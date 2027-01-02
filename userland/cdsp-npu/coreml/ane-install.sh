#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run on the tablet from a root-only staging directory containing the payload.
set -euo pipefail
umask 077
label=org.muyu.ane
root=/private/var/db/muyu-npu
dest=$root/ane
job=/Library/LaunchDaemons/$label.plist
src="$(pwd -P)"
[[ $EUID == 0 && "$src" =~ ^/private/var/db/muyu-npu/[a-zA-Z0-9._-]+$ && "$src" != "$dest" ]] || exit 2
for d in "$root" "$src"; do
    [[ -d "$d" && ! -L "$d" && $(stat -f '%u:%Lp' "$d") == 0:700 ]] || exit 2
done
[[ -f "$label.plist" && ! -L "$label.plist" ]] || exit 2
plutil -lint "$label.plist"
case "${1:-}" in
    uninstall)
        [[ -d "$dest" && ! -L "$dest" && -f "$job" && ! -L "$job" ]] || exit 2
        cmp "$label.plist" "$job"
        if current="$(launchctl print system/$label 2>/dev/null)"; then
            grep -Fq "program = $dest/muyu-ane-model-worker" <<<"$current"
            launchctl bootout system/$label
        fi
        saved="$(mktemp -d "$root/ane-rollback.XXXXXXXX")"
        mv "$job" "$saved/"
        mv "$dest" "$saved/"
        echo "Disabled $label and retained files in $saved"
        exit 0 ;;
    install) ;;
    *) echo "usage: bash ane-install.sh install|uninstall" >&2; exit 64 ;;
esac
[[ ! -e "$job" && ! -L "$job" && ! -e "$dest" && ! -L "$dest" ]] || exit 2
if launchctl print system/$label >/dev/null 2>&1; then
    echo "Stop the existing $label job before installing" >&2
    exit 1
fi
for file in muyu-ane-model-worker libcdsprpc.dylib libmuyu_vector.so "$label.plist"; do
    [[ -f "$file" && ! -L "$file" && $(stat -f %u "$file") == 0 ]] || exit 2
    mode="$(stat -f %Lp "$file")"
    (( (8#$mode & 022) == 0 )) || exit 2
done
codesign --verify --strict muyu-ane-model-worker
codesign --verify --strict libcdsprpc.dylib
stage="$(mktemp -d "$root/ane-install.XXXXXXXX")"
mkdir -m 700 "$stage/ane"
install -m 700 muyu-ane-model-worker "$stage/ane/"
install -m 600 libcdsprpc.dylib libmuyu_vector.so "$stage/ane/"
install -m 644 "$label.plist" "$stage/$label.plist"
mv "$stage/ane" "$dest"
if ! mv "$stage/$label.plist" "$job"; then
    mv "$dest" "$stage/"
    exit 1
fi
if ! launchctl bootstrap system "$job"; then
    mv "$job" "$stage/"
    mv "$dest" "$stage/"
    exit 1
fi
rmdir "$stage"
echo "Installed $job"
