#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-offline deep verifier for Q6 ROM HAL_SRNG vtable, untested 0xe090xxxx
Android baselines vs boot73/boot76 prefetch progression, and cnss2/DTS host
platform layer closure.

Usage:
    python3 tools/wifi/firmware/wifi-q6rom-srng-cnss2-xref.py --selftest
    python3 tools/wifi/firmware/wifi-q6rom-srng-cnss2-xref.py --check [--out <outside-repo>]
    python3 tools/wifi/firmware/wifi-q6rom-srng-cnss2-xref.py --selftest --check [--out <outside-repo>]

Refuses to write `--out` inside the git repository.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import struct
import sys
import tempfile
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parents[3]
DEFAULT_DUMP = ROOT.parent / "muyu-private-dump"
DEFAULT_AMSS = DEFAULT_DUMP / "os4040/firmware/kiwi/amss20.bin"
DEFAULT_CNSS2 = DEFAULT_DUMP / "os4040/modules/wifi-ref/cnss2.ko"
DEFAULT_XIAOMI_GPIO = DEFAULT_DUMP / "os4040/modules/wifi-ref/xiaomi_wifi_gpio.ko"
DEFAULT_DTS = DEFAULT_DUMP / "os4040/live-fdt.dts"
DEFAULT_IPC = DEFAULT_DUMP / "android-baseline-20261213/ipc_logs_pre.txt"
DEFAULT_SRNG_H2 = DEFAULT_DUMP / "android-srng-h2-20261213"
DEFAULT_BOOT73 = DEFAULT_DUMP / "boot73-wifi.log"
DEFAULT_BOOT76 = DEFAULT_DUMP / "boot76-wifi.log"

ROM_DIRS: tuple[str, ...] = (
    "android-q6rom-20261213",
    "android-q6rom-rxdma-20261213",
    "android-q6rom-f1-20261213",
)

# 25 exact Q6 ROM (rel_path, base_va, va, expected_u32) anchors
ROM_ANCHORS: tuple[tuple[str, int, int, int], ...] = (
    ("android-q6rom-20261213/w_f2c000.bin", 0x01F2C000, 0x01F2C348, 0x5BFE6F5C),
    ("android-q6rom-20261213/w_f2c000.bin", 0x01F2C000, 0x01F2C3C0, 0x8CC24602),
    ("android-q6rom-20261213/w_f2c000.bin", 0x01F2C000, 0x01F2C3EC, 0x73306020),
    ("android-q6rom-20261213/w_f2c000.bin", 0x01F2C000, 0x01F2C3F4, 0x00144740),
    ("android-q6rom-20261213/w_e54800.bin", 0x01E54800, 0x01E54C98, 0x5BFB4762),
    ("android-q6rom-20261213/w_e54800.bin", 0x01E54800, 0x01E55200, 0x5BFB4508),
    ("android-q6rom-20261213/w_e54800.bin", 0x01E54800, 0x01E5529C, 0xA800C000),
    ("android-q6rom-20261213/w_e54800.bin", 0x01E54800, 0x01E553B8, 0x70604010),
    ("android-q6rom-20261213/w_e54800.bin", 0x01E54800, 0x01E55570, 0x70604010),
    ("android-q6rom-20261213/w_e54800.bin", 0x01E54800, 0x01E5582C, 0x5BFB41F2),
    ("android-q6rom-20261213/w_e54800.bin", 0x01E54800, 0x01E55908, 0x5BFB412A),
    ("android-q6rom-20261213/w_d1a000.bin", 0x01D1A000, 0x01D1ABFC, 0x7C004004),
    ("android-q6rom-20261213/w_d1a000.bin", 0x01D1A000, 0x01D1AC08, 0x6901C029),
    ("android-q6rom-f1-20261213/w_1c20200.bin", 0x01C20200, 0x01C20798, 0x5A004128),
    ("android-q6rom-f1-20261213/w_1c20200.bin", 0x01C20200, 0x01C20D54, 0x5A0E58F8),
    ("android-q6rom-f1-20261213/w_1c20200.bin", 0x01C20200, 0x01C20E00, 0x0E095085),
    ("android-q6rom-f1-20261213/w_1c20200.bin", 0x01C20200, 0x01C20EC8, 0x0E095092),
    ("android-q6rom-f1-20261213/w_1c1eb00.bin", 0x01C1EB00, 0x01C1EF04, 0x5BFF7F18),
    ("android-q6rom-f1-20261213/w_1c1eb00.bin", 0x01C1EB00, 0x01C1F378, 0x5A004B38),
    ("android-q6rom-f1-20261213/w_1c1eb00.bin", 0x01C1EB00, 0x01C1F480, 0x0015464B),
    ("android-q6rom-rxdma-20261213/w_1e52600.bin", 0x01E52600, 0x01E527EC, 0x5BFB59B8),
    ("android-q6rom-rxdma-20261213/w_1e52600.bin", 0x01E52600, 0x01E535B4, 0x0E094241),
    ("android-q6rom-rxdma-20261213/w_1e53800.bin", 0x01E53800, 0x01E5410C, 0x0E094240),
    ("android-q6rom-rxdma-20261213/w_1e53800.bin", 0x01E53800, 0x01E54210, 0xF5014010),
    ("android-q6rom-rxdma-20261213/w_1e53800.bin", 0x01E53800, 0x01E5426C, 0x70604010),
)

# 16 exact amss20.bin (phdr_idx, va, expected_u32) anchors
AMSS_SRNG_ANCHORS: tuple[tuple[int, int, int], ...] = (
    (10, 0x0141D000, 0x01E54C98),
    (10, 0x0141D00C, 0x014C604C),
    (10, 0x0141D034, 0x01E55200),
    (10, 0x0141D048, 0x01E553B8),
    (10, 0x0141D058, 0x01E55570),
    (10, 0x0141D078, 0x01E5582C),
    (10, 0x0141D07C, 0x01E55908),
    (10, 0x0141D080, 0x014C609C),
    (10, 0x0141D0A0, 0x014C602C),
    (11, 0x014C602C, 0x5A00400C),
    (11, 0x014C604C, 0xED044505),
    (11, 0x014C609C, 0x5BBD7D9E),
    (11, 0x014C3C90, 0x0E0940C3),
    (16, 0x0181A2F8, 0x0E0940C3),
    (16, 0x018D3288, 0x0E0953C0),
    (16, 0x018D6898, 0x0E094180),
)

EXPECTED_XIAOMI_GPIO_TEXT_SYMS: set[str] = {
    "sar_status_set",
    "sar_send_status",
    "xiaomi_wifi_gpio_probe",
    "xiaomi_wifi_gpio_remove",
    "gpio_debounce_work",
    "gpio_testing_threaded_irq_handler",
}


def is_inside_repo(path: pathlib.Path, repo_root: pathlib.Path = ROOT) -> bool:
    """Return True if path resolves inside repo_root (inclusive)."""
    try:
        path.resolve().relative_to(repo_root.resolve())
        return True
    except ValueError:
        return False


def parse_elf32_loads(elf: bytes) -> list[tuple[int, int, int, int, int]]:
    """Parse ELF32 PT_LOAD headers as (phdr_idx, vaddr, offset, filesz, flags)."""
    if elf[:4] != b"\x7fELF" or elf[4] != 1 or elf[5] != 1:
        raise ValueError("Expected little-endian ELF32 image")
    (e_phoff,) = struct.unpack_from("<I", elf, 28)
    e_phentsize, e_phnum = struct.unpack_from("<HH", elf, 42)
    segs: list[tuple[int, int, int, int, int]] = []
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, _paddr, p_filesz, _memsz, p_flags, _align = struct.unpack_from(
            "<8I", elf, e_phoff + i * e_phentsize
        )
        if p_type == 1 and p_filesz > 0:
            segs.append((i, p_vaddr, p_offset, p_filesz, p_flags))
    return segs


def read_elf32_u32_seg(
    elf: bytes, segs: list[tuple[int, int, int, int, int]], phdr_idx: int, va: int
) -> int:
    """Read little-endian u32 at va from explicit PT_LOAD phdr_idx."""
    for idx, vaddr, offset, filesz, _flags in segs:
        if idx == phdr_idx:
            if not (vaddr <= va <= vaddr + filesz - 4):
                raise ValueError(f"VA 0x{va:08x} out of range for seg{phdr_idx}")
            return struct.unpack_from("<I", elf, offset + (va - vaddr))[0]
    raise ValueError(f"PT_LOAD seg{phdr_idx} not found")


def parse_elf64_sections_and_syms(elf: bytes) -> tuple[dict[str, tuple[int, int, int]], dict[str, tuple[int, int, int, int]]]:
    """Parse ELF64 section headers and symtab entries purely in Python.

    Returns (sections[name] = (idx, offset, size),
             syms[name] = (st_shndx, st_value, st_size, st_info)).
    """
    if elf[:4] != b"\x7fELF" or elf[4] != 2 or elf[5] != 1:
        raise ValueError("Expected little-endian ELF64 object")
    (e_shoff,) = struct.unpack_from("<Q", elf, 40)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", elf, 58)

    shdrs: list[tuple[int, int, int, int, int]] = []
    for i in range(e_shnum):
        sh_name, sh_type, _flags, _addr, sh_offset, sh_size, sh_link, _info, _align, sh_entsize = struct.unpack_from(
            "<IIQQQQIIQQ", elf, e_shoff + i * e_shentsize
        )
        shdrs.append((sh_name, sh_type, sh_offset, sh_size, sh_link))

    str_off, str_sz = shdrs[e_shstrndx][2], shdrs[e_shstrndx][3]
    shstr = elf[str_off : str_off + str_sz]

    def read_cstr(tbl: bytes, pos: int) -> str:
        end = tbl.find(b"\x00", pos)
        return tbl[pos : (end if end >= 0 else len(tbl))].decode("utf-8", errors="replace")

    sections: dict[str, tuple[int, int, int]] = {}
    symtab_sec: tuple[int, int, int] | None = None
    for idx, (sh_name, sh_type, sh_offset, sh_size, sh_link) in enumerate(shdrs):
        name = read_cstr(shstr, sh_name)
        sections[name] = (idx, sh_offset, sh_size)
        if sh_type == 2:  # SHT_SYMTAB
            symtab_sec = (sh_offset, sh_size, sh_link)

    syms: dict[str, tuple[int, int, int, int]] = {}
    if symtab_sec is not None:
        sym_off, sym_sz, sym_link = symtab_sec
        strtab_off, strtab_sz = shdrs[sym_link][2], shdrs[sym_link][3]
        strtab = elf[strtab_off : strtab_off + strtab_sz]
        for off in range(sym_off, sym_off + sym_sz, 24):
            st_name, st_info, _other, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", elf, off)
            if st_name:
                sname = read_cstr(strtab, st_name)
                syms[sname] = (st_shndx, st_value, st_size, st_info)
    return sections, syms


def decode_arm64_movz_w9_imms(words: list[int]) -> list[int]:
    """Decode MOVZ w9, #imm16 (shift 0) constants from AArch64 instruction words."""
    out: list[int] = []
    for ins in words:
        # 32-bit MOVZ w9, #imm16 (hw=0): bits 31:21 == 0b01010010100, rd == 9
        if (ins & 0xFFE0001F) == 0x52800009:
            out.append((ins >> 5) & 0xFFFF)
    return out


def extract_dts_node(dts_text: str, node_header: str) -> str:
    """Extract balanced DTS block for node_header, ignoring braces inside quotes."""
    idx = dts_text.find(node_header)
    if idx < 0:
        raise ValueError(f"DTS node not found: {node_header}")
    depth = 0
    in_q = False
    for i in range(idx, len(dts_text)):
        ch = dts_text[i]
        if ch == '"' and (i == 0 or dts_text[i - 1] != "\\"):
            in_q = not in_q
        elif not in_q:
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return dts_text[idx : i + 1]
    raise ValueError(f"Unbalanced braces in DTS node: {node_header}")


def _load_rom_windows(dump_dir: pathlib.Path) -> list[tuple[str, int, bytes]]:
    """Load all w_*.bin Q6 ROM code windows from the 3 q6rom manifests."""
    windows: list[tuple[str, int, bytes]] = []
    for dname in ROM_DIRS:
        d = dump_dir / dname
        mf = json.loads((d / "manifest.json").read_text(encoding="utf-8"))
        items = mf if isinstance(mf, list) else (mf.get("reads") or mf.get("entries") or [])
        for it in items:
            if not isinstance(it, dict):
                continue
            name = it.get("name") or it.get("file") or it.get("out")
            addr_v = it.get("addr") or it.get("offset") or it.get("va")
            if not name or not addr_v or not str(name).startswith("w_"):
                continue
            addr = int(addr_v, 0) if isinstance(addr_v, str) else int(addr_v)
            fname = name if str(name).endswith(".bin") else f"{name}.bin"
            windows.append((f"{dname}/{fname}", addr, (d / fname).read_bytes()))
    return windows


def check_stage1_q6rom(dump_dir: pathlib.Path) -> dict[str, Any]:
    """Verify 26 Q6 ROM windows (92,160 B) and 25 exact u32 anchors."""
    windows = _load_rom_windows(dump_dir)
    total_bytes = sum(len(b) for _, _, b in windows)
    if len(windows) != 26 or total_bytes != 92160:
        raise AssertionError(f"Expected 26 Q6 ROM windows / 92160 B, got {len(windows)} / {total_bytes}")

    by_rel = {rel: (base_va, data) for rel, base_va, data in windows}
    for rel, exp_base, va, exp_u32 in ROM_ANCHORS:
        base_va, data = by_rel[rel]
        if base_va != exp_base:
            raise AssertionError(f"Base mismatch for {rel}: 0x{base_va:08x} vs 0x{exp_base:08x}")
        got = struct.unpack_from("<I", data, va - base_va)[0]
        if got != exp_u32:
            raise AssertionError(f"{rel} @ 0x{va:08x}: expected 0x{exp_u32:08x}, got 0x{got:08x}")

    return {
        "windows": len(windows),
        "total_bytes": total_bytes,
        "anchors_verified": len(ROM_ANCHORS),
    }


def check_stage2_amss_hal_srng(amss_path: pathlib.Path) -> dict[str, Any]:
    """Verify 16 amss20.bin anchors and full HAL_SRNG vtable partition (0x0141d000..a0)."""
    elf = amss_path.read_bytes()
    segs = parse_elf32_loads(elf)
    for phdr_idx, va, exp_u32 in AMSS_SRNG_ANCHORS:
        got = read_elf32_u32_seg(elf, segs, phdr_idx, va)
        if got != exp_u32:
            raise AssertionError(f"amss20 seg{phdr_idx} 0x{va:08x}: expected 0x{exp_u32:08x}, got 0x{got:08x}")

    ram_slots: list[tuple[str, str]] = []
    rom_slots: list[tuple[str, str]] = []
    for va in range(0x0141D000, 0x0141D0A4, 4):
        ptr = read_elf32_u32_seg(elf, segs, 10, va)
        if ptr == 0:
            continue
        if 0x014C6000 <= ptr < 0x014C6200:
            ram_slots.append((f"0x{va:08x}", f"0x{ptr:08x}"))
        elif 0x01E54C00 <= ptr <= 0x01E55E00:
            rom_slots.append((f"0x{va:08x}", f"0x{ptr:08x}"))
        else:
            raise AssertionError(f"Unexpected HAL_SRNG pointer at 0x{va:08x}: 0x{ptr:08x}")

    expected_ram = [
        ("0x0141d00c", "0x014c604c"),
        ("0x0141d080", "0x014c609c"),
        ("0x0141d0a0", "0x014c602c"),
    ]
    if ram_slots != expected_ram:
        raise AssertionError(f"Unexpected RAM HAL_SRNG slots: {ram_slots}")

    return {
        "amss_anchors_verified": len(AMSS_SRNG_ANCHORS),
        "hal_srng_rom_slots": len(rom_slots),
        "hal_srng_ram_slots": len(ram_slots),
        "hal_srng_total_nonzero": len(rom_slots) + len(ram_slots),
    }


def _read_words(path: pathlib.Path) -> tuple[int, ...]:
    data = path.read_bytes()
    return struct.unpack(f"<{len(data) // 4}I", data)


def check_stage3_srng_h2_and_boots(
    srng_h2_dir: pathlib.Path, boot73_log: pathlib.Path, boot76_log: pathlib.Path
) -> dict[str, Any]:
    """Verify 4 untested 0xe090xxxx Android baselines and boot73/boot76 R0+0x0c progression."""
    w903000 = _read_words(srng_h2_dir / "h_903000.bin")
    w9030c0 = _read_words(srng_h2_dir / "h_9030c0.bin")
    w906000 = _read_words(srng_h2_dir / "h_906000.bin")
    w909000 = _read_words(srng_h2_dir / "h_909000.bin")
    tp_area = _read_words(srng_h2_dir / "s_tp_area.bin")

    if len(w903000) != 16 or w903000[0] != 0x1 or w903000[0x38 // 4] != 0x4000:
        raise AssertionError("h_903000.bin mismatch")
    if sum(1 for w in w903000 if w == 0xDEADC0DE) != 1:
        raise AssertionError("h_903000.bin hole count mismatch")
    if w9030c0[0] != 0x9F or list(w9030c0[1:9]) != [0x1F] * 8:
        raise AssertionError("h_9030c0.bin mismatch")

    exp_906_prefix = (0x7810, 0x7FFFFBFF, 0x0, 0x3FCFF, 0x3FCFF, 0x6, 0xA, 0xA)
    if w906000[:8] != exp_906_prefix or w906000[8] != 0x03850CF1:
        raise AssertionError("h_906000.bin mismatch")
    if w909000[:8] != exp_906_prefix or w909000[8] != 0x02850CD0:
        raise AssertionError("h_909000.bin mismatch")

    if not (tp_area[3] == tp_area[6] == tp_area[7] == 0x0A and tp_area[8] == 0x28):
        raise AssertionError(f"srng-h2 s_tp_area.bin 5-frame parity mismatch: {tp_area[3:9]}")

    b73 = boot73_log.read_text(encoding="utf-8", errors="replace")
    for marker in (
        "step 637: stock post-HTT radio parameters",
        "rxdma rx1 hw: r2 hp=00000020 tp=00000000 r0 base=01484aa8/00004010 id=00000002 st=00360008 misc=000080c0",
        "rxdma dst0 hw: r2 hp=00000020 tp=00000020",
    ):
        if marker not in b73:
            raise AssertionError(f"boot73 missing marker: {marker}")

    b76 = boot76_log.read_text(encoding="utf-8", errors="replace")
    for marker in (
        "rxdma stage post-wmi-ready (step=633): misc(rx0=000080c0 rx1=000080c0 rx3=000080c0 dst0=000080c0 rx2=00000080 rx4=00000080 m1_rx1=000080c0) st(rx0=002e0010 rx1=00260018 rx3=00260018 dst0_hp=00000000)",
        "rxdma stage post-htt-srng (step=631): misc(rx0=000080c0 rx1=000080c0 rx3=000080c0 dst0=000080c0 rx2=000080c2 rx4=000080c2 m1_rx1=000080c0) st(rx0=003e0000 rx1=003e0000 rx3=003e0000 dst0_hp=00000000)",
        "rx1_tp[@0147f318]=00000000 dst0_hp[@0147f320]=000000d8 rx0_tp[@0147f30c]=00000036 rx3_tp[@0147f31c]=00000000",
    ):
        if marker not in b76:
            raise AssertionError(f"boot76 missing marker: {marker}")

    return {
        "untested_0xe090_blocks_verified": 4,
        "srng_h2_5frame_tp": {"rx0": tp_area[3], "rx1": tp_area[6], "rx3": tp_area[7], "dst0": tp_area[8]},
        "boot73_rx1_st": "0x00360008",
        "boot76_post_wmi_ready_rx1_st": "0x00260018",
        "boot76_post_htt_srng_rx1_st": "0x003e0000",
    }


def check_stage4_platform_layer(
    cnss2_ko: pathlib.Path,
    xiaomi_gpio_ko: pathlib.Path,
    dts_path: pathlib.Path,
    ipc_log: pathlib.Path,
) -> dict[str, Any]:
    """Verify cnss2.ko, xiaomi_wifi_gpio.ko, live-fdt.dts, and ipc time_sync closure."""
    cnss_secs, cnss_syms = parse_elf64_sections_and_syms(cnss2_ko.read_bytes())
    _text_idx, text_off, _text_sz = cnss_secs[".text"]
    _sh, cfg_val, cfg_sz, _info = cnss_syms["cnss_pci_config_regs"]
    cnss_bytes = cnss2_ko.read_bytes()
    cfg_words = list(struct.unpack_from(f"<{min(cfg_sz, 64) // 4}I", cnss_bytes, text_off + cfg_val))
    movz_ids = decode_arm64_movz_w9_imms(cfg_words[:10])
    if movz_ids != [0x1103, 0x1101]:
        raise AssertionError(f"cnss_pci_config_regs unexpected device IDs: {[hex(x) for x in movz_ids]}")

    gpio_secs, gpio_syms = parse_elf64_sections_and_syms(xiaomi_gpio_ko.read_bytes())
    gtext_idx = gpio_secs[".text"][0]
    gpio_text_syms = {
        name
        for name, (shndx, _val, _sz, info) in gpio_syms.items()
        if shndx == gtext_idx and (info & 0xF) == 2  # STT_FUNC
    }
    if gpio_text_syms != EXPECTED_XIAOMI_GPIO_TEXT_SYMS:
        raise AssertionError(f"xiaomi_wifi_gpio.ko unexpected funcs: {gpio_text_syms}")

    dts_node = extract_dts_node(dts_path.read_text(encoding="utf-8", errors="replace"), "qcom,cnss-kiwi@b0000000")
    if "qcom,wlan-cbc-enabled;" not in dts_node or "qcom,pdc_init_table" not in dts_node:
        raise AssertionError("DTS qcom,cnss-kiwi missing expected calibration/PDC properties")
    if "set-wlaon-pwr-ctrl" in dts_node:
        raise AssertionError("Unexpected set-wlaon-pwr-ctrl in DTS qcom,cnss-kiwi")

    ipc_txt = ipc_log.read_text(encoding="utf-8", errors="replace")
    if "cnss_pci_time_sync_reg_update: Updated time sync regs [0x98c]" not in ipc_txt:
        raise AssertionError("ipc_logs_pre.txt missing WLAON time_sync [0x98c] update")

    return {
        "cnss_pci_config_regs_device_ids": [f"0x{x:04x}" for x in movz_ids],
        "xiaomi_gpio_func_count": len(gpio_text_syms),
        "dts_has_set_wlaon_pwr_ctrl": False,
        "cnss2_runtime_bar0_write": "0x98c",
    }


def run_checks(dump_dir: pathlib.Path = DEFAULT_DUMP) -> dict[str, Any]:
    """Run all 4 offline Q6 ROM / HAL_SRNG / cnss2 closure stages."""
    return {
        "stage1_q6rom": check_stage1_q6rom(dump_dir),
        "stage2_hal_srng": check_stage2_amss_hal_srng(dump_dir / "os4040/firmware/kiwi/amss20.bin"),
        "stage3_srng_h2_boots": check_stage3_srng_h2_and_boots(
            dump_dir / "android-srng-h2-20261213",
            dump_dir / "boot73-wifi.log",
            dump_dir / "boot76-wifi.log",
        ),
        "stage4_platform": check_stage4_platform_layer(
            dump_dir / "os4040/modules/wifi-ref/cnss2.ko",
            dump_dir / "os4040/modules/wifi-ref/xiaomi_wifi_gpio.ko",
            dump_dir / "os4040/live-fdt.dts",
            dump_dir / "android-baseline-20261213/ipc_logs_pre.txt",
        ),
    }


def _build_synthetic_elf64_with_text_and_sym(fn_name: str, insns: list[int]) -> bytes:
    """Build minimal valid little-endian ELF64 relocatable object for selftest."""
    text_bytes = struct.pack(f"<{len(insns)}I", *insns)
    shstr_bytes = b"\x00.text\x00.symtab\x00.strtab\x00.shstrtab\x00"
    strtab_bytes = b"\x00" + fn_name.encode() + b"\x00"
    sym_bytes = struct.pack("<IBBHQQ", 0, 0, 0, 0, 0, 0) + struct.pack(
        "<IBBHQQ", 1, 2, 0, 1, 0, len(text_bytes)
    )

    off_text = 64
    off_sym = off_text + len(text_bytes)
    off_str = off_sym + len(sym_bytes)
    off_shstr = off_str + len(strtab_bytes)
    off_shdr = (off_shstr + len(shstr_bytes) + 7) & ~7

    ehdr = bytearray(64)
    ehdr[0:4] = b"\x7fELF"
    ehdr[4], ehdr[5], ehdr[6] = 2, 1, 1
    struct.pack_into("<HHIQQQIHHHHHH", ehdr, 16, 1, 183, 1, 0, 0, off_shdr, 0, 64, 0, 0, 64, 5, 4)

    shdrs = b"".join(
        [
            struct.pack("<IIQQQQIIQQ", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
            struct.pack("<IIQQQQIIQQ", 1, 1, 6, 0, off_text, len(text_bytes), 0, 0, 4, 0),
            struct.pack("<IIQQQQIIQQ", 7, 2, 0, 0, off_sym, len(sym_bytes), 3, 1, 8, 24),
            struct.pack("<IIQQQQIIQQ", 15, 3, 0, 0, off_str, len(strtab_bytes), 0, 0, 1, 0),
            struct.pack("<IIQQQQIIQQ", 23, 3, 0, 0, off_shstr, len(shstr_bytes), 0, 0, 1, 0),
        ]
    )
    pad = b"\x00" * (off_shdr - (off_shstr + len(shstr_bytes)))
    return bytes(ehdr) + text_bytes + sym_bytes + strtab_bytes + shstr_bytes + pad + shdrs


def run_selftest() -> None:
    """Synthetic unit tests requiring no private dump files."""
    assert is_inside_repo(ROOT / "tools/tmp.json") is True
    assert is_inside_repo(pathlib.Path(tempfile.gettempdir()) / "q6rom_srng.json") is False

    # Synthetic AArch64 MOVZ w9, #0x1103 / #0x1101 decoding
    movz_1103 = 0x52800009 | (0x1103 << 5)
    movz_1101 = 0x52800009 | (0x1101 << 5)
    assert decode_arm64_movz_w9_imms([0xD503233F, movz_1103, 0x6B09011F, movz_1101]) == [0x1103, 0x1101]

    elf64 = _build_synthetic_elf64_with_text_and_sym("cnss_pci_config_regs", [movz_1103, movz_1101])
    secs, syms = parse_elf64_sections_and_syms(elf64)
    assert secs[".text"][0] == 1
    assert syms["cnss_pci_config_regs"] == (1, 0, 8, 2)

    dts_node = extract_dts_node(
        'soc { qcom,cnss-kiwi@b0000000 { note = "{inner}"; qcom,wlan-cbc-enabled; }; };',
        "qcom,cnss-kiwi@b0000000",
    )
    assert "qcom,wlan-cbc-enabled;" in dts_node


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--selftest", action="store_true", help="Run synthetic unit tests")
    parser.add_argument(
        "--check",
        action="store_true",
        help="Run pure-offline Q6 ROM HAL_SRNG / untested 0xe090 / cnss2 closure check",
    )
    parser.add_argument("--dump-dir", type=pathlib.Path, default=DEFAULT_DUMP)
    parser.add_argument("--out", type=pathlib.Path, default=None)
    args = parser.parse_args(argv)

    if not args.selftest and not args.check:
        parser.error("Specify at least one of --selftest or --check")

    if args.out is not None and is_inside_repo(args.out):
        print(f"ERROR: refusing to write --out inside repository: {args.out}", file=sys.stderr)
        return 2

    if args.selftest:
        run_selftest()
        print("selftest: PASS")

    report: dict[str, Any] = {}
    if args.check:
        report = run_checks(dump_dir=args.dump_dir)
        s1 = report["stage1_q6rom"]
        s2 = report["stage2_hal_srng"]
        s3 = report["stage3_srng_h2_boots"]
        s4 = report["stage4_platform"]
        print(
            f"check: PASS (q6rom={s1['windows']}w/{s1['total_bytes']}B[{s1['anchors_verified']}a], "
            f"hal_srng={s2['hal_srng_rom_slots']}rom+{s2['hal_srng_ram_slots']}ram[{s2['amss_anchors_verified']}a], "
            f"h2_90=4[{s3['srng_h2_5frame_tp']['rx1']}], "
            f"b73_st={s3['boot73_rx1_st']}, "
            f"cnss2={s4['cnss_pci_config_regs_device_ids']}/0x{s4['cnss2_runtime_bar0_write'].lstrip('0x')})"
        )

    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"wrote report: {args.out}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
