#!/usr/bin/env bash
# 生成最小 initramfs（busybox），挂载 /dev/mmcblk0p1 后 switch_root
# 用法：W=/path/to/work OUT=/path/to/out ./scripts/build-initramfs-boot.sh
set -euo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
W=${W:-$HOME/ws215i/initramfs-boot}
OUT=${OUT:-$REPO/out}
BB=$(command -v busybox) || { echo "需要 busybox（apt install busybox-static）"; exit 1; }

rm -rf "$W"
mkdir -p "$W/bin" "$W/proc" "$W/sys" "$W/dev" "$W/newroot"
cp "$BB" "$W/bin/busybox"
cat > "$W/init" <<'EOF'
#!/bin/busybox sh
/bin/busybox --install -s /bin 2>/dev/null
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null
mkdir -p /newroot
i=0
while [ $i -lt 30 ]; do
  if [ -b /dev/mmcblk0p1 ]; then break; fi
  sleep 0.5; i=$((i+1))
done
mount -t ext4 -o rw /dev/mmcblk0p1 /newroot || {
  echo "BOOTINIT: mount root failed" > /dev/kmsg
  exec sh
}
echo "BOOTINIT: root mounted, switching" > /dev/kmsg
exec switch_root /newroot /sbin/init
EOF
chmod +x "$W/init"
mkdir -p "$OUT"
cd "$W"
find . | cpio -o -H newc 2>/dev/null | gzip -9 > "$OUT/initramfs-boot.gz"
ls -lh "$OUT/initramfs-boot.gz"
