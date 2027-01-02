#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, sign (arm64e, 16K page-aligned), and verify CDSP/NPU userland artifacts:
#   - libcdsprpc.dylib
#   - muyu-npud
#   - muyu-npu-probe
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC="$ROOT/userland/cdsp-npu"
ABI_DIR="$ROOT/drivers/soc/cdsp"
OUT="${1:-${OUT_DIR:-$ROOT/out/cdsp-npu-arm64e}}"
DEPLOYMENT_TARGET="${DEPLOYMENT_TARGET:-26.0}"
PAGESIZE="${PAGESIZE:-${MUYU_PAGE_SIZE:-16384}}"
INSTALL_NAME="${LIBCDSPRPC_INSTALL_NAME:-@rpath/libcdsprpc.dylib}"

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

SDK="${SDK:-$(xcrun --sdk macosx --show-sdk-path)}"

mkdir -p "$OUT"

COMMON_FLAGS=(
  -target "arm64e-apple-macos${DEPLOYMENT_TARGET}"
  -isysroot "$SDK"
  -std=c11
  -O2
  -Wall -Wextra -Werror
  -fstack-protector-strong
  -I"$SRC/include"
  -I"$ABI_DIR"
)

DYLIB="$OUT/libcdsprpc.dylib"
NPUD="$OUT/muyu-npud"
PROBE="$OUT/muyu-npu-probe"
ANED="$OUT/muyu-aned"
ANED_XPC="$OUT/muyu-aned-xpc"
ANED_GATE_OBJ="$OUT/muyu_aned_gate.o"
ANED_GATE_IMPL_OBJ="$OUT/muyu_ane_gate.o"
ANED_MAIN_OBJ="$OUT/muyu_aned.o"
ANED_NPUD_OBJ="$OUT/muyu_aned_npud.o"
ANED_COMPUTE_OBJ="$OUT/muyu_aned_compute.o"
PLIST_OUT="$OUT/org.muyu.npud.plist"
ANED_PLIST_OUT="$OUT/org.muyu.aned.plist"
ANED_XPC_PLIST_OUT="$OUT/org.muyu.aned-xpc.plist"
INSTALL_OUT="$OUT/install-aned.sh"
ROLLBACK_OUT="$OUT/rollback-aned.sh"

echo "[cdsp-npu] Building arm64e-apple-macos${DEPLOYMENT_TARGET} binaries into $OUT (pagesize=$PAGESIZE)..."

# 1. Build libcdsprpc.dylib (real macOS IOKit transport)
"${CC_BIN[@]}" "${COMMON_FLAGS[@]}" \
  -dynamiclib \
  -install_name "$INSTALL_NAME" \
  -Wl,-segalign,0x4000 \
  -Wl,-dead_strip \
  "$SRC/src/libcdsprpc.c" "$SRC/src/muyu_compute.c" \
  -framework CoreFoundation \
  -framework IOKit \
  -o "$DYLIB"

# 2. Build muyu-npud daemon
"${CC_BIN[@]}" "${COMMON_FLAGS[@]}" \
  -DMUYU_NPUD_MAIN \
  -Wl,-segalign,0x4000 \
  -Wl,-dead_strip \
  -Wl,-rpath,@executable_path \
  -Wl,-rpath,@loader_path/../lib \
  -Wl,-rpath,"/Library/Application Support/Muyu/lib" \
  "$SRC/src/muyu_npud.c" \
  -L"$OUT" -lcdsprpc \
  -lpthread \
  -o "$NPUD"

# 3. Build muyu-npu-probe diagnostic & smoke benchmark CLI
"${CC_BIN[@]}" "${COMMON_FLAGS[@]}" \
  -Wl,-segalign,0x4000 \
  -Wl,-dead_strip \
  -Wl,-rpath,@executable_path \
  -Wl,-rpath,@loader_path/../lib \
  -Wl,-rpath,"/Library/Application Support/Muyu/lib" \
  "$SRC/src/muyu_npu_probe.c" \
  -L"$OUT" -lcdsprpc \
  -framework CoreFoundation \
  -framework IOKit \
  -o "$PROBE"

# 4. Build the fail-closed ANE service boundary.
"${CC_BIN[@]}" "${COMMON_FLAGS[@]}" -c "$SRC/src/muyu_aned.c" -o "$ANED_MAIN_OBJ"
"${CC_BIN[@]}" "${COMMON_FLAGS[@]}" -c "$SRC/src/muyu_npud.c" -o "$ANED_NPUD_OBJ"
"${CC_BIN[@]}" "${COMMON_FLAGS[@]}" -c "$SRC/src/muyu_compute.c" -o "$ANED_COMPUTE_OBJ"
"${CXX_BIN[@]}" -target "arm64e-apple-macos${DEPLOYMENT_TARGET}" -isysroot "$SDK" \
  -std=c++17 -O2 -Wall -Wextra -Werror -fstack-protector-strong \
  -I"$SRC/include" -I"$ABI_DIR" -c "$SRC/src/muyu_aned_gate.cpp" -o "$ANED_GATE_OBJ"
"${CXX_BIN[@]}" -target "arm64e-apple-macos${DEPLOYMENT_TARGET}" -isysroot "$SDK" \
  -std=c++17 -O2 -Wall -Wextra -Werror -fstack-protector-strong \
  -I"$SRC/include" -I"$ABI_DIR" -c "$SRC/src/muyu_ane_gate.cpp" -o "$ANED_GATE_IMPL_OBJ"
"${CXX_BIN[@]}" -target "arm64e-apple-macos${DEPLOYMENT_TARGET}" -isysroot "$SDK" \
  -Wl,-segalign,0x4000 -Wl,-dead_strip \
  -Wl,-rpath,@executable_path -Wl,-rpath,@loader_path/../lib \
  -Wl,-rpath,"/Library/Application Support/Muyu/lib" \
  "$ANED_MAIN_OBJ" "$ANED_NPUD_OBJ" "$ANED_COMPUTE_OBJ" "$ANED_GATE_OBJ" "$ANED_GATE_IMPL_OBJ" \
  -L"$OUT" -lcdsprpc -lpthread -o "$ANED"

# 5. Build the isolated Espresso mode alongside the Apple protocol boundary.
espresso_objs=()
for name in MuyuDensePair MuyuEspresso MuyuEspressoXPC; do
  obj="$OUT/$name.o"
  "${CC_BIN[@]}" "${COMMON_FLAGS[@]}" -fobjc-arc -c "$SRC/coreml/$name.m" -o "$obj"
  espresso_objs+=("$obj")
done
"${CXX_BIN[@]}" -target "arm64e-apple-macos${DEPLOYMENT_TARGET}" -isysroot "$SDK" \
  -std=c++17 -O2 -Wall -Wextra -Werror -fobjc-arc -fstack-protector-strong \
  "${espresso_objs[@]}" -framework IOKit -framework IOSurface -framework CoreML -L"$OUT" -lcdsprpc \
  -Wl,-rpath,@executable_path -Wl,-rpath,@loader_path/../lib \
  "$SRC/src/muyu_aned_xpc.mm" -framework Foundation -framework CoreFoundation \
  -Wl,-segalign,0x4000 -Wl,-dead_strip -o "$ANED_XPC"

# Copy & lint LaunchDaemon plist
cp "$SRC/org.muyu.npud.plist" "$PLIST_OUT"
chmod 0644 "$PLIST_OUT"
plutil -lint "$PLIST_OUT" >/dev/null
cp "$SRC/org.muyu.aned.plist" "$ANED_PLIST_OUT"
chmod 0644 "$ANED_PLIST_OUT"
plutil -lint "$ANED_PLIST_OUT" >/dev/null
cp "$SRC/org.muyu.aned-xpc.plist" "$ANED_XPC_PLIST_OUT"
chmod 0644 "$ANED_XPC_PLIST_OUT"
plutil -lint "$ANED_XPC_PLIST_OUT" >/dev/null
cp "$SRC/install-aned.sh" "$INSTALL_OUT"
cp "$SRC/rollback-aned.sh" "$ROLLBACK_OUT"
chmod 0755 "$INSTALL_OUT" "$ROLLBACK_OUT"

# Sign & strictly verify every binary
verify_binary() {
  local bin="$1"
  local ident="$2"
  local is_dylib="$3"

  chmod 0755 "$bin"

  local archs
  archs="$(lipo -archs "$bin")"
  if [[ "$archs" != "arm64e" ]]; then
    echo "Error: expected thin arm64e binary for $bin, got: $archs" >&2
    exit 1
  fi

  codesign --force --sign - --timestamp=none --pagesize "$PAGESIZE" --identifier "$ident" "$bin"
  codesign --verify --strict "$bin"

  local file_out otool_hv otool_l cs_v2 cs_v4
  file_out="$(file "$bin")"
  otool_hv="$(otool -hv "$bin")"
  otool_l="$(otool -L "$bin")"
  cs_v2="$(codesign -dv --verbose=2 "$bin" 2>&1)"
  cs_v4="$(codesign -dvvvv "$bin" 2>&1)"

  grep -q "arm64e" <<<"$file_out" || { echo "Error: file output missing arm64e for $bin" >&2; exit 1; }
  grep -Eq "ARM64[[:space:]]+E" <<<"$otool_hv" || { echo "Error: otool -hv missing ARM64 E subtype for $bin" >&2; exit 1; }
  grep -q "Page size=$PAGESIZE" <<<"$cs_v4" || { echo "Error: Page size=$PAGESIZE missing on $bin" >&2; exit 1; }
  grep -q "Signature=adhoc" <<<"$cs_v2" || { echo "Error: ad-hoc signature missing on $bin" >&2; exit 1; }

  # Enforce clean system-only dylib deps (plus @rpath/libcdsprpc.dylib for CLI/daemon)
  local line dep line_no=0
  while IFS= read -r line; do
    line_no=$((line_no + 1))
    [[ $line_no -eq 1 ]] && continue
    if [[ "$is_dylib" == "1" && $line_no -eq 2 ]]; then
      continue
    fi
    dep="$(awk '{print $1}' <<<"$line")"
    [[ -z "$dep" ]] && continue
    if [[ "$dep" == /System/Library/* || "$dep" == /usr/lib/* ]]; then
      continue
    fi
    if [[ "$is_dylib" == "0" && ( "$dep" == "@rpath/libcdsprpc.dylib" || "$dep" == "/Library/Application Support/Muyu/lib/libcdsprpc.dylib" ) ]]; then
      continue
    fi
    echo "Error: forbidden non-system dylib dependency on $bin: $dep" >&2
    exit 1
  done <<<"$otool_l"

  echo "=== Verified: $(basename "$bin") ==="
  echo "$file_out"
  echo "$otool_hv"
  echo "$otool_l"
  echo "$cs_v2"
}

verify_binary "$DYLIB" "org.muyu.libcdsprpc" "1"
verify_binary "$NPUD"  "org.muyu.npud"       "0"
verify_binary "$PROBE" "org.muyu.npu-probe"  "0"
verify_binary "$ANED"  "org.muyu.aned"       "0"
verify_binary "$ANED_XPC" "org.muyu.aned-xpc" "0"

DYLIB_SHA="$(shasum -a 256 "$DYLIB" | awk '{print $1}')"
NPUD_SHA="$(shasum -a 256 "$NPUD" | awk '{print $1}')"
PROBE_SHA="$(shasum -a 256 "$PROBE" | awk '{print $1}')"
PLIST_SHA="$(shasum -a 256 "$PLIST_OUT" | awk '{print $1}')"
ANED_SHA="$(shasum -a 256 "$ANED" | awk '{print $1}')"
ANED_PLIST_SHA="$(shasum -a 256 "$ANED_PLIST_OUT" | awk '{print $1}')"
ANED_XPC_SHA="$(shasum -a 256 "$ANED_XPC" | awk '{print $1}')"
ANED_XPC_PLIST_SHA="$(shasum -a 256 "$ANED_XPC_PLIST_OUT" | awk '{print $1}')"

python3 - "$OUT/build.json" "$DEPLOYMENT_TARGET" "$PAGESIZE" "$INSTALL_NAME" \
  "$DYLIB_SHA" "$NPUD_SHA" "$PROBE_SHA" "$PLIST_SHA" "$ANED_SHA" "$ANED_PLIST_SHA" "$ANED_XPC_SHA" "$ANED_XPC_PLIST_SHA" <<'PY'
import json, pathlib, sys
out, target, pagesize, install_name, dylib_sha, npud_sha, probe_sha, plist_sha, aned_sha, aned_plist_sha, aned_xpc_sha, aned_xpc_plist_sha = sys.argv[1:13]
pathlib.Path(out).write_text(json.dumps({
    "name": "muyu-cdsp-npu",
    "arch": "arm64e",
    "min_os": target,
    "pagesize": int(pagesize),
    "libcdsprpc_install_name": install_name,
    "files": {
        "libcdsprpc.dylib": dylib_sha,
        "muyu-npud": npud_sha,
        "muyu-npu-probe": probe_sha,
        "org.muyu.npud.plist": plist_sha,
        "muyu-aned": aned_sha,
        "org.muyu.aned.plist": aned_plist_sha,
        "muyu-aned-xpc": aned_xpc_sha,
        "org.muyu.aned-xpc.plist": aned_xpc_plist_sha,
    },
}, indent=2) + "\n", encoding="utf-8")
PY

echo "[cdsp-npu] Build complete:"
echo "  libcdsprpc.dylib : $DYLIB_SHA"
echo "  muyu-npud        : $NPUD_SHA"
echo "  muyu-npu-probe   : $PROBE_SHA"
echo "  org.muyu.npud.plist: $PLIST_SHA"
echo "  muyu-aned        : $ANED_SHA"
echo "  org.muyu.aned.plist: $ANED_PLIST_SHA"
echo "  muyu-aned-xpc     : $ANED_XPC_SHA"
echo "  org.muyu.aned-xpc.plist: $ANED_XPC_PLIST_SHA"
