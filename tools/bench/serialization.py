#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compute FrameTrace CPU/GPU frame serialization overlap from cap.{disp,gpu}.bin."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import struct
import sys

ERHAI_TRACE_MAGIC = 0x31525445


def decode_ring(path: Path) -> tuple[int, int, list[tuple[int, int, int, int, int]]]:
    data = path.read_bytes()
    hdr = struct.unpack_from("<IIIIIIIIQQ", data, 0)
    magic, version, entry_bytes, capacity, _on, numer, denom, _rsv, next_idx, _now = hdr
    if magic != ERHAI_TRACE_MAGIC or version != 1 or entry_bytes != 24:
        raise ValueError(f"{path}: invalid FrameTrace header {hdr[:4]}")
    count = min(next_idx, capacity)
    start = next_idx - count
    entries = [
        struct.unpack_from("<QIIII", data, 48 + ((start + i) % capacity) * 24)
        for i in range(count)
    ]
    entries.sort(key=lambda e: e[0])
    return numer, denom, entries


def _pct(vals: list[float], p: float) -> float:
    if not vals:
        return 0.0
    s = sorted(vals)
    return s[int((len(s) - 1) * p)]


def analyze_dir(run_dir: Path) -> dict[str, object]:
    gn, gd, gents = decode_ring(run_dir / "cap.gpu.bin")
    dn, dd, dents = decode_ring(run_dir / "cap.disp.bin")
    if (gn, gd) != (dn, dd):
        raise ValueError("timebase mismatch between cap.gpu.bin and cap.disp.bin")
    to_ms = lambda dt: (dt * gn) / (gd * 1e6)

    retire_t: dict[int, int] = {}
    gpu_sub_t: dict[int, int] = {}
    for t, kind, a, b, _c in gents:
        if kind == 1:
            gpu_sub_t.setdefault(a, t)
        elif kind == 2 and a >= b and a - b < 10000:
            for fence in range(b + 1, a + 1):
                retire_t.setdefault(fence, t)

    swap_sub: dict[int, int] = {}
    frames: list[tuple[int, int | None, int, int]] = []
    for t, kind, a, b, _c in dents:
        if kind == 16:
            swap_sub[a] = t
        elif kind == 17:
            frames.append((a, swap_sub.get(a), t, b))

    ov_ws: list[float] = []
    ov_gpu: list[float] = []
    for i in range(len(frames) - 1):
        _sid0, _s0, _p0, f0 = frames[i]
        _sid1, s1, _p1, f1 = frames[i + 1]
        r0 = retire_t.get(f0)
        if r0 is not None and s1 is not None:
            ov_ws.append(to_ms(s1 - r0))
        gs1 = gpu_sub_t.get(f1)
        if r0 is not None and gs1 is not None:
            ov_gpu.append(to_ms(gs1 - r0))

    ser_ws = sum(1 for x in ov_ws if x >= 0.0)
    ser_gpu = sum(1 for x in ov_gpu if x >= 0.0)
    out: dict[str, object] = {
        "dir": str(run_dir),
        "frames": len(frames),
        "swap_sub_minus_retire_n": len(ov_ws),
        "swap_sub_minus_retire_p50_ms": round(_pct(ov_ws, 0.5), 3),
        "swap_sub_minus_retire_p95_ms": round(_pct(ov_ws, 0.95), 3),
        "swap_sub_serialized": ser_ws,
        "swap_sub_serialized_pct": round(100.0 * ser_ws / len(ov_ws), 1) if ov_ws else 0.0,
        "gpu_sub_minus_retire_p50_ms": round(_pct(ov_gpu, 0.5), 3),
        "gpu_sub_minus_retire_p95_ms": round(_pct(ov_gpu, 0.95), 3),
        "gpu_sub_serialized_pct": round(100.0 * ser_gpu / len(ov_gpu), 1) if ov_gpu else 0.0,
    }
    cap_json = run_dir / "cap.json"
    if cap_json.is_file():
        cap = json.loads(cap_json.read_text(encoding="utf-8"))
        out["avg_fps"] = cap.get("avg_fps")
        out["long_frame_pct"] = cap.get("long_frame_pct")
        out["dpu_work_p50_us"] = cap.get("dpu_work_us", {}).get("p50")
    tfile = run_dir / "thermal-series.txt"
    if tfile.is_file():
        socs = [int(tok.split("=")[1]) / 10.0 for l in tfile.read_text().splitlines() for tok in l.split() if tok.startswith("soc=")]
        loads = [int(tok.split("=")[1]) for l in tfile.read_text().splitlines() for tok in l.split() if tok.startswith("load_mW=")]
        bands = [int(tok.split("=")[1]) for l in tfile.read_text().splitlines() for tok in l.split() if tok.startswith("band=")]
        if socs:
            out["peak_soc_c"] = round(max(socs), 1)
        if loads:
            out["avg_load_mw"] = round(sum(loads) / len(loads))
        if bands:
            out["band_gt0"] = f"{sum(1 for b in bands if b > 0)}/{len(bands)}"
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("dirs", nargs="+", type=Path, help="Directories containing cap.disp.bin and cap.gpu.bin")
    ap.add_argument("--json", action="store_true", help="Emit JSON array instead of text table")
    args = ap.parse_args()
    rows = [analyze_dir(d) for d in args.dirs]
    if args.json:
        print(json.dumps(rows, indent=2))
        return 0
    print(f"{'run':26s} {'fps':>7s} {'long%':>6s} {'dpu_us':>6s} {'ov_p50':>7s} {'ov_p95':>7s} {'ser%':>6s} {'socC':>5s} {'mW':>5s} {'b>0':>5s}")
    for r in rows:
        name = Path(str(r["dir"])).name[:26]
        print(
            f"{name:26s} "
            f"{r.get('avg_fps', 0):7.3f} "
            f"{r.get('long_frame_pct', 0):6.3f} "
            f"{r.get('dpu_work_p50_us', 0):6.1f} "
            f"{r['swap_sub_minus_retire_p50_ms']:+7.3f} "
            f"{r['swap_sub_minus_retire_p95_ms']:+7.3f} "
            f"{r['swap_sub_serialized_pct']:6.1f} "
            f"{r.get('peak_soc_c', 0):5.1f} "
            f"{r.get('avg_load_mw', 0):5.0f} "
            f"{str(r.get('band_gt0', '-')):>5s}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
