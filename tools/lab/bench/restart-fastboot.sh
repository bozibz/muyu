#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run on the tablet over SSH after saving all temporary work.
# Only request the next boot. Never update the ESP or the default OS.
set -eu

switch=/usr/local/bin/boot-switch
stop() { printf '%s\n' "$*" >&2; exit 1; }
[ "$(uname -s)" = Darwin ] && [ -x "$switch" ] || stop "Expected macOS with boot-switch"
sysctl -n machdep.piano_sleep >/dev/null || stop "Missing tablet sleep interface"
uid=$(id -u)
if [ "$uid" != 0 ]; then
    [ "$uid" = "$(stat -f %u /dev/console)" ] || stop "SSH user is not the current console user"
    [ -x /usr/bin/osascript ] || stop "Missing macOS restart helper"
fi

mailbox_matches() {
    expected=$1
    if state=$("$switch" dump 2>&1); then
        printf '%s\n' "$state" | grep -qx 'service=ErhaiBootMailbox' || return 1
        [ "$(printf '%s\n' "$state" | grep -c '^pending_next=')" = 1 ] || return 1
        printf '%s\n' "$state" | grep -qx "pending_next=$expected"
        return
    else
        # The older console helper has next but no dump subcommand. Only
        # accept the known usage response, never hide a mailbox I/O error.
        [ "$?" = 2 ] || return 1
        printf '%s\n' "$state" | grep -Fq 'boot-switch next <macos|linux|android|menu|fastboot> [--no-reboot]' || return 1
    fi
    registry=$(ioreg -rc ErhaiBootMailbox -w0) || return 1
    [ "$(printf '%s\n' "$registry" | grep -c '"IOClass" = "ErhaiBootMailbox"')" = 1 ] || return 1
    printf '%s\n' "$registry" | grep -q '"have-android" = ' || return 1
    if [ "$expected" = none ]; then
        if printf '%s\n' "$registry" | grep -q '"pending-next"'; then return 1; fi
        return 0
    fi
    [ "$(printf '%s\n' "$registry" | grep -c '"pending-next"')" = 1 ] || return 1
    printf '%s\n' "$registry" | grep -q '"pending-next" = "fastboot"'
}
mailbox_matches none || stop "Cannot verify an empty boot mailbox"
"$switch" next fastboot --no-reboot
mailbox_matches fastboot || stop "Fastboot request could not be verified"
echo "One-shot Fastboot request verified. Requesting a normal restart."
sync
if [ "$uid" = 0 ]; then
    /sbin/shutdown -r now
else
    /usr/bin/osascript -e 'tell application "System Events" to restart' ||
        stop "Restart failed. Check boot-switch dump before another attempt."
fi
