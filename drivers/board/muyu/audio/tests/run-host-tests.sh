#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Compile and run Xiaomi Pad 7 Pro (muyu) built-in speaker strict C11 checks,
# ACF header validation (when aw882xx_acf.bin is available), and ASan + UBSan host tests.
# The duplex integration test is linked by userland/audio-mic-ns/build.sh with RNNoise.
set -euo pipefail
umask 077
ulimit -c 0

ROOT="$(cd "$(dirname "$0")/../../../../.." && pwd)"
AUDIO_DIR="$ROOT/drivers/board/muyu/audio"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/muyu-audio-tests.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT
export PYTHONPYCACHEPREFIX="$TMP_DIR/pycache"

CC="${CC:-clang}"
CXX="${CXX:-clang++}"
SANITIZE_FLAGS=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
C_WARN_FLAGS=(
  -std=c11 -Wall -Wextra -Werror
  -Wsign-compare -Wunused-function -Wmissing-field-initializers
)
if "$CC" --version | grep -qi clang; then
  C_WARN_FLAGS+=(-Wincompatible-pointer-types-discards-qualifiers)
else
  C_WARN_FLAGS+=(-Wdiscarded-qualifiers)
fi
CXXFLAGS=(-std=c++20 -Wall -Wextra -Werror "${SANITIZE_FLAGS[@]}")

echo "Running MuyuAudio strict C11 + ASan/UBSan host tests from $ROOT..."

python3 -m py_compile "$ROOT/tools/muyu-audio-acf.py" "$AUDIO_DIR/capture/board-header.py"

mkdir -p "$TMP_DIR/gen"
python3 "$ROOT/drivers/soc/wifi/board-header.py" "$ROOT/boards/muyu/board.toml" "$TMP_DIR/gen/MuyuWifiBoard.h"
python3 "$AUDIO_DIR/capture/board-header.py" "$ROOT/boards/muyu/board.toml" "$TMP_DIR/gen/MuyuMicBoard.h"

ACF_PATH="${1:-${MUYU_AUDIO_ACF:-}}"
if [[ "$ACF_PATH" == "--without-acf" ]]; then
  ACF_PATH=""
elif [[ -z "$ACF_PATH" ]]; then
  if [[ -f "$ROOT/../muyu-inputs/vendor/aw882xx_acf.bin" ]]; then
    ACF_PATH="$ROOT/../muyu-inputs/vendor/aw882xx_acf.bin"
  elif [[ -f "$HOME/muyu-inputs/vendor/aw882xx_acf.bin" ]]; then
    ACF_PATH="$HOME/muyu-inputs/vendor/aw882xx_acf.bin"
  fi
fi

if [[ -n "$ACF_PATH" ]]; then
  python3 "$ROOT/tools/muyu-audio-acf.py" "$ACF_PATH" --strict-stock --out-dir "$TMP_DIR/gen"
else
  echo "Skipping aw882xx_acf.bin generation check (no vendor ACF binary found)."
fi

"$CC" "${C_WARN_FLAGS[@]}" "${SANITIZE_FLAGS[@]}" -I"$AUDIO_DIR" \
  -c "$AUDIO_DIR/reach/AudioSequence.c" -o "$TMP_DIR/AudioSequence.o"
"$CC" "${C_WARN_FLAGS[@]}" "${SANITIZE_FLAGS[@]}" -I"$AUDIO_DIR" \
  -c "$AUDIO_DIR/reach/PianoAudioReach.c" -o "$TMP_DIR/PianoAudioReach.o"
"$CC" "${C_WARN_FLAGS[@]}" "${SANITIZE_FLAGS[@]}" -I"$AUDIO_DIR" \
  -c "$AUDIO_DIR/reach/PianoGpr.c" -o "$TMP_DIR/PianoGpr.o"

"$CXX" "${CXXFLAGS[@]}" -I"$AUDIO_DIR" -I"$TMP_DIR/gen" -I"$ROOT/drivers/soc/adsp" -I"$ROOT/drivers/common/include" \
  "$AUDIO_DIR/tests/audio_host.cpp" \
  "$TMP_DIR/AudioSequence.o" "$TMP_DIR/PianoAudioReach.o" "$TMP_DIR/PianoGpr.o" \
  -o "$TMP_DIR/audio_host"

"$TMP_DIR/audio_host"

"$CXX" "${CXXFLAGS[@]}" -I"$AUDIO_DIR/tests/host-shim" -I"$AUDIO_DIR" -I"$TMP_DIR/gen" \
  -I"$ROOT/drivers/common/include" "$AUDIO_DIR/tests/capture_stack_host.cpp" -o "$TMP_DIR/capture_stack_host"
"$TMP_DIR/capture_stack_host"

for name in amp_volume_host amp_wire_host tap_hold_host echo_reference_host echo_room_host speaker_profile_host; do
  "$CXX" "${CXXFLAGS[@]}" -O2 -I"$AUDIO_DIR" -I"$TMP_DIR/gen" \
    "$AUDIO_DIR/tests/$name.cpp" -o "$TMP_DIR/$name"
  "$TMP_DIR/$name"
done
"$CXX" "${CXXFLAGS[@]}" -O2 -I"$AUDIO_DIR" -I"$TMP_DIR/gen" \
  "$AUDIO_DIR/tests/mic_route_host.cpp" \
  "$TMP_DIR/AudioSequence.o" "$TMP_DIR/PianoAudioReach.o" "$TMP_DIR/PianoGpr.o" \
  -o "$TMP_DIR/mic_route_host"
"$TMP_DIR/mic_route_host" --json >"$TMP_DIR/mic-routes.json"
python3 -B "$AUDIO_DIR/tests/check_muyu_audio_routes.py" --self-test \
  --model-report "$TMP_DIR/mic-routes.json" --board "$ROOT/boards/muyu/board.toml"
python3 -B "$AUDIO_DIR/tests/check_muyu_volume.py" --self-test --header "$AUDIO_DIR/output/OutputVolume.h"
python3 -B "$AUDIO_DIR/tests/fit_muyu_speaker.py" --self-test --header "$AUDIO_DIR/MuyuSpeakerEq.h"
for name in check_muyu_amplifiers check_muyu_voice_processing check_muyu_playback_graph check_muyu_stock_audio; do
  python3 -B "$AUDIO_DIR/tests/$name.py" --self-test
done

"$CXX" "${CXXFLAGS[@]}" -I"$AUDIO_DIR" \
  "$AUDIO_DIR/tests/capture_worker_host.cpp" \
  "$TMP_DIR/AudioSequence.o" "$TMP_DIR/PianoAudioReach.o" "$TMP_DIR/PianoGpr.o" \
  -o "$TMP_DIR/capture_worker_host"
"$TMP_DIR/capture_worker_host" "$TMP_DIR/echo.stats" "$TMP_DIR/isolation.log" | tee "$TMP_DIR/capture.log"
python3 -B "$AUDIO_DIR/tests/test_mic_report.py" "$TMP_DIR/capture.log" "$TMP_DIR/isolation.log"
python3 -B "$AUDIO_DIR/tests/test_echo_report.py" "$TMP_DIR/echo.stats"

"$CXX" "${CXXFLAGS[@]}" -I"$AUDIO_DIR" "$AUDIO_DIR/tests/playback_quality_host.cpp" \
  -o "$TMP_DIR/playback_quality_host"
"$TMP_DIR/playback_quality_host"

"$CXX" "${CXXFLAGS[@]}" -O2 -I"$AUDIO_DIR" "$AUDIO_DIR/tests/speaker_precision_host.cpp" \
  -o "$TMP_DIR/speaker_precision_host"
"$TMP_DIR/speaker_precision_host"

"$CXX" "${CXXFLAGS[@]}" -I"$AUDIO_DIR" "$AUDIO_DIR/tests/playback_worker_host.cpp" \
  "$TMP_DIR/AudioSequence.o" "$TMP_DIR/PianoAudioReach.o" "$TMP_DIR/PianoGpr.o" \
  -o "$TMP_DIR/playback_worker_host"
"$TMP_DIR/playback_worker_host" "$TMP_DIR/original.stats" "$TMP_DIR/wide.stats"
# Use the actual worker's exported values and binary ring, never PCM.
python3 -B - "$TMP_DIR" <<'PY'
from pathlib import Path
import plistlib
import sys
for mode in ('original', 'wide'):
    root = Path(sys.argv[1])
    row = {'IOClass': 'MuyuAudioBackend'}
    for line in (root / (mode + '.stats')).read_text().splitlines():
        name, data = line.split()
        if name == 'PlaybackLastTimingV1':
            row[name] = bytes.fromhex(data)
        elif name == 'PlaybackLastComplete':
            row[name] = bool(int(data))
        else:
            row[name] = int(data)
    (root / (mode + '.plist')).write_bytes(plistlib.dumps([row], fmt=plistlib.FMT_BINARY))
PY
python3 -B "$AUDIO_DIR/tests/test_playback_report.py" "$TMP_DIR/wide.plist"
python3 -B "$AUDIO_DIR/tests/playback_report.py" "$TMP_DIR/original.plist" "$TMP_DIR/wide.plist" > "$TMP_DIR/compare.json"

"$CXX" "${CXXFLAGS[@]}" -I"$ROOT/drivers/soc/adsp" \
  "$AUDIO_DIR/tests/audio_binding.cpp" -o "$TMP_DIR/audio_binding"
"$TMP_DIR/audio_binding"
