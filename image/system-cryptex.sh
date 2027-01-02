# SPDX-License-Identifier: BSD-2-Clause-Patent
# Disk order: writable SystemOS, original System cryptex, original App cryptex.
set -eu
set -o pipefail
mkdir -p /source
mount -t apfs -o readwrite /dev/vda /m
mount -t apfs -o ro /dev/vdb /source
# The native arm64e installation does not use the x86 or Rosetta caches.
/usr/bin/tar -C /source --exclude='./System/Library/dyld/dyld_shared_cache_x86_64*' \
    --exclude='./System/Library/dyld/aot_shared_cache*' -cpf - . | /usr/bin/tar -C /m -xpf -
umount /source
mount -t apfs -o ro /dev/vdc /source
base=/m/System/Volumes/Preboot/Cryptexes
mkdir -p "$base/App"
ln -s / "$base/OS"
/usr/bin/tar -C /source -cpf - . | /usr/bin/tar -C "$base/App" -xpf -
umount /source
ls -lh /m/System/Library/dyld/
du -sh /m
umount /m
