# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only macOS W7 devproxy adapter for SM8635 register snapshots.

Enforces the manifest address allowlist and never issues write commands.
"""
from __future__ import annotations

from datetime import datetime, timezone
import json
from pathlib import Path
from typing import Callable, Mapping
import urllib.error
import urllib.request

ReadFn = Callable[[int, int], int]


def load_manifest(path: str | Path) -> dict:
    with Path(path).open("r", encoding="utf-8") as fh:
        data = json.load(fh)
    if data.get("schema_version") != 1:
        raise ValueError(f"unsupported manifest schema_version: {data.get('schema_version')!r}")
    return data


def flatten_manifest_registers(manifest: Mapping) -> list[dict]:
    entries: list[dict] = []
    for subsys, info in manifest.get("subsystems", {}).items():
        for reg in info.get("registers", []):
            item = dict(reg)
            item["subsystem"] = subsys
            entries.append(item)
    return entries


def export_android_tsv(manifest: Mapping, out_path: str | Path) -> int:
    """Export NAME<TAB>ADDR<TAB>VERIFIED TSV for collect_android.sh."""
    lines = ["# name\taddr\tverified"]
    count = 0
    for reg in flatten_manifest_registers(manifest):
        addr = str(reg.get("addr", ""))
        if addr.startswith("logical:"):
            continue
        verified = "1" if reg.get("verified") else "0"
        lines.append(f"{reg['name']}\t{addr}\t{verified}")
        count += 1
    Path(out_path).write_text("\n".join(lines) + "\n", encoding="utf-8")
    return count


def make_http_devproxy_reader(base_url: str, timeout_s: float = 2.0) -> ReadFn:
    """Create a read-only HTTP client for the W7 devproxy daemon."""
    base = base_url.rstrip("/")

    def read_reg(addr: int, width: int) -> int:
        if width not in (32, 64):
            raise ValueError(f"unsupported register width: {width}")
        url = f"{base}/mmio/read?addr=0x{addr:08x}&width={width}"
        req = urllib.request.Request(url, method="GET")
        with urllib.request.urlopen(req, timeout=timeout_s) as resp:
            payload = json.loads(resp.read().decode("utf-8"))
        if "value" not in payload:
            raise ValueError(f"devproxy reply missing 'value' for 0x{addr:08x}")
        raw = payload["value"]
        return int(raw, 0) if isinstance(raw, str) else int(raw)

    return read_reg


def collect_macos_dump(
    manifest: Mapping,
    read_fn: ReadFn,
    *,
    allow_unverified: bool = False,
    logical_values: Mapping[str, int] | None = None,
    source: str = "macos-w7-devproxy",
) -> dict:
    """Collect a read-only register snapshot using a W7 devproxy reader callable.

    Any physical address not present in the manifest allowlist is never queried.
    """
    logical = logical_values or {}
    allowed_addrs = {
        int(reg["addr"], 0)
        for reg in flatten_manifest_registers(manifest)
        if not str(reg.get("addr", "")).startswith("logical:")
    }
    registers: dict[str, dict] = {}
    for reg in flatten_manifest_registers(manifest):
        name = reg["name"]
        addr_s = str(reg["addr"])
        width = int(reg.get("width", 32))
        if addr_s.startswith("logical:"):
            if name in logical:
                registers[name] = {
                    "addr": addr_s,
                    "value": f"0x{int(logical[name]):08x}",
                    "raw_ok": True,
                }
            else:
                registers[name] = {
                    "addr": addr_s,
                    "value": None,
                    "raw_ok": False,
                    "reason": "logical_unavailable",
                }
            continue
        if not reg.get("verified") and not allow_unverified:
            registers[name] = {
                "addr": addr_s,
                "value": None,
                "raw_ok": False,
                "reason": "unverified_skipped",
            }
            continue
        addr = int(addr_s, 0)
        if addr not in allowed_addrs:
            raise PermissionError(f"address 0x{addr:08x} is outside manifest allowlist")
        try:
            val = int(read_fn(addr, width))
            registers[name] = {
                "addr": f"0x{addr:08x}",
                "value": f"0x{val:08x}",
                "raw_ok": True,
            }
        except (OSError, ValueError, RuntimeError, urllib.error.URLError) as exc:
            registers[name] = {
                "addr": f"0x{addr:08x}",
                "value": None,
                "raw_ok": False,
                "reason": f"read_error:{exc}",
            }

    return {
        "schema_version": 1,
        "platform": manifest.get("platform", "sm8635-muyu"),
        "source": source,
        "timestamp": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "registers": registers,
    }
