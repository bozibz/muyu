#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Package a single compiled fixture in an App Sandbox client.
set -euo pipefail
fixture="$(cd "${1:?model fixture directory required}" && pwd -P)"
out="$(cd "${2:?output directory required}" && pwd -P)"
cd "$(dirname "$0")"
app="$out/MuyuPlan.app"
mkdir "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
case "${3:-plan}" in
    plan)
        cp -R "$fixture"/{Standard.mlmodelc,digits.json} "$app/Contents/Resources/"
        source_args=(-DMUYU_PLAN_APP=1 coreml_plan.m)
        ;;
    image|vision)
        cp "$fixture"/{image.bin,ref{0..6}.bin} "$app/Contents/Resources/"
        source_args=(-DMUYU_IMAGE_APP=1 test_image_coreml.m -framework CoreVideo)
        if [[ "$3" == vision ]]; then
            source_args+=(-DMUYU_IMAGE_VISION=1 -framework Vision)
        fi
        ;;
    *) exit 64 ;;
esac
xcrun clang -target arm64e-apple-macos26.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
    "${source_args[@]}" -framework CoreML -framework Foundation \
    -o "$app/Contents/MacOS/MuyuPlan"
cat >"$app/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>MuyuPlan</string>
<key>CFBundleIdentifier</key><string>org.muyu.CoreMLPlanTest</string>
<key>CFBundleName</key><string>MuyuPlan</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleVersion</key><string>1</string>
<key>LSBackgroundOnly</key><true/>
</dict></plist>
EOF
entitlements="$(mktemp)"
trap 'rm -f "$entitlements"' EXIT
cat >"$entitlements" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>com.apple.security.app-sandbox</key><true/>
</dict></plist>
EOF
codesign --force --sign - --pagesize 16384 --entitlements "$entitlements" "$app"
codesign --verify --strict "$app"
codesign -d --entitlements - "$app"
