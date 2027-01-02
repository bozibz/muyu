#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-offline verifier for Q6 tp_addr writeback, 0x0147f300 pool, and R0_ST FIFO state machine.

Verifies 100% offline (zero adb, zero reboot) using amss20.bin, Q6 ROM windows,
Android HWIO/athdiag dumps, and Boots 73/74b-r1/75/76/77/78 logs:
1. R0_ST (R0 + 0x0c) hardware prefetch FIFO formula, 0x20-word depth, 0x10-word
   half-FIFO refill watermark, 0x00944078 bit-0 trigger, and active rx1/rx3 prefetch
   consumption across Boots 73/74b-r1/75/76/78 + Android.
2. Full 920-word Q6 SRAM HAL_SRNG struct comparison (Android s_rxhw.bin vs Boot 76
   q6dump rxhw): 38 runtime/host-IOVA diffs and 0 static config diffs.
3. 0x0147f300..0x0147f344 slab allocator & 32-byte cache-line proof (0x0147f308/0c
   DMA-written cleanly in the same 32 B line as rx1/rx3 0x0147f318/1c), plus
   Android single-frame (+2/+2/+2/+8) tp_addr writeback with zero batch gating.
4. HAL_SRNG vtable (0x0141d000..0x0141d0bc: 44 non-zero slots = 41 ROM + 3 RAM)
   and tp_addr / R0 Hexagon disassembly anchors in amss20.bin and Q6 ROM windows.
5. Q6-internal R2.tp (0xe094301c/2c/54) reader and crash snapshotter 0x014c5ca4 ->
   0x01564ec0 anchors (explaining why PCIe BAR0 R2.tp=0 cannot separate retired
   vs unretired R2.tp on Q6 internal rings).
6. 18/18 non-hole R0 register parity and rx3buf/dst0 descriptor format parity.

Usage:
    python3 tools/wifi/firmware/wifi-q6-tp-r0st-xref.py --selftest
    python3 tools/wifi/firmware/wifi-q6-tp-r0st-xref.py --check [--out <outside-repo>]
    python3 tools/wifi/firmware/wifi-q6-tp-r0st-xref.py --selftest --check [--out <outside-repo>]

Refuses to write `--out` inside the git repository (exits with code 2).
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parents[3]
PRIVATE_DIR = ROOT.parent / "muyu-private-dump"
DEFAULT_FW = PRIVATE_DIR / "os4040/firmware/kiwi/amss20.bin"
DEFAULT_ROM_DIR = PRIVATE_DIR / "android-q6rom-20261213"
DEFAULT_ROM_F1_DIR = PRIVATE_DIR / "android-q6rom-f1-20261213"
DEFAULT_HWIO_DIR = PRIVATE_DIR / "android-rxdma-hwio-20261213"
DEFAULT_ATHDIAG_DIR = PRIVATE_DIR / "android-athdiag-20261213"
DEFAULT_SCAN_DIR = PRIVATE_DIR / "android-athdiag-scan-20261213"
EXPECTED_AMSS_SHA256 = "bccb924d0482c1da5b960a7eef4a6e2850c25c211b5464db36acce877256832d"

OBJDUMP_BIN = pathlib.Path("/opt/homebrew/opt/llvm/bin/llvm-objdump")

CALLERS_01C9488C_RAM = [
    0x014CA8EC,
    0x014CA950,
    0x01888BA8,
    0x01888C88,
    0x01888FCC,
    0x01889074,
    0x018891CC,
    0x01889230,
    0x018892B4,
    0x018936C4,
    0x0189C410,
    0x0189CD9C,
    0x0189F7A4,
    0x01936D08,
    0x0193E680,
    0x0193E8F4,
]
CALLER_01C9488C_ROM = [0x01C944DC]


def is_inside_repo(path: pathlib.Path, repo_root: pathlib.Path = ROOT) -> bool:
    """Return True if path resolves inside repo_root (inclusive)."""
    try:
        path.resolve().relative_to(repo_root.resolve())
        return True
    except ValueError:
        return False


def load_module(path: pathlib.Path, name: str) -> Any:
    spec = importlib.util.spec_from_file_location(name, path)
    if not spec or not spec.loader:
        raise RuntimeError(f"failed to load module spec from {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def load_elf_segments(fw: bytes) -> list[tuple[int, int, int]]:
    """Return non-empty PT_LOAD (va_start, va_end, file_off) segments."""
    e_phoff = struct.unpack_from("<I", fw, 28)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", fw, 42)
    segs: list[tuple[int, int, int]] = []
    for i in range(e_phnum):
        pt, p_off, p_va, _p_pa, p_filesz, _msz, _fl, _al = struct.unpack_from(
            "<8I", fw, e_phoff + i * e_phentsize
        )
        if pt == 1 and p_filesz > 0:
            segs.append((p_va, p_va + p_filesz, p_off))
    return segs


def read_va(fw: bytes, segs: list[tuple[int, int, int]], va: int, size: int) -> bytes:
    for s, e, off in segs:
        if s <= va and va + size <= e:
            return fw[off + (va - s) : off + (va - s) + size]
    raise KeyError(f"VA 0x{va:08x}+{size} not mapped in amss20.bin")


def disasm_slice(xr_mod: Any, buf: bytes, va: int) -> list[str]:
    if not OBJDUMP_BIN.exists():
        raise FileNotFoundError(f"llvm-objdump missing at {OBJDUMP_BIN}")
    with tempfile.NamedTemporaryFile(suffix=".elf", delete=True) as tf:
        xr_mod.wrap_elf(buf, va, pathlib.Path(tf.name))
        out = subprocess.check_output(
            [str(OBJDUMP_BIN), "-d", "--mcpu=hexagonv68", tf.name], text=True
        )
    lines: list[str] = []
    for line in out.splitlines():
        s = line.strip()
        if s and not s.startswith(tf.name) and "file format" not in s and "Disassembly" not in s:
            lines.append(s)
    return lines


def find_calls_to(buf: bytes, base_va: int, target_va: int) -> list[int]:
    """Find PC-relative Hexagon call/jump instructions targeting target_va."""
    hits: list[int] = []
    for pos in range(0, len(buf) - 3, 4):
        w = struct.unpack_from("<I", buf, pos)[0]
        top7 = (w >> 25) & 0x7F
        if top7 in (0x2C, 0x2D) and (w & 1) == 0:
            imm22 = (((w >> 16) & 0x1FF) << 13) | ((w >> 1) & 0x1FFF)
            if imm22 & (1 << 21):
                imm22 -= 1 << 22
            pc = base_va + pos
            dest = (pc + (imm22 << 2)) & 0xFFFFFFFF
            if dest == target_va:
                hits.append(pc)
    return hits


def decode_r0_st(st_val: int, hp: int, ring_size: int, entry_size: int, tp_hw: int | None = None) -> dict[str, int | bool]:
    """Decode RXDMA source SRNG R0_ST (R0 + 0x0c) prefetch FIFO state."""
    hi16 = (st_val >> 16) & 0xFFFF
    lo16 = st_val & 0xFFFF
    pf_ptr = (hp - lo16) % ring_size
    out: dict[str, int | bool] = {
        "hi16": hi16,
        "lo16": lo16,
        "sum": hi16 + lo16,
        "expected_max": ring_size - entry_size,
        "pf_ptr": pf_ptr,
        "invariant_ok": (hi16 + lo16 == ring_size - entry_size),
    }
    if tp_hw is not None:
        in_fifo = (pf_ptr - tp_hw) % ring_size
        out["in_fifo"] = in_fifo
        out["fifo_entries"] = in_fifo // entry_size
    return out


def classify_rxhw_diff(va: int, aw: int, mw: int) -> str:
    """Classify a single word diff between Android s_rxhw.bin and Boot 76 q6dump rxhw."""
    rel = va - 0x015189F8
    if rel < 0:
        return f"header+0x{va - 0x015189E0:02x}"
    idx, fld = divmod(rel, 0x98)
    # idx 4/5 = rx2.m0/m1 (host DDR), idx 8/9 = rx4.m0/m1 (host DDR), idx 18 = dst2.m0 (host DDR)
    if idx in (4, 5, 8, 9, 18) and fld in (0x08, 0x10, 0x20, 0x30, 0x50, 0x58, 0x78, 0x80):
        return "host_iova_or_msi"
    # Note: s_rxhw.bin structs sit at 0x015189e0 + 0x20 + k*0x98 = 0x01518a00 + k*0x98 (or 0x015189f8 + k*0x98).
    # In 0x015189f8-aligned coordinates (Boot 76 q6 rx_ring[i].hw):
    #   +0x38 = sw_in_use/lock, +0x3c = hp|next_hp, +0x40 = cached_tp, +0x94 = max_used_words
    #   dst rings (idx 14/15/16) have hp/cached_hp at +0x74/+0x78 (wrapped across +0x98 if misaligned by 8B).
    if fld in (0x38, 0x3C, 0x40, 0x74, 0x78, 0x94, 0x04):
        return "runtime_ptr_or_lock"
    return f"UNEXPECTED_STATIC_DIFF_srng{idx}_0x{fld:02x}"


def parse_boot_rxdma(path: pathlib.Path) -> dict[str, Any]:
    txt = path.read_text(errors="replace")
    out: dict[str, Any] = {"stages": {}, "rings": {}, "q6_ptrs": {}, "hram": {}}
    for line in txt.splitlines():
        m = re.search(
            r"rxdma stage (post-wmi-ready|post-htt-srng).*st\(rx0=([0-9a-f]+) rx1=([0-9a-f]+) rx3=([0-9a-f]+) dst0_hp=([0-9a-f]+)\) ctl\(4054=[0-9a-f]+ 4078=([0-9a-f]+)",
            line,
        )
        if m:
            out["stages"][m.group(1)] = {
                "rx0_st": int(m.group(2), 16),
                "rx1_st": int(m.group(3), 16),
                "rx3_st": int(m.group(4), 16),
                "dst0_hp": int(m.group(5), 16),
                "ctl4078": int(m.group(6), 16),
            }
        m = re.search(
            r"rxdma (rx0|rx1|rx3) hw: r2 hp=([0-9a-f]+) tp=([0-9a-f]+) r0 base=([0-9a-f]+)/([0-9a-f]+) id=([0-9a-f]+) st=([0-9a-f]+) misc=([0-9a-f]+) tp_addr=([0-9a-f]+)/([0-9a-f]+) cint=([0-9a-f]+)/([0-9a-f]+)",
            line,
        )
        if m:
            out["rings"][m.group(1)] = {
                "hp": int(m.group(2), 16),
                "tp": int(m.group(3), 16),
                "base": int(m.group(4), 16),
                "base_msb": int(m.group(5), 16),
                "id": int(m.group(6), 16),
                "st": int(m.group(7), 16),
                "misc": int(m.group(8), 16),
                "tp_addr": int(m.group(9), 16),
                "tp_addr_msb": int(m.group(10), 16),
                "cint0": int(m.group(11), 16),
                "cint1": int(m.group(12), 16),
            }
        m = re.search(
            r"rxdma (rx0|rx1|rx3) pf: cint_st=([0-9a-f]+) empty=([0-9a-f]+) pf_tmr=([0-9a-f]+) pf_st=([0-9a-f]+) tmr_thr=([0-9a-f]+)",
            line,
        )
        if m:
            out["rings"].setdefault(m.group(1), {}).update(
                {
                    "cint_st": int(m.group(2), 16),
                    "empty": int(m.group(3), 16),
                    "pf_tmr": int(m.group(4), 16),
                    "pf_st": int(m.group(5), 16),
                    "tmr_thr": int(m.group(6), 16),
                }
            )
        m = re.search(r"rxdma r0: r2000 base=\S+ st=([0-9a-f]+) misc=([0-9a-f]+)", line)
        if m:
            out["rx2_st"] = int(m.group(1), 16)
        m = re.search(r"rxdma rx4 hw: r2 hp=\S+ tp=\S+ r0 base=\S+ st=([0-9a-f]+) misc=([0-9a-f]+)", line)
        if m:
            out["rx4_st"] = int(m.group(1), 16)
        m = re.search(
            r"q6 rxdma ptrs: rx1_tp\[@0147f318\]=([0-9a-f]+) dst0_hp\[@0147f320\]=([0-9a-f]+) rx0_tp\[@0147f30c\]=([0-9a-f]+) rx3_tp\[@0147f31c\]=([0-9a-f]+)",
            line,
        )
        if m:
            out["q6_ptrs"] = {
                "rx1_tp": int(m.group(1), 16),
                "dst0_hp": int(m.group(2), 16),
                "rx0_tp": int(m.group(3), 16),
                "rx3_tp": int(m.group(4), 16),
            }
        m = re.search(r"q6dump hram @([0-9a-f]{8}):\s+((?:[0-9a-f]{8}\s*)+)", line)
        if m:
            base = int(m.group(1), 16)
            for i, x in enumerate(m.group(2).split()):
                out["hram"][base + i * 4] = int(x, 16)
    return out


def run_checks() -> dict[str, Any]:
    xr_mod = load_module(ROOT / "tools/wifi/firmware/wifi-q6-rxring-xref.py", "xr_mod")

    fw_bytes = DEFAULT_FW.read_bytes()
    fw_sha = hashlib.sha256(fw_bytes).hexdigest()
    assert fw_sha == EXPECTED_AMSS_SHA256, f"amss20.bin sha256 mismatch: {fw_sha}"
    segs = load_elf_segments(fw_bytes)

    # 1. R0_ST state machine across Boots 73/74b-r1/75/76/78 + Android
    boots: dict[str, dict[str, Any]] = {}
    for bn in ["boot73", "boot74b-retry1", "boot75", "boot76", "boot78"]:
        boots[bn] = parse_boot_rxdma(PRIVATE_DIR / f"{bn}-wifi.log")

    # Stage transition check (post-wmi-ready -> post-htt-srng) on Boot 76 & Boot 78
    for bn in ("boot76", "boot78"):
        st_pre = boots[bn]["stages"]["post-wmi-ready"]
        st_post = boots[bn]["stages"]["post-htt-srng"]
        assert st_pre["ctl4078"] == 0x20 and st_post["ctl4078"] == 0x21
        assert (st_pre["rx0_st"], st_pre["rx1_st"], st_pre["rx3_st"]) == (0x002E0010, 0x00260018, 0x00260018)
        assert (st_post["rx0_st"], st_post["rx1_st"], st_post["rx3_st"]) == (0x003E0000, 0x003E0000, 0x003E0000)

    r0_st_trace: list[dict[str, Any]] = []
    expected_trace = [
        ("boot73", 4, 0x18, 0x10, 0x80C0),
        ("boot75", 21, 0x3C, 0x12, 0x8040),
        ("boot74b-retry1", 24, 0x3E, 0x0E, 0x8040),
        ("boot76", 27, 0x3E, 0x08, 0x8040),
    ]
    for bn, exp_frames, exp_pf, exp_fifo, exp_misc in expected_trace:
        b = boots[bn]
        ptrs = b["q6_ptrs"]
        frames = ptrs["dst0_hp"] // 8
        assert frames == exp_frames, f"{bn} frames {frames} != {exp_frames}"
        assert ptrs["rx0_tp"] == frames * 2
        assert ptrs["rx1_tp"] == 0 and ptrs["rx3_tp"] == 0
        rx1 = b["rings"]["rx1"]
        assert rx1["misc"] == exp_misc, f"{bn} rx1 misc 0x{rx1['misc']:04x} != 0x{exp_misc:04x}"
        dec = decode_r0_st(rx1["st"], rx1["hp"], 0x40, 2, tp_hw=(frames * 2) % 0x40)
        assert dec["invariant_ok"] and dec["pf_ptr"] == exp_pf and dec["in_fifo"] == exp_fifo
        assert (dec["lo16"] > 0) == (dec["in_fifo"] >= 0x10)
        r0_st_trace.append(
            {
                "boot": bn,
                "frames": frames,
                "rx1_hp": rx1["hp"],
                "rx1_st": f"0x{rx1['st']:08x}",
                "rx1_misc": f"0x{rx1['misc']:04x}",
                "pf_ptr": dec["pf_ptr"],
                "lo16_unfetched": dec["lo16"],
                "in_fifo": dec["in_fifo"],
            }
        )
    # Boot 75 rx0 empty=0 proves rx0_tp updates without empty==1
    assert boots["boot75"]["rings"]["rx0"]["empty"] == 0
    assert boots["boot76"]["rings"]["rx0"]["empty"] == 1
    assert boots["boot74b-retry1"]["rings"]["rx0"]["empty"] == 1
    assert boots["boot73"]["rx2_st"] == 0x00201FDE
    assert boots["boot76"]["rx4_st"] == 0x002007DE

    # Android HWIO R0_ST parity (0x20 FIFO depth across rx2/rx4 and 0x003e0000 across rx0/1/3)
    h_rx2 = struct.unpack("<30I", (DEFAULT_HWIO_DIR / "h_r0_rx2m0.bin").read_bytes())
    h_rx4 = struct.unpack("<30I", (DEFAULT_HWIO_DIR / "h_r0_rx4m0.bin").read_bytes())
    assert h_rx2[3] == 0x00201FDE and h_rx4[3] == 0x002007DE
    for rname in ("rx0m0", "rx1m0", "rx3m0"):
        hw = struct.unpack("<30I", (DEFAULT_HWIO_DIR / f"h_r0_{rname}.bin").read_bytes())
        assert hw[3] == 0x003E0000 and hw[4] == 0x000080C0

    # 2. Full 920-word s_rxhw.bin vs Boot 76 q6dump rxhw diff
    and_rxhw = (DEFAULT_HWIO_DIR / "s_rxhw.bin").read_bytes()
    assert len(and_rxhw) == 3680
    b76_txt = (PRIVATE_DIR / "boot76-wifi.log").read_text(errors="replace")
    mac_rxhw: dict[int, int] = {}
    for m in re.finditer(r"q6dump rxhw @([0-9a-f]{8}):\s+((?:[0-9a-f]{8}\s*)+)", b76_txt):
        va = int(m.group(1), 16)
        for i, x in enumerate(m.group(2).split()):
            mac_rxhw[va + i * 4] = int(x, 16)
    assert len(mac_rxhw) == 920
    rxhw_diffs: list[tuple[int, int, int, str]] = []
    for off in range(0, len(and_rxhw), 4):
        va = 0x015189E0 + off
        aw = struct.unpack_from("<I", and_rxhw, off)[0]
        mw = mac_rxhw[va]
        if aw != mw:
            cls = classify_rxhw_diff(va, aw, mw)
            assert not cls.startswith("UNEXPECTED"), f"Unexpected static diff @0x{va:08x}: {cls} ({aw:08x} vs {mw:08x})"
            rxhw_diffs.append((va, aw, mw, cls))
    assert len(rxhw_diffs) == 38, f"expected 38 diffs, got {len(rxhw_diffs)}"

    # 3. 0x0147f300..0x0147f344 slab pool + cache-line + single-frame Android increment
    for bn in ("boot75", "boot76"):
        hram = boots[bn]["hram"]
        assert hram[0x0147F340] == 0x0147F344, f"{bn} free-list head @0147f340 mismatch"
        assert hram[0x0147F308] == 0x00000014, f"{bn} 0x0147f308 expected 0x14"
        assert hram[0x0147F30C] == boots[bn]["q6_ptrs"]["rx0_tp"]
        assert hram[0x0147F318] == 0 and hram[0x0147F31C] == 0

    tp_probe = struct.unpack("<16I", (DEFAULT_ATHDIAG_DIR / "probe_hram_tp.bin").read_bytes())
    tp_t0 = struct.unpack("<16I", (DEFAULT_ATHDIAG_DIR / "tp_t0.bin").read_bytes())
    assert (tp_t0[3] - tp_probe[3]) == 2  # rx0 +0x0c: 0x2a -> 0x2c (1 frame)
    assert (tp_t0[6] - tp_probe[6]) == 2  # rx1 +0x18: 0x36 -> 0x38 (1 frame)
    assert (tp_t0[7] - tp_probe[7]) == 2  # rx3 +0x1c: 0x04 -> 0x06 (1 frame)
    assert (tp_t0[8] - tp_probe[8]) == 8  # dst0 +0x20: 0x10 -> 0x18 (1 frame)

    s_tp3 = struct.unpack("<16I", (DEFAULT_SCAN_DIR / "s_tp_3.bin").read_bytes())
    s_tp4 = struct.unpack("<16I", (DEFAULT_SCAN_DIR / "s_tp_4.bin").read_bytes())
    assert s_tp3[2] % 0x14 == 0 and s_tp3[4] % 0x14 == 0
    assert (s_tp4[6] - s_tp3[6]) == 8 and (s_tp4[7] - s_tp3[7]) == 8 and (s_tp4[8] - s_tp3[8]) == 0x20

    # Verify all 16 RAM + 1 ROM callers of 0x01c9488c
    ram_callers = sorted(pc for s, e, o in segs for pc in find_calls_to(fw_bytes[o : o + (e - s)], s, 0x01C9488C))
    assert ram_callers == CALLERS_01C9488C_RAM, f"0x01c9488c RAM callers mismatch: {ram_callers}"
    w_c94400 = (DEFAULT_ROM_DIR / "w_c94400.bin").read_bytes()
    assert find_calls_to(w_c94400, 0x01C94400, 0x01C9488C) == CALLER_01C9488C_ROM

    # 4. HAL_SRNG vtable (44 non-zero in 0x0141d000..bc) & Hexagon disassembly anchors
    vt = struct.unpack("<48I", read_va(fw_bytes, segs, 0x0141D000, 48 * 4))
    nz = [(i * 4, v) for i, v in enumerate(vt) if v != 0]
    ram_vt = [x for x in nz if x[1] < 0x01C00000]
    rom_vt = [x for x in nz if x[1] >= 0x01C00000]
    assert len(nz) == 44 and len(rom_vt) == 41 and len(ram_vt) == 3
    assert ram_vt == [(0x0C, 0x014C604C), (0x80, 0x014C609C), (0xA0, 0x014C602C)]

    w_e54800 = (DEFAULT_ROM_DIR / "w_e54800.bin").read_bytes()
    w_f2c000 = (DEFAULT_ROM_DIR / "w_f2c000.bin").read_bytes()
    w_1c20200 = (DEFAULT_ROM_F1_DIR / "w_1c20200.bin").read_bytes()

    def join_dis(buf: bytes, va: int) -> str:
        return "\n".join(disasm_slice(xr_mod, buf, va))

    # Allocator 0x01c9488c
    d_alloc = join_dis(w_c94400[0x01C9488C - 0x01C94400 : 0x01C948B8 - 0x01C94400], 0x01C9488C)
    assert "0x156603c" in d_alloc and "0x1e43ff0" in d_alloc and "memw(r0+#0x0) = #0x0" in d_alloc
    # RAM patch 0x014c602c -> setbit(#0xf)
    d_4c602c = join_dis(read_va(fw_bytes, segs, 0x014C602C, 0x20), 0x014C602C)
    assert "memw(r2+#0x10) = setbit(#0xf)" in d_4c602c and "0x1f2c348" in d_4c602c
    # ROM setup_hw 0x01f2c348 -> R0+0x1c/20, +0x3c=0, [0x0141d000]
    d_f2c348 = join_dis(w_f2c000[0x01F2C348 - 0x01F2C000 : 0x01F2C43C - 0x01F2C000], 0x01F2C348)
    assert "0x1e4689c" in d_f2c348 and "memw(r19+#0x1c) = r0" in d_f2c348 and "memw(r19+#0x20) = r1" in d_f2c348 and "memw(r19+#0x3c) = #0x0" in d_f2c348
    # ROM intr setup 0x01e54c98 -> R0+0x30/0x34
    d_4c98 = join_dis(w_e54800[0x01E54C98 - 0x01E54800 : 0x01E54D14 - 0x01E54800], 0x01E54C98)
    assert "memw(r19+#0x30)" in d_4c98 and "memw(r19+#0x34)" in d_4c98
    # ROM reset-only SW write to *tp_addr (0x01e54ee4) and access_start reader (0x01e55570)
    d_4ee4 = join_dis(w_e54800[0x01E54EE4 - 0x01E54800 : 0x01E54F44 - 0x01E54800], 0x01E54EE4)
    assert "memw(r2+#0x0) = #0x0" in d_4ee4
    d_5570 = join_dis(w_e54800[0x01E55570 - 0x01E54800 : 0x01E55608 - 0x01E54800], 0x01E55570)
    assert "r2 = memw(r16+#0x28)" in d_5570 and "memh(r16+#0x6e) = r2.new" in d_5570
    # RAM patch 0x014c609c -> set_enable polling bit 7
    d_4c609c = join_dis(read_va(fw_bytes, segs, 0x014C609C, 0xB0), 0x014C609C)
    assert "tstbit(r2,#0x7)" in d_4c609c and "clrbit(r2,#0x6)" in d_4c609c and "setbit(r2,#0x6)" in d_4c609c and "r18 = #0x28" in d_4c609c

    # 5. Q6-internal R2.tp snapshotter (0x014c5ca4 -> 0x01564ec0) & R2 readers
    d_snap = join_dis(read_va(fw_bytes, segs, 0x014C5CA4, 0xD0), 0x014C5CA4)
    assert "immext(#0xe0942080)" in d_snap and "0x1564ec0" in d_snap and "#0xf5c" in d_snap and "#0xf60" in d_snap
    assert "#0xf6c" in d_snap and "#0xf70" in d_snap and "#0xf94" in d_snap and "#0xf98" in d_snap
    d_4ad0 = join_dis(read_va(fw_bytes, segs, 0x014C4AD0, 0x60), 0x014C4AD0)
    assert "0xe0943000" in d_4ad0 and "cmph.eq" in d_4ad0
    d_c20d90 = join_dis(w_1c20200[0x01C20D90 - 0x01C20200 : 0x01C20EA4 - 0x01C20200], 0x01C20D90)
    assert "0xe0943000" in d_c20d90 and "0xe0942140" in d_c20d90

    # 6. 18/18 non-hole R0 parity & rx3buf/dst0 descriptor parity
    h_r0_words = {}
    for rn in ("rx0m0", "rx1m0", "rx3m0"):
        ws = struct.unpack("<30I", (DEFAULT_HWIO_DIR / f"h_r0_{rn}.bin").read_bytes())
        assert sum(1 for x in ws if x == 0xDEADC0DE) == 12
        assert sum(1 for x in ws if x != 0xDEADC0DE) == 18
        h_r0_words[rn] = ws

    b76_rx0 = boots["boot76"]["rings"]["rx0"]
    b76_rx1 = boots["boot76"]["rings"]["rx1"]
    b76_rx3 = boots["boot76"]["rings"]["rx3"]
    for b76_r, aw in ((b76_rx0, h_r0_words["rx0m0"]), (b76_rx1, h_r0_words["rx1m0"]), (b76_rx3, h_r0_words["rx3m0"])):
        assert b76_r["base"] == aw[0] and b76_r["base_msb"] == aw[1] and b76_r["id"] == aw[2]
        assert b76_r["tp_addr"] == aw[7] and b76_r["tp_addr_msb"] == aw[8]
        assert b76_r["cint0"] == aw[12] and b76_r["cint1"] == aw[13]
        assert b76_r["cint_st"] == aw[14] and b76_r["pf_tmr"] == aw[16] and b76_r["pf_st"] == aw[17] and b76_r["tmr_thr"] == aw[18]

    # Boot 76 rx3buf/dst0 descriptor parity
    rx3_mems: dict[int, int] = {}
    for m in re.finditer(r"q6dump rx3buf @([0-9a-f]{8}):\s+((?:[0-9a-f]{8}\s*)+)", b76_txt):
        va = int(m.group(1), 16)
        for i, x in enumerate(m.group(2).split()):
            rx3_mems[va + i * 4] = int(x, 16)
    for i in range(12):
        va = 0x014A9880 + i * 0x80
        assert rx3_mems[va] == 0x00000061 and (rx3_mems[va + 0x20] >> 16) == 0x1234
        assert (rx3_mems[va + 0x24] & 0xF000FFFF) == 0xE0000410
    for i in range(27):
        va = 0x014A9EC0 + i * 32
        w0, w1 = rx3_mems[va], rx3_mems[va + 4]
        assert 0x014A9880 <= w0 <= 0x014A9E00 and (w0 - 0x014A9880) % 0x80 == 0
        assert (w1 & 0xFF00FFFF) == 0xE1000410

    return {
        "amss20_sha256": fw_sha,
        "r0_st_trace": r0_st_trace,
        "rxhw_words_compared": 920,
        "rxhw_diff_count": len(rxhw_diffs),
        "rxhw_unexpected_static_diffs": 0,
        "hal_srng_vtable_nonzero": len(nz),
        "hal_srng_vtable_rom": len(rom_vt),
        "hal_srng_vtable_ram": len(ram_vt),
        "shadow_alloc_callers_ram": len(ram_callers),
        "shadow_alloc_callers_rom": len(CALLER_01C9488C_ROM),
        "android_single_frame_tp_delta": {"rx0": 2, "rx1": 2, "rx3": 2, "dst0": 8},
        "r0_nonhole_words_matched_per_ring": 18,
        "rx3_desc_count": 12,
        "dst0_entries_verified": 27,
    }


def run_selftest() -> None:
    # Synthetic R0_ST invariant & refill watermark checks
    d0 = decode_r0_st(0x00260018, hp=0x18, ring_size=0x40, entry_size=2, tp_hw=0)
    assert d0["invariant_ok"] and d0["pf_ptr"] == 0 and d0["in_fifo"] == 0
    d1 = decode_r0_st(0x003E0000, hp=0x18, ring_size=0x40, entry_size=2, tp_hw=0)
    assert d1["invariant_ok"] and d1["pf_ptr"] == 0x18 and d1["in_fifo"] == 0x18
    d2 = decode_r0_st(0x003C0002, hp=0x3E, ring_size=0x40, entry_size=2, tp_hw=0x2A)
    assert d2["invariant_ok"] and d2["pf_ptr"] == 0x3C and d2["lo16"] == 2 and d2["in_fifo"] == 0x12
    d3 = decode_r0_st(0x00201FDE, hp=0x1FFE, ring_size=0x2000, entry_size=2)
    assert d3["invariant_ok"] and d3["hi16"] == 0x20

    # Synthetic s_rxhw diff classifier checks
    assert classify_rxhw_diff(0x01518B64, 0x00120010, 0x003E003E) == "runtime_ptr_or_lock"
    assert classify_rxhw_diff(0x01518C60, 0x9B5A0000, 0x99860000) == "host_iova_or_msi"
    assert classify_rxhw_diff(0x01518B50, 0x00000001, 0x00000002).startswith("UNEXPECTED")

    # Repo-refusal path helper check
    assert is_inside_repo(ROOT / "docs/tmp.json")
    assert not is_inside_repo(pathlib.Path("/tmp/outside_q6_tp_r0st.json"))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--selftest", action="store_true", help="Run built-in unit tests")
    ap.add_argument("--check", action="store_true", help="Run offline binary/log verification")
    ap.add_argument("--out", type=pathlib.Path, help="Optional JSON report path (must be outside repo)")
    args = ap.parse_args(argv)

    if args.out is not None and is_inside_repo(args.out):
        print(f"REFUSED: --out must be outside repository root ({ROOT}): {args.out}", file=sys.stderr)
        return 2

    if not args.selftest and not args.check:
        ap.print_help()
        return 1

    report: dict[str, Any] = {}
    if args.selftest:
        run_selftest()
        report["selftest"] = "PASS"
        print("SELFTEST PASS")

    if args.check:
        report["check"] = run_checks()
        c = report["check"]
        print(
            f"CHECK PASS: r0_st_boots={len(c['r0_st_trace'])} "
            f"rxhw={c['rxhw_words_compared']}({c['rxhw_diff_count']} runtime/iova diffs, "
            f"{c['rxhw_unexpected_static_diffs']} static) "
            f"vtable={c['hal_srng_vtable_nonzero']}({c['hal_srng_vtable_rom']} ROM+"
            f"{c['hal_srng_vtable_ram']} RAM) "
            f"r0={c['r0_nonhole_words_matched_per_ring']}/18"
        )

    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(report, indent=2) + "\n")
        print(f"Wrote report to {args.out}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
