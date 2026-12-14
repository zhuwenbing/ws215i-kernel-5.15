#!/usr/bin/env bash
# 把 out/ 下的编译产物打成可离线分发的升级包（任意 ws215i 设备）
# 用法：./scripts/make-dist-package.sh
set -euo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OUT=${OUT:-$REPO/out}
REL=5.15.227-ws215i
# 包名/目录只保留内核版本，不再重复设备名（设备名已在 vmlinuz/modules 文件名里）
PKG="ws215i-kernel-${REL%-ws215i}"
DIST="$OUT/$PKG"

for f in "bzImage-$REL" "modules-$REL.tar.gz" "initramfs-boot.gz"; do
	[ -f "$OUT/$f" ] || { echo "缺少 $OUT/$f（先跑 rebuild-kernel.sh / build-initramfs-boot.sh）"; exit 1; }
done

rm -rf "$DIST"
mkdir -p "$DIST"
cp -f "$OUT/bzImage-$REL" "$DIST/vmlinuz-$REL"
cp -f "$OUT/initramfs-boot.gz" "$DIST/initrd.img-$REL"
cp -f "$OUT/modules-$REL.tar.gz" "$DIST/"
cp -f "$REPO/scripts/install-boot.sh" "$REPO/scripts/rollback-to-4.3.3.sh" "$DIST/"

cat > "$DIST/README.txt" <<'EOF'
ws215i 5.15.227 内核离线升级包
================================
适用：Inventec Barcelona / ws215i（Intel Atom CE5300），原厂 Ubuntu 16.04 + 4.3.3 系统

安装（root）：
  sudo bash install-boot.sh
  sudo reboot

回退：
  sudo bash /boot/rollback-to-4.3.3.sh && sudo reboot

说明：
  - 本包不含静态 IP / netconsole 参数，通用安全。
  - cmdline 中的 8250.nr_uarts=0 必须保留：0x3e8 被 PM51(8051) vUART 占用，
    否则风扇、看门狗、电源键、SATA 灯全部失效。
  - 首次安装会把原 cmdline 备份为 /boot/cmdline.4.3.3.bak。
EOF

(cd "$DIST" && sha256sum ./* > SHA256SUMS)
tar -C "$OUT" -czf "$OUT/$PKG.tar.gz" "$PKG"
ls -lh "$OUT/$PKG.tar.gz"
echo "校验：sha256sum -c SHA256SUMS（解压后目录内执行）"
