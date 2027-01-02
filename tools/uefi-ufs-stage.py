#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the read-only SM8635 UFS ESP loader (UfsEspDxe + FatDxe) into a muyuPkg firmware tree."""
import argparse
import re
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOADER = ROOT / "firmware/ufs-loader"
SOC = ROOT / "drivers/soc/ufs"


def stage(tree, esp_name, linux_rootfs_name):
    board = tree / "Platforms/Xiaomi/muyuPkg"
    dest = board / "UfsEsp"
    dest.mkdir()
    common = ("EspVolume.c", "EspVolume.h", "Transport.c", "Transport.h", "Stream.cpp", "UfsEspDxe.c", "UfsEspDxe.inf")
    sunuefi = ("UfsDmaLayout.c", "UfsDmaLayout.h", "UfsGpt.c", "UfsGpt.h")
    for name in (*common, *sunuefi):
        shutil.copyfile(LOADER / name, dest / name)
    for name in ("SmmuTakeover.h", "Muyu.h"):
        shutil.copyfile(SOC / name, dest / name)
    shutil.copyfile(ROOT / "drivers/common/smmu/SmmuAsid.h", dest / "SmmuAsid.h")
    shutil.copyfile(ROOT / "firmware/diagnostic/Checkpoint.h", dest / "Checkpoint.h")
    shutil.copyfile(ROOT / "boot/guard/boot_guard.h", dest / "boot_guard.h")
    shutil.copyfile(ROOT / "boot/guard/nvram_layout.h", dest / "nvram_layout.h")
    registers = (SOC / "Muyu.h").read_text().splitlines()
    (dest / "BoardRegisters.h").write_text(
        "/* SPDX-License-Identifier: BSD-2-Clause-Patent */\n"
        + "\n".join(line for line in registers if re.match(r"#define (?:GCC_|UFS_).+\s+0x", line))
        + "\n"
    )
    (dest / "BoardPartition.h").write_text(
        '/* SPDX-License-Identifier: BSD-2-Clause-Patent */\n'
        '#define UFS_ESP_NAME L"' + esp_name + '"\n'
        '#define UFS_LINUX_ROOTFS_NAME L"' + linux_rootfs_name + '"\n'
    )

    drivers = [
        "MdeModulePkg/Universal/Disk/UnicodeCollation/EnglishDxe/EnglishDxe.inf",
        "MdeModulePkg/Universal/Disk/DiskIoDxe/DiskIoDxe.inf",
        "FatPkg/EnhancedFatDxe/Fat.inf",
        "muyuPkg/UfsEsp/UfsEspDxe.inf",
    ]
    launcher = "muyuPkg/BootManager/UniXNULaunchDxe.inf"

    def replace_exact(text, old, new, label):
        if text.count(old) != 1:
            raise ValueError(f"Unexpected {label} source (expected 1 match for {old!r})")
        return text.replace(old, new)

    dsc = board / "muyu.dsc"
    dsc.write_text(replace_exact(
        dsc.read_text(),
        "  " + launcher + "\n",
        "".join("  " + d + "\n" for d in [*drivers, launcher]),
        "muyu.dsc",
    ))

    fdf = board / "muyu.fdf"
    text = fdf.read_text()
    text = replace_exact(
        text,
        "    INF " + launcher + "\n",
        "".join("    INF " + d + "\n" for d in [*drivers, launcher]),
        "muyu.fdf APRIORI",
    )
    text = replace_exact(
        text,
        "\n  INF " + launcher + "\n",
        "\n" + "".join("  INF " + d + "\n" for d in [*drivers, launcher]),
        "muyu.fdf INF",
    )
    fdf.write_text(text)

    memory = board / "Library/MemoryMapLib/MemoryMapLib.c"

    def number(name):
        line = next(v for v in registers if v.startswith("#define " + name + " "))
        return int(line.split()[2].rstrip("UL"), 0)

    def region(name, base, length):
        return f'  {{"{name}", 0x{base:X}, 0x{length:X}, AddDev, MMAP_IO, UNCACHEABLE, MmIO, NS_DEVICE}},\n'

    key = "  // Register Regions\n"
    mtext = memory.read_text()
    if mtext.count(key) != 1:
        raise ValueError("Unknown board MMIO map")
    clock_page = (number("GCC_BASE") + number("GCC_UFS_PHY_GDSCR")) & ~4095
    memory.write_text(mtext.replace(
        key,
        key + region("UFS_GCC", clock_page, 4096) + region("UFS_HCI", number("UFS_HC_BASE"), number("UFS_HC_SIZE")),
    ))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    parser.add_argument("--esp-name", default="macos_esp")
    parser.add_argument("--linux-rootfs-name", default="linux_rootfs")
    args = parser.parse_args()
    for label in (args.esp_name, args.linux_rootfs_name):
        if not re.fullmatch("[A-Za-z0-9_-]{1,35}", label):
            parser.error("Expected an ASCII GPT partition label")
    stage(args.tree, args.esp_name, args.linux_rootfs_name)


if __name__ == "__main__":
    main()
