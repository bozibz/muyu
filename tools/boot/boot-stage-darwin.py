#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the boot manager launcher and UniXNU.efi (with DarwinBoot) into a muyu firmware tree."""
import argparse
import json
import re
from pathlib import Path
import runpy
import shutil
import tomllib


def render_boot_board_header(board_cfg):
    """C constants for the menu drivers from boards/muyu/board.toml; a missing optional key disables its feature."""
    spmi = board_cfg["spmi"]
    inp = board_cfg["input"]
    boot = board_cfg.get("boot", {})
    stage0 = boot.get("stage0", {})
    mailbox = stage0.get("mailbox_base", 0)
    sdam_ppid = stage0.get("sdam_ppid", 0)
    sdam_offset = stage0.get("sdam_offset", 0)
    sdam_stage_offset = stage0.get("sdam_stage_offset", 0)
    reason = boot.get("menu", {})
    values = [
        ("ERHAI_SPMI_CORE", spmi["core"], "UL"),
        ("ERHAI_SPMI_CONFIG", spmi["config"], "UL"),
        ("ERHAI_SPMI_OBSERVER", spmi["observer"], "UL"),
        ("ERHAI_SPMI_CHANNELS", spmi["channels"], "UL"),
        ("ERHAI_INPUT_PON_PPID", inp["pon_ppid"], "U"),
        ("ERHAI_INPUT_PON_POWER_BIT", inp["pon_power_bit"], "U"),
        ("ERHAI_INPUT_PON_VOL_UP_BIT", inp["pon_vol_up_bit"], "U"),
        ("ERHAI_INPUT_PON_VOL_DOWN_BIT", inp["pon_vol_down_bit"], "U"),
        ("ERHAI_INPUT_GPIO_PPID", inp["gpio_ppid"], "U"),
        ("ERHAI_INPUT_GPIO_VOL_DOWN_BIT", inp["gpio_vol_down_bit"], "U"),
        ("ERHAI_INPUT_GPIO_VOL_UP_BIT", inp["gpio_vol_up_bit"], "U"),
        ("ERHAI_MAILBOX_BASE", mailbox, "UL"),
        ("ERHAI_SDAM_PPID", sdam_ppid, "U"),
        ("ERHAI_SDAM_OFFSET", sdam_offset, "U"),
        ("ERHAI_SDAM_STAGE_OFFSET", sdam_stage_offset, "U"),
        ("ERHAI_REBOOT_REASON_PPID", reason.get("reboot_reason_ppid", 0), "U"),
        ("ERHAI_REBOOT_REASON_OFFSET", reason.get("reboot_reason_offset", 0), "U"),
        ("ERHAI_REBOOT_REASON_SHIFT", reason.get("reboot_reason_shift", 0), "U"),
        ("ERHAI_REBOOT_MODE_BOOTLOADER", reason.get("reboot_mode_bootloader", 0), "U"),
    ]
    return "/* SPDX-License-Identifier: BSD-2-Clause-Patent */\n#pragma once\n" + "".join(
        f"#define {name:<30} {value:#x}{suffix}\n" for name, value, suffix in values)


def check_mailbox_mapping(memory_map_c, base):
    """Stage 0 writes the mailbox with the MMU off; the firmware must map it uncached to see those writes."""
    if not base:
        return
    for line in memory_map_c.splitlines():
        m = re.match(r'\s*\{"([^"]+)",\s*(0x[0-9a-fA-F]+)\w*,\s*(0x[0-9a-fA-F]+)\w*,.*,\s*(\w+)\},?\s*$', line)
        if m and int(m[2], 16) <= base and base + 4096 <= int(m[2], 16) + int(m[3], 16):
            if "UNCACHED" not in m[4]:
                raise ValueError(f"Mailbox {base:#x} lies in {m[1]}, mapped {m[4]}; it must be uncached")
            return
    raise ValueError(f"Mailbox {base:#x} is not in the firmware memory map")


def main():
    repo = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("firmware", type=Path)
    parser.add_argument("--board-config", type=Path, default=repo / "boards/muyu/board.toml")
    parser.add_argument("--memory-map", type=Path, required=True)
    parser.add_argument("--esp-name", default="macos_esp", help="GPT name of the ESP that holds UniXNU.efi")
    args = parser.parse_args()
    if not re.fullmatch("[A-Za-z0-9_-]{1,35}", args.esp_name):
        parser.error("Expected an ASCII GPT partition label")

    firmware = args.firmware
    board_cfg = tomllib.loads(args.board_config.read_text())
    board_memory = runpy.run_path(str(repo / "tools/firmware/fw-prepare-diagnostic.py"))["board_memory"]
    mem = runpy.run_path(str(repo / "tools/muyu-memory.py"))
    # Apply the SM8635 12 GiB top-of-DRAM guard only on 12 GiB DDR geometry (8 GiB unaffected).
    layout = mem["load"](args.memory_map, sku_top_reserve="auto")
    board_memory(board_cfg, layout)

    def replace_exact(text, old, new, label):
        if text.count(old) != 1:
            raise ValueError(f"Unexpected {label} source (expected 1 match for {old!r})")
        return text.replace(old, new)

    board = firmware / "Platforms/Xiaomi/muyuPkg"
    driver = board / "DarwinLoader"
    driver.mkdir()

    def source(name):
        return (repo / "boot/darwin/DarwinBoot" / name).read_bytes()

    for name in ("Entry.S", "BootArgs.h", "WindowSize.h"):
        (driver / name).write_bytes(source(name))
    c = source("DarwinBoot.c").decode()

    def part(a, b):
        return c[c.index(a):c.index(b)]

    readers = (
        part("#define WINDOW_SIZE", "STATIC EFI_HANDLE")
        + part("STATIC UINT32 U32", "STATIC\nEFI_STATUS\nReadBootVideo")
        + part("STATIC\nEFI_STATUS\nParseKernelHeader", "STATIC\nBOOLEAN\nValidTrustCaches")
        + part("STATIC\nEFI_STATUS\nGetMap", "// End of the run")
    )
    readers = replace_exact(
        readers,
        "(U32 (Data + Header + 8) != U32 (Data + 8))",
        "(((U32 (Data + Header + 8) ^ U32 (Data + 8)) & 0x00ffffff) != 0)",
        "DarwinBoot header",
    )
    readers = replace_exact(readers, "!DarwinWindowSizeValid (*WindowSize)", "*WindowSize != MAIN_SPAN", "DarwinBoot window")
    (driver / "DarwinReaders.inc").write_text("// SPDX-License-Identifier: BSD-2-Clause-Patent\n" + readers)

    for name in ("Handoff.h", "MemoryHandoff.inc", "DarwinLoader.c", "DarwinLoader.inf", "DarwinBundle.c",
                 "DarwinBundle.h"):
        shutil.copyfile(repo / "boot/darwin" / name, driver / name)
    for name in ("boot_guard.h", "trial_boot.h", "nvram_layout.h"):
        shutil.copyfile(repo / "boot/guard" / name, driver / name)
    muyu_dir = driver / "muyu"
    muyu_dir.mkdir()
    for name in ("MuyuCore.h", "MuyuCore.c", "MuyuMemoryFdt.h", "MuyuMemoryFdt.c", "MuyuBoardReserved.h",
                 "MuyuMemoryHandoff.h", "MuyuMemoryHandoff.c"):
        shutil.copyfile(repo / "boot/darwin/muyu" / name, muyu_dir / name)
    shutil.copyfile(repo / "firmware/diagnostic/Checkpoint.h", driver / "Checkpoint.h")

    bm_src = repo / "firmware/boot-manager"
    bm_dir = board / "BootManager"
    bm_dir.mkdir()
    board_header = render_boot_board_header(board_cfg)
    (bm_dir / "ErhaiBootBoard.h").write_text(board_header)
    for name in ("ButtonsLogic.h", "ErhaiBootTerminal.h", "ErhaiButtonsDxe.c", "ErhaiButtonsDxe.inf",
                 "ErhaiGuardStore.h", "ErhaiSdam.h", "UniXNULaunchDxe.c", "UniXNULaunchDxe.inf"):
        shutil.copyfile(bm_src / name, bm_dir / name)
    shutil.copyfile(repo / "firmware/diagnostic/Checkpoint.h", bm_dir / "Checkpoint.h")
    (bm_dir / "BoardPartition.h").write_text(
        '/* SPDX-License-Identifier: BSD-2-Clause-Patent */\n#define UFS_ESP_NAME L"' + args.esp_name + '"\n')
    shutil.copyfile(firmware / "Mu_Basecore/MdeModulePkg/Universal/Console/GraphicsConsoleDxe/LaffStd.c",
                    bm_dir / "LaffStd.c")
    (bm_dir / "GraphicsConsole.h").write_text("/* SPDX-License-Identifier: BSD-2-Clause-Patent */\n"
                                              "#include <Uefi.h>\n#include <Uefi/UefiInternalFormRepresentation.h>\n")

    unixnu_lib = firmware / "package/UniXNUPkg/Library/UniXNULib"
    if not unixnu_lib.is_dir():
        raise ValueError("Expected staged package/UniXNUPkg/Library/UniXNULib (pass --unixnu to fw-prepare-diagnostic.py)")
    (unixnu_lib / "ErhaiBootBoard.h").write_text(board_header)
    shutil.copyfile(repo / "boot/stage0/handoff.h", unixnu_lib / "stage0_handoff.h")
    shutil.copyfile(repo / "boot/guard/boot_guard.h", unixnu_lib / "boot_guard.h")
    shutil.copyfile(repo / "boot/guard/trial_boot.h", unixnu_lib / "trial_boot.h")
    shutil.copyfile(repo / "boot/guard/nvram_layout.h", unixnu_lib / "nvram_layout.h")
    shutil.copyfile(repo / "boot/darwin/Handoff.h", unixnu_lib / "Handoff.h")
    shutil.copyfile(bm_src / "BootHandoff.h", unixnu_lib / "BootHandoff.h")
    shutil.copyfile(bm_src / "ErhaiSdam.h", unixnu_lib / "ErhaiSdam.h")
    shutil.copyfile(bm_src / "ErhaiGuardStore.h", unixnu_lib / "ErhaiGuardStore.h")
    shutil.copyfile(bm_src / "ErhaiBootTerminal.h", unixnu_lib / "ErhaiBootTerminal.h")
    shutil.copyfile(bm_src / "LinuxFdtTransplant.h", unixnu_lib / "LinuxFdtTransplant.h")
    shutil.copyfile(bm_src / "ErhaiBootBridge.c", unixnu_lib / "ErhaiBootBridge.c")
    shutil.copyfile(bm_src / "PickerLogic.h", unixnu_lib / "PickerLogic.h")
    shutil.copyfile(bm_src / "UiPicker.c", unixnu_lib / "UiPicker.c")
    shutil.copyfile(bm_src / "generated/PickerAssets.h", unixnu_lib / "PickerAssets.h")
    shutil.copyfile(repo / "firmware/diagnostic/Checkpoint.h", unixnu_lib / "Checkpoint.h")

    rt_dir = board / "RtPropertiesLib"
    rt_dir.mkdir()
    for name in ("RtPropertiesLib.c", "RtPropertiesLib.inf"):
        shutil.copyfile(repo / "firmware/muyu" / name, rt_dir / name)

    product_name = board_cfg["adt"]["product"]["string"]["product-name"]
    cfg_c = unixnu_lib / "Config.c"
    cfg_c.write_text(
        replace_exact(
            cfg_c.read_text(),
            '  "title = \\"OnePlus Pad 2 Pro\\"\\n"',
            f'  "title = \\"{json.dumps(product_name)[1:-1]}\\"\\n"',
            "Config.c built-in title",
        )
    )

    mods = [
        "MdeModulePkg/Universal/PCD/Dxe/Pcd.inf",
        "MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf",
        "ArmPkg/Drivers/CpuDxe/CpuDxe.inf",
        "ArmPkg/Drivers/ArmGicDxe/ArmGicDxe.inf",
        "ArmPkg/Drivers/TimerDxe/TimerDxe.inf",
        "EmbeddedPkg/MetronomeDxe/MetronomeDxe.inf",
        "MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf",
        "MdeModulePkg/Universal/DevicePathDxe/DevicePathDxe.inf",
        "SiliciumPkg/Drivers/SimpleFbDxe/SimpleFbDxe.inf",
        "MdeModulePkg/Universal/Console/ConSplitterDxe/ConSplitterDxe.inf",
        "muyuPkg/BootManager/ErhaiButtonsDxe.inf",
        "muyuPkg/BootManager/UniXNULaunchDxe.inf",
    ]
    app = "UniXNUPkg/Application/UniXNU/UniXNU.inf"

    old = "muyuPkg/Diagnostic/Banner.inf"
    dsc = board / "muyu.dsc"
    dsc_text = replace_exact(
        dsc.read_text(),
        "[Components]",
        "  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf\n\n[Components]",
        "muyu.dsc UniXNULib",
    )
    app_component = app + " {\n    <LibraryClasses>\n      NULL|muyuPkg/DarwinLoader/DarwinLoader.inf\n  }"
    rt_null_libs = (
        "    <LibraryClasses>\n"
        "      DebugLib|MdePkg/Library/BaseDebugLibNull/BaseDebugLibNull.inf\n"
        "      ReportStatusCodeLib|MdePkg/Library/BaseReportStatusCodeLibNull/BaseReportStatusCodeLibNull.inf\n"
    )
    dsc_mods = []
    for m in mods:
        if m == "MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf":
            dsc_mods.append(m + " {\n" + rt_null_libs + "  }")
        elif m == "MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf":
            dsc_mods.append(m + " {\n" + rt_null_libs +
                            "      NULL|muyuPkg/RtPropertiesLib/RtPropertiesLib.inf\n  }")
        else:
            dsc_mods.append(m)
    dsc.write_text(replace_exact(dsc_text, old, "\n  ".join([*dsc_mods, app_component]), "muyu.dsc components"))

    fdf = board / "muyu.fdf"
    s = replace_exact(
        fdf.read_text(),
        "  APRIORI DXE {\n    INF " + old + "\n  }",
        "  APRIORI DXE {\n" + "".join("    INF " + m + "\n" for m in mods) + "  }",
        "muyu.fdf APRIORI",
    )
    fdf.write_text(replace_exact(s, "  INF " + old, "\n".join("  INF " + m for m in [*mods, app]), "muyu.fdf INF"))

    memory = board / "Library/MemoryMapLib/MemoryMapLib.c"
    mapped, eligible = mem["fd_map"](layout, memory.read_text(), universal_staging=True)
    memory.write_text(mapped)
    check_mailbox_mapping(mapped, board_cfg.get("boot", {}).get("stage0", {}).get("mailbox_base", 0))
    (driver / "ErhaiMemory.h").write_text(mem["c_header"](layout, eligible))

    sec = firmware / "Silicon/Qualcomm/PalawanPkg/Library/PlatformSecLib/PlatformSec.c"
    sec.write_text(
        replace_exact(
            sec.read_text(),
            "  if (!MapDiagnosticMailbox",
            '  checkpoint(box, "SEC enter\\n");\n  if (!MapDiagnosticMailbox',
            "PlatformSec.c",
        )
    )


if __name__ == "__main__":
    main()
