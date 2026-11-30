#!/bin/bash
# 回退到原厂 4.3.3 内核（使用 install-boot.sh 之前备份的 cmdline）
set -e
B=${BOOTDIR:-/boot}

[ "$(id -u)" = 0 ] || { echo "需要 root 权限"; exit 1; }
[ -f "$B/cmdline.4.3.3.bak" ] || { echo "缺少 $B/cmdline.4.3.3.bak，无法回退"; exit 1; }

# 自动识别原厂内核文件名（可能是 vmlinuz-4.3.3.001+ 或 vmlinuz-4.3.3）
V=$(ls "$B"/vmlinuz-4.3.3* 2>/dev/null | head -n1)
R=$(ls "$B"/initrd.img-4.3.3* 2>/dev/null | head -n1)
[ -n "$V" ] || { echo "找不到 /boot/vmlinuz-4.3.3*"; exit 1; }

cp -f "$B/cmdline.4.3.3.bak" "$B/cmdline"
ln -sfn "$(basename "$V")" "$B/bzImage"
if [ -n "$R" ]; then
	ln -sfn "$(basename "$R")" "$B/ramdisk"
fi
sync

echo "== 已回退 =="
ls -l "$B/bzImage" "$B/ramdisk"
cat "$B/cmdline"
echo "重启生效：reboot"
