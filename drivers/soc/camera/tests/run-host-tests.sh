#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile and run all SM8635 (muyu) camera & virtual UVC offline C++20 host tests under ASan + UBSan.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
CAM_DIR="$ROOT/drivers/soc/camera"
COMMON_INC="$ROOT/drivers/common/include"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-camera-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

CXX="${CXX:-clang++}"
CXXFLAGS=(-std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
STACK_FLAGS=(-std=c++20 -O2 -Wall -Wextra -Werror -Wframe-larger-than=2048)

echo "Running Camera & Virtual UVC offline tests from $ROOT..."

"$CXX" "${CXXFLAGS[@]}" -I"$CAM_DIR" "$CAM_DIR/tests/camera_isp_host.cpp" -o "$TMP_DIR/camera_isp_host"
"$TMP_DIR/camera_isp_host"

"$CXX" "${CXXFLAGS[@]}" -I"$CAM_DIR" "$CAM_DIR/tests/camera_uvc_host.cpp" -o "$TMP_DIR/camera_uvc_host"
"$TMP_DIR/camera_uvc_host"

"$CXX" "${CXXFLAGS[@]}" -I"$CAM_DIR" -I"$COMMON_INC" "$CAM_DIR/tests/camera_core_host.cpp" -o "$TMP_DIR/camera_core_host"
"$TMP_DIR/camera_core_host"

"$CXX" "${CXXFLAGS[@]}" -I"$CAM_DIR" "$CAM_DIR/tests/camera_probe_host.cpp" -o "$TMP_DIR/camera_probe_host"
"$TMP_DIR/camera_probe_host"

"$CXX" "${CXXFLAGS[@]}" -I"$CAM_DIR" "$CAM_DIR/tests/camera_ring_host.cpp" -o "$TMP_DIR/camera_ring_host"
"$TMP_DIR/camera_ring_host"

# Verify kernel-side camera headers stay strictly under -Wframe-larger-than=2048
"$CXX" "${STACK_FLAGS[@]}" -c -I"$CAM_DIR" "$CAM_DIR/tests/camera_ring_host.cpp" -o "$TMP_DIR/camera_ring_stack.o"

"$CXX" "${CXXFLAGS[@]}" -O2 -DMUYU_PATTERN_STANDALONE "$ROOT/tools/bench/camera-pattern.cpp" -o "$TMP_DIR/pattern"
"$TMP_DIR/pattern" > "$TMP_DIR/frames.json"
python3 - "$TMP_DIR/frames.json" <<'PY_CHECK'
import json, sys
r=json.load(open(sys.argv[1]))
assert r["source"]=="synthetic-raw10" and not r["sensor_opened"]
assert [i["bayer"]for i in r["cases"]]==list(range(4))
for row in r['cases']:
    assert row["old_mismatch"] > 0 and row["new_abs_error"] == 0
    assert row["luma_mismatch"] == 0 and row["luma_checked"] == 921600
    assert row["chroma_checked"] == 460800 and row["checksum"] > 0
PY_CHECK
echo "5 Camera & Virtual UVC C++ host tests and synthetic RAW10 to NV12 comparison PASSED"
