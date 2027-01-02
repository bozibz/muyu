#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
cd "$(dirname "$0")/.."
require() {
    command -v "$1" >/dev/null 2>&1 || { echo "Missing $1" >&2; return 1; }
}
case "${1:-}" in
    --self-test)
        require sh
        if require muyu-nonexistent-command-test 2>/dev/null; then exit 1; fi
        python3 tools/checks/check-pins.py --self-test
        echo "host dependency tests passed"
        exit 0 ;;
    "") ;;
    --inputs) [ "$#" -eq 2 ] || { echo '--inputs requires exactly one PATH' >&2; exit 2; } ;;
    *) echo 'usage: tools/check-host.sh [--inputs PATH | --self-test]' >&2; exit 2 ;;
esac
for tool in python3 git patch docker; do require "$tool"; done
python3 -c 'import sys; sys.exit(sys.version_info < (3, 11))' || { echo 'Need Python 3.11+' >&2; exit 1; }
python3 tools/checks/check-pins.py
docker info >/dev/null
python3 - "${2:-$HOME/muyu-inputs}" <<'PY'
import hashlib
from pathlib import Path
import sys
import tomllib

root = Path(sys.argv[1])
lock = tomllib.loads(Path("pins/kernel-build.lock.toml").read_text())
files = {lock[k]["filename"]: lock[k]["sha256"] for k in ("cltools", "kdk")}
for key in ("sdk", "mac_sdk"):
    files[lock[key]["directory"] + "/SDKSettings.json"] = lock[key]["settings_sha256"]
for name, digest in files.items():
    with (root / name).open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
            sys.exit(f"Input digest mismatch: {name}")
for name in ("muyu-memory.json", "muyu-stock-dtb.dtb", "vendor/novatek_nt36532_o81_fw_csot.bin",
             "vendor/gen71100_gmu.bin", "vendor/gen71100_sqe.fw", "vendor/gen71100_zap.mbn"):
    if not (root / name).is_file():
        sys.exit(f"Missing {name}")
print("Host and boot input checks passed (vendor presence only)")
PY
