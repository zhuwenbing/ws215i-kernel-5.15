#!/usr/bin/env bash
# 给 ws215i 的 AHCI 打补丁：
# 1) CE5300 固件未填 PORTS_IMPL（读出来是 0），强制成 0x3，否则 libata
#    会把两个 SATA 口当成不存在（ata1/ata2: DUMMY），硬盘完全消失；
# 2) 让 Intel PCS quirk 对本机控制器生效：本机 8086:0c82 走的是通用类匹配，
#    pci_match_id() 返回的表项 vendor 是 PCI_ANY_ID，原判断 id->vendor 会
#    直接返回，导致 PCS(PCI 配置 0x92) 停在 0x01，port1 的 PHY offline
#    （SStatus 4），第二块盘无法被探测。
# 用法：./scripts/patch-ahci-ports.sh /path/to/linux-src
set -euo pipefail

SRC=${1:?用法: patch-ahci-ports.sh <内核源码目录>}
F="$SRC/drivers/ata/ahci.c"
[ -f "$F" ] || { echo "找不到 $F"; exit 1; }

if grep -q 'WS215I_SATA_PORTS' "$F"; then
	echo "AHCI ports 补丁已存在"
else
python3 - "$F" <<'PY'
import sys

path = sys.argv[1]
src = open(path).read()
anchor = "\tahci_save_initial_config(&pdev->dev, hpriv);\n"
if src.count(anchor) != 1:
    sys.exit("锚点数量异常: %d" % src.count(anchor))

patch = anchor + """
\t/*
\t * WS215I_SATA_PORTS: Inventec Barcelona / Intel CE5300 固件未填
\t * PORTS_IMPL（读出来是 0），但两个 SATA 口实际都已接线。原厂 4.3.3
\t * 内核会强制成 0x3；这里做同样的事，否则 libata 生成 DUMMY 端口，
\t * 硬盘完全不会被探测到。
\t */
\tif (!hpriv->port_map) {
\t\thpriv->port_map = 0x3;
\t\t/*
\t\t * 关键：ahci_reset_controller() 全局复位后会调用
\t\t * ahci_restore_initial_config()，把 saved_port_map 写回硬件
\t\t * PI 寄存器；只改 port_map 不改它，复位会写回 0，端口不使能。
\t\t */
\t\thpriv->saved_port_map = hpriv->port_map;
\t\tdev_info(&pdev->dev, "ws215i: forcing PORTS_IMPL to 0x%x\\n",
\t\t\t hpriv->port_map);
\t}
"""
open(path, "w").write(src.replace(anchor, patch))
PY
fi

python3 - "$F" <<'PY'
import sys

path = sys.argv[1]
src = open(path).read()
old = "\tif (!id || id->vendor != PCI_VENDOR_ID_INTEL)\n\t\treturn;\n"
new = ("\t/*\n"
       "\t * WS215I_PCS: 本机 8086:0c82 走通用类匹配，id->vendor 为\n"
       "\t * PCI_ANY_ID，用 pdev->vendor 判断才能走到下面的 PCS 端口使能。\n"
       "\t */\n"
       "\tif (!id || pdev->vendor != PCI_VENDOR_ID_INTEL)\n"
       "\t\treturn;\n")
if "WS215I_PCS" in src:
    pass
elif old in src:
    src = src.replace(old, new, 1)
    open(path, "w").write(src)
else:
    sys.exit("PCS 锚点未找到")
PY

grep -n 'WS215I_SATA_PORTS\|WS215I_PCS' "$F"
echo "AHCI 补丁完成"
