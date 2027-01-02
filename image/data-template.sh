# SPDX-License-Identifier: BSD-2-Clause-Patent
# Disk order: writable Data, read-only OS, read-only overlay tar.
set -eu
set -o pipefail
mkdir /os
mount -t apfs -o readwrite /dev/vda /m
mount -t apfs -o ro /dev/vdb /os
template=/os/System/Library/Templates/Data
test -d "$template/private/var"
cd /m
for path in private/var private/etc Library Users Applications Volumes cores opt pkg usr/local System/Library/Caches System/Volumes/Hardware; do
    if test -d "$template/$path"; then
        /usr/bin/tar -C "$template" --exclude='Library/Apple' --exclude='Library/Application Support/Apple' \
            --exclude='Library/Documentation' --exclude='Library/WebServer' -cpf - "$path" |
            /usr/bin/tar -xpf -
    else
        mkdir -p "$path"
    fi
done
for path in Library/Apple 'Library/Application Support/Apple' Library/Documentation Library/WebServer; do
    if test -e "$template/$path"; then
        mkdir -p "$(dirname "$path")"
        ln -s "/System/Library/DroidVMData/$path" "$path"
    fi
done
for path in tmp log run vm folders db/dslocal/nodes/Default; do mkdir -p "private/var/$path"; done
mkdir -p private/tmp
chmod 1777 private/var/tmp private/tmp Volumes
ln -s /System/Cryptexes System/Cryptexes
# XNU has already mounted these two read-only volumes when Disk Arbitration starts.
if test -n "${PREMOUNTED_UUIDS:-}" && ! test -e private/etc/fstab; then
    for uuid in $PREMOUNTED_UUIDS; do
        printf 'UUID=%s none apfs ro,noauto 0 0\n' "$uuid"
    done > private/etc/fstab
    chmod 644 private/etc/fstab
fi
if test -n "$SEED_USER"; then
    home="Users/$SEED_USER"
    mkdir -p "$home/Library/Preferences"
    # Apple's localized user template for the seeded language; English.lproj when there is none.
    localized=English.lproj
    for part in ${SEED_TEMPLATES:-}; do
        if test -d "$template/Library/User Template/$part"; then localized=$part; break; fi
    done
    for part in Non_localized "$localized"; do
        source="$template/Library/User Template/$part"
        if test -d "$source"; then
            /usr/bin/tar -C "$source" -cpf - . | /usr/bin/tar -C "$home" -xpf -
        fi
    done
fi
/usr/bin/tar -xpf /dev/vdc
if test -n "$SEED_USER"; then
    chown -R 501:20 "$home"
    chmod 750 "$home"
fi
cd /
umount /os
umount /m
