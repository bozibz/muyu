#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate MuyuInputBoard.h from boards/muyu/board.toml [spmi] and [input]."""
import argparse
from pathlib import Path
import tomllib


def _u32(section, key, name):
    val = section.get(key)
    if not isinstance(val, int) or isinstance(val, bool) or val < 0 or val > 0xFFFFFFFF:
        raise SystemExit(f"{name}.{key} must be an unsigned 32-bit integer (got {val!r})")
    return val


def _mask8(section, key, name):
    val = section.get(key)
    if not isinstance(val, int) or isinstance(val, bool) or val < 0 or val > 0xFF:
        raise SystemExit(f"{name}.{key} must be a byte mask 0..0xff (got {val!r})")
    return val


def _ppid(section, key, name):
    val = section.get(key)
    if not isinstance(val, int) or isinstance(val, bool) or val < 0 or val > 0xFFF:
        raise SystemExit(f"{name}.{key} must be a 12-bit PPID 0..0xfff (got {val!r})")
    return val


def generate(board_path: Path) -> str:
    board = tomllib.loads(board_path.read_text())
    spmi = board["spmi"]
    inp = board["input"]

    core = _u32(spmi, "core", "spmi")
    cnfg = _u32(spmi, "config", "spmi")
    obsv = _u32(spmi, "observer", "spmi")
    for label, addr in (("spmi.core", core), ("spmi.config", cnfg), ("spmi.observer", obsv)):
        if addr == 0 or (addr & 0xFFF) != 0:
            raise SystemExit(f"{label} must be nonzero and 4 KiB page-aligned (got {addr:#x})")

    pon_ppid = _ppid(inp, "pon_ppid", "input")
    gpio_ppid = _ppid(inp, "gpio_ppid", "input")

    pon_power = _mask8(inp, "pon_power_bit", "input")
    pon_vol_up = _mask8(inp, "pon_vol_up_bit", "input")
    pon_vol_down = _mask8(inp, "pon_vol_down_bit", "input")
    gpio_vol_up = _mask8(inp, "gpio_vol_up_bit", "input")
    gpio_vol_down = _mask8(inp, "gpio_vol_down_bit", "input")

    if pon_power == 0:
        raise SystemExit("input.pon_power_bit must be nonzero")
    if (pon_vol_up | gpio_vol_up) == 0:
        raise SystemExit("volume-up must be mapped to input.pon_vol_up_bit or input.gpio_vol_up_bit")
    if (pon_vol_down | gpio_vol_down) == 0:
        raise SystemExit("volume-down must be mapped to input.pon_vol_down_bit or input.gpio_vol_down_bit")
    if (pon_power & pon_vol_up) or (pon_power & pon_vol_down) or (pon_vol_up & pon_vol_down):
        raise SystemExit("input.pon_power_bit, pon_vol_up_bit, and pon_vol_down_bit must not overlap")
    if gpio_vol_up & gpio_vol_down:
        raise SystemExit("input.gpio_vol_up_bit and gpio_vol_down_bit must not overlap")

    return "\n".join([
        "// SPDX-License-Identifier: BSD-2-Clause-Patent",
        "// Auto-generated from board.toml [spmi] and [input]. Do not edit by hand.",
        "#pragma once",
        "#include <stdint.h>",
        "",
        f"#define MUYU_INPUT_SPMI_CORE     {core:#010x}ULL",
        f"#define MUYU_INPUT_SPMI_CNFG     {cnfg:#010x}ULL",
        f"#define MUYU_INPUT_SPMI_OBSV     {obsv:#010x}ULL",
        "",
        f"#define MUYU_INPUT_PON_PPID      {pon_ppid:#05x}U",
        f"#define MUYU_INPUT_GPIO_PPID     {gpio_ppid:#05x}U",
        "",
        f"#define MUYU_INPUT_PON_POWER_BIT     {pon_power:#04x}U",
        f"#define MUYU_INPUT_PON_VOL_UP_BIT    {pon_vol_up:#04x}U",
        f"#define MUYU_INPUT_PON_VOL_DOWN_BIT  {pon_vol_down:#04x}U",
        f"#define MUYU_INPUT_GPIO_VOL_UP_BIT   {gpio_vol_up:#04x}U",
        f"#define MUYU_INPUT_GPIO_VOL_DOWN_BIT {gpio_vol_down:#04x}U",
        "",
    ])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    text = generate(args.board)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(text)


if __name__ == "__main__":
    main()
