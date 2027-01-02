#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
tests="$root/drivers/common/smmu/tests"
compiler=${CXX:-clang++}
out=$(mktemp -d "${TMPDIR:-/tmp}/smmu-host.XXXXXXXX")
trap 'rm -rf "$out"' EXIT HUP INT TERM
mkdir -p "$out/IOKit"
cat > "$out/IOKit/IOLib.h" << 'EOF'
#pragma once
EOF
for t in dram_stage1 smmu_asid; do
  "$compiler" -std=c++20 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all \
    -I"$root/drivers/common/smmu" "$tests/$t.cpp" -o "$out/$t"
  "$out/$t"
done
"$compiler" -std=c++20 -O1 -g -Wall -Wextra -Werror \
  -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all \
  -I"$out" -I"$root/drivers/common/smmu" "$tests/smmu_lock.cpp" -o "$out/smmu_lock"
"$out/smmu_lock"
