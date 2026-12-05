# ws215i 5.15 内核（Inventec Barcelona / Intel Atom CE5300）

让 **ws215i / WS215i**（原厂 Ubuntu 16.04 + Linux 4.3.3）运行 5.15.227 LTS，并补齐原厂 PM51(8051) 板级功能。

本仓库只放"改动量很小、可复现"的部分，不放 1.8G 内核整树：

```
drivers/platform/x86/ws215i_pm51.c     PM51 vUART 驱动（风扇/LED/GPIO/电源键/看门狗/SATA 活动灯）
patches/0001-sata-led-hooks.patch      在 libata-core.c、sd.c 注入活动灯钩子
config/config-5.15.227-ws215i          完整 .config（可直接使用）
config/ws215i-5.15.fragment            配置要点说明
scripts/rebuild-kernel.sh              打补丁 + 编译 + 收集 bzImage/modules
scripts/build-initramfs-boot.sh        生成最小 initramfs（busybox）
scripts/make-dist-package.sh           打成离线升级包（分发给其它用户）
scripts/install-boot.sh                设备端安装脚本（root）
scripts/rollback-to-4.3.3.sh           回退原厂内核
scripts/ws215i-fan.sh / .service       风扇 + 电源灯温控守护（可选）
scripts/10-watchdog.conf               systemd RuntimeWatchdogSec=20s（可选）
```

## 内核相对原厂 4.3.3 的变化

| 功能 | 说明 |
| --- | --- |
| `/proc/FAN_io` | 读 RPM、写 PWM（0–99），与原厂接口一致 |
| `/proc/BOARD_io` | 原厂 LED/GPIO 命令（S_LED/A_LED/U_LED/W_LED/WF_LED/PWR_LED/ZB_RST/W_DIS/WOL_EN） |
| `/proc/BOARD_event` | 电源键/复位键事件（原厂接口） |
| 电源键 | 长按约 1 秒触发 `orderly_poweroff` |
| `/dev/watchdog` | 标准 watchdog 设备（`ws215i-pm51`），由 PM51 硬件看门狗实现 |
| SATA 活动灯 | 通过 libata/sd 钩子驱动，50ms 工作队列写 vUART |
| 关机 | CE53xx 专用 `outb(0x4, 0xcf9)` |

关键约束：

- **`8250.nr_uarts=0` 必须写进 cmdline**。0x3e8 是 2015 年固件分配给 PCI 设备 `00:1e.0` 的 I/O BAR，PM51 vUART 就在其中；驱动会通过 `pci_request_region` 声明占用该 BAR，但 8250 若抢先探测仍会冲突，导致风扇/看门狗/电源键/活动灯全部失效。
- **`rw pci=nocrs` 必须写进 cmdline**。5.15 需要 `rw` 才能以读写方式挂载根分区；CE5300 的 ACPI `_CRS` 会干扰 PCI 资源分配，必须 `pci=nocrs`。
- 通用分发包里**不要**写静态 IP / netconsole（`ip=...`、`netconsole=...` 只用于调试）。
- `CONFIG_WATCHDOG_CORE` 必须是 `=y`（驱动内置，不能等模块加载）。
- 看门狗说明：PM51 由内核每 200ms 读电源键 GPIO 持续喂狗，`RuntimeWatchdogSec=20s` 只能兜住整机/内核级卡死；用户态卡死但内核心跳正常时不会复位（与厂商 4.3.3 行为一致）。

上游厂商源码参考：<https://github.com/matianfu/barcelona-4.3.3>。厂商驱动位于
`arch/x86/platform/ce5300/iec_board.c` 与 `pm51_gpio.c`；已核对风扇/LED/看门狗命令与厂商一致。
厂商未对 0x3e8 做 `request_region`，本仓库额外用 `pci_request_region` 声明占用对应 BAR。

## Docker / NAS 支持（5.15.226 build 18 起）

`5.15.226-ws215i-18` 起补齐了 Docker/NAS 常用能力（大部分为模块 `=m`，不影响无 initramfs 启动的约束）：

- cgroup：`MEMCG`(+`MEMCG_SWAP`)、`CGROUP_DEVICE/PIDS/NET_PRIO/NET_CLASSID/HUGETLB`、`CFS_BANDWIDTH`、`BLK_CGROUP`+`BLK_DEV_THROTTLING`、`CGROUP_BPF`
- namespace：`USER_NS`（支持 rootless / userns-remap）、`SECCOMP_FILTER`
- 网络：nftables（`NF_TABLES`/`INET`/`NETDEV` + `NFT_*` + `NFT_COMPAT`）、`BRIDGE_NETFILTER`、xt comment/limit/multiport/owner/iprange/physdev/bpf/mark/redirect/netmap、ipset、ip6 nat
- 文件系统：FUSE、NTFS3、exFAT、CIFS、NFSD、SQUASHFS(+zstd)、FANOTIFY
- VPN/高级网络：WireGuard、PPP(+MPPE/PPPoE/L2TP)、macvlan、ipvlan、802.1Q、bonding、vxlan
- 拥塞控制：BBR、fq、fq_codel、htb、ingress、cls_u32/fw/bpf（默认仍是 cubic + pfifo_fast，可用 sysctl/tc 切换）

说明：同样这些软件直接装在宿主机上时，内核侧需求与容器内基本一致；Docker 额外依赖 overlayfs、veth/bridge、nf_tables、cgroups、namespace、seccomp。

## 构建

环境：Ubuntu 22.04/24.04 或 WSL2，依赖：

```bash
sudo apt install build-essential bc bison flex libelf-dev libssl-dev \
                 dpkg-dev fakeroot rsync kmod cpio busybox-static
```

```bash
wget https://cdn.kernel.org/pub/linux/kernel/v5.x/linux-5.15.227.tar.xz
tar xf linux-5.15.227.tar.xz
SRC=$PWD/linux-5.15.227 ./scripts/rebuild-kernel.sh
W=$PWD/initramfs-boot ./scripts/build-initramfs-boot.sh
```

产物在 `out/`：

```
bzImage-5.15.227-ws215i
modules-5.15.227-ws215i.tar.gz
initramfs-boot.gz
```

打离线升级包：

```bash
./scripts/make-dist-package.sh
# => out/ws215i-kernel-5.15.227-ws215i.tar.gz
```

## 安装到 ws215i 设备

设备端已开启原厂系统，root 权限：

```bash
# PC 侧
scp out/ws215i-kernel-5.15.227-ws215i.tar.gz root@<设备IP>:/tmp/
# 设备侧
cd /tmp && tar xzf ws215i-kernel-5.15.227-ws215i.tar.gz
cd ws215i-kernel-5.15.227-ws215i
sudo bash install-boot.sh
sudo reboot
```

安装脚本会：

1. 首次安装备份 `/boot/cmdline` → `/boot/cmdline.4.3.3.bak`
2. 安装 `vmlinuz-5.15.227-ws215i`、`initrd.img-5.15.227-ws215i`
3. 解压模块到 `/lib/modules/5.15.227-ws215i` 并 `depmod`
4. 写通用 cmdline（无静态 IP）
5. 把 `/boot/bzImage`、`/boot/ramdisk` 指向新内核
6. 安装回退脚本 `/boot/rollback-to-4.3.3.sh`

回退：

```bash
sudo bash /boot/rollback-to-4.3.3.sh && sudo reboot
```

## 构建刷机镜像

配合 [wisnuc-installer](https://github.com/zhuwenbing/wisnuc-installer)：把本仓库产出的
`linux-image-5.15.227-ws215i_*.deb` 放进 `assets/`，installer 的 rootfs 构建脚本会：

- 安装 5.15 内核 deb 并 `apt-mark hold`
- 建立 `/boot/bzImage` → `vmlinuz-5.15.227-ws215i`、`/boot/ramdisk` → `initrd.img-5.15.227-ws215i`
- 写入带 `rw pci=nocrs 8250.nr_uarts=0` 的 cmdline

详见 installer 仓库 README。

## 验证（设备上）

```bash
uname -r                                # 5.15.227-ws215i
cat /proc/FAN_io                        # 风扇 RPM
echo 25 | sudo tee /proc/FAN_io         # 设置 PWM
ls -l /dev/watchdog                     # 标准 watchdog 设备
systemctl show -p RuntimeWatchdogUSec   # 20s 心跳
```

## 分享

仓库：<https://github.com/zhuwenbing/ws215i-kernel-5.15>

预编译的 `linux-image` / `linux-headers` deb 发布在 Releases 页面：<https://github.com/zhuwenbing/ws215i-kernel-5.15/releases>
