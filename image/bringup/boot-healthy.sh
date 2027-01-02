#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Fail-safe macOS desktop health verifier for macos_nvram boot-guard clearing.
#
# Runs once as root via org.muyu.boot-healthy.plist (RunAtLoad=true,
# LaunchOnlyOnce=true, no KeepAlive). Waits until BOTH:
#   1. System uptime >= MIN_UPTIME seconds (default 30), AND
#   2. The same WindowServer PID has stayed continuously alive for at least
#      STABLE_WINDOW seconds (default 10),
# before invoking `boot-switch clear-attempts` (which calls ErhaiBootMailbox ->
# NativeUfs to zero the BGRD dual-slot counters in macos_nvram LBAs 0..1).
#
# Fail-safe guarantees:
#   - Early panics/resets never reach MIN_UPTIME -> attempts remain incremented.
#   - WindowServer crash-loops (>= MAX_WS_RESTARTS PID changes/exits) abort
#     immediately without clearing attempts so DarwinLoader falls back to
#     BOOT.PREV.BIN after 2 consecutive failed attempts.
#   - Missing WindowServer, missing boot-switch, or ErhaiBootMailbox refusal
#     never silently marks the boot healthy.

set -eu

SYS_ROOT="${MUYU_SYS_ROOT:-}"
while :; do
    case "$SYS_ROOT" in
        */) SYS_ROOT="${SYS_ROOT%/}" ;;
        *) break ;;
    esac
done

DATA_ROOT="${MUYU_DATA_ROOT:-}"
while :; do
    case "$DATA_ROOT" in
        */) DATA_ROOT="${DATA_ROOT%/}" ;;
        *) break ;;
    esac
done

MIN_UPTIME="${MUYU_BOOT_HEALTHY_MIN_UPTIME:-30}"
STABLE_WINDOW="${MUYU_BOOT_HEALTHY_STABLE_WINDOW:-10}"
POLL_SEC="${MUYU_BOOT_HEALTHY_POLL:-2}"
TIMEOUT_SEC="${MUYU_BOOT_HEALTHY_TIMEOUT:-180}"
MAX_WS_RESTARTS="${MUYU_BOOT_HEALTHY_MAX_WS_RESTARTS:-3}"
MAX_CLEAR_RETRIES="${MUYU_BOOT_HEALTHY_MAX_CLEAR_RETRIES:-3}"
RETRY_DELAY="${MUYU_BOOT_HEALTHY_RETRY_DELAY:-5}"

PGREP_BIN="${MUYU_PGREP:-/usr/bin/pgrep}"
SYSCTL_BIN="${MUYU_SYSCTL:-/usr/sbin/sysctl}"
IOREG_BIN="${MUYU_IOREG:-/usr/sbin/ioreg}"
DATE_BIN="${MUYU_DATE:-/bin/date}"
SLEEP_BIN="${MUYU_SLEEP:-/bin/sleep}"
CONSOLE_DEV="${MUYU_BOOT_HEALTHY_CONSOLE:-/dev/console}"
MARKER="${MUYU_BOOT_HEALTHY_MARKER:-${DATA_ROOT}/private/var/run/muyu-boot-healthy.cleared}"

log_msg() {
    printf 'muyu-boot-healthy: %s\n' "$1" >&2
}

log_console() {
    if [ -n "$CONSOLE_DEV" ] && [ -w "$CONSOLE_DEV" ]; then
        printf 'muyu-boot-healthy: %s\n' "$1" >> "$CONSOLE_DEV" 2>/dev/null || true
    fi
}

require_nonneg_int() {
    name="$1"
    val="$2"
    case "$val" in
        ''|*[!0-9]*)
            log_msg "invalid numeric setting ${name}=${val}; aborting without clearing attempts"
            exit 1
            ;;
    esac
}

require_nonneg_int MUYU_BOOT_HEALTHY_MIN_UPTIME "$MIN_UPTIME"
require_nonneg_int MUYU_BOOT_HEALTHY_STABLE_WINDOW "$STABLE_WINDOW"
require_nonneg_int MUYU_BOOT_HEALTHY_POLL "$POLL_SEC"
require_nonneg_int MUYU_BOOT_HEALTHY_TIMEOUT "$TIMEOUT_SEC"
require_nonneg_int MUYU_BOOT_HEALTHY_MAX_WS_RESTARTS "$MAX_WS_RESTARTS"
require_nonneg_int MUYU_BOOT_HEALTHY_MAX_CLEAR_RETRIES "$MAX_CLEAR_RETRIES"
require_nonneg_int MUYU_BOOT_HEALTHY_RETRY_DELAY "$RETRY_DELAY"

if [ "$POLL_SEC" -lt 1 ]; then
    POLL_SEC=1
fi
if [ "$MAX_WS_RESTARTS" -lt 1 ]; then
    MAX_WS_RESTARTS=1
fi
if [ "$MAX_CLEAR_RETRIES" -lt 1 ]; then
    MAX_CLEAR_RETRIES=1
fi

if [ -f "$MARKER" ]; then
    log_msg "already cleared earlier in this boot (${MARKER}); exiting"
    exit 0
fi

find_boot_switch() {
    if [ -n "${MUYU_BOOT_SWITCH:-}" ]; then
        if [ -x "$MUYU_BOOT_SWITCH" ] && [ ! -d "$MUYU_BOOT_SWITCH" ]; then
            printf '%s\n' "$MUYU_BOOT_SWITCH"
            return 0
        fi
        return 1
    fi
    for cand in \
        "${SYS_ROOT}/Library/Application Support/Muyu/bin/boot-switch" \
        "${DATA_ROOT}/usr/local/bin/boot-switch"
    do
        if [ -x "$cand" ] && [ ! -d "$cand" ]; then
            printf '%s\n' "$cand"
            return 0
        fi
    done
    return 1
}

get_monotonic_uptime_seconds() {
    if [ ! -x "$SYSCTL_BIN" ]; then
        return 1
    fi
    mono_raw="$("$SYSCTL_BIN" -n kern.monotonicclock_usecs 2>/dev/null || true)"
    tbfreq_raw="$("$SYSCTL_BIN" -n hw.tbfrequency 2>/dev/null || true)"
    # macOS XNU kern.monotonicclock_usecs prints "<monotonic_usecs> <mach_absolute_time>".
    # Field 1 carries a large persistent base offset across boots, while field 2 is the
    # boot-relative ARM/Mach hardware timebase counter (immune to RTC/NTP jumps).
    mono_first=""
    abstime=""
    mono_rest=""
    read -r mono_first abstime mono_rest <<EOF
$mono_raw
EOF
    tbfreq=""
    tbfreq_rest=""
    read -r tbfreq tbfreq_rest <<EOF
$tbfreq_raw
EOF
    if [ -n "$mono_rest" ] || [ -n "$tbfreq_rest" ]; then
        return 1
    fi
    case "$mono_first:$abstime:$tbfreq" in
        ''|:*|*:|*:*:|*::*|*[![:digit:]:]*)
            return 1
            ;;
    esac
    if [ "$tbfreq" -le 0 ]; then
        return 1
    fi
    printf '%d\n' $((abstime / tbfreq))
    return 0
}

get_wall_uptime_seconds() {
    boottime_raw=""
    if [ -x "$SYSCTL_BIN" ]; then
        boottime_raw="$("$SYSCTL_BIN" -n kern.boottime 2>/dev/null || true)"
    fi
    boot_sec="$(printf '%s\n' "$boottime_raw" | sed -n 's/.*sec[[:space:]]*=[[:space:]]*\([0-9][0-9]*\).*/\1/p' | head -n 1)"
    now_sec=""
    if [ -x "$DATE_BIN" ]; then
        now_sec="$("$DATE_BIN" +%s 2>/dev/null || true)"
    fi
    case "$boot_sec:$now_sec" in
        ''|:*|*:|*[![:digit:]:]*)
            return 1
            ;;
    esac
    # Reject a 1970 -> 20xx RTC step where kern.boottime stayed in the 1970 epoch (< 2000-01-01)
    # while wall clock jumped forward, or any backward/absurdly large (> 1 year) delta at boot.
    if [ "$boot_sec" -lt 946684800 ] && [ "$now_sec" -ge 946684800 ]; then
        return 2
    fi
    if [ "$now_sec" -lt "$boot_sec" ]; then
        return 2
    fi
    wall_diff=$((now_sec - boot_sec))
    if [ "$wall_diff" -gt 31536000 ]; then
        return 2
    fi
    printf '%d\n' "$wall_diff"
    return 0
}

get_windowserver_pid() {
    if [ ! -x "$PGREP_BIN" ]; then
        printf '\n'
        return 0
    fi
    pid="$("$PGREP_BIN" -x WindowServer 2>/dev/null | head -n 1 | tr -d '[:space:]' || true)"
    case "$pid" in
        ''|*[!0-9]*)
            printf '\n'
            ;;
        *)
            printf '%s\n' "$pid"
            ;;
    esac
}

check_data_store_persistence() {
    if [ ! -x "$IOREG_BIN" ]; then
        return 0
    fi
    ioreg_out="$("$IOREG_BIN" -r -c NativeRamBlock -d 1 2>/dev/null || true)"
    if [ -z "$ioreg_out" ]; then
        return 0
    fi
    ds_state="$(printf '%s\n' "$ioreg_out" | sed -n 's/.*"DataStoreState"[[:space:]]*=[[:space:]]*\([0-9][0-9]*\).*/\1/p' | head -n 1)"
    ds_direct="$(printf '%s\n' "$ioreg_out" | sed -n 's/.*"DataStoreDirect"[[:space:]]*=[[:space:]]*\([A-Za-z][A-Za-z]*\).*/\1/p' | head -n 1)"
    ds_req="$(printf '%s\n' "$ioreg_out" | sed -n 's/.*"DataStoreRequiredBlocks"[[:space:]]*=[[:space:]]*\([0-9][0-9]*\).*/\1/p' | head -n 1)"
    ds_unavail="$(printf '%s\n' "$ioreg_out" | sed -n 's/.*"DataStoreUnavailable"[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1)"

    is_volatile=0
    case "$ds_direct" in
        No|no|false|FALSE|False|0)
            is_volatile=1
            ;;
    esac
    case "$ds_state" in
        4|5|7)
            is_volatile=1
            ;;
    esac
    if [ -n "$ds_unavail" ]; then
        is_volatile=1
    fi

    if [ "$is_volatile" -eq 1 ]; then
        warn_msg="WARNING: Data volume is VOLATILE (DataStoreDirect=${ds_direct:-unknown}, DataStoreState=${ds_state:-unknown}"
        if [ -n "$ds_req" ]; then
            warn_msg="${warn_msg}, required_blocks=${ds_req}"
        fi
        if [ -n "$ds_unavail" ]; then
            warn_msg="${warn_msg}, reason=${ds_unavail}"
        fi
        warn_msg="${warn_msg}) — changes stay in RAM and are lost on reboot"
        log_msg "$warn_msg"
        log_console "$warn_msg"
    fi
    return 0
}

BOOT_SWITCH="$(find_boot_switch || true)"
if [ -z "$BOOT_SWITCH" ]; then
    msg="boot-switch executable not found; refusing to clear boot-guard attempts"
    log_msg "$msg"
    log_console "$msg"
    exit 1
fi

log_msg "waiting for healthy desktop (min_uptime=${MIN_UPTIME}s stable_window=${STABLE_WINDOW}s timeout=${TIMEOUT_SEC}s max_ws_restarts=${MAX_WS_RESTARTS})"
check_data_store_persistence

elapsed=0
stable_elapsed=0
ws_was_alive=0
ws_restarts=0
last_ws_pid=""
uptime_sec=0
have_uptime=0
wall_clock_untrusted=0
max_wall_step=$((POLL_SEC + 30))

while :; do
    if mono_up="$(get_monotonic_uptime_seconds)"; then
        uptime_sec="$mono_up"
        have_uptime=1
    elif [ "$wall_clock_untrusted" -eq 1 ]; then
        uptime_sec=$((uptime_sec + POLL_SEC))
    else
        wall_rc=0
        wall_up="$(get_wall_uptime_seconds)" || wall_rc=$?
        if [ "$wall_rc" -eq 0 ]; then
            if [ "$have_uptime" -eq 0 ]; then
                uptime_sec="$wall_up"
                have_uptime=1
            elif [ "$wall_up" -lt "$uptime_sec" ] || [ $((wall_up - uptime_sec)) -gt "$max_wall_step" ]; then
                prev_uptime="$uptime_sec"
                wall_clock_untrusted=1
                uptime_sec=$((prev_uptime + POLL_SEC))
                log_msg "detected wall-clock jump (prev=${prev_uptime}s raw=${wall_up}s); switching to monotonic loop timer"
            else
                uptime_sec="$wall_up"
            fi
        elif [ "$wall_rc" -eq 2 ]; then
            wall_clock_untrusted=1
            if [ "$have_uptime" -eq 0 ]; then
                uptime_sec=0
                have_uptime=1
            else
                uptime_sec=$((uptime_sec + POLL_SEC))
            fi
            log_msg "detected RTC epoch jump in kern.boottime/date; using monotonic loop timer (uptime=${uptime_sec}s)"
        else
            if [ "$have_uptime" -eq 0 ]; then
                uptime_sec=0
                have_uptime=1
            else
                uptime_sec=$((uptime_sec + POLL_SEC))
            fi
        fi
    fi
    ws_pid="$(get_windowserver_pid)"

    if [ -z "$ws_pid" ]; then
        if [ "$ws_was_alive" -eq 1 ]; then
            ws_restarts=$((ws_restarts + 1))
            ws_was_alive=0
            stable_elapsed=0
            log_msg "WindowServer exited (was pid=${last_ws_pid}; restarts=${ws_restarts}/${MAX_WS_RESTARTS}); resetting stability window"
            if [ "$ws_restarts" -ge "$MAX_WS_RESTARTS" ]; then
                msg="WindowServer crash-loop detected (restarts=${ws_restarts}); refusing to clear boot-guard attempts"
                log_msg "$msg"
                log_console "$msg"
                exit 1
            fi
        fi
    else
        if [ "$ws_was_alive" -eq 1 ]; then
            if [ "$ws_pid" != "$last_ws_pid" ]; then
                ws_restarts=$((ws_restarts + 1))
                stable_elapsed=0
                log_msg "WindowServer PID changed (${last_ws_pid} -> ${ws_pid}; restarts=${ws_restarts}/${MAX_WS_RESTARTS}); resetting stability window"
                if [ "$ws_restarts" -ge "$MAX_WS_RESTARTS" ]; then
                    msg="WindowServer crash-loop detected (restarts=${ws_restarts}); refusing to clear boot-guard attempts"
                    log_msg "$msg"
                    log_console "$msg"
                    exit 1
                fi
            else
                stable_elapsed=$((stable_elapsed + POLL_SEC))
            fi
        else
            ws_was_alive=1
            stable_elapsed=0
            log_msg "observed WindowServer pid=${ws_pid} (uptime=${uptime_sec}s)"
        fi
        last_ws_pid="$ws_pid"
    fi

    if [ "$ws_was_alive" -eq 1 ] && [ "$uptime_sec" -ge "$MIN_UPTIME" ] && [ "$stable_elapsed" -ge "$STABLE_WINDOW" ]; then
        break
    fi

    if [ "$elapsed" -ge "$TIMEOUT_SEC" ]; then
        msg="timed out after ${elapsed}s waiting for healthy desktop (uptime=${uptime_sec}s stable=${stable_elapsed}s ws_pid=${last_ws_pid:-none}); refusing to clear boot-guard attempts"
        log_msg "$msg"
        log_console "$msg"
        exit 1
    fi

    "$SLEEP_BIN" "$POLL_SEC"
    elapsed=$((elapsed + POLL_SEC))
done

attempt=1
cleared=0
while [ "$attempt" -le "$MAX_CLEAR_RETRIES" ]; do
    cur_ws_pid="$(get_windowserver_pid)"
    if [ -z "$cur_ws_pid" ] || [ "$cur_ws_pid" != "$last_ws_pid" ]; then
        msg="WindowServer became unstable before clear-attempts (expected pid=${last_ws_pid}, saw ${cur_ws_pid:-none}); refusing to clear boot-guard attempts"
        log_msg "$msg"
        log_console "$msg"
        exit 1
    fi

    if out="$("$BOOT_SWITCH" clear-attempts 2>&1)"; then
        cleared=1
        break
    else
        rc=$?
        log_msg "boot-switch clear-attempts failed (attempt ${attempt}/${MAX_CLEAR_RETRIES}, rc=${rc}): ${out}"
    fi

    if [ "$attempt" -lt "$MAX_CLEAR_RETRIES" ]; then
        "$SLEEP_BIN" "$RETRY_DELAY"
    fi
    attempt=$((attempt + 1))
done

if [ "$cleared" -ne 1 ]; then
    msg="failed to clear macos_nvram boot-guard attempts after ${MAX_CLEAR_RETRIES} attempt(s)"
    log_msg "$msg"
    log_console "$msg"
    exit 1
fi

marker_dir="$(dirname "$MARKER")"
if mkdir -p "$marker_dir" 2>/dev/null; then
    marker_tmp="${MARKER}.tmp.$$"
    if printf 'uptime=%s stable=%s ws_pid=%s\n' "$uptime_sec" "$stable_elapsed" "$last_ws_pid" > "$marker_tmp" 2>/dev/null; then
        chmod 0644 "$marker_tmp" 2>/dev/null || true
        mv -f "$marker_tmp" "$MARKER" 2>/dev/null || rm -f "$marker_tmp" 2>/dev/null || true
    else
        rm -f "$marker_tmp" 2>/dev/null || true
    fi
fi

msg="cleared macos_nvram boot-guard attempts (uptime=${uptime_sec}s stable=${stable_elapsed}s ws_pid=${last_ws_pid})"
log_msg "$msg"
log_console "$msg"
exit 0
