#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host test suite for PianoVideo (SM8635 cliffs Iris 3.0 2P).
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
ROOT=$(cd "$P/../../../.." && pwd)
INC="$ROOT/drivers/common/include"
ADSP="$ROOT/drivers/soc/adsp"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

flags=(-std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
cflags=(-std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)

echo "=== PianoVideo host tests: video_host (V0 survey) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P" "$P/tests/video_host.cpp" -o "$T/video_host"
"$T/video_host"

echo "=== PianoVideo host tests: session_host (V4 protocol/arena) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P" "$P/tests/session_host.cpp" -o "$T/session_host"
"$T/session_host"

echo "=== PianoVideo host tests: stream_host (V6 streaming ownership) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P" "$P/tests/stream_host.cpp" -o "$T/stream_host"
"$T/stream_host"

echo "=== PianoVideo host tests: fixture_host.py ==="
python3 "$P/tests/fixture_host.py"

echo "=== PianoVideo host tests: vt_host (VT wire) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P/vt" "$P/tests/vt_host.cpp" -o "$T/vt_host"
"$T/vt_host"

echo "=== PianoVideo host tests: vt_surface_host (VT surface lifetime) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P/vt" "$P/tests/vt_surface_host.cpp" -o "$T/vt_surface_host"
"$T/vt_surface_host"

echo "=== PianoVideo host tests: vt_contract_host (V5a VT contract) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P/vt" "$P/tests/vt_contract_host.cpp" -o "$T/vt_contract_host"
"$T/vt_contract_host"

echo "=== PianoVideo host tests: bringup_host (V1-V3 + real firmware check) ==="
"${CC:-cc}" "${cflags[@]}" -c "$ADSP/QcomMdt.c" -o "$T/QcomMdt.o"
"${CXX:-c++}" "${flags[@]}" -I "$P" -I "$INC" -I "$ADSP" "$P/tests/bringup_host.cpp" "$T/QcomMdt.o" -o "$T/bringup_host"
FW=${VIDEO_HOST_FW:-${MUYU_INPUTS:-$HOME/muyu-inputs}/vendor/vpu30_2v.mbn}
VIDEO_HOST_FW=$([ -f "$FW" ] && echo "$FW" || true) "$T/bringup_host"

echo "=== PianoVideo host tests: encode_host (HFI encode + VT =fds/=sbf) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P" -I "$P/vt" "$P/tests/encode_host.cpp" -o "$T/encode_host"
"$T/encode_host"

echo "=== PianoVideo host tests: upgrade_4k_host (IRQ + 4K geometry/mixed arena + Direct L3 + OPP) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P" "$P/tests/upgrade_4k_host.cpp" -o "$T/upgrade_4k_host"
"$T/upgrade_4k_host"

echo "=== PianoVideo host tests: irq_power_host (SPI 174 quiescence) ==="
"${CXX:-c++}" "${flags[@]}" -pthread -I "$P" "$P/tests/irq_power_host.cpp" -o "$T/irq_power_host"
"$T/irq_power_host"

echo "=== PianoVideo host tests: retire_pages_host (SMMU retire and retry) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P" "$P/tests/retire_pages_host.cpp" -o "$T/retire_pages_host"
"$T/retire_pages_host"

echo "=== PianoVideo host tests: vt_4k60_host (AVC 4K + HEVC Main10/RA/Seek + Timing/Cadence + VP9 fallback) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P" -I "$P/vt" "$P/tests/vt_4k60_host.cpp" -o "$T/vt_4k60_host"
"$T/vt_4k60_host"

echo "=== PianoVideo host tests: multisession_host (Multi-session scheduler + HFI dispatcher + AV1 10-bit/VP9 + IOSurface LRU) ==="
"${CXX:-c++}" "${flags[@]}" -I "$P" -I "$P/vt" "$P/tests/multisession_host.cpp" -o "$T/multisession_host"
"$T/multisession_host"
