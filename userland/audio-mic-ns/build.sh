#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build and test userland/audio-mic-ns ("Mic (noise reduced)" AudioServerPlugIn):
#   1. Run ASan + UBSan host tests (tap, micns, duplex and plugin I/O).
#   2. Build thin arm64e PianoMicNS.driver bundle (macOS 14.0 min) and sign with
#      codesign --force --sign - --pagesize 16384 (overridable via PAGESIZE=4096).
#   3. Verify signature page size, CFBundle load, factory, and properties in an
#      arm64e host process (plugin_host), plus negative control refusing arm64.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
P="$ROOT/userland/audio-mic-ns"
R="$P/third_party/rnnoise"
A="$ROOT/drivers/board/muyu/audio/output"
O="${OUT_DIR:-$ROOT/out/piano-micns}"
T="$O/host-tests"
B="$O/PianoMicNS.driver"
PAGESIZE="${PAGESIZE:-16384}"
if [[ -n "${CC:-}" ]]; then
  read -r -a CC_BIN <<<"$CC"
else
  CC_BIN=(xcrun clang)
fi
if [[ -n "${CXX:-}" ]]; then
  read -r -a CXX_BIN <<<"$CXX"
else
  CXX_BIN=(xcrun clang++)
fi

rm -rf "$O"
mkdir -p "$T" "$O/obj"

RN=(denoise rnn rnn_data pitch kiss_fft celt_lpc)
SANITIZE=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
RFLAGS=(-std=c11 -O2 -w -DNDEBUG -I "$R/include" -I "$R/src")
OURS=(-std=c11 -O2 -Wall -Wextra -Werror -I "$P" -I "$A" -I "$R/include")

echo "Running PianoMicNS ASan+UBSan host tests..."
for f in "${RN[@]}"; do
  "${CC_BIN[@]}" "${RFLAGS[@]}" "${SANITIZE[@]}" -c "$R/src/$f.c" -o "$T/rn-$f.o"
done

"${CC_BIN[@]}" -std=c11 -O1 -Wall -Wextra -Werror "${SANITIZE[@]}" -I "$A" \
  "$P/tests/tap_host.c" -o "$T/tap_host"
"$T/tap_host"

"${CC_BIN[@]}" "${OURS[@]}" "${SANITIZE[@]}" \
  "$P/tests/micns_host.c" "$P/MicNsCore.c" "$T"/rn-*.o -lm -o "$T/micns_host"
"$T/micns_host"

"${CC_BIN[@]}" "${OURS[@]}" "${SANITIZE[@]}" -c "$P/MicNsCore.c" -o "$T/MicNsCore.o"
"${CXX_BIN[@]}" -std=c++20 -O2 -Wall -Wextra -Werror "${SANITIZE[@]}" \
  -I "$P" -I "$A" -I "$A/.." "$A/../tests/duplex_host.cpp" "$T/MicNsCore.o" \
  "$T"/rn-*.o -lm -o "$T/duplex_host"
"$T/duplex_host"

"${CC_BIN[@]}" "${OURS[@]}" "${SANITIZE[@]}" -DPIANO_MICNS_TEST_TAP \
  "$P/tests/plugin_io_host.c" "$P/PianoMicNS.c" "$P/MicNsCore.c" "$T"/rn-*.o \
  -framework CoreAudio -framework CoreFoundation -framework IOKit -lm -o "$T/plugin_io_host"
"$T/plugin_io_host"

if [[ "${TEST_ONLY:-0}" == "1" ]]; then
  echo "TEST_ONLY=1: skipping bundle build."
  exit 0
fi

build_bundle() {
  local arch="$1" bundle="$2" obj="$3"
  local arch_flags=(-arch "$arch" -mmacosx-version-min=14.0)
  mkdir -p "$obj" "$bundle/Contents/MacOS"
  for f in "${RN[@]}"; do
    "${CC_BIN[@]}" "${arch_flags[@]}" "${RFLAGS[@]}" -c "$R/src/$f.c" -o "$obj/rn-$f.o"
  done
  "${CC_BIN[@]}" "${arch_flags[@]}" "${OURS[@]}" -c "$P/MicNsCore.c" -o "$obj/MicNsCore.o"
  "${CC_BIN[@]}" "${arch_flags[@]}" "${OURS[@]}" -c "$P/PianoMicNS.c" -o "$obj/PianoMicNS.o"
  cp "$P/Info.plist" "$bundle/Contents/Info.plist"
  "${CC_BIN[@]}" "${arch_flags[@]}" -bundle "$obj/PianoMicNS.o" "$obj/MicNsCore.o" "$obj"/rn-*.o \
    -framework CoreAudio -framework CoreFoundation -framework IOKit -lm \
    -Wl,-exported_symbol,_PianoMicNS_Create \
    -o "$bundle/Contents/MacOS/PianoMicNS"
  [[ "$(lipo -archs "$bundle/Contents/MacOS/PianoMicNS")" == "$arch" ]] || {
    echo "Error: $bundle is not a thin $arch Mach-O" >&2
    exit 1
  }
  plutil -lint "$bundle/Contents/Info.plist" >/dev/null
  nm -u "$bundle/Contents/MacOS/PianoMicNS" | grep -q '_IOServiceOpen' || {
    echo "Error: plug-in does not open the tap" >&2
    exit 1
  }
  nm -g "$bundle/Contents/MacOS/PianoMicNS" | grep -q ' T _PianoMicNS_Create$' || {
    echo "Error: missing _PianoMicNS_Create factory symbol" >&2
    exit 1
  }
  codesign --force --sign - --timestamp=none --pagesize "$PAGESIZE" "$bundle"
  codesign --verify --strict --verbose=1 "$bundle" 2>&1 | tail -1
  local sig_info
  sig_info="$(codesign -dvvvv "$bundle" 2>&1)"
  grep -q "Page size=$PAGESIZE" <<<"$sig_info" || {
    echo "Error: expected Page size=$PAGESIZE on $bundle" >&2
    echo "$sig_info" >&2
    exit 1
  }
}

build_bundle arm64e "$B" "$O/obj"
C="$O/control-arm64/PianoMicNS.driver"
build_bundle arm64 "$C" "$O/obj-arm64"

"${CC_BIN[@]}" -arch arm64e "${OURS[@]}" "$P/tests/plugin_host.c" \
  -framework CoreAudio -framework CoreFoundation -framework Security -o "$T/plugin_host"
[[ "$(lipo -archs "$T/plugin_host")" == "arm64e" ]] || {
  echo "Error: plugin_host is not arm64e" >&2
  exit 1
}
"$T/plugin_host" "$B"
"$T/plugin_host" --refused "$C"

CDHASH="$(codesign -dvvv "$B" 2>&1 | sed -n 's/^CDHash=\([0-9a-f]*\)$/\1/p' | head -1)"
[[ -n "$CDHASH" ]] || { echo "Error: missing CDHash" >&2; exit 1; }
BIN_SHA="$(shasum -a 256 "$B/Contents/MacOS/PianoMicNS" | awk '{print $1}')"

python3 - "$B" "$CDHASH" "$BIN_SHA" "$PAGESIZE" "$O/build.json" "$ROOT" <<'PY'
import hashlib, json, pathlib, subprocess, sys
b, cdhash, bin_sha, pagesize, out, root = (
    pathlib.Path(sys.argv[1]),
    sys.argv[2],
    sys.argv[3],
    int(sys.argv[4]),
    pathlib.Path(sys.argv[5]),
    pathlib.Path(sys.argv[6]),
)
files = {
    str(p.relative_to(b)): hashlib.sha256(p.read_bytes()).hexdigest()
    for p in sorted(b.rglob("*"))
    if p.is_file()
}
commit = subprocess.run(
    ["git", "-C", str(root), "rev-parse", "HEAD"],
    capture_output=True, text=True
).stdout.strip()
out.write_text(json.dumps({
    "bundle": b.name,
    "arch": "arm64e",
    "min_os": "14.0",
    "pagesize": pagesize,
    "cdhash": cdhash,
    "executable_sha256": bin_sha,
    "files": files,
    "commit": commit,
}, indent=2) + "\n")
PY

echo "PianoMicNS built: $B (pagesize=$PAGESIZE, CDHash=$CDHASH, sha256=$BIN_SHA, $(stat -f %z "$B/Contents/MacOS/PianoMicNS") bytes)"
