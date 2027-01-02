#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
[[ $# == 2 ]] || { echo "expected model.mil weights1.bin" >&2; exit 64; }
dir="$(cd "$(dirname "$0")" && pwd)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
xcrun clang -fobjc-arc -Wall -Wextra -Werror -O1 -fsanitize=address,undefined \
    -fno-sanitize-recover=all -ffunction-sections -Wl,-dead_strip \
    -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp" \
    "$dir/test_sequence_weights.m" "$dir/MuyuQuantized.m" \
    -framework Foundation -framework CoreML -o "$tmp/decode"
PYTHONDONTWRITEBYTECODE=1 "${PYTHON:-python3}" "$dir/check_sequence_weights.py" "$tmp/decode" "$@"
