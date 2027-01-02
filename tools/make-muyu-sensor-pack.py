#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xiaomipad7pro-macos contributors.
"""Build a private SSCPACK1 sensor pack for Xiaomi Pad 7 Pro (muyu, SM8635)
from the unit's own read-only Android sensor dumps kept outside the checkout.
"""
import argparse
import os
import struct
import tarfile
import tempfile
from pathlib import Path, PurePosixPath

MAX_ENTRIES = 8192
MAX_NAMES = 0x100000
MAX_PACK = 4 << 20
SOC_ATTRS = (
    "hw_platform",
    "platform_subtype",
    "platform_subtype_id",
    "platform_version",
    "soc_id",
    "revision",
)
DEFAULT_LIBRARY_PATH = (
    "/odm/lib/rfsa/adsp;/vendor/lib/rfsa/adsp/;/system/lib/rfsa/adsp;"
    "/system/vendor/lib/rfsa/adsp;/dsp"
)


def fail(message):
    raise SystemExit(message)


def pack(files):
    """Build SSCPACK1 bytes matching drivers/soc/adsp/SensorsPack.h."""
    directories = {"/"}
    for path in files:
        parent = PurePosixPath(path).parent
        while str(parent) != "/":
            directories.add(str(parent))
            parent = parent.parent
    clash = directories & set(files)
    if clash:
        fail("both a file and a directory: " + ", ".join(sorted(clash)))
    names = sorted(directories | set(files), key=lambda text: text.encode())
    if len(names) > MAX_ENTRIES:
        fail(f"{len(names)} entries, kernel limit is {MAX_ENTRIES}")
    area, offsets = b"", {}
    for name in names:
        encoded = name.encode()
        if len(encoded) >= 256:
            fail(f"path too long: {name}")
        offsets[name] = len(area)
        area += encoded + b"\0"
    if len(area) > MAX_NAMES:
        fail(f"{len(area)} bytes of names, kernel limit is {MAX_NAMES}")
    at = 32 + 24 * len(names) + len(area)
    table, data = b"", []
    for name in names:
        if name in directories:
            table += struct.pack("<QQII", 0, 0, offsets[name], 1)
        else:
            body = files[name]
            table += struct.pack("<QQII", at, len(body), offsets[name], 0)
            data.append(body)
            at += len(body)
    head = table + area
    header = b"SSCPACK1" + struct.pack("<IIQII", len(names), len(area), at, sum(head) & 0xFFFFFFFF, 0)
    return header + head + b"".join(data)


def norm_rel(member_name):
    p = member_name.replace("\\", "/")
    while p.startswith("./"):
        p = p[2:]
    p = p.lstrip("/")
    if not p or ".." in PurePosixPath(p).parts:
        return None
    return p


def add_tar(files, tar_path, prefix, keep_pred=None):
    if not tar_path.is_file():
        fail(f"missing tar archive: {tar_path}")
    count = 0
    with tarfile.open(tar_path, "r:*") as tf:
        for m in tf.getmembers():
            if not m.isfile():
                continue
            rel = norm_rel(m.name)
            if not rel:
                continue
            if keep_pred is not None and not keep_pred(rel):
                continue
            fp = tf.extractfile(m)
            if fp is None:
                continue
            files[f"{prefix}/{rel}"] = fp.read()
            count += 1
    if not count:
        fail(f"no files extracted from {tar_path} for prefix {prefix}")
    return count


def parse_soc0_file(soc0_path):
    vals = {}
    for line in soc0_path.read_text(encoding="utf-8").splitlines():
        if "=" not in line:
            continue
        k, v = line.split("=", 1)
        k = k.strip()
        if k in SOC_ATTRS:
            vals[k] = (v.strip() + "\n").encode("utf-8")
    missing = [k for k in SOC_ATTRS if k not in vals]
    if missing:
        fail(f"missing soc0 attributes in {soc0_path}: {missing}")
    return vals


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--vendor-tar", type=Path, required=True)
    ap.add_argument("--odm-tar", type=Path, required=True)
    ap.add_argument("--persist-tar", type=Path, required=True)
    ap.add_argument("--soc0-file", type=Path, required=True)
    ap.add_argument("--library-path", default=DEFAULT_LIBRARY_PATH)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    out = args.out.absolute()
    repo_root = Path(__file__).resolve().parents[1]
    if out.parent.resolve().is_relative_to(repo_root):
        fail("Refusing to write private sensor pack inside the repository checkout")

    files = {}
    add_tar(files, args.vendor_tar, "/vendor/etc/sensors")
    add_tar(files, args.odm_tar, "/odm/etc/sensors")
    # Include persist registry + metadata files (sns_reg_version, parsed_file_list.csv, file1/file2)
    # and sensor calibration txt files under /mnt/vendor/persist/sensors/.
    add_tar(files, args.persist_tar, "/mnt/vendor/persist/sensors")

    if "/vendor/etc/sensors/sns_reg_config" not in files:
        fail("Missing /vendor/etc/sensors/sns_reg_config")
    if "/odm/etc/sensors/config/json.lst" not in files:
        fail("Missing /odm/etc/sensors/config/json.lst")
    if not any(p.startswith("/mnt/vendor/persist/sensors/registry/registry/") for p in files):
        fail("Missing /mnt/vendor/persist/sensors/registry/registry/ entries")

    for k, v in parse_soc0_file(args.soc0_file).items():
        files[f"/sys/devices/soc0/{k}"] = v

    files["/.muyu/library_path"] = (args.library_path.strip() + "\n").encode("utf-8")

    blob = pack(files)
    if len(blob) > MAX_PACK:
        fail(f"Sensor pack too large: {len(blob)} > {MAX_PACK}")

    out.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=out.parent, delete=False) as tmp:
        try:
            tmp.write(blob)
            tmp.close()
            os.replace(tmp.name, out)
        finally:
            Path(tmp.name).unlink(missing_ok=True)
    print(f"Sensor pack: {len(files)} files, {len(blob)} bytes -> {out}")


if __name__ == "__main__":
    main()
