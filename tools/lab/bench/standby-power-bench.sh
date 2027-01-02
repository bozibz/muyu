#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Pure POSIX /bin/sh unplugged (ac=0) standby power benchmark for Xiaomi Pad 7 Pro (muyu).
# Uses ONLY built-in macOS tools (sysctl, ioreg, date, sleep, awk, sed, grep, cat, shasum,
# pmset, uptime). Zero python3 / strings / git / clang dependencies.
#
# Designed to run detached on the tablet across screen-off s2idle windows where Wi-Fi drops:
#   nohup sh /tmp/standby-power-bench.sh --duration-sec 300 --delay-sec 15 \
#     --out /tmp/standby-300s.log </dev/null >/dev/null 2>&1 &
set -eu

SYSCTL_CMD="${BENCH_SYSCTL_CMD:-sysctl}"
IOREG_CMD="${BENCH_IOREG_CMD:-ioreg}"
DATE_CMD="${BENCH_DATE_CMD:-date}"
SLEEP_CMD_BIN="${BENCH_SLEEP_CMD:-sleep}"
UPTIME_CMD="${BENCH_UPTIME_CMD:-uptime}"
PMSET_CMD="${BENCH_PMSET_CMD:-pmset}"
PGREP_CMD="${BENCH_PGREP_CMD:-pgrep}"
SHASUM_CMD="${BENCH_SHASUM_CMD:-shasum}"

DELAY_SEC=0
DURATION_SEC=300
POLL_SEC=10
OUT_FILE=""
CHECK_ONLY=0
TRIGGER_CMD=""
AUTO_SLEEP=0
WAKE_ON_JUMP=0
JUMP_MARGIN_SEC=15

usage() {
    cat <<'EOF'
Usage: standby-power-bench.sh [options]
  --duration-sec N   Target standby window in wall seconds [default: 300]
  --delay-sec N      Wait N seconds before pre-sleep snapshot (unplug USB) [default: 0]
  --poll-sec N       Wake detection poll interval in seconds (0 = single sleep) [default: 10]
  --out FILE         Append snapshots and report to FILE [default: stdout]
  --sleep-cmd CMD    Optional command to trigger sleep after pre-sleep snapshot
  --auto-sleep       Trigger 'pmset sleepnow' after pre-sleep snapshot (requires root)
  --wake-on-jump     Stop waiting early if wall clock jumps > poll-sec + 15 s (wake detected)
  --check-only       Capture one snapshot, print parsed fields, and exit without sleeping
  --help, -h         Show this help

Power estimates require the opt-in muyu-standby-gauge=1 port readings.
The reported interval includes time awake. For one bounded suspend and a
recorded pair of charge counters use sleep-window.sh --standby-seconds.
EOF
}

is_nonneg_int() {
    case "$1" in
        ''|*[!0-9]*) return 1 ;;
        *) return 0 ;;
    esac
}

is_pos_int() {
    is_nonneg_int "$1" && [ "$1" -gt 0 ]
}

while [ $# -gt 0 ]; do
    case "$1" in
        --duration-sec)
            [ $# -ge 2 ] || { echo "ERROR: --duration-sec requires a value" >&2; exit 2; }
            DURATION_SEC="$2"; shift 2 ;;
        --delay-sec)
            [ $# -ge 2 ] || { echo "ERROR: --delay-sec requires a value" >&2; exit 2; }
            DELAY_SEC="$2"; shift 2 ;;
        --poll-sec)
            [ $# -ge 2 ] || { echo "ERROR: --poll-sec requires a value" >&2; exit 2; }
            POLL_SEC="$2"; shift 2 ;;
        --out)
            [ $# -ge 2 ] || { echo "ERROR: --out requires a value" >&2; exit 2; }
            OUT_FILE="$2"; shift 2 ;;
        --sleep-cmd)
            [ $# -ge 2 ] || { echo "ERROR: --sleep-cmd requires a value" >&2; exit 2; }
            TRIGGER_CMD="$2"; shift 2 ;;
        --auto-sleep)
            AUTO_SLEEP=1; shift ;;
        --wake-on-jump)
            WAKE_ON_JUMP=1; shift ;;
        --check-only)
            CHECK_ONLY=1; shift ;;
        --help|-h)
            usage; exit 0 ;;
        *)
            echo "ERROR: unknown option: $1" >&2
            usage >&2
            exit 2 ;;
    esac
done

is_pos_int "$DURATION_SEC" || { echo "ERROR: --duration-sec must be > 0" >&2; exit 2; }
is_nonneg_int "$DELAY_SEC" || { echo "ERROR: --delay-sec must be >= 0" >&2; exit 2; }
is_nonneg_int "$POLL_SEC" || { echo "ERROR: --poll-sec must be >= 0" >&2; exit 2; }

if [ -n "$OUT_FILE" ]; then
    out_dir="$(dirname "$OUT_FILE")"
    if [ ! -d "$out_dir" ]; then
        mkdir -p "$out_dir"
    fi
fi

emit() {
    if [ -n "$OUT_FILE" ]; then
        printf '%s\n' "$1" >> "$OUT_FILE"
    else
        printf '%s\n' "$1"
    fi
}

flatten_line() {
    awk '{
        if (NR > 1) printf " ";
        printf "%s", $0;
    } END { printf "\n"; }' | sed 's/[[:space:]]*$//'
}

read_sysctl() {
    val="$($SYSCTL_CMD -n "$1" 2>/dev/null | flatten_line || true)"
    if [ -n "$val" ]; then
        printf '%s' "$val"
    else
        printf 'N/A'
    fi
}

read_ws_pid() {
    pid=""
    if command -v "$PGREP_CMD" >/dev/null 2>&1; then
        pid="$($PGREP_CMD -x WindowServer 2>/dev/null | awk 'NR==1{print $1}' || true)"
    fi
    if [ -z "$pid" ]; then
        printf 'missing'
    else
        printf '%s' "$pid"
    fi
}

# Extract top-level scalar property from ioreg -rc AppleSmartBattery text.
# Handles: "Key" = 1234, "Key" = -567, "Key" = Yes, "Key" = No.
# Avoids matching nested BatteryData keys unless allow_nested=1.
batt_prop() {
    raw="$1"
    key="$2"
    allow_nested="${3:-0}"
    printf '%s\n' "$raw" | awk -v key="\"$key\"" -v nested="$allow_nested" '
        BEGIN { depth = 0; found = 0; }
        {
            line = $0;
            if (nested == 0 && depth == 1 && index(line, key " = ") > 0) {
                pos = index(line, key " = ");
                val = substr(line, pos + length(key) + 3);
                gsub(/^[[:space:]]+|[[:space:]]+$/, "", val);
                gsub(/,$/, "", val);
                gsub(/^"|"$/, "", val);
                print val;
                found = 1;
                exit;
            }
            if (nested == 1 && index(line, key " = ") > 0) {
                pos = index(line, key " = ");
                val = substr(line, pos + length(key) + 3);
                gsub(/^[[:space:]]+|[[:space:]]+$/, "", val);
                gsub(/,$/, "", val);
                gsub(/^"|"$/, "", val);
                print val;
                found = 1;
                exit;
            }
            # Track brace nesting after stripping string literals loosely
            for (i = 1; i <= length(line); i++) {
                c = substr(line, i, 1);
                if (c == "{") depth++;
                else if (c == "}" && depth > 0) depth--;
            }
        }
        END { if (!found) print "N/A"; }
    '
}

# Extract PowerTelemetryData dict as a compact single line.
batt_telemetry_line() {
    raw="$1"
    printf '%s\n' "$raw" | awk '
        BEGIN { in_tel = 0; out = ""; }
        /"PowerTelemetryData"[[:space:]]*=[[:space:]]*\{/ {
            in_tel = 1;
            if (index($0, "}") > 0) {
                sub(/.*\{/, "", $0);
                sub(/\}.*/, "", $0);
                gsub(/[[:space:]]+/, " ", $0);
                gsub(/^[ ]+|[ ]+$/, "", $0);
                out = $0;
                in_tel = 0;
            }
            next;
        }
        in_tel {
            if (index($0, "}") > 0) {
                sub(/\}.*/, "", $0);
                gsub(/^[[:space:]]+|[[:space:]]+$/, "", $0);
                if (length($0) > 0) out = (out == "" ? $0 : out "; " $0);
                in_tel = 0;
            } else {
                line = $0;
                gsub(/^[[:space:]]+|[[:space:]]+$/, "", line);
                gsub(/"/, "", line);
                gsub(/ = /, "=", line);
                gsub(/,$/, "", line);
                if (length(line) > 0) out = (out == "" ? line : out " " line);
            }
        }
        END {
            if (out == "") print "N/A";
            else print out;
        }
    '
}

# Parse a machdep.piano_sleep string into key=value tokens on stdout.
# Handles the exact kernel format from piano_pm.c:
#   suspends <N> (aborted <N>)
#   wfi=<N> pc=<N> rail-pc=<N> l3-off=<N> cx-ret=<N>(...) llcc-off=<N>(...)
#   smem ... apss <C>/<S.MS>s[*] ... adsp <C>/<S.MS>s[*]
#   rpmh aosd <C> entries <S.MS> s, cxsd <C> entries <S.MS> s, ddr <C> entries <S.MS> s
#   pdc v0x... rtc:<N> foreign:<N>
parse_piano_sleep() {
    printf '%s\n' "$1" | awk '
        function grab_re(s, re, pre_len, post_trim,    val) {
            if (match(s, re)) {
                val = substr(s, RSTART + pre_len, RLENGTH - pre_len - post_trim);
                return val;
            }
            return "N/A";
        }
        function grab_smem(s, name,    smem_s, re, tok, sl) {
            smem_s = s;
            if (match(s, /smem [^;]*/)) {
                smem_s = substr(s, RSTART, RLENGTH);
            }
            re = "(^|[ ;])" name " [0-9]+/[0-9.]+s";
            if (match(smem_s, re)) {
                tok = substr(smem_s, RSTART, RLENGTH);
                if (match(tok, /[0-9]+\/[0-9.]+s$/)) {
                    sl = substr(tok, RSTART, RLENGTH - 1);
                    return sl;
                }
            }
            return "N/A";
        }
        function grab_rpmh_cnt(s, name,    re, tok) {
            re = name " [0-9]+ entries";
            if (match(s, re)) {
                tok = substr(s, RSTART, RLENGTH);
                if (match(tok, /[0-9]+/)) return substr(tok, RSTART, RLENGTH);
            }
            return "N/A";
        }
        function grab_rpmh_s(s, name,    re, tok) {
            re = name " [0-9]+ entries [0-9.]+ s";
            if (match(s, re)) {
                tok = substr(s, RSTART, RLENGTH);
                if (match(tok, /[0-9.]+ s$/)) return substr(tok, RSTART, RLENGTH - 2);
            }
            return "N/A";
        }
        {
            line = $0;
            susp = grab_re(line, "suspends [0-9]+", 9, 0);
            abrt = grab_re(line, "\\(aborted [0-9]+\\)", 9, 1);
            l3   = grab_re(line, "l3-off=[0-9]+", 7, 0);
            cxr  = grab_re(line, "cx-ret=[0-9]+", 7, 0);
            llcc = grab_re(line, "llcc-off=[0-9]+", 9, 0);
            rpc  = grab_re(line, "rail-pc=[0-9]+", 8, 0);
            pc   = grab_re(line, "(^|[ ;])pc=[0-9]+", 0, 0);
            if (pc != "N/A") {
                if (match(pc, /[0-9]+/)) pc = substr(pc, RSTART, RLENGTH);
            }
            wfi  = grab_re(line, "wfi=[0-9]+", 4, 0);

            apss_pair = grab_smem(line, "apss");
            apss_c = "N/A"; apss_s = "N/A";
            if (apss_pair != "N/A") {
                split(apss_pair, a, "/"); apss_c = a[1]; apss_s = a[2];
            }
            adsp_pair = grab_smem(line, "adsp");
            adsp_c = "N/A"; adsp_s = "N/A";
            if (adsp_pair != "N/A") {
                split(adsp_pair, d, "/"); adsp_c = d[1]; adsp_s = d[2];
            }

            aosd_c = grab_rpmh_cnt(line, "aosd");
            aosd_s = grab_rpmh_s(line, "aosd");
            cxsd_c = grab_rpmh_cnt(line, "cxsd");
            cxsd_s = grab_rpmh_s(line, "cxsd");
            ddr_c  = grab_rpmh_cnt(line, "ddr");
            ddr_s  = grab_rpmh_s(line, "ddr");
            # The kernel prints zeroes for absent records and a dash in the offset list.
            if (match(line, /\[@[^]]+\]/)) {
                offsets = substr(line, RSTART + 2, RLENGTH - 3);
                split(offsets, loc, "/");
                if (loc[1] !~ /^0x[[:xdigit:]]+$/) aosd_c = aosd_s = "N/A";
                if (loc[2] !~ /^0x[[:xdigit:]]+$/) cxsd_c = cxsd_s = "N/A";
                if (loc[3] !~ /^0x[[:xdigit:]]+$/) ddr_c = ddr_s = "N/A";
            }

            asleep = grab_re(line, "total [0-9]+ ms", 6, 3);
            pon = grab_re(line, "pon:[0-9]+", 4, 0);
            feeds = grab_re(line, "rtc_feeds:[0-9]+", 10, 0);
            cancelled = grab_re(line, "cancelled [0-9]+", 10, 0);
            printf "sleep_ms=%s pon=%s feeds=%s cancelled=%s ", asleep, pon, feeds, cancelled;
            rescue = grab_re(line, "rescue:[0-9]+", 7, 0);
            wake = grab_re(line, "last [0-9]+ ms by [a-zA-Z0-9_-]+", 0, 0);
            sub(/^last [0-9]+ ms by /, "", wake);
            rtc     = grab_re(line, "rtc:[0-9]+", 4, 0);
            foreign = grab_re(line, "foreign:[0-9]+", 8, 0);

            printf "susp=%s abrt=%s wfi=%s pc=%s rail_pc=%s l3_off=%s cx_ret=%s llcc_off=%s ", susp, abrt, wfi, pc, rpc, l3, cxr, llcc;
            printf "apss_c=%s apss_s=%s adsp_c=%s adsp_s=%s ", apss_c, apss_s, adsp_c, adsp_s;
            printf "aosd_c=%s aosd_s=%s cxsd_c=%s cxsd_s=%s ddr_c=%s ddr_s=%s ", aosd_c, aosd_s, cxsd_c, cxsd_s, ddr_c, ddr_s;
            printf "rtc=%s foreign=%s pon_rescue=%s last_wake=%s\n", rtc, foreign, rescue, wake;
        }
    '
}

kv_get() {
    kv_str="$1"
    kv_key="$2"
    printf '%s\n' "$kv_str" | awk -v k="$kv_key=" '{
        for (i = 1; i <= NF; i++) {
            if (index($i, k) == 1) {
                print substr($i, length(k) + 1);
                exit;
            }
        }
        print "N/A";
    }'
}

gauge_port() {
    # Power source and physical cable state are independent for USB-PD.
    printf '%s\n' "$1" | awk '
        /"MuyuStandbyGauge" = / && match($0, /"NowPort"=[0-3][,}]/) {
            role = substr($0, RSTART + RLENGTH - 2, 1)
            seen++
        }
        END {print (seen == 1 ? role : "N/A")}'
}

instant_ma() {
    # IORegistry can format a negative OSNumber as unsigned 64-bit decimal.
    # Subtract the common high digits as text before doing arithmetic in awk.
    printf '%s\n' "$1" | awk '{
        if ($0 !~ /^-?[0-9]+$/) { print "N/A"; exit }
        n = $0
        base = "18446744073709551616"
        if (length(n) == 20 && substr(n,1,14) == substr(base,1,14))
            n = substr(n,15) - substr(base,15)
        if (n < -100000 || n > 100000) print "N/A"; else printf "%.0f\n", n
    }'
}

take_snapshot() {
    tag="$1"
    s_iso="$($DATE_CMD -u '+%Y-%m-%dT%H:%M:%SZ')"
    s_ep="$($DATE_CMD -u '+%s')"
    s_up="$($UPTIME_CMD 2>/dev/null | flatten_line || printf 'N/A')"
    s_bt="$(read_sysctl kern.boottime)"
    s_ws="$(read_ws_pid)"
    s_th="$(read_sysctl machdep.muyu_thermal)"
    s_ps="$(read_sysctl machdep.piano_sleep)"
    s_batt_raw="$($IOREG_CMD -rc AppleSmartBattery -w0 2>/dev/null || true)"

    s_raw_mah="$(batt_prop "$s_batt_raw" AppleRawCurrentCapacity 0)"
    s_pct="$(batt_prop "$s_batt_raw" CurrentCapacity 0)"
    s_fcc="$(batt_prop "$s_batt_raw" FullChargeCapacity 0)"
    if [ "$s_fcc" = "N/A" ]; then
        s_fcc="$(batt_prop "$s_batt_raw" AppleRawMaxCapacity 0)"
    fi
    if [ "$s_fcc" = "N/A" ]; then
        s_fcc="$(batt_prop "$s_batt_raw" FullChargeCapacity 1)"
    fi
    s_design="$(batt_prop "$s_batt_raw" DesignCapacity 0)"
    s_volt="$(batt_prop "$s_batt_raw" Voltage 0)"
    s_amp="$(instant_ma "$(batt_prop "$s_batt_raw" InstantAmperage 0)")"
    s_ext="$(batt_prop "$s_batt_raw" ExternalConnected 0)"
    s_raw_ext="$(batt_prop "$s_batt_raw" AppleRawExternalConnected 0)"
    s_port="$(gauge_port "$s_batt_raw")"
    s_valid="$(batt_prop "$s_batt_raw" TelemetryValid 0)"
    s_update="$(batt_prop "$s_batt_raw" UpdateTime 0)"
    s_chg="$(batt_prop "$s_batt_raw" IsCharging 0)"
    s_temp="$(batt_prop "$s_batt_raw" Temperature 0)"
    s_dpu="$($IOREG_CMD -rc PianoDpu -w0 2>/dev/null || true)"
    s_mm0="$($IOREG_CMD -rc MuyuThermal -w0 2>/dev/null || true)"
    s_tel="$(batt_telemetry_line "$s_batt_raw")"
    s_ps_kv="$(parse_piano_sleep "$s_ps")"

    emit "[$tag] ts_utc=$s_iso ts_epoch=$s_ep"
    emit "[$tag] uptime=$s_up"
    emit "[$tag] kern.boottime=$s_bt"
    emit "[$tag] WindowServer_pid=$s_ws"
    emit "[$tag] battery raw_mAh=$s_raw_mah pct=$s_pct full_mAh=$s_fcc design_mAh=$s_design voltage_mV=$s_volt instant_mA=$s_amp external=$s_ext charging=$s_chg temp_cC=$s_temp"
    emit "[$tag] gauge raw_external=$s_raw_ext port=$s_port valid=$s_valid updated=$s_update"
    emit "[$tag] PowerTelemetryData={$s_tel}"
    emit "[$tag] machdep.muyu_thermal=$s_th"
    emit "[$tag] phase=$(batt_prop "$s_dpu" muyu-display-phase 1) depth=$(batt_prop "$s_dpu" muyu-display-depth 1) restored=$(batt_prop "$s_dpu" muyu-display-restored 1) failure=$(batt_prop "$s_dpu" muyu-display-failure 1)"
    emit "[$tag] panel=$(batt_prop "$s_dpu" piano-dpu-panel 1) scanout=$(batt_prop "$s_dpu" piano-display-scanout 1) cold_sleeps=$(batt_prop "$s_dpu" piano-dpu-cold-sleeps 1) cold_wakes=$(batt_prop "$s_dpu" piano-dpu-cold-wakes 1) frame_stalls=$(batt_prop "$s_dpu" piano-dpu-frame-stalls 1) late_wakes=$(batt_prop "$s_dpu" piano-dpu-late-wakes 1)"
    emit "[$tag] mm0_word=$(batt_prop "$s_mm0" Mm0VoteWord 1) mm0_rc=$(batt_prop "$s_mm0" Mm0VoteResult 1) cold_reason=$(batt_prop "$s_dpu" piano-dpu-cold-fail-reason 1)"
    emit "[$tag] machdep.sm8750_policy=$(read_sysctl machdep.sm8750_policy)"
    emit "[$tag] machdep.piano_sleep=$s_ps"
    emit "[$tag] piano_sleep_parsed=$s_ps_kv"

    # Store globals for summary calculation (avoid subshell loss)
    SNAP_EP="$s_ep"
    SNAP_ISO="$s_iso"
    SNAP_BT="$s_bt"
    SNAP_WS="$s_ws"
    SNAP_RAW_MAH="$s_raw_mah"
    SNAP_PCT="$s_pct"
    SNAP_FCC="$s_fcc"
    SNAP_VOLT="$s_volt"
    SNAP_EXT="$s_ext"
    SNAP_RAW_EXT="$s_raw_ext"
    SNAP_PORT="$s_port"
    SNAP_VALID="$s_valid"
    SNAP_UPDATE="$s_update"
    SNAP_CHG="$s_chg"
    SNAP_PS_KV="$s_ps_kv"
}

delta_num() {
    awk -v a="$1" -v b="$2" -v fmt="$3" '
        function isnum(x) { return (x ~ /^-?[0-9]+(\.[0-9]+)?$/); }
        BEGIN {
            if (isnum(a) && isnum(b)) printf fmt "\n", (b + 0) - (a + 0);
            else print "N/A";
        }
    '
}

sleep_delta() {
    delta_num "$(kv_get "$PRE_PS_KV" "$1")" "$(kv_get "$POST_PS_KV" "$1")" "%.0f"
}

# RPMh counters include awake time. Report window residency and the actual
# suspend fraction separately. A reboot or an idle-only window cannot qualify.
window_pct() {
    awk -v sec="$1" -v scale="$2" -v dt="$elapsed_s" -v slept="$d_sleep" -v boot="$bt_changed" '
        BEGIN {
            if (boot != "no" || dt <= 0 || slept !~ /^[0-9]+$/ || slept <= 0 ||
                sec !~ /^[0-9]+([.][0-9]+)?$/ || sec > scale * (dt + 1)) print "N/A";
            else printf "%.2f%%\n", sec * 100 / (scale * dt);
        }'
}

compute_summary() {
    elapsed_s=$((POST_EP - PRE_EP))
    bt_changed="no"
    [ "$PRE_BT" != "$POST_BT" ] && bt_changed="yes"
    if [ "$PRE_BT" = "N/A" ] || [ "$POST_BT" = "N/A" ]; then bt_changed=unknown; fi
    ws_unchanged="no"
    if [ "$PRE_WS" = "missing" ] || [ "$POST_WS" = "missing" ]; then
        ws_unchanged="missing"
    elif [ "$PRE_WS" = "$POST_WS" ]; then
        ws_unchanged="yes"
    fi

    unplugged_ok="yes"
    for flag in "$PRE_EXT" "$POST_EXT" "$PRE_RAW_EXT" "$POST_RAW_EXT" "$PRE_CHG" "$POST_CHG"; do
        case "$flag" in
            No|no|false|FALSE|0) ;;
            Yes|yes|true|TRUE|1) unplugged_ok="NO" ;;
            *) if [ "$unplugged_ok" = yes ]; then unplugged_ok=unknown; fi ;;
        esac
    done

    for port in "$PRE_PORT" "$POST_PORT"; do
        case "$port" in
            1) ;;
            2|3) unplugged_ok="NO" ;;
            *) if [ "$unplugged_ok" = yes ]; then unplugged_ok=unknown; fi ;;
        esac
    done

    d_susp="$(delta_num "$(kv_get "$PRE_PS_KV" susp)" "$(kv_get "$POST_PS_KV" susp)" "%.0f")"
    d_abrt="$(delta_num "$(kv_get "$PRE_PS_KV" abrt)" "$(kv_get "$POST_PS_KV" abrt)" "%.0f")"
    d_llcc="$(delta_num "$(kv_get "$PRE_PS_KV" llcc_off)" "$(kv_get "$POST_PS_KV" llcc_off)" "%.0f")"
    d_cxr="$(delta_num "$(kv_get "$PRE_PS_KV" cx_ret)" "$(kv_get "$POST_PS_KV" cx_ret)" "%.0f")"
    d_l3="$(delta_num "$(kv_get "$PRE_PS_KV" l3_off)" "$(kv_get "$POST_PS_KV" l3_off)" "%.0f")"
    d_apss_c="$(delta_num "$(kv_get "$PRE_PS_KV" apss_c)" "$(kv_get "$POST_PS_KV" apss_c)" "%.0f")"
    d_apss_s="$(delta_num "$(kv_get "$PRE_PS_KV" apss_s)" "$(kv_get "$POST_PS_KV" apss_s)" "%.3f")"
    d_adsp_c="$(delta_num "$(kv_get "$PRE_PS_KV" adsp_c)" "$(kv_get "$POST_PS_KV" adsp_c)" "%.0f")"
    d_adsp_s="$(delta_num "$(kv_get "$PRE_PS_KV" adsp_s)" "$(kv_get "$POST_PS_KV" adsp_s)" "%.3f")"
    d_aosd_c="$(delta_num "$(kv_get "$PRE_PS_KV" aosd_c)" "$(kv_get "$POST_PS_KV" aosd_c)" "%.0f")"
    d_aosd_s="$(delta_num "$(kv_get "$PRE_PS_KV" aosd_s)" "$(kv_get "$POST_PS_KV" aosd_s)" "%.3f")"
    d_cxsd_c="$(delta_num "$(kv_get "$PRE_PS_KV" cxsd_c)" "$(kv_get "$POST_PS_KV" cxsd_c)" "%.0f")"
    d_cxsd_s="$(delta_num "$(kv_get "$PRE_PS_KV" cxsd_s)" "$(kv_get "$POST_PS_KV" cxsd_s)" "%.3f")"
    d_ddr_c="$(delta_num "$(kv_get "$PRE_PS_KV" ddr_c)" "$(kv_get "$POST_PS_KV" ddr_c)" "%.0f")"
    d_ddr_s="$(delta_num "$(kv_get "$PRE_PS_KV" ddr_s)" "$(kv_get "$POST_PS_KV" ddr_s)" "%.3f")"
    d_sleep="$(sleep_delta sleep_ms)"
    d_pon="$(sleep_delta pon)"
    d_feeds="$(sleep_delta feeds)"
    d_cancelled="$(sleep_delta cancelled)"
    d_rescue="$(delta_num "$(kv_get "$PRE_PS_KV" pon_rescue)" "$(kv_get "$POST_PS_KV" pon_rescue)" "%.0f")"
    d_rtc="$(delta_num "$(kv_get "$PRE_PS_KV" rtc)" "$(kv_get "$POST_PS_KV" rtc)" "%.0f")"
    d_for="$(delta_num "$(kv_get "$PRE_PS_KV" foreign)" "$(kv_get "$POST_PS_KV" foreign)" "%.0f")"

    pwr_line="$(awk \
        -v dt="$elapsed_s" \
        -v battery="$unplugged_ok" -v boot="$bt_changed" -v ws="$ws_unchanged" \
        -v valid0="$PRE_VALID" -v valid1="$POST_VALID" \
        -v t0="$PRE_EP" -v t1="$POST_EP" -v u0="$PRE_UPDATE" -v u1="$POST_UPDATE" \
        -v slept="$d_sleep" -v suspends="$d_susp" -v aborted="$d_abrt" \
        -v mah0="$PRE_RAW_MAH" -v mah1="$POST_RAW_MAH" \
        -v pct0="$PRE_PCT" -v pct1="$POST_PCT" \
        -v fcc="$PRE_FCC" \
        -v v0="$PRE_VOLT" -v v1="$POST_VOLT" \
        -v apss_s="$d_apss_s" -v adsp_s="$d_adsp_s" \
        '
        function isnum(x) { return (x ~ /^-?[0-9]+(\.[0-9]+)?$/); }
        BEGIN {
            eh = (dt > 0) ? (dt / 3600.0) : 0.0;
            dmah = (isnum(mah0) && isnum(mah1)) ? (mah0 - mah1) : "N/A";
            dpct = (isnum(pct0) && isnum(pct1)) ? (pct0 - pct1) : "N/A";
            avgv = (isnum(v0) && isnum(v1)) ? ((v0 + v1) / 2.0) : "N/A";
            # Only gauge update timestamps bound the measured discharge.
            # A short flat window cannot establish zero standby current.
            span = u1 - u0;
            valid = (battery == "yes" && boot == "no" && ws == "yes" &&
                     valid0 == "Yes" && valid1 == "Yes" && dt > 0 && span > 0 &&
                     isnum(u0) && isnum(u1) && t0-u0 >= -1 && t0-u0 <= 7 &&
                     t1-u1 >= -1 && t1-u1 <= 7 &&
                     isnum(suspends) && suspends > 0 && aborted == "0" &&
                     isnum(slept) && slept > 0 && slept <= 1000*(dt+1) &&
                     isnum(dmah) && dmah > 0 && mah1 >= 0 && mah0 <= 25000 &&
                     isnum(avgv) && v0 >= 2500 && v0 <= 4800 && v1 >= 2500 && v1 <= 4800);
            mw = valid ? (dmah * avgv / span * 3.6) : "N/A";
            pph = (valid && isnum(dpct) && dpct > 0) ? (dpct / span * 3600.0) : "N/A";
            rpph = (valid && isnum(fcc) && fcc > 0) ? ((dmah / fcc) * 100.0 / span * 3600.0) : "N/A";
            apss_pct = (dt > 0 && isnum(apss_s)) ? (apss_s / dt * 100.0) : "N/A";
            adsp_pct = (dt > 0 && isnum(adsp_s)) ? (adsp_s / dt * 100.0) : "N/A";

            printf "elapsed_s=%d elapsed_h=%.4f ", dt, eh;
            if (valid) printf "gauge_s=%d ", span; else printf "gauge_s=N/A ";
            if (isnum(dmah)) printf "delta_mAh=%.0f ", dmah; else printf "delta_mAh=N/A ";
            if (isnum(dpct)) printf "delta_pct=%.0f ", dpct; else printf "delta_pct=N/A ";
            if (isnum(avgv)) printf "avg_V_mV=%.1f ", avgv; else printf "avg_V_mV=N/A ";
            if (isnum(mw)) printf "avg_mW=%.1f ", mw; else printf "avg_mW=N/A ";
            if (isnum(pph)) printf "pct_per_hr=%.3f ", pph; else printf "pct_per_hr=N/A ";
            if (isnum(rpph)) printf "raw_pct_per_hr=%.3f ", rpph; else printf "raw_pct_per_hr=N/A ";
            if (isnum(apss_pct)) printf "apss_pct=%.2f%% ", apss_pct; else printf "apss_pct=N/A ";
            if (isnum(adsp_pct)) printf "adsp_pct=%.2f%%\n", adsp_pct; else printf "adsp_pct=N/A\n";
        }
    ')"

    emit "=== standby-power-bench summary ==="
    emit "[summary] window_utc=${PRE_ISO} -> ${POST_ISO} wake_reason=${WAKE_DETECTED}"
    emit "[summary] power $pwr_line"
    emit "[summary] averages cover the gauge interval including awake overhead"
    emit "[summary] battery_check pure_battery=$unplugged_ok (pre ext=$PRE_EXT chg=$PRE_CHG, post ext=$POST_EXT chg=$POST_CHG)"
    emit "[summary] s2idle delta_suspends=$d_susp delta_aborted=$d_abrt delta_llcc_off=$d_llcc delta_cx_ret=$d_cxr delta_l3_off=$d_l3"
    emit "[summary] smem delta_apss=${d_apss_c}/${d_apss_s}s delta_adsp=${d_adsp_c}/${d_adsp_s}s"
    emit "[summary] rpmh delta_aosd=${d_aosd_c}/${d_aosd_s}s delta_cxsd=${d_cxsd_c}/${d_cxsd_s}s delta_ddr=${d_ddr_c}/${d_ddr_s}s"
    emit "[summary] window_residency sleep_ms=$d_sleep sleep=$(window_pct "$d_sleep" 1000) aosd=$(window_pct "$d_aosd_s" 1) cxsd=$(window_pct "$d_cxsd_s" 1) ddr=$(window_pct "$d_ddr_s" 1)"
    emit "[summary] handoff delta_pon=$d_pon delta_rtc_feeds=$d_feeds delta_cancelled=$d_cancelled"
    emit "[summary] kernel last_wake=$(kv_get "$POST_PS_KV" last_wake) delta_pon_rescue=$d_rescue"
    emit "[summary] pdc delta_rtc=$d_rtc delta_foreign=$d_for"
    emit "[summary] health boottime_changed=$bt_changed ws_pid_unchanged=$ws_unchanged (pre=$PRE_WS post=$POST_WS)"
    if [ "$unplugged_ok" != "yes" ]; then
        emit "[summary] WARNING: External power, charging or unknown battery state. Power estimate withheld."
    fi
    if [ "$bt_changed" != "no" ]; then
        emit "[summary] WARNING: kern.boottime changed during window (reboot/reset occurred)!"
    fi
    if [ "$ws_unchanged" != "yes" ]; then
        emit "[summary] WARNING: WindowServer PID changed or missing ($PRE_WS -> $POST_WS)!"
    fi
}

SELF_SHA="N/A"
if [ -f "$0" ] && command -v "$SHASUM_CMD" >/dev/null 2>&1; then
    SELF_SHA="$($SHASUM_CMD -a 256 "$0" 2>/dev/null | awk '{print $1}' || printf 'N/A')"
fi

emit "=== standby-power-bench start duration=${DURATION_SEC}s delay=${DELAY_SEC}s poll=${POLL_SEC}s wake_on_jump=${WAKE_ON_JUMP} check_only=${CHECK_ONLY} sha256=${SELF_SHA} ==="

if [ "$CHECK_ONLY" -eq 1 ]; then
    take_snapshot "check-only"
    emit "=== standby-power-bench check-only done ==="
    exit 0
fi

if [ "$DELAY_SEC" -gt 0 ]; then
    emit "[wait] delaying ${DELAY_SEC}s before pre-sleep snapshot (unplug USB now)..."
    "$SLEEP_CMD_BIN" "$DELAY_SEC"
fi

take_snapshot "pre"
PRE_EP="$SNAP_EP"
PRE_ISO="$SNAP_ISO"
PRE_BT="$SNAP_BT"
PRE_WS="$SNAP_WS"
PRE_RAW_MAH="$SNAP_RAW_MAH"
PRE_PCT="$SNAP_PCT"
PRE_FCC="$SNAP_FCC"
PRE_VOLT="$SNAP_VOLT"
PRE_EXT="$SNAP_EXT"
PRE_RAW_EXT="$SNAP_RAW_EXT"
PRE_PORT="$SNAP_PORT"
PRE_VALID="$SNAP_VALID"
PRE_UPDATE="$SNAP_UPDATE"
PRE_CHG="$SNAP_CHG"
PRE_PS_KV="$SNAP_PS_KV"

if [ -n "$TRIGGER_CMD" ]; then
    emit "[sleep] running --sleep-cmd: $TRIGGER_CMD"
    sh -c "$TRIGGER_CMD" || emit "[sleep] WARNING: --sleep-cmd exited non-zero"
elif [ "$AUTO_SLEEP" -eq 1 ]; then
    if command -v "$PMSET_CMD" >/dev/null 2>&1; then
        emit "[sleep] triggering $PMSET_CMD sleepnow"
        "$PMSET_CMD" sleepnow >/dev/null 2>&1 || emit "[sleep] WARNING: pmset sleepnow failed"
    else
        emit "[sleep] WARNING: --auto-sleep requested but pmset not found; waiting passively"
    fi
else
    emit "[sleep] waiting for user-driven sleep (target window ${DURATION_SEC}s)"
fi

WAKE_DETECTED="duration_elapsed"
if [ "$POLL_SEC" -eq 0 ]; then
    "$SLEEP_CMD_BIN" "$DURATION_SEC"
    now_ep="$($DATE_CMD -u '+%s')"
    if [ $((now_ep - PRE_EP)) -gt $((DURATION_SEC + JUMP_MARGIN_SEC)) ]; then
        WAKE_DETECTED="wall_jump_after_sleep"
    fi
else
    last_ep="$PRE_EP"
    while :; do
        now_ep="$($DATE_CMD -u '+%s')"
        elapsed=$((now_ep - PRE_EP))
        if [ "$elapsed" -ge "$DURATION_SEC" ]; then
            if [ $((now_ep - last_ep)) -gt $((POLL_SEC + JUMP_MARGIN_SEC)) ]; then
                WAKE_DETECTED="wall_jump_and_duration"
            fi
            break
        fi
        rem=$((DURATION_SEC - elapsed))
        step="$POLL_SEC"
        [ "$rem" -lt "$step" ] && step="$rem"
        last_ep="$now_ep"
        "$SLEEP_CMD_BIN" "$step"
        after_ep="$($DATE_CMD -u '+%s')"
        if [ "$WAKE_ON_JUMP" -eq 1 ] && [ $((after_ep - last_ep)) -gt $((step + JUMP_MARGIN_SEC)) ]; then
            WAKE_DETECTED="wall_jump_early"
            break
        fi
    done
fi

take_snapshot "post"
POST_EP="$SNAP_EP"
POST_ISO="$SNAP_ISO"
POST_BT="$SNAP_BT"
POST_WS="$SNAP_WS"
POST_RAW_MAH="$SNAP_RAW_MAH"
POST_PCT="$SNAP_PCT"
POST_FCC="$SNAP_FCC"
POST_VOLT="$SNAP_VOLT"
POST_EXT="$SNAP_EXT"
POST_RAW_EXT="$SNAP_RAW_EXT"
POST_PORT="$SNAP_PORT"
POST_VALID="$SNAP_VALID"
POST_UPDATE="$SNAP_UPDATE"
POST_CHG="$SNAP_CHG"
POST_PS_KV="$SNAP_PS_KV"

compute_summary
emit "=== standby-power-bench done ==="
