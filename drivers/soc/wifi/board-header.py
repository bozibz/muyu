#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the SM8635 + WCN7850 (muyu) board constants used by PianoWifi and PianoWifiEthernet."""
import argparse
import json
import re
import tomllib
from pathlib import Path


def digest(text):
    raw = bytes.fromhex(text)
    if len(raw) != 32:
        raise ValueError("expected a SHA-256 digest")
    return "{" + ", ".join(f"0x{v:02x}" for v in raw) + "}"


def generate(board):
    wifi = board["wifi"]
    lines = ["/* SPDX-License-Identifier: BSD-2-Clause-Patent */", "#pragma once"]
    for name in ("wlan_en", "sw_ctrl", "perst", "clkreq", "wake", "bt_en"):
        lines.append(f"#define MUYU_WIFI_{name.upper()} {int(wifi[name])}")
    supplies = ("vddio", "vddio1p2", "vddaon", "vdddig", "vddrfa1p8", "vddrfa1p2", "vddantshare",
                "vdda-phy", "vdda-pll")
    voted_count = 7
    rails = {r["supply"]: r for r in wifi["rails"]}
    if len(rails) != len(supplies) or len(wifi["rails"]) != len(supplies):
        raise ValueError("expected seven WCN7850 PMU/RF rails and two PHY rails")
    rows = []
    for index, supply in enumerate(supplies):
        r = rails[supply]
        resource = r["resource"]
        match = re.fullmatch(r"(ldo|smp)([a-p])([1-9][0-9]*)", resource)
        if not match:
            raise ValueError(f"invalid cmd-db regulator name {resource}")
        kind, pmic, number = match.groups()
        sid = int(r["sid"]) if "sid" in r else (ord(pmic) - ord("a"))
        order = index + 1 if index < voted_count else 0
        fields = [json.dumps(supply), json.dumps(r["regulator"]), json.dumps(resource), sid,
                  number if kind == "smp" else 0, number if kind == "ldo" else 0,
                  order, r["min_mv"], r["max_mv"], {"ret": 3, "lpm": 4, "auto": 6, "hpm": 7}[r["initial_mode"]]]
        rows.append("    X(" + ", ".join(map(str, fields)) + ")")
    lines.append(f"#define MUYU_WIFI_RAIL_COUNT {len(supplies)}")
    lines.append(f"#define MUYU_WIFI_VOTED_RAILS {voted_count}")
    lines.append("#define MUYU_WIFI_RAILS(X) " + "\\\n" + " \\\n".join(rows))
    files = {f["name"]: f for f in wifi["firmware"]}
    required = {"amss20.bin", "phy_ucode20.elf", "bd_o81.elf", "regdb_xiaomi.bin", "qdss_trace_config_v2.cfg"}
    missing = required.difference(files)
    if missing:
        raise ValueError("missing WCN7850 firmware metadata: " + ", ".join(sorted(missing)))
    if len(files) != len(wifi["firmware"]):
        raise ValueError("duplicate WCN7850 firmware member")
    lines.append(f"#define MUYU_WIFI_AMSS_SIZE {files['amss20.bin']['size']}")
    lines.append("#define MUYU_WIFI_AMSS_DIGEST " + digest(files["amss20.bin"]["sha256"]))
    lines.append("#define MUYU_WIFI_SBL_DIGEST " + digest(files["amss20.bin"]["sbl_sha256"]))
    # Multi-SKU firmware digest table (erhai 0abc919): pin all board firmware members and any
    # variant overrides (amss20.bin cannot be replaced and sizes must match the board entry).
    names = sorted(files)
    images = ["    {" + f'{json.dumps(n)}, {files[n]["size"]}, {digest(files[n]["sha256"])}' + "},"
              for n in names]
    lines.append("#define MUYU_WIFI_IMAGES \\\n" + " \\\n".join(images))
    own = [f for v in board.get("variants", []) for f in v.get("wifi_firmware", [])]
    for f in own:
        if f["name"] not in files or f["name"] == "amss20.bin" or f["size"] != files[f["name"]]["size"]:
            raise ValueError(f"{f['name']}: a model replaces a board file other than amss20.bin, of the same size")
    lines.append("#define MUYU_WIFI_MODEL_IMAGES " + " ".join(
        "{" + f'{json.dumps(f["name"])}, {f["size"]}, {digest(f["sha256"])}' + "}," for f in own))
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("board", type=Path)
    parser.add_argument("header", type=Path)
    args = parser.parse_args()
    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(generate(tomllib.loads(args.board.read_text())))
