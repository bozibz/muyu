#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
dir="$(cd "$(dirname "$0")" && pwd)"
flags=(-Wall -Wextra -Werror -ffunction-sections -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp")
sources=("$dir/MuyuDensePair.m" "$dir/MuyuQuantized.m")
link=(-fobjc-arc -Wl,-dead_strip -framework Foundation -framework CoreML)
if [[ $# == 2 && ( $1 == --build-device || $1 == --build-mapped-device ) ]]; then
    if [[ $1 == --build-mapped-device ]]; then
        flags+=(-DMUYU_IMAGE_MAPPED_BATCH)
    fi
    out="$2/muyu-image-graph"
    xcrun clang "${flags[@]}" -O2 -target arm64e-apple-macos26.0 "${sources[@]}" \
        "$dir/MuyuImageGraph.m" "$dir/test_image_graph.m" "${link[@]}" \
        -L"$2" -lcdsprpc -Wl,-rpath,@executable_path -o "$out"
    codesign -fs - --pagesize 16384 "$out"
    codesign --verify --strict "$out"
    if [[ $1 == --build-mapped-device ]]; then
        out="$2/coreml-image"
        xcrun clang "${flags[@]}" -O2 -target arm64e-apple-macos26.0 "$dir/test_image_coreml.m" \
            "${link[@]}" -framework CoreVideo -o "$out"
        codesign -fs - --pagesize 16384 "$out"
        codesign --verify --strict "$out"
        out="$2/muyu-image-surfaces"
        xcrun clang "${flags[@]}" -O2 -target arm64e-apple-macos26.0 "${sources[@]}" \
            "$dir/MuyuImageGraph.m" "$dir/MuyuImageSurfaces.m" "$dir/MuyuImagePorts.m" "$dir/MuyuAneCache.m" "$dir/test_image_native.m" "$dir/test_image_ipc.m" "$dir/test_image_surfaces.m" \
            "${link[@]}" -framework IOSurface -L"$2" -lcdsprpc -Wl,-rpath,@executable_path -o "$out"
        codesign -fs - --pagesize 16384 "$out"
        codesign --verify --strict "$out"
    fi
    exit
fi
[[ $# == 3 || $# == 5 ]] || { echo "expected model.hwx model.mil weights1.bin [source.mil weight.bin]" >&2; exit 64; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
head -c 131072 "$1" >"$tmp/metadata"
if [[ $(wc -c <"$1") -gt 131072 ]]; then
    cp "$1" "$tmp/model.hwx"
fi
cp "$2" "$tmp/model.mil"
cp "$3" "$tmp/weights1.bin"
ipc_args=(--ipc)
if [[ $# == 5 ]]; then
    cp "$4" "$tmp/source.mil"
    cp "$5" "$tmp/weight.bin"
    ipc_args+=(--source ../source.mil ../weight.bin)
fi
cd "$tmp"
export PYTHONDONTWRITEBYTECODE=1
flags+=(-DMUYU_CDSP_HOST_MOCK)
san=(-O2 -fsanitize=address,undefined -fno-sanitize-recover=all)
xcrun clang "${flags[@]}" "${san[@]}" "$dir/test_surface_cleanup.m" "${link[@]}" -framework IOSurface -o cleanup
./cleanup
if [[ $# == 5 ]]; then
    xcrun clang "${flags[@]}" "${san[@]}" "$dir/MuyuQuantized.m" "$dir/test_image_coefficients.m" "${link[@]}" -o coefficients
    ./coefficients source.mil weight.bin model.mil weights1.bin
fi
xcrun clang "${flags[@]}" "${san[@]}" -c "$dir/../tests/espresso_graph_host.c" -o graph.o
xcrun clang "${flags[@]}" "${san[@]}" "${sources[@]}" "$dir/test_quantized.m" "${link[@]}" graph.o -o layers
"${PYTHON:-python3}" "$dir/check_quantized.py" --run ./layers
xcrun clang "${flags[@]}" "${san[@]}" "${sources[@]}" "$dir/MuyuImageGraph.m" "$dir/test_image_graph.m" \
    "${link[@]}" graph.o -o validate
"${PYTHON:-python3}" "$dir/check_image_graph.py" --validate ./validate --generate
# Run the complete scalar HMX simulation without instrumentation.
xcrun clang "${flags[@]}" -O3 -c "$dir/../tests/espresso_graph_host.c" -o graph.o
xcrun clang "${flags[@]}" -O3 "${sources[@]}" "$dir/MuyuImageGraph.m" "$dir/test_image_graph.m" \
    "${link[@]}" graph.o -o replay
./replay model.mil weights1.bin image.bin
"${PYTHON:-python3}" "$dir/check_image_graph.py" --compare .
xcrun clang "${flags[@]}" -O3 "${sources[@]}" "$dir/MuyuImageGraph.m" "$dir/MuyuImageSurfaces.m" \
    "$dir/MuyuImagePorts.m" "$dir/MuyuAneCache.m" "$dir/test_image_native.m" "$dir/test_image_ipc.m" "$dir/test_image_surfaces.m" "${link[@]}" -framework IOSurface graph.o -o surfaces
./surfaces model.mil weights1.bin image.bin
"${PYTHON:-python3}" "$dir/check_image_graph.py" --compare-surfaces .
mkdir ipc
cp image.bin metadata ipc/
(cd ipc && ../surfaces ../model.mil ../weights1.bin image.bin "${ipc_args[@]}")
"${PYTHON:-python3}" "$dir/check_image_graph.py" --compare-surfaces ipc
if [[ $# == 5 ]]; then
    ./validate source.mil weight.bin --layout
    if [[ -f model.hwx ]]; then
        ./validate source.mil weight.bin --coefficients
    fi
    if ./validate source.mil weights1.bin; then
        echo "Source accepted reordered clone weights" >&2
        exit 1
    fi
    mkdir direct
    cp image.bin metadata direct/
    (cd direct && ../surfaces ../source.mil ../weight.bin image.bin --ipc)
    "${PYTHON:-python3}" "$dir/check_image_graph.py" --compare-surfaces direct
fi
