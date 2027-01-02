#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check the two patch inventories, platform exceptions, and declared order."""
import argparse
import ast
from collections import Counter
from pathlib import Path
import re
import tomllib

ROOT = Path(__file__).resolve().parents[2]


PLATFORM = {
    "platform/armcpu-spi-counts.patch",
    "platform/armcpu-cliffs-arch-irq.patch",
    "platform/armcpu-tricluster-mcore-spi.patch",
    "platform/armdt-options.patch",
}
PSCI = "sm8750/k27/0053-k27-one-kernel-for-the-VM-and-the-HLOS-the-PSCI-conduit-from.patch"
DEPENDENCIES = (
    ("veil/0050-vm-guest-tlb.patch", PSCI),
    ("veil/0051-vm-guest-poweroff-unmount-bootstrap-tables.patch", PSCI),
    ("veil/0052-vm-guest-zone-va-12g.patch", PSCI),
    ("local/Trace-native-boot-trust-cache-queries-for-the-GPU-module.patch",
     "local/Use-the-XNU-array-count-and-reserve-trace-entries-for-the-GP.patch"),
)


def inventory(folder):
    series = [s.strip() for s in (folder / "series").read_text().splitlines()
              if s.strip() and not s.lstrip().startswith("#")]
    disk = {p.relative_to(folder).as_posix() for p in folder.rglob("*.patch")}
    return series, disk


def validate(series, disk, index, count):
    if len(set(series)) != len(series) or count != len(series):
        raise ValueError("duplicate entry or incorrect patch-index count")
    platform = {p for p in disk if p.startswith("platform/")}
    if platform != PLATFORM:
        raise ValueError(f"platform manifest differs: {sorted(platform ^ PLATFORM)}")
    if set(series) != disk - platform:
        raise ValueError(f"patch inventory differs: {sorted((disk - platform) ^ set(series))}")
    actual = Counter(path.split("/")[0] for path in disk)
    if dict(actual) != index["counts"]:
        raise ValueError(f"classification counts differ: {actual}")
    patches = index.get("patches", {})
    if set(series) != set(patches):
        raise ValueError(f"classification inventory differs: {sorted(set(series) ^ set(patches))}")
    categories = index.get("categories", {})
    for path, item in patches.items():
        if not isinstance(item, dict) or item.get("classification") not in categories:
            raise ValueError(f"unknown classification for {path}")
    order = {path: i for i, path in enumerate(series)}
    for before, after in DEPENDENCIES:
        if before not in order or after not in order or order[before] >= order[after]:
            raise ValueError(f"expected {before} before {after}")


def risk_summary(series, patches):
    groups = {name: [] for name in ("sm8750_erhai_legacy", "early_debug_wave", "s2idle_rpmh_llcc")}
    for number, path in enumerate(series, 1):
        category = patches[path]["classification"]
        if category in groups:
            groups[category].append(str(number))
    return [f"{name} ({len(rows)}) series: {', '.join(rows)}" for name, rows in groups.items()]


def check(legacy_risk=False):
    version = tomllib.loads((ROOT / "pins/kernel.lock.toml").read_text())["xnu"]["version"]
    xnu = ROOT / "kernel/patches" / version
    series, disk = inventory(xnu)
    index = tomllib.loads((xnu / "CLASSIFICATION.toml").read_text())
    match = re.search(r"当前\s*(\d+)\s*项", (ROOT / "docs/kernel/xnu-12377.121.6-patches.md").read_text())
    validate(series, disk, index, int(match[1]) if match else -1)
    # ArmCpu loops over basenames, ArmDT uses the full repository-relative path.
    script = ast.parse((ROOT / "tools/build-support/kernel.py").read_text())
    literals = {n.value for n in ast.walk(script) if isinstance(n, ast.Constant) and isinstance(n.value, str)}
    base = (xnu / "platform").relative_to(ROOT).as_posix()
    expected = {base, f"{base}/armdt-options.patch"} | {
        Path(p).name for p in PLATFORM if p.startswith("platform/armcpu-")}
    if not expected <= literals:
        raise ValueError(f"platform references missing in kernel.py: {sorted(expected - literals)}")
    folder = ROOT / "userland/native-metal-v2/patches"
    metal, files = inventory(folder)
    lock = tomllib.loads((ROOT / "pins/native-metal-v2.lock.toml").read_text())
    pinned = lock["nativemetal"]["patches"]
    if (len(metal) != len(files) or set(metal) != files or
            [(folder / p).relative_to(ROOT).as_posix() for p in metal] != pinned):
        raise ValueError("NativeMetal series, disk and pins must agree in order")
    mesa_folder = ROOT / "userland/native-metal-v2/mesa-patches"
    mesa_series, mesa_files = inventory(mesa_folder)
    mesa_pinned = lock["mesa"].get("patches", [])
    if (len(mesa_series) != len(mesa_files) or set(mesa_series) != mesa_files or
            [(mesa_folder / p).relative_to(ROOT).as_posix() for p in mesa_series] != mesa_pinned):
        raise ValueError("Mesa ir3 series, disk and pins must agree in order")
    turnip_mesa = ROOT / "userland/metal/mesa"
    turnip_series, turnip_files = inventory(turnip_mesa)
    if len(turnip_series) != len(turnip_files) or set(turnip_series) != turnip_files:
        raise ValueError("TurnipMetal Mesa series and disk patches must agree")
    print(f"XNU {len(series)}, platform {len(PLATFORM)}, NativeMetal {len(metal)}, Mesa ir3 {len(mesa_series)}, TurnipMesa {len(turnip_series)} patches checked")
    if legacy_risk:
        print(*risk_summary(series, index["patches"]), sep="\n")
        print("分类仅用于风险筛查。待对照 muyu 实时 FDT/厂商模块核实")


def self_test():
    series = [before for before, _ in DEPENDENCIES] + list(dict.fromkeys(after for _, after in DEPENDENCIES))
    disk = set(series) | PLATFORM
    counts = dict(Counter(p.split("/")[0] for p in disk))
    patches = {p: {"classification": "generic_k27"} for p in series}
    index = {"counts": counts, "categories": {"generic_k27": "通用 k27"}, "patches": patches}
    count = len(series)
    validate(series, disk, index, count)

    def reject(rows=series, files=disk, table=index, size=count):
        try:
            validate(rows, files, table, size)
        except ValueError:
            return
        raise AssertionError("invalid series accepted")

    reject(rows=series[1:], size=count - 1)
    reject(rows=series + series[:1], size=count + 1)
    reject(table=index | {"counts": {}})
    reject(size=count + 1)
    reject(table=index | {"patches": {p: patches[p] for p in series[1:]}})
    reject(table=index | {"patches": patches | {"local/extra.patch": patches[series[0]]}})
    reject(table=index | {"patches": patches | {series[0]: {"classification": "unknown"}}})
    for before, after in DEPENDENCIES:
        rows = series.copy()
        rows.remove(before)
        rows.insert(rows.index(after) + 1, before)
        reject(rows=rows)
    reject(files=disk | {"platform/orphan.patch"},
           table=index | {"counts": counts | {"platform": len(PLATFORM) + 1}})
    sample = dict(zip("abcd", ({"classification": c} for c in (
        "early_debug_wave", "generic_k27", "sm8750_erhai_legacy", "early_debug_wave"))))
    assert risk_summary("cbda", sample) == [
        "sm8750_erhai_legacy (1) series: 1", "early_debug_wave (2) series: 3, 4",
        "s2idle_rpmh_llcc (0) series: "]
    print("patch inventory tests passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--legacy-risk", action="store_true", help="list risk categories by 1-based series position")
    args = parser.parse_args()
    self_test() if args.self_test else check(args.legacy_risk)
