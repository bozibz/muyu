#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
dir="$(cd "$(dirname "$0")" && pwd)"
out="${1:?directory containing libcdsprpc.dylib and Digits.mlmodel}"
xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp" \
    "$dir/MuyuDensePair.m" "$dir/main.m" -framework CoreML -framework Foundation \
    -L"$out" -lcdsprpc -Wl,-rpath,@executable_path -o "$out/muyu-coreml-test"
codesign -fs - --pagesize 16384 "$out/muyu-coreml-test"
codesign --verify --strict "$out/muyu-coreml-test"
xcrun coremlcompiler compile "$out/Digits.mlmodel" "$out"

if [[ -f "$out/Standard.mlmodel" ]]; then
    xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
        -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp" \
        "$dir/MuyuDensePair.m" "$dir/MuyuEspresso.m" "$dir/espresso_test.m" \
        -framework CoreML -framework Foundation -L"$out" -lcdsprpc -Wl,-rpath,@executable_path \
        -o "$out/muyu-espresso-test"
    codesign -fs - --pagesize 16384 "$out/muyu-espresso-test"
    codesign --verify --strict "$out/muyu-espresso-test"
    xcrun coremlcompiler compile "$out/Standard.mlmodel" "$out"
fi

xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -I"$dir/../../../drivers/soc/cdsp" "$dir/espresso_xpc_test.m" -framework IOKit -framework Foundation -framework IOSurface \
    -o "$out/muyu-espresso-xpc-test"
codesign -fs - --pagesize 16384 "$out/muyu-espresso-xpc-test"
codesign --verify --strict "$out/muyu-espresso-xpc-test"

xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    "$dir/coreml_plan.m" -framework CoreML -framework Foundation -o "$out/muyu-coreml-plan"
codesign -fs - --pagesize 16384 "$out/muyu-coreml-plan"
codesign --verify --strict "$out/muyu-coreml-plan"

xcrun clang -target arm64e-apple-macos26.0 -O2 -Wall -Wextra -Werror \
    -I"$dir/../../../drivers/soc/cdsp" "$dir/ane_open_test.c" -framework IOKit -o "$out/muyu-ane-open-test"
codesign -fs - --pagesize 16384 "$out/muyu-ane-open-test"
codesign --verify --strict "$out/muyu-ane-open-test"

xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp" \
    "$dir/MuyuDensePair.m" "$dir/MuyuEspresso.m" "$dir/MuyuAneCache.m" "$dir/ane_model_worker.m" \
    "$dir/MuyuSequenceStem.m" "$dir/MuyuSequenceEncoder.m" "$dir/MuyuOrientation.m" \
    -DMUYU_IMAGE_MAPPED_BATCH -DMUYU_DENSE3 "$dir/MuyuQuantized.m" "$dir/MuyuImageGraph.m" "$dir/MuyuImageSurfaces.m" "$dir/MuyuImagePorts.m" \
    -framework CoreML -framework Foundation -framework IOKit -framework IOSurface -L"$out" -lcdsprpc \
    -Wl,-rpath,@executable_path -o "$out/muyu-ane-model-worker"
codesign -fs - --pagesize 16384 "$out/muyu-ane-model-worker"
codesign --verify --strict "$out/muyu-ane-model-worker"

# A separate diagnostic. The ordinary public MLModel client never links
# against the CDSP transport.
xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp" -DMUYU_MIL_PARSER_ONLY \
    "$dir/MuyuMIL.m" "$dir/measure_dense3.m" -framework Foundation -framework CoreML \
    -L"$out" -lcdsprpc -Wl,-rpath,@executable_path -o "$out/muyu-dense3-compare"
codesign -fs - --pagesize 16384 "$out/muyu-dense3-compare"
codesign --verify --strict "$out/muyu-dense3-compare"

xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    "$dir/ane_target_test.m" -framework Foundation -framework IOKit -o "$out/muyu-ane-target-test"
codesign -fs - --pagesize 16384 "$out/muyu-ane-target-test"
codesign --verify --strict "$out/muyu-ane-target-test"

xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    "$dir/ane_mil_compile_test.m" -framework Foundation -o "$out/muyu-mil-compile"
codesign -fs - --pagesize 16384 "$out/muyu-mil-compile"
codesign --verify --strict "$out/muyu-mil-compile"

xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -DMUYU_MIL_TEST -I"$dir/../include" -I"$dir/../../../drivers/soc/cdsp" \
    "$dir/MuyuDensePair.m" "$dir/MuyuMIL.m" "$dir/espresso_test.m" \
    -framework CoreML -framework Foundation -L"$out" -lcdsprpc -Wl,-rpath,@executable_path \
    -o "$out/muyu-mil-test"
codesign -fs - --pagesize 16384 "$out/muyu-mil-test"
codesign --verify --strict "$out/muyu-mil-test"
