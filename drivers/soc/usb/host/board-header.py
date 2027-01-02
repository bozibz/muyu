#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the board-specific USB host survey data."""
import argparse
import json
from pathlib import Path
import tomllib


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    board = tomllib.loads(args.board.read_text())
    usb = board["usb"]
    mux = usb["host"]
    uefi = board["boot"]["uefi"]
    trace = mux["trace_sdam_offset"]
    taken = {
        "restart reason": (uefi["sdam_restart_offset"], 1),
        "sleep forensics": (board["sleep"]["sdam_poll_offset"], 8),
        # tools/boot/boot-hook.py SDAM_RESERVED (0x48 belongs to restart reason).
        "stock restart": (0x49, 1),
        "stock 0x4e": (0x4e, 1),
        "stock 0x58": (0x58, 1),
        "stock log": (0x5a, 8),
        "reset cause": (0x66, 1),
        "stock 0x67": (0x67, 1),
        "wake IRQ": (0x68, 8),
        "XNU RTC": (0x72, 4),
        "stock alarm log": (0x76, 6),
        "stock 0x7c": (0x7c, 1),
        "trace_sdam_offset": (trace, 4),
    }
    if type(trace) is not int or not 0x45 <= trace <= 0x78 - 3:
        raise SystemExit("trace_sdam_offset: 4 bytes inside SDAM2 0x45..0x78")
    if type(board["sleep"]["sdam_poll_offset"]) is not int or board["sleep"]["sdam_poll_offset"] > 0x78 - 7:
        raise SystemExit("sdam_poll_offset: 8 bytes inside SDAM2 0x40..0x78")
    occupied = {}
    for name, (first, count) in taken.items():
        if type(first) is not int or not 0x40 <= first <= 0x80 - count:
            raise SystemExit(f"{name}: expected {count} bytes inside SDAM2")
        for offset in range(first, first + count):
            if offset in occupied:
                raise SystemExit(f"{name} overlaps {occupied[offset]} at {offset:#x}")
            occupied[offset] = name
    rows = [f"    {{0x{register:02x}, 0x{value:02x}}}," for register, value in usb["repeater"]["tuning"]]
    args.output.write_text("\n".join([
        "// SPDX-License-Identifier: BSD-2-Clause-Patent",
        "#pragma once",
        "#include <stdint.h>",
        "namespace erhaiusb {",
        f"constexpr char muxName[] = {json.dumps(mux['sbu_mux'])};",
        f"constexpr unsigned muxBus = {mux['sbu_i2c_bus']};",
        f"constexpr unsigned muxAddress = {mux['sbu_i2c_address']:#x};",
        f"constexpr unsigned orientationGpio = {mux['orientation_gpio']};",
        f"constexpr uint16_t traceSdamPpid = {uefi['sdam_ppid']:#x};",
        f"constexpr uint8_t traceSdamOffset = {trace:#x};",
        f"constexpr uint16_t ponLogPpids[] = {{{', '.join(f'{v:#x}' for v in mux['pon_log_ppids'])}}};",
        "constexpr struct { uint8_t reg, value; } repeater[] = {",
        *rows, "};", "}", "",
    ]))


if __name__ == "__main__":
    main()
