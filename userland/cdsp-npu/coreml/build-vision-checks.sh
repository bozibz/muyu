#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
fixture=$(cd "${1:?directory containing image.bin and ref0..6.bin}" && pwd -P)
out=$(cd "${2:?empty output directory}" && pwd -P)
cd "$(dirname "$0")"
mkdir "$out/boxed" "$out/plain"
bash build-sandbox-plan.sh "$fixture" "$out/boxed" vision
flags=(-target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror
       -framework Foundation -framework CoreVideo -framework Vision)
xcrun clang "${flags[@]}" -DMUYU_IMAGE_VISION=1 test_image_coreml.m -framework CoreML -o "$out/plain/vision"
xcrun clang "${flags[@]}" test_vision_text.m -framework CoreGraphics -framework CoreText -o "$out/text"
for bin in "$out/plain/vision" "$out/text"; do
    codesign -fs - --pagesize 16384 "$bin"
    codesign --verify --strict "$bin"
done
cp check-vision.sh "$out/"
