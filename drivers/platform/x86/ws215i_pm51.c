// SPDX-License-Identifier: GPL-2.0
/*
 * ws215i / Inventec Barcelona (Intel CE5300) PM51(8051) vUART 驱动
 *
 *  - 看门狗：启动时 pm51_wdtset(0)，之后每 200ms 读电源键 GPIO 兼作喂狗
 *  - 风扇：/proc/FAN_io 读 RPM，写 PWM duty
 *  - LED/GPIO：/proc/BOARD_io，兼容厂商 S_LED/A_LED/U_LED/W_LED/WF_LED/PWR_LED/ZB_RST/W_DIS/WOL_EN
 *  - 电源键：连续按下约 1 秒触发 orderly_poweroff
 *  - 关机：CE53xx 专用 outb(0x4, 0xcf9)（Intel PR29 / 原厂 4.3.3 做法）
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/reboot.h>
#include <linux/init.h>
#include <linux/wait.h>
#include <linux/fs.h>
#include <linux/watchdog.h>
#include <linux/miscdevice.h>
#include <linux/pci.h>

#define VUART_BASE		0x3e8
#define VUART_LSR		(VUART_BASE + 5)

#define SYNC_BYTE		0xaa
#define CMD_VERSION		9
#define CMD_LED			19
#define CMD_PWM_FAN		20
#define CMD_GPIO		22
#define CMD_WDT_SET		25
#define CMD_GPIO_READ		29
#define WDT_WARM_RESET		1
#define WDT_COLD_RESET		2

#define PM_PWR_BTN		17
#define LED_POWER		0
#define LED_ON			1
#define LED_OFF			0
#define LED_BLINK		2

#define HB_INTERVAL_MS		200
#define CHAR_DELAY_US		1041
#define RX_SPIN			200
#define PWR_PRESS_LIMIT		5

static DEFINE_MUTEX(pm51_lock);
static struct delayed_work pm51_hb_work;
static u8 pwr_btn_state = 1;
static int pwr_press_cnt;
static bool pwr_seen_released;

/* /dev/BOARD_event：与厂商接口一致的事件字符串 */
static DECLARE_WAIT_QUEUE_HEAD(board_event_wq);
static DEFINE_MUTEX(board_msg_lock);
static char board_msg[32];
static u8 copy_btn_state = 1;
static u8 rst_btn_state = 1;

static void board_event_send(const char *msg)
{
	mutex_lock(&board_msg_lock);
	strscpy(board_msg, msg, sizeof(board_msg));
	mutex_unlock(&board_msg_lock);
	wake_up_interruptible(&board_event_wq);
}

/* 厂商接口是 /proc/BOARD_event，这里保持同名 proc 入口 */
static int board_event_finished;

static ssize_t board_event_proc_read(struct file *f, char __user *buf,
				     size_t len, loff_t *ppos)
{
	size_t n;

	/* 与厂商一致：读完一次后下一次返回 EOF */
	if (board_event_finished) {
		board_event_finished = 0;
		return 0;
	}
	if (wait_event_interruptible(board_event_wq, board_msg[0] != '\0'))
		return -ERESTARTSYS;
	mutex_lock(&board_msg_lock);
	n = strnlen(board_msg, sizeof(board_msg));
	if (n > len)
		n = len;
	if (copy_to_user(buf, board_msg, n)) {
		mutex_unlock(&board_msg_lock);
		return -EFAULT;
	}
	/* 与厂商一致：Message 不清空，重复读返回同一状态 */
	board_event_finished = 1;
	mutex_unlock(&board_msg_lock);
	return n;
}

static const struct proc_ops board_event_proc_ops = {
	.proc_read	= board_event_proc_read,
};

static u8 to_hex(u8 v)
{
	return v < 10 ? '0' + v : 'A' + v - 10;
}

static int from_hex(u8 c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

static int encode_cmd(const u8 *in, int n, u8 *out)
{
	u8 sum = 0;
	int i;
	u8 *p = out;

	p[0] = SYNC_BYTE;
	p[1] = 2 * n;
	p += 2;
	for (i = 0; i < n; i++) {
		sum += in[i];
		*p++ = to_hex((in[i] >> 4) & 0x0f);
		*p++ = to_hex(in[i] & 0x0f);
	}
	*p++ = to_hex((sum >> 4) & 0x0f);
	*p++ = to_hex(sum & 0x0f);
	return 2 * n + 4;
}

static void pm51_drain(void)
{
	int i;

	for (i = 0; i < 64 && (inb(VUART_LSR) & 1); i++)
		inb(VUART_BASE);
}

static int wait_rx(void)
{
	int i;

	for (i = 0; i < RX_SPIN; i++) {
		if (inb(VUART_LSR) & 1)
			return 0;
		udelay(500);
	}
	return -ETIMEDOUT;
}

/* 发送并解析回复，out 为去掉命令字节后的数据，返回数据长度 */
static int pm51_xfer(const u8 *in, int n, u8 *out, int outsz)
{
	u8 enc[64];
	int len = encode_cmd(in, n, enc);
	int i, ret = 0, bytes;
	u8 b, rlen;

	mutex_lock(&pm51_lock);
	pm51_drain();
	for (i = 0; i < len; i++) {
		outb(enc[i], VUART_BASE);
		udelay(CHAR_DELAY_US);
	}
	if (wait_rx()) {
		ret = -ETIMEDOUT;
		goto out;
	}
	if (inb(VUART_BASE) != SYNC_BYTE) {
		ret = -ENODEV;
		goto out;
	}
	if (2 * n == 6) {	/* 3 字节负载只有 ACK */
		ret = 0;
		goto out;
	}
	for (i = 0; i < RX_SPIN; i++) {
		if (inb(VUART_BASE) == SYNC_BYTE)
			break;
		udelay(CHAR_DELAY_US);
	}
	if (i == RX_SPIN) {
		ret = -ENODEV;
		goto out;
	}
	if (wait_rx()) {
		ret = -ETIMEDOUT;
		goto out;
	}
	rlen = inb(VUART_BASE);
	bytes = rlen / 2;
	for (i = 0; i < bytes; i++) {
		int hi, lo;

		if (wait_rx()) {
			ret = -ETIMEDOUT;
			goto out;
		}
		hi = from_hex(inb(VUART_BASE));
		if (wait_rx()) {
			ret = -ETIMEDOUT;
			goto out;
		}
		lo = from_hex(inb(VUART_BASE));
		if (hi < 0 || lo < 0) {
			ret = -EIO;
			goto out;
		}
		b = (hi << 4) | lo;
		if (i >= 1 && (i - 1) < outsz)
			out[i - 1] = b;
	}
	ret = bytes > 0 ? bytes - 1 : 0;
out:
	pm51_drain();
	mutex_unlock(&pm51_lock);
	return ret;
}

static int pm51_wdt_set(u8 val)
{
	u8 cmd[13] = { CMD_WDT_SET, WDT_COLD_RESET, val, 0, val, 0, 1,
		       WDT_WARM_RESET, val, 0, val, 0, 1 };

	return pm51_xfer(cmd, sizeof(cmd), NULL, 0) < 0 ? -EIO : 0;
}

static int pm51_read_rpm(u16 *rpm)
{
	u8 cmd[2] = { CMD_PWM_FAN, 100 };
	u8 buf[8] = { 0 };
	int ret = pm51_xfer(cmd, sizeof(cmd), buf, sizeof(buf));

	if (ret < 2)
		return -EIO;
	*rpm = (buf[1] << 8) | buf[0];
	return 0;
}

static int pm51_write_fan(u8 duty)
{
	u8 cmd[3] = { CMD_PWM_FAN, duty, 0 };

	return pm51_xfer(cmd, sizeof(cmd), NULL, 0) < 0 ? -EIO : 0;
}

static int pm51_write_led(u8 num, u8 status)
{
	u8 cmd[3] = { CMD_LED, num, status };

	return pm51_xfer(cmd, sizeof(cmd), NULL, 0) < 0 ? -EIO : 0;
}

static int pm51_read_led(u8 num, u8 *status)
{
	u8 cmd[2] = { CMD_LED, num + 8 };
	u8 buf[4] = { 0 };
	int ret = pm51_xfer(cmd, sizeof(cmd), buf, sizeof(buf));

	/* 回复格式: [cmd][len][status]，数据从第 2 个负载字节开始 */
	if (ret < 2)
		return -EIO;
	*status = buf[1];
	return 0;
}

static int pm51_read_gpio(u8 pin, u8 *val)
{
	u8 cmd[2] = { CMD_GPIO_READ, pin };
	u8 buf[4] = { 0 };
	int ret = pm51_xfer(cmd, sizeof(cmd), buf, sizeof(buf));

	/* 回复格式: [cmd][pin][value] */
	if (ret < 2)
		return -EIO;
	*val = buf[1];
	return 0;
}

static int pm51_write_gpio(u8 pin, u8 val)
{
	u8 cmd[3] = { CMD_GPIO, pin, val };

	return pm51_xfer(cmd, sizeof(cmd), NULL, 0) < 0 ? -EIO : 0;
}

static int pm51_read_version(char *buf, int sz)
{
	u8 cmd[1] = { CMD_VERSION };
	u8 rsp[32] = { 0 };
	int ret, len, i;

	ret = pm51_xfer(cmd, 1, rsp, sizeof(rsp));
	if (ret < 1)
		return -EIO;
	len = min_t(int, rsp[0], ret - 1);
	if (len <= 0 || len >= sz)
		return -ENODATA;
	for (i = 0; i < len; i++)
		buf[i] = (char)rsp[1 + i];
	buf[len] = '\0';
	return 0;
}

/* ---------------- SATA 活动灯 ---------------- */
/*
 * 复刻厂商 4.3.3（arch/x86/platform/ce5300/iec_board.c）的两态控制：
 *   白灯 = 在位/活动，tray i 对应 LED(i+1)
 *          在位空闲常亮(1)；有 IO 时切 7 —— 固件自带“分周期快闪”：
 *          快闪几下、停一瞬、再快闪几下，如此往复
 *   红灯 = 在位状态，tray i 对应 LED(i+3)
 *          在位熄灭(0)；掉线/空位点亮(1)
 * 与原厂一致：只在状态变化时写 PM51（vUART 每次写约 1ms/字符），
 * 不做保持/迟滞，IO 停止的下一拍立刻回到常亮。
 * index 语义：act >= DISK_LED_ENABLE 时传 tray_id(1..2)，否则传 host_no(0..1)。
 */
#define SATA_LED_INTERVAL_MS	50
#define SATA_DISK_NUM		2
#define DISK_ACT_QUEUED		0
#define DISK_ACT_DONE		1
#define DISK_LED_ENABLE		4
#define DISK_LED_DISABLE	5
/* 厂商固件：2 = 慢闪，3 = 持续快闪，7 = 分周期快闪（节奏最自然） */
#define LED_BLINK_CYCLE		7

static u8 disk_led_en[SATA_DISK_NUM];
static u8 disk_qc_new[SATA_DISK_NUM];	/* 这一拍是否有 IO */
static u8 disk_qc_cur[SATA_DISK_NUM];	/* 已写入白灯的状态 */
static s8 disk_qc_fail[SATA_DISK_NUM] = { -1, -1 };	/* -1 = 无需写红灯 */
static struct delayed_work sata_led_work;

void ws215i_disk_access(int index, int act)
{
	if (act >= DISK_LED_ENABLE)
		index--;
	if (index < 0 || index >= SATA_DISK_NUM)
		return;

	switch (act) {
	case DISK_LED_ENABLE:
		disk_qc_new[index] = LED_ON;
		disk_qc_fail[index] = 0;
		disk_led_en[index] = 1;
		return;
	case DISK_LED_DISABLE:
		disk_qc_fail[index] = 1;
		disk_led_en[index] = 0;
		return;
	}

	/* 未启用的盘位不响应 IO */
	if (!disk_led_en[index])
		return;
	/* 命令下发：标记本拍有 IO，活动灯切到分周期快闪；完成事件无需处理 */
	if (act == DISK_ACT_QUEUED)
		disk_qc_new[index] = LED_BLINK_CYCLE;
}
EXPORT_SYMBOL_GPL(ws215i_disk_access);

static void sata_led_routine(struct work_struct *w)
{
	int i;

	for (i = 0; i < SATA_DISK_NUM; i++) {
		u8 act;

		if (disk_led_en[i]) {
			act = disk_qc_new[i];
			disk_qc_new[i] = LED_ON;
		} else {
			act = LED_OFF;
		}

		/* 与厂商一致：只在状态变化时写，红灯随白灯一起更新 */
		if (disk_qc_cur[i] == act)
			continue;
		pm51_write_led(i + 1, act);
		if (disk_qc_fail[i] >= 0) {
			pm51_write_led(i + 3, disk_qc_fail[i]);
			disk_qc_fail[i] = -1;
		}
		disk_qc_cur[i] = act;
	}

	schedule_delayed_work(&sata_led_work,
			      msecs_to_jiffies(SATA_LED_INTERVAL_MS));
}

/* ---------------- 标准 /dev/watchdog ---------------- */
/*
 * pm51_wdtset(val) 的单位为 100ms（厂商 init 用 100 表示 10 秒，
 * 超时后调用 pm51_wdtset(1) 立即复位）。读电源键 GPIO 即为心跳。
 */
#define WDT_UNIT_MS		100
#define WDT_MAX_SEC		(255 * WDT_UNIT_MS / 1000)

static bool nowayout;
module_param(nowayout, bool, 0444);
MODULE_PARM_DESC(nowayout, "Watchdog cannot be stopped once started (default=0)");

static unsigned int wdt_timeout = 10;
module_param(wdt_timeout, uint, 0444);
MODULE_PARM_DESC(wdt_timeout, "Watchdog timeout in seconds (default=10)");

static int ws215i_wdt_arm(unsigned int sec)
{
	unsigned int units = sec * 1000 / WDT_UNIT_MS;

	return pm51_wdt_set((u8)min_t(unsigned int, units, 255)) ? -EIO : 0;
}

static int ws215i_wdt_start(struct watchdog_device *wdd)
{
	return ws215i_wdt_arm(wdd->timeout);
}

static int ws215i_wdt_stop(struct watchdog_device *wdd)
{
	return pm51_wdt_set(0) ? -EIO : 0;
}

static int ws215i_wdt_ping(struct watchdog_device *wdd)
{
	u8 v;

	return pm51_read_gpio(PM_PWR_BTN, &v);
}

static int ws215i_wdt_set_timeout(struct watchdog_device *wdd, unsigned int t)
{
	wdd->timeout = t;
	if (watchdog_active(wdd))
		return ws215i_wdt_arm(t);
	return 0;
}

static const struct watchdog_info ws215i_wdt_info = {
	.identity	= "ws215i-pm51",
	.options	= WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING | WDIOF_MAGICCLOSE,
};

static const struct watchdog_ops ws215i_wdt_ops = {
	.owner		= THIS_MODULE,
	.start		= ws215i_wdt_start,
	.stop		= ws215i_wdt_stop,
	.ping		= ws215i_wdt_ping,
	.set_timeout	= ws215i_wdt_set_timeout,
};

static struct watchdog_device ws215i_wdd = {
	.info		= &ws215i_wdt_info,
	.ops		= &ws215i_wdt_ops,
	.min_timeout	= 1,
	.max_timeout	= WDT_MAX_SEC,
	.timeout	= 10,
};

static void pm51_hb(struct work_struct *w)
{
	u8 v = 1;

	if (!pm51_read_gpio(PM_PWR_BTN, &v)) {
		bool changed = (v != pwr_btn_state);

		pwr_btn_state = v;
		if (v) {
			/* 与厂商一致：无按键时恢复到 NOBTN 状态 */
			if (changed)
				board_event_send("NOBTN ON\n");
			pwr_seen_released = true;
			pwr_press_cnt = 0;
		} else if (pwr_seen_released) {
			if (pwr_press_cnt == 0)
				board_event_send("PWR ON\n");
			if (++pwr_press_cnt >= PWR_PRESS_LIMIT) {
				pwr_press_cnt = 0;
				pr_info("ws215i-pm51: power button pressed, powering off\n");
				orderly_poweroff(true);
			}
		}
	}
	schedule_delayed_work(&pm51_hb_work,
			      msecs_to_jiffies(HB_INTERVAL_MS));
}

/* ---------------- /proc/FAN_io ---------------- */

static int fan_show(struct seq_file *m, void *v)
{
	u16 rpm = 0;
	int ret = pm51_read_rpm(&rpm);

	if (ret)
		seq_puts(m, "-1\n");
	else
		seq_printf(m, "%u\n", rpm);
	return 0;
}

static int fan_open(struct inode *inode, struct file *file)
{
	return single_open(file, fan_show, NULL);
}

static ssize_t fan_write(struct file *file, const char __user *buf,
			 size_t len, loff_t *ppos)
{
	unsigned long val;
	char tmp[16];

	if (len == 0 || len >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';
	if (kstrtoul(tmp, 10, &val))
		return -EINVAL;
	pm51_write_fan((u8)min_t(unsigned long, val, 99));
	return len;
}

static const struct proc_ops fan_proc_ops = {
	.proc_open	= fan_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= fan_write,
};

/* ---------------- /proc/BOARD_io ---------------- */

static int board_show(struct seq_file *m, void *v)
{
	/* 3 = 快闪（厂商 LED_BLINK2），实机确认；刷机脚本用它表示“正在刷机” */
	static const char * const pwr_st[4] = { "OFF", "ON", "BLINK", "BLINK_FAST" };
	static const char * const u_st[5] = { "OFF", "ON", "BLINK", "BLINK1", "OFF" };
	u8 u = 0, pwr = 0;

	pm51_read_led(7, &u);
	pm51_read_led(LED_POWER, &pwr);
	/* 与厂商一致：>3 时显示 "-" */
	if (pwr > 3)
		pwr = 3;
	if (u > 4)
		u = 0;
	seq_printf(m, "MODELNAME: Barcelona\n");
	seq_printf(m, "MBTYPE: Barcelona\n");
	seq_printf(m, "Recovery button: %s\n", rst_btn_state ? "OFF" : "ON");
	seq_printf(m, "Copy button: %s\n", copy_btn_state ? "OFF" : "ON");
	seq_printf(m, "U_LED: %s\n", u_st[u]);
	seq_printf(m, "UF_LED: %s\n", u == 4 ? "ON" : "OFF");
	seq_printf(m, "LED_Power: %s\n", pwr_st[pwr]);
	seq_printf(m, "PM_GPIO17: %s\n", pwr_btn_state ? "HIGH" : "LOW");
	return 0;
}

static int board_open(struct inode *inode, struct file *file)
{
	return single_open(file, board_show, NULL);
}

static ssize_t board_write(struct file *file, const char __user *buf,
			   size_t len, loff_t *ppos)
{
	char tmp[64], item[16];
	int num = 0, status = 0, n;

	if (len == 0 || len >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';

	n = sscanf(tmp, "%15s %d %d", item, &num, &status);
	if (n < 2)
		return -EINVAL;
	if (n == 2) {
		status = num;
		num = 0;
	}

	if (!strncmp(item, "S_LED", 5)) {
		if (n == 3 && num > 0)
			pm51_write_led(num + 2, status);
	} else if (!strncmp(item, "A_LED", 5)) {
		if (n == 3 && num > 0)
			pm51_write_led(num, status);
	} else if (!strncmp(item, "U_LED", 5)) {
		pm51_write_led(7, status);
	} else if (!strncmp(item, "W_LED", 5)) {
		pm51_write_led(5, status);
	} else if (!strncmp(item, "WF_LED", 6)) {
		pm51_write_led(6, status);
	} else if (!strncmp(item, "PWR_LED", 7)) {
		pm51_write_led(LED_POWER, status);
	} else if (!strncmp(item, "ZB_RST", 6)) {
		pm51_write_gpio(5, status);
	} else if (!strncmp(item, "W_DIS", 5)) {
		pm51_write_gpio(21, status);
	} else if (!strncmp(item, "WOL_EN", 6)) {
		pm51_write_gpio(4, status);
	}
	*ppos = 0;
	return len;
}

static const struct proc_ops board_proc_ops = {
	.proc_open	= board_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= board_write,
};

/*
 * PM51 vUART 的 0x3e8 来自 2015 年固件为 PCI 设备 00:1e.0 分配的 I/O BAR。
 * 找到覆盖该端口的 BAR 并声明占用，避免 8250 等驱动再次探测同一端口；
 * 找不到或已被其他驱动占用时只告警，保持原有功能可用。
 */
static int pm51_claim_vuart(void)
{
	struct pci_dev *pdev = NULL;
	int bar;

	for_each_pci_dev(pdev) {
		for (bar = 0; bar < PCI_STD_NUM_BARS; bar++) {
			struct resource *r = &pdev->resource[bar];

			if (!(r->flags & IORESOURCE_IO))
				continue;
			if (r->start > VUART_BASE || r->end < VUART_LSR)
				continue;
			if (!pci_request_region(pdev, bar, "ws215i_pm51")) {
				pci_dev_put(pdev);
				return 0;
			}
		}
	}
	return -EBUSY;
}

/* ---------------- CE53xx 关机 ---------------- */
/*
 * CF9 位 2 会真正切断整机电源，与原厂 4.3.3 native_machine_power_off 一致。
 * 5.15 没有 sys_off 框架，由 device_initcall 覆盖 ACPI 在 subsys_initcall
 * 阶段设置的 pm_power_off。
 */
extern void (*pm_power_off)(void);

static void ws215i_power_off(void)
{
	local_irq_disable();
	while (1) {
		outb(0x4, 0xcf9);
		udelay(50);
	}
}

/*
 * 关机/重启前（reboot_notifier 对 SYS_POWER_OFF 与 SYS_RESTART 都会触发）：
 * - 停掉 PM51 看门狗，避免关机/卸载盘耗时超过超时值时被硬复位；
 * - 熄灭托盘灯 1~7，与厂商初始化/重启行为一致，避免灯停在半亮/半闪状态。
 * 电源灯（LED 0）不动，保留厂商"电源灯常闪"的语义。
 */
static int ws215i_reboot_notify(struct notifier_block *nb,
				unsigned long action, void *data)
{
	int i;

	pm51_wdt_set(0);
	for (i = 1; i <= 7; i++)
		pm51_write_led(i, LED_OFF);

	pr_info("ws215i-pm51: shutdown/reboot, watchdog stopped, tray LEDs off\n");
	return NOTIFY_DONE;
}

static struct notifier_block ws215i_reboot_nb = {
	.notifier_call = ws215i_reboot_notify,
};

static int __init ws215i_pm51_init(void)
{
	u16 rpm = 0;
	char ver[24];
	int i, ret;

	ret = pm51_claim_vuart();
	if (ret)
		pr_warn("ws215i-pm51: vUART 0x%x not free/not found, continue anyway\n",
			VUART_BASE);
	else
		pr_info("ws215i-pm51: vUART 0x%x-0x%x claimed\n",
			VUART_BASE, VUART_BASE + 7);

	/* 冷启动后 8051 可能还没准备好，第一个事务偶发超时，重试几次 */
	for (i = 0; i < 3; i++) {
		ret = pm51_read_version(ver, sizeof(ver));
		if (!ret)
			break;
		msleep(50);
	}
	if (!ret)
		pr_info("ws215i-pm51: 8051 fw version %s\n", ver);
	else
		pr_warn("ws215i-pm51: read 8051 fw version failed\n");

	/*
	 * 与厂商一致：初始 arm 10 秒看门狗（100 x 100ms），
	 * 由 200ms 心跳读电源键 GPIO 持续喂狗。
	 */
	ret = pm51_wdt_set(100);
	pr_info("ws215i-pm51: arm 10s watchdog %s\n", ret ? "failed" : "ok");

	if (!pm51_read_rpm(&rpm))
		pr_info("ws215i-pm51: fan %u rpm\n", rpm);
	else
		pr_warn("ws215i-pm51: read fan tach failed\n");

	/* 与厂商初始化一致：电源灯闪烁，其余灯关闭 */
	pm51_write_led(LED_POWER, LED_BLINK);
	for (i = 1; i <= 7; i++)
		pm51_write_led(i, LED_OFF);

	{
		u8 v = 0xff;
		if (!pm51_read_gpio(PM_PWR_BTN, &v))
			pr_info("ws215i-pm51: power button idle state=%u\n", v);
	}

	/* proc 权限与厂商一致：FAN_io/BOARD_io 0444，BOARD_event 0400 */
	proc_create("FAN_io", 0444, NULL, &fan_proc_ops);
	proc_create("BOARD_io", 0444, NULL, &board_proc_ops);
	if (!proc_create("BOARD_event", 0400, NULL, &board_event_proc_ops))
		pr_warn("ws215i-pm51: create /proc/BOARD_event failed\n");
	else
		board_event_send("NOBTN ON\n");

	ws215i_wdd.timeout = clamp_t(unsigned int, wdt_timeout, 1, WDT_MAX_SEC);
	watchdog_set_nowayout(&ws215i_wdd, nowayout);
	ret = watchdog_register_device(&ws215i_wdd);
	if (ret)
		pr_warn("ws215i-pm51: register /dev/watchdog failed (%d)\n", ret);
	else
		pr_info("ws215i-pm51: /dev/watchdog ready (timeout %us)\n",
			ws215i_wdd.timeout);

	INIT_DELAYED_WORK(&pm51_hb_work, pm51_hb);
	schedule_delayed_work(&pm51_hb_work, 0);

	INIT_DELAYED_WORK(&sata_led_work, sata_led_routine);
	schedule_delayed_work(&sata_led_work, 0);

	pm_power_off = ws215i_power_off;

	ret = register_reboot_notifier(&ws215i_reboot_nb);
	if (ret)
		pr_warn("ws215i-pm51: register reboot notifier failed (%d)\n", ret);

	return 0;
}
device_initcall(ws215i_pm51_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PM51 vUART watchdog/fan/LED/poweroff driver for Inventec Barcelona / ws215i");
