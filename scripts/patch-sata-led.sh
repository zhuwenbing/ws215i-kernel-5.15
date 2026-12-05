#!/usr/bin/env bash
# 给 5.15 内核树加 SATA 活动灯钩子（对齐厂商 4.3.3 的 iec_disk_access 调用点）。
# 可重复执行：已打过则跳过。
set -euo pipefail
T="${1:-$HOME/ws215i/linux-5.15.227}"
LIBATA="$T/drivers/ata/libata-core.c"
SD="$T/drivers/scsi/sd.c"

python3 - "$LIBATA" "$SD" <<'PY'
import sys

MARK = "WS215I_SATA_LED"
libata_path, sd_path = sys.argv[1], sys.argv[2]

EXTERN = (
    "/* WS215I_SATA_LED: 由 ws215i_pm51 提供，中断上下文只置标志 */\n"
    "extern void ws215i_disk_access(int index, int act);\n"
)

LIBATA_JOBS = [
    (
        "#include <linux/libata.h>\n",
        "#include <linux/libata.h>\n\n" + EXTERN,
    ),
    (
        "\tata_qc_reinit(qc);\n\n\treturn qc;\n",
        "\tata_qc_reinit(qc);\n\n"
        "\t/* WS215I_SATA_LED: 命令下发，活动灯闪一下 */\n"
        "\tif (ap->scsi_host)\n"
        "\t\tws215i_disk_access(ap->scsi_host->host_no, 0);\n\n"
        "\treturn qc;\n",
    ),
    (
        "\t\tif (ap->flags & ATA_FLAG_SAS_HOST)\n"
        "\t\t\tata_sas_free_tag(tag, ap);\n"
        "\t}\n",
        "\t\tif (ap->flags & ATA_FLAG_SAS_HOST)\n"
        "\t\t\tata_sas_free_tag(tag, ap);\n"
        "\t\t/* WS215I_SATA_LED: 命令完成 */\n"
        "\t\tif (ap->scsi_host)\n"
        "\t\t\tws215i_disk_access(ap->scsi_host->host_no, 1);\n"
        "\t}\n",
    ),
]

SD_JOBS = [
    (
        "#include <linux/major.h>\n",
        "#include <linux/major.h>\n\n" + EXTERN,
    ),
    (
        "\tsd_printk(KERN_NOTICE, sdkp, \"Attached SCSI %sdisk\\n\",\n"
        "\t\t  sdp->removable ? \"removable \" : \"\");\n"
        "\tscsi_autopm_put_device(sdp);\n\n"
        "\treturn 0;\n",
        "\tsd_printk(KERN_NOTICE, sdkp, \"Attached SCSI %sdisk\\n\",\n"
        "\t\t  sdp->removable ? \"removable \" : \"\");\n"
        "\tscsi_autopm_put_device(sdp);\n\n"
        "\t/* WS215I_SATA_LED: 磁盘上线，开启活动灯/错误灯控制 */\n"
        "\tif (!strncmp(sdkp->device->host->hostt->name, \"ahci\", 4))\n"
        "\t\tws215i_disk_access(sdkp->device->host->host_no + 1, 4);\n\n"
        "\treturn 0;\n",
    ),
    (
        "\tsd_shutdown(dev);\n\n\tfree_opal_dev(sdkp->opal_dev);\n",
        "\tsd_shutdown(dev);\n\n"
        "\t/* WS215I_SATA_LED: 磁盘下线 */\n"
        "\tif (!strncmp(sdkp->device->host->hostt->name, \"ahci\", 4))\n"
        "\t\tws215i_disk_access(sdkp->device->host->host_no + 1, 5);\n\n"
        "\tfree_opal_dev(sdkp->opal_dev);\n",
    ),
]


def patch(path, jobs, name):
    with open(path) as f:
        src = f.read()
    if MARK in src:
        print("%s: 已有 %s 钩子，跳过" % (name, MARK))
        return
    for old, new in jobs:
        if src.count(old) != 1:
            sys.exit("%s: 锚点不唯一/不存在 (%d): %r" % (name, src.count(old), old[:50]))
        src = src.replace(old, new, 1)
    with open(path, "w") as f:
        f.write(src)
    print("%s: 已插入 SATA 活动灯钩子" % name)


patch(libata_path, LIBATA_JOBS, "libata-core.c")
patch(sd_path, SD_JOBS, "sd.c")
PY
