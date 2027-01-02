#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Clean-room runtime NVRAM persistence daemon for muyu.
#
# Persists only the runtime NVRAM variable subset across reboots under a
# root-only directory (umask 077, mode 0700):
#   - brightness (backlight-level, backlight-nits, brightness)
#   - audio volume (SystemAudioVolume, SystemAudioVolumeExtension,
#                   SystemAudioVolumeSaved, StartupMute)
#   - login-window keyboard/language (prev-lang:kbd)
#   - Wi-Fi preferred networks (preferred-networks)
#
# Intentionally does NOT override the system clock floor (muyu uses piano-rtc)
# and does NOT rewrite ComputerName / LocalHostName.

set -u
umask 077

DIR="${MUYU_NVRAM_PERSIST_DIR:-/private/var/db/muyu-nvram-persist}"
SAVED="${DIR}/nvram.txt"
BASELINE="${DIR}/nvram-boot.txt"
SESSION_FILE="${DIR}/session"
RESTORE_FILE="${DIR}/restore.txt"
ONE_FILE="${DIR}/one.txt"

NVRAM_BIN="${MUYU_NVRAM_BIN:-/usr/sbin/nvram}"
SYSCTL_BIN="${MUYU_SYSCTL:-/usr/sbin/sysctl}"
SLEEP_BIN="${MUYU_SLEEP:-/bin/sleep}"
AWK_BIN="${MUYU_AWK:-/usr/bin/awk}"
CMP_BIN="${MUYU_CMP:-/usr/bin/cmp}"
INTERVAL="${MUYU_NVRAM_PERSIST_INTERVAL:-60}"
ONCE="${MUYU_NVRAM_PERSIST_ONCE:-0}"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --once)
            ONCE=1
            shift
            ;;
        *)
            printf 'muyu-nvram-persist: unknown argument: %s\n' "$1" >&2
            exit 2
            ;;
    esac
done

TAB="$(printf '\t')"
sleep_pid=""

say() {
    printf 'muyu-nvram-persist: %s\n' "$*" >&2
}

case "$INTERVAL" in
    ''|*[!0-9]*|0)
        INTERVAL=60
        ;;
esac

mkdir -p "$DIR" && chmod 700 "$DIR" || {
    say "could not create state directory ${DIR}"
    exit 1
}

# Read current NVRAM entries (NAME<tab>VALUE). Exit non-zero only if nvram -p
# itself fails; an empty store is valid on initial boot.
current() {
    dump="$("$NVRAM_BIN" -p 2>/dev/null)" || return 1
    if [ -z "$dump" ]; then
        return 0
    fi
    printf '%s\n' "$dump" | "$AWK_BIN" -F '\t' 'NF >= 2 && $1 != "" { print }'
}

# Keep only allowlisted non-boot NVRAM keys, excluding bootloader/kernel keys
# and device identity keys (MLB/ROM). Optional "<GUID>:" prefix is accepted.
# Allowlisted keys present in the boot baseline (e.g. macOS defaults for
# backlight-nits, SystemAudioVolume, prev-lang:kbd) are skipped only while
# their value still matches the boot baseline; any user/runtime change is saved
# and restored on subsequent boots.
keep() {
    keep_mode="${1:-save}"
    "$AWK_BIN" -F '\t' -v basefile="$BASELINE" -v mode="$keep_mode" '
        BEGIN {
            if (basefile != "") {
                while ((status = getline line < basefile) > 0) {
                    bsep = index(line, "\t")
                    if (bsep > 1) {
                        base_val[substr(line, 1, bsep - 1)] = substr(line, bsep + 1)
                    }
                }
                close(basefile)
                if (status < 0) exit 1
            }
            allow["backlight-level"] = 1
            allow["backlight-nits"] = 1
            allow["brightness"] = 1
            allow["SystemAudioVolume"] = 1
            allow["SystemAudioVolumeExtension"] = 1
            allow["SystemAudioVolumeSaved"] = 1
            allow["StartupMute"] = 1
            allow["prev-lang:kbd"] = 1
            allow["preferred-networks"] = 1
        }
        {
            sep = index($0, "\t")
            if (sep <= 1) next
            key = substr($0, 1, sep - 1)
            val = substr($0, sep + 1)
            if (key == "boot-args" || key == "aapl,panic-info" || key ~ /^panicmedic/) next
            bkey = key
            colon = index(bkey, ":")
            if (colon == 37) {
                prefix = substr(bkey, 1, 36)
                if (prefix ~ /^[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]$/) {
                    bkey = substr(bkey, 38)
                }
            }
            if (bkey == "boot-args" || bkey == "aapl,panic-info" || bkey ~ /^panicmedic/) next
            if (bkey == "MLB" || bkey == "ROM") next
            if (!(bkey in allow)) next
            if ((mode == "save" || mode == "restore") && (key in base_val) && val == base_val[key]) next
            print
        }'
}

write_records() {
    [ -z "$1" ] || printf '%s\n' "$1"
}

save() {
    records="$(current)" || return 1
    if [ -n "$records" ]; then
        records="$(printf '%s\n' "$records" | keep save)" || return 1
    fi
    if [ -f "$SAVED" ] && write_records "$records" | "$CMP_BIN" -s - "$SAVED" 2>/dev/null; then
        return 0
    fi
    saved_tmp="${SAVED}.new.$$"
    if write_records "$records" > "$saved_tmp" && chmod 600 "$saved_tmp" && mv -f "$saved_tmp" "$SAVED"; then
        return 0
    fi
    rm -f "$saved_tmp"
    return 1
}

# On a new boot session, capture the loader/kernel NVRAM baseline and replay
# previously saved allowlisted variables one at a time (never logging values).
session="$("$SYSCTL_BIN" -n kern.bootsessionuuid 2>/dev/null || true)"
prev_session="$(cat "$SESSION_FILE" 2>/dev/null || true)"
if [ -n "$session" ] && [ "$session" != "$prev_session" ]; then
    base_tmp="${BASELINE}.new.$$"
    if ! current > "$base_tmp" || ! chmod 600 "$base_tmp" || ! mv -f "$base_tmp" "$BASELINE"; then
        rm -f "$base_tmp"
        say "could not capture boot NVRAM baseline"
        exit 1
    fi
    if [ -s "$SAVED" ]; then
        if ! keep restore < "$SAVED" > "$RESTORE_FILE"; then
            rm -f "$RESTORE_FILE"
            say "could not filter saved NVRAM entries"
            exit 1
        fi
        chmod 600 "$RESTORE_FILE"
        restored=0
        refused=""
        had_entries=0
        while IFS= read -r line; do
            [ -n "$line" ] || continue
            had_entries=1
            printf '%s\n' "$line" > "$ONE_FILE"
            chmod 600 "$ONE_FILE"
            if "$NVRAM_BIN" -f "$ONE_FILE" 2>/dev/null; then
                restored=$((restored + 1))
            else
                refused="${refused} ${line%%${TAB}*}"
            fi
        done < "$RESTORE_FILE"
        rm -f "$ONE_FILE" "$RESTORE_FILE"
        if [ "$had_entries" -eq 1 ]; then
            say "restored ${restored} NVRAM variable(s)${refused:+; refused:${refused}}"
        fi
    fi
    sess_tmp="${SESSION_FILE}.new.$$"
    if printf '%s\n' "$session" > "$sess_tmp" && chmod 600 "$sess_tmp" && mv -f "$sess_tmp" "$SESSION_FILE"; then
        :
    else
        rm -f "$sess_tmp"
        say "could not record boot session"
        exit 1
    fi
fi

if [ "$ONCE" = "1" ]; then
    save || {
        say "could not save NVRAM"
        exit 1
    }
    exit 0
fi

on_stop() {
    save || say "could not save NVRAM"
    rm -f "$ONE_FILE" "$RESTORE_FILE"
    if [ -n "$sleep_pid" ]; then
        kill "$sleep_pid" 2>/dev/null || true
    fi
    exit 0
}

trap on_stop TERM INT HUP

while :; do
    save || say "could not save NVRAM"
    "$SLEEP_BIN" "$INTERVAL" &
    sleep_pid=$!
    wait "$sleep_pid" 2>/dev/null || true
    sleep_pid=""
done
