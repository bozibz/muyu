# SPDX-License-Identifier: BSD-2-Clause-Patent
# Disk order: writable SystemOS, read-only OS, read-only overlay tar.
set -eu
set -o pipefail
mkdir /os
mount -t apfs -o readwrite /dev/vda /m
mount -t apfs -o ro /dev/vdb /os
template=/os/System/Library/Templates/Data
test -d "$template/private/var"
copy_tree() {
    mkdir -p "$2"
    /usr/bin/tar -C "$template" -cpf - "$1" | /usr/bin/tar -C "$2" -xpf -
}
for path in System/Library/Assets System/Library/AssetsV2 System/Library/PreinstalledAssets \
    System/Library/PreinstalledAssetsV2 System/Library/Speech \
    System/Library/CoreServices/CoreTypes.bundle/Contents/Library usr/libexec/cups usr/share/snmp; do
    if test -e "$template/$path"; then copy_tree "$path" /m; fi
done
for path in Library/Apple 'Library/Application Support/Apple' Library/Documentation Library/WebServer; do
    if test -e "$template/$path"; then copy_tree "$path" /m/System/Library/DroidVMData; fi
done
cd /m
mkdir -p Library Users Applications Volumes cores opt pkg usr/local System/Library/Caches \
    System/Volumes/Hardware System/Volumes/Data System/Volumes/Preboot/com.apple.security.cryptexd/Cryptexes sbin
# The upper sbin shadows the lower directory even though most binaries remain below it.
/usr/bin/tar -C /os --no-recursion -cpf - sbin | /usr/bin/tar -xpf -
/usr/bin/tar -C /os --transform='s,^sbin/mount$,sbin/mount.real,' -cpf - sbin/mount | /usr/bin/tar -xpf -
printf '#!/bin/sh\nexit 0\n' >sbin/fsck
printf '#!/bin/sh\ncase "$1" in -P) exit 0 ;; esac\nexec /sbin/mount.real "$@"\n' >sbin/mount
chmod 755 sbin/fsck sbin/mount
for name in var etc tmp; do mkdir -p "private/$name"; ln -s "private/$name" "$name"; done
/usr/bin/tar -xpf /dev/vdc
cd /
umount /os
umount /m
