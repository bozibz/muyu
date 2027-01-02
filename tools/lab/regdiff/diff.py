#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare Android and macOS SM8635 register dumps and emit candidate MuyuCore overrides."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
from typing import Mapping

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
    from regdiff.macos_adapter import export_android_tsv, flatten_manifest_registers, load_manifest
else:
    from .macos_adapter import export_android_tsv, flatten_manifest_registers, load_manifest


def _parse_int(val: object) -> int | None:
    if val is None:
        return None
    if isinstance(val, int) and not isinstance(val, bool):
        return val
    if isinstance(val, str):
        return int(val, 0)
    raise ValueError(f"cannot parse register value: {val!r}")


def diff_dumps(manifest: Mapping, android_dump: Mapping, macos_dump: Mapping) -> dict:
    a_regs = android_dump.get("registers", {})
    m_regs = macos_dump.get("registers", {})

    summary = {"match": 0, "diff": 0, "missing_android": 0, "missing_macos": 0, "missing_both": 0}
    by_subsystem: dict[str, dict[str, int]] = {}
    entries: list[dict] = []
    overrides: dict[str, dict] = {}

    for reg in flatten_manifest_registers(manifest):
        name = reg["name"]
        subsys = reg["subsystem"]
        sub_stats = by_subsystem.setdefault(subsys, {"match": 0, "diff": 0, "missing": 0})
        mask = _parse_int(reg.get("mask", "0xffffffff"))
        assert mask is not None

        a_entry = a_regs.get(name, {})
        m_entry = m_regs.get(name, {})
        a_val = _parse_int(a_entry.get("value")) if a_entry.get("raw_ok") else None
        m_val = _parse_int(m_entry.get("value")) if m_entry.get("raw_ok") else None

        if a_val is None and m_val is None:
            status = "missing_both"
            summary["missing_both"] += 1
            sub_stats["missing"] += 1
        elif a_val is None:
            status = "missing_android"
            summary["missing_android"] += 1
            sub_stats["missing"] += 1
        elif m_val is None:
            status = "missing_macos"
            summary["missing_macos"] += 1
            sub_stats["missing"] += 1
        elif (a_val & mask) == (m_val & mask):
            status = "match"
            summary["match"] += 1
            sub_stats["match"] += 1
        else:
            status = "diff"
            summary["diff"] += 1
            sub_stats["diff"] += 1
            ov_key = reg.get("override_key")
            if ov_key:
                overrides[ov_key] = {
                    "register": name,
                    "addr": reg["addr"],
                    "subsystem": subsys,
                    "severity": reg.get("severity", "info"),
                    "android_value": f"0x{a_val:08x}",
                    "macos_value": f"0x{m_val:08x}",
                    "mask": f"0x{mask:08x}",
                    "candidate_value": f"0x{a_val & mask:08x}",
                    "safe_to_override": False,
                    "review_note": "Manual silicon/power-domain review required before enabling.",
                }

        entries.append({
            "name": name,
            "subsystem": subsys,
            "addr": reg["addr"],
            "severity": reg.get("severity", "info"),
            "status": status,
            "mask": f"0x{mask:08x}",
            "android_value": f"0x{a_val:08x}" if a_val is not None else None,
            "macos_value": f"0x{m_val:08x}" if m_val is not None else None,
            "diff_bits": f"0x{(a_val ^ m_val) & mask:08x}" if (a_val is not None and m_val is not None) else None,
        })

    return {
        "schema_version": 1,
        "platform": manifest.get("platform", "sm8635-muyu"),
        "android_source": android_dump.get("source"),
        "macos_source": macos_dump.get("source"),
        "summary": summary,
        "by_subsystem": by_subsystem,
        "entries": entries,
        "candidate_muyucore_overrides": overrides,
    }


def render_markdown(report: Mapping) -> str:
    s = report["summary"]
    lines = [
        f"# Register Diff Report ({report['platform']})",
        "",
        f"- Android source: `{report.get('android_source')}`",
        f"- macOS source: `{report.get('macos_source')}`",
        f"- Summary: **{s['diff']} diff**, {s['match']} match, "
        f"{s['missing_android']} missing Android, {s['missing_macos']} missing macOS, {s['missing_both']} missing both",
        "",
        "## Per-Subsystem Breakdown",
        "",
        "| Subsystem | Match | Diff | Missing |",
        "| --- | ---: | ---: | ---: |",
    ]
    for subsys, st in report["by_subsystem"].items():
        lines.append(f"| `{subsys}` | {st['match']} | {st['diff']} | {st['missing']} |")

    diffs = [e for e in report["entries"] if e["status"] == "diff"]
    if diffs:
        lines.extend([
            "",
            "## Differences",
            "",
            "| Register | Addr | Severity | Android | macOS | Diff Bits |",
            "| --- | --- | --- | --- | --- | --- |",
        ])
        for e in diffs:
            lines.append(
                f"| `{e['name']}` | `{e['addr']}` | {e['severity']} | "
                f"`{e['android_value']}` | `{e['macos_value']}` | `{e['diff_bits']}` |"
            )

    ov = report.get("candidate_muyucore_overrides", {})
    if ov:
        lines.extend([
            "",
            "## Candidate MuyuCore Config Overrides (manual review required)",
            "",
            "```json",
            json.dumps(ov, indent=2, sort_keys=True),
            "```",
        ])
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_tsv = sub.add_parser("export-tsv", help="Export NAME/ADDR/VERIFIED TSV for collect_android.sh")
    p_tsv.add_argument("--manifest", default=str(Path(__file__).with_name("manifest.json")))
    p_tsv.add_argument("--out", required=True)

    p_diff = sub.add_parser("diff", help="Diff Android vs macOS register JSON dumps")
    p_diff.add_argument("--manifest", default=str(Path(__file__).with_name("manifest.json")))
    p_diff.add_argument("--android", required=True)
    p_diff.add_argument("--macos", required=True)
    p_diff.add_argument("--out-json")
    p_diff.add_argument("--out-md")
    p_diff.add_argument("--out-overrides")

    args = parser.parse_args(argv)
    manifest = load_manifest(args.manifest)

    if args.cmd == "export-tsv":
        count = export_android_tsv(manifest, args.out)
        print(f"exported {count} MMIO registers to {args.out}")
        return 0

    android_dump = json.loads(Path(args.android).read_text(encoding="utf-8"))
    macos_dump = json.loads(Path(args.macos).read_text(encoding="utf-8"))
    report = diff_dumps(manifest, android_dump, macos_dump)

    if args.out_json:
        Path(args.out_json).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if args.out_md:
        Path(args.out_md).write_text(render_markdown(report), encoding="utf-8")
    if args.out_overrides:
        Path(args.out_overrides).write_text(
            json.dumps(report["candidate_muyucore_overrides"], indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
    if not (args.out_json or args.out_md or args.out_overrides):
        sys.stdout.write(render_markdown(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
