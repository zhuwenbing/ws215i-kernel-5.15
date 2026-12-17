#!/usr/bin/env bash
# 在 linux-5.15.227 纯净源码树上打 ws215i 补丁并编译
# 用法：SRC=/path/to/linux-5.15.227 ./scripts/rebuild-kernel.sh
set -euo pipefail

REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
SRC=${SRC:-$HOME/ws215i/linux-5.15.227}
OUT=${OUT:-$REPO/out}
REL=5.15.227-ws215i

[ -d "$SRC/drivers/platform/x86" ] || { echo "SRC 不是内核源码树：$SRC"; exit 1; }
mkdir -p "$OUT"

echo "== 1. 放入驱动并接入 Makefile =="
cp -f "$REPO/drivers/platform/x86/ws215i_pm51.c" "$SRC/drivers/platform/x86/"
if ! grep -q 'ws215i_pm51' "$SRC/drivers/platform/x86/Makefile"; then
	echo 'obj-y += ws215i_pm51.o' >> "$SRC/drivers/platform/x86/Makefile"
fi

echo "== 2. 首次构建时套用 .config =="
if [ ! -f "$SRC/.config" ]; then
	cp -f "$REPO/config/config-5.15.227-ws215i" "$SRC/.config"
	make -C "$SRC" olddefconfig
fi

echo "== 3. 打 SATA 活动灯钩子（幂等） =="
bash "$REPO/scripts/patch-sata-led.sh" "$SRC"

echo "== 3b. 打 AHCI PORTS_IMPL 补丁（幂等） =="
bash "$REPO/scripts/patch-ahci-ports.sh" "$SRC"

echo "== 4. 确认 watchdog core 内置 =="
if ! grep -q '^CONFIG_WATCHDOG_CORE=y' "$SRC/.config"; then
	"$SRC/scripts/config" --file "$SRC/.config" --enable WATCHDOG_CORE --enable WATCHDOG_SYSFS
	make -C "$SRC" olddefconfig
fi

echo "== 5. 编译（默认用系统 gcc，可用 CC=... HOSTCC=... 覆盖） =="
make -C "$SRC" -j"$(nproc)" CC="${CC:-gcc}" HOSTCC="${HOSTCC:-gcc}" bzImage modules

echo "== 6. 收集产物 =="
BUILT_REL=$(make -s -C "$SRC" kernelrelease)
[ "$BUILT_REL" = "$REL" ] || echo "警告：实际 kernelrelease=$BUILT_REL"
cp -f "$SRC/arch/x86/boot/bzImage" "$OUT/bzImage-$BUILT_REL"
rm -rf "$OUT/modstage"
mkdir -p "$OUT/modstage"
make -C "$SRC" INSTALL_MOD_PATH="$OUT/modstage" modules_install
tar -C "$OUT/modstage/lib/modules" -czf "$OUT/modules-$BUILT_REL.tar.gz" "$BUILT_REL"
rm -rf "$OUT/modstage"
ls -lh "$OUT/bzImage-$BUILT_REL" "$OUT/modules-$BUILT_REL.tar.gz"
echo "下一步：W=... $REPO/scripts/build-initramfs-boot.sh"

echo "== 7. 如已用 bindeb-pkg 出 deb，补 Provides 与 /boot 软链 hooks =="
# Debian 的 wireguard-tools 依赖虚包 wireguard-modules，发行版内核靠 Provides 声明；
# 定制内核自带 wireguard.ko（CONFIG_WIREGUARD=m），补上声明可避免 apt 去装发行版内核。
# 另外注入 /etc/kernel/{postinst,prerm}.d 钩子，让 u-boot 读取的 /boot/bzImage、
# /boot/ramdisk 软链跟随内核版本。
# 只处理本次刚构建出的 deb（按 mtime 取最新），避免动到已发布的历史包。
NEWDEB=$(ls -t "$SRC"/../linux-image-${REL}_*.deb 2>/dev/null | head -1 || true)
if [ -n "$NEWDEB" ]; then
	tmp=$(mktemp -d)
	dpkg-deb -R "$NEWDEB" "$tmp"
	grep -q '^Provides:.*wireguard-modules' "$tmp/DEBIAN/control" || \
		printf 'Provides: wireguard-modules (= 1.0.0)\n' >> "$tmp/DEBIAN/control"
	install -D -m 0755 "$REPO/scripts/kernel-hooks/postinst.d-zz-ws215i-bootlink" \
		"$tmp/etc/kernel/postinst.d/zz-ws215i-bootlink"
	install -D -m 0755 "$REPO/scripts/kernel-hooks/prerm.d-zz-ws215i-bootlink" \
		"$tmp/etc/kernel/prerm.d/zz-ws215i-bootlink"
	dpkg-deb -b "$tmp" "$NEWDEB" >/dev/null
	echo "  patched $(basename "$NEWDEB")（Provides + bootlink hooks）"
	rm -rf "$tmp"
fi
