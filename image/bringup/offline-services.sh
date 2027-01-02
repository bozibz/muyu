#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The RAM seed pre-disables these jobs. Unregister any already loaded by launchd.
# SAFETY: NEVER bootout com.apple.watchdogd — stopping a live watchdogd panics XNU.
for label do
    target="system/$label"
    if /bin/launchctl disable "$target"; then
        if [ "$label" = "com.apple.watchdogd" ]; then
            printf 'muyu-offline-services: refusing bootout of %s (disabled for next boot)\n' "$target" >&2
            continue
        fi
        if /bin/launchctl print "$target" >/dev/null 2>&1; then
            /bin/launchctl bootout "$target"
        fi
    fi
done

# This job has a normal system bootstrap. Test the live store separately from
# the boot reporter's directory reader, without streaming the log to the console.
/usr/bin/log show --last 1s --process logd --no-pager --style compact >/dev/null
printf 'ERHAI-LOGD live_store_rc=%d\n' "$?" >&2
