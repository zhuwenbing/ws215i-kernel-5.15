#!/bin/bash
# ws215i（Inventec Barcelona / Intel CE5300）5.15 内核安装脚本
# 适配原厂 4.3.3 系统的 /boot 布局（bzImage / ramdisk 两个符号链接）
# 在目标设备上以 root 运行；同目录需有：
#   vmlinuz-5.15.226-ws215i
#   initrd.img-5.15.226-ws215i
#   modules-5.15.226-ws215i.tar.gz
#   rollback-to-4.3.3.sh
set -e

KREL=5.15.226-ws215i
HERE=$(cd "$(dirname "$0")" && pwd)
B=${BOOTDIR:-/boot}

[ "$(id -u)" = 0 ] || { echo "需要 root 权限"; exit 1; }
for f in "vmlinuz-$KREL" "initrd.img-$KREL" "modules-$KREL.tar.gz" "rollback-to-4.3.3.sh"; do
	[ -f "$HERE/$f" ] || { echo "缺少 $HERE/$f"; exit 1; }
done

echo "== 备份原厂 cmdline（仅首次） =="
if [ -f "$B/cmdline" ] && [ ! -f "$B/cmdline.4.3.3.bak" ]; then
	cp -f "$B/cmdline" "$B/cmdline.4.3.3.bak"
fi

echo "== 安装内核 / initramfs / 模块 =="
cp -f "$HERE/vmlinuz-$KREL" "$B/vmlinuz-$KREL"
cp -f "$HERE/initrd.img-$KREL" "$B/initrd.img-$KREL"
mkdir -p /lib/modules
tar -C /lib/modules -xzf "$HERE/modules-$KREL.tar.gz"
command -v depmod >/dev/null 2>&1 && depmod -a "$KREL"

echo "== 写 cmdline =="
# 说明：8250.nr_uarts=0 必须保留，否则 8250 串口驱动会占用 0x3e8，
# 与 PM51(8051) vUART 冲突，风扇/看门狗/电源键全部失效。
cat > "$B/cmdline" <<EOF
console=tty0 console=ttyS0,115200 root=/dev/mmcblk0p1 rootwait rw pci=nocrs panic=10 8250.nr_uarts=0
EOF

echo "== 切换 bzImage / ramdisk 符号链接 =="
ln -sfn "vmlinuz-$KREL" "$B/bzImage"
ln -sfn "initrd.img-$KREL" "$B/ramdisk"
install -m 0755 "$HERE/rollback-to-4.3.3.sh" "$B/rollback-to-4.3.3.sh"
sync

echo "== 完成，当前 /boot =="
ls -l "$B" | sed -n '1,40p'
echo "== cmdline =="
cat "$B/cmdline"
echo
echo "重启后生效：reboot"
echo "回退原厂内核：sudo bash $B/rollback-to-4.3.3.sh && reboot"
