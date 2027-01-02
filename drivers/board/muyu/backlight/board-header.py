#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate MuyuBacklightBoard.h from boards/muyu/board.toml [display.backlight]."""
import argparse
import math
from pathlib import Path
import tomllib

# SM8635 cliffs live-fdt qcom,gpios-reserved
RESERVED_GPIOS = {8, 9, 10, 11, 56, 57, 58, 59, 60}


def _int(cfg, key, lo, hi):
    val = cfg.get(key)
    if not isinstance(val, int) or isinstance(val, bool) or val < lo or val > hi:
        raise SystemExit(f"display.backlight.{key} must be an integer in [{lo}, {hi}] (got {val!r})")
    return val


def _num(cfg, key):
    val = cfg.get(key)
    if not isinstance(val, (int, float)) or isinstance(val, bool) or not math.isfinite(val):
        raise SystemExit(f"display.backlight.{key} must be a finite number (got {val!r})")
    return float(val)


def generate(board_path: Path) -> str:
    board = tomllib.loads(board_path.read_text())
    cfg = board["display"]["backlight"]

    tlmm = _int(cfg, "tlmm", 1, 0xFFFFFFFF)
    if (tlmm & 0xFFF) != 0:
        raise SystemExit(f"display.backlight.tlmm must be 4 KiB page-aligned (got {tlmm:#x})")

    address = _int(cfg, "address", 0x08, 0x77)

    raw_pins = cfg.get("i2c_pins")
    if not isinstance(raw_pins, list) or len(raw_pins) != 2:
        raise SystemExit(f"display.backlight.i2c_pins must have 2 [sda, scl] pairs (got {raw_pins!r})")
    seen_pins = set()
    pins = []
    for pair in raw_pins:
        if not isinstance(pair, list) or len(pair) != 2:
            raise SystemExit(f"display.backlight.i2c_pins entries must be [sda, scl] (got {pair!r})")
        p0, p1 = pair
        for pin in (p0, p1):
            if not isinstance(pin, int) or isinstance(pin, bool) or pin < 0 or pin > 215:
                raise SystemExit(f"display.backlight.i2c_pins GPIO out of range 0..215 (got {pin!r})")
            if pin in RESERVED_GPIOS:
                raise SystemExit(f"display.backlight.i2c_pins uses reserved GPIO {pin}")
            if pin in seen_pins:
                raise SystemExit(f"display.backlight.i2c_pins duplicates GPIO {pin}")
            seen_pins.add(pin)
        pins.append((p0, p1))

    sources = cfg.get("led_sources")
    if not isinstance(sources, list) or not sources or len(sources) != len(set(sources)):
        raise SystemExit(f"display.backlight.led_sources must be a non-empty unique list (got {sources!r})")
    sinks = 0
    for bit in sources:
        if not isinstance(bit, int) or isinstance(bit, bool) or bit < 0 or bit > 5:
            raise SystemExit(f"display.backlight.led_sources bit out of range 0..5 (got {bit!r})")
        sinks |= 1 << bit

    min_code = _int(cfg, "min_code", 1, 2046)
    max_code = _int(cfg, "max_code", min_code + 1, 2047)
    default_code = _int(cfg, "default_code", min_code, max_code)

    min_nits = _num(cfg, "min_nits")
    max_nits = _num(cfg, "max_nits")
    codes_per_octave = _num(cfg, "codes_per_octave")
    if not (0.0 < min_nits < max_nits):
        raise SystemExit(f"display.backlight must satisfy 0 < min_nits < max_nits (got {min_nits}, {max_nits})")
    if codes_per_octave <= 0.0:
        raise SystemExit(f"display.backlight.codes_per_octave must be positive (got {codes_per_octave})")

    count = 256
    rows = []
    high_nits = 0
    high_code = min_code
    ratio = max_nits / min_nits
    # Span [min_code, max_code] smoothly across log-spaced nits so i=0 -> 1 never jumps by a cliff.
    effective_codes_per_octave = (max_code - min_code) / math.log2(ratio)
    for i in range(count):
        nits = min_nits * (ratio ** (i / float(count - 1)))
        nits_fp = max(high_nits + 1, int(round(nits * 65536.0)))
        high_nits = nits_fp
        if i == 0:
            code = min_code
        elif i == count - 1:
            code = max_code
        else:
            raw_code = int(round(min_code + effective_codes_per_octave * math.log2(nits / min_nits)))
            code = max(min_code, min(max_code, raw_code))
            code = max(high_code, code)
        high_code = code
        rows.append(f"{{{nits_fp}u, {code}u}}")

    pins_lit = ", ".join(f"{{{p[0]}u, {p[1]}u}}" for p in pins)
    lines = [
        "// SPDX-License-Identifier: BSD-2-Clause-Patent",
        "// Auto-generated from board.toml [display.backlight]. Do not edit by hand.",
        "#pragma once",
        "#include <stdint.h>",
        "",
        "namespace muyubacklight {",
        f"constexpr uint64_t kTlmm = {tlmm:#010x}ULL;",
        f"constexpr unsigned kPins[2][2] = {{{pins_lit}}};",
        f"constexpr uint8_t kAddress = {address:#04x}u;",
        f"constexpr uint8_t kSinks = {sinks:#04x}u;",
        f"constexpr unsigned kMinCode = {min_code}u;",
        f"constexpr unsigned kMaxCode = {max_code}u;",
        f"constexpr unsigned kDefaultCode = {default_code}u;",
        f"constexpr unsigned kMinLevel = 0u;",
        f"constexpr unsigned kLastLevel = {count - 1}u;",
        "struct CalPoint { uint32_t nits; uint16_t code; };",
        f"constexpr CalPoint kPanel[{count}] = {{",
    ]
    lines.extend("  " + ", ".join(rows[i:i + 6]) + "," for i in range(0, len(rows), 6))
    lines.extend(["};", "}  // namespace muyubacklight", ""])
    return "\n".join(lines)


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
