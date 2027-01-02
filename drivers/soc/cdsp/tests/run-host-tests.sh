#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu

cdsp_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/muyu-cdsp-host.XXXXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM

# The parent service also registers on disabled boots for diagnostics.
# Neither logical accelerator should match that provider.
python3 -B - "$cdsp_dir/MuyuCdsp.json" <<'CHECK'
import json, sys
with open(sys.argv[1]) as stream:
    personalities = json.load(stream)["personalities"]
for name in ("ANEDriver", "H11ANEIn"):
    service = personalities[name]
    if (service["IOProviderClass"] != "MuyuCdsp" or
            service["IOPropertyMatch"].get("muyu-cdsp-enabled") is not True):
        sys.exit(f"{name} must require an enabled CDSP provider")
CHECK

cc=${CC:-cc}
cxx=${CXX:-c++}
warn="-O2 -Wall -Wextra -Werror -Wframe-larger-than=2048"
san="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g"

# Verify strict non-sanitized kernel-like C11 build also passes -Wframe-larger-than=2048
"$cc" -std=c11 $warn -I"$cdsp_dir" \
  -c "$cdsp_dir/MuyuCdspCore.c" -o "$out/MuyuCdspCore_nosan.o"

"$cc" -std=c11 $warn $san -I"$cdsp_dir" \
  -c "$cdsp_dir/MuyuCdspCore.c" -o "$out/MuyuCdspCore.o"

"$cxx" -std=c++20 $warn $san -I"$cdsp_dir" \
  "$cdsp_dir/tests/cdsp_core_host.cpp" "$out/MuyuCdspCore.o" \
  -o "$out/cdsp_core_host"

"$out/cdsp_core_host"

"$cc" -std=c11 $warn $san -I"$cdsp_dir/../adsp" \
  -c "$cdsp_dir/../adsp/QcomGlink.c" -o "$out/QcomGlink.o"
"$cxx" -std=c++20 $warn $san -I"$cdsp_dir" -I"$cdsp_dir/../adsp" \
  "$cdsp_dir/tests/cdsp_backpressure_host.cpp" "$out/QcomGlink.o" -o "$out/cdsp_backpressure_host"
"$out/cdsp_backpressure_host"
