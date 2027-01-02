#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Configure the tablet side of the Xiaomi Pad 7 Pro USB-NCM wired lab link (169.254.77.2/24).
# Auto-detects the PianoUsbNet Ethernet interface by fixed device MAC (025049414e02) or
# IORegistry lookup, assigns 169.254.77.2 netmask 255.255.255.0, and checks that sshd listens
# on all interfaces or specifically on 169.254.77.2:22.
#
# Usage:
#   ./setup-ncm-tablet.sh [--interface enX] [--ip 169.254.77.2] [--netmask 255.255.255.0]
#                         [--dry-run] [--check-sshd] [--json]
set -euo pipefail

IFACE="${MUYU_NCM_IFACE:-}"
TABLET_IP="${MUYU_NCM_TABLET_IP:-169.254.77.2}"
NETMASK="${MUYU_NCM_NETMASK:-255.255.255.0}"
DEVICE_MAC="025049414e02"
DRY_RUN=0
CHECK_SSHD=0
JSON_OUT=0

while [ $# -gt 0 ]; do
    case "$1" in
        --interface|-i) IFACE="$2"; shift 2 ;;
        --ip) TABLET_IP="$2"; shift 2 ;;
        --netmask) NETMASK="$2"; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
        --check-sshd) CHECK_SSHD=1; shift ;;
        --json) JSON_OUT=1; shift ;;
        -h|--help)
            sed -n '2,10p' "$0"
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

detect_interface() {
    local if_out=""
    if [ -n "${MUYU_NCM_IFCONFIG_CMD:-}" ]; then
        if_out="$(eval "$MUYU_NCM_IFCONFIG_CMD" 2>/dev/null || true)"
    elif command -v ifconfig >/dev/null 2>&1; then
        if_out="$(ifconfig -a 2>/dev/null || true)"
    fi
    if [ -n "$if_out" ]; then
        local found=""
        found="$(printf '%s\n' "$if_out" | NCM_MAC="$DEVICE_MAC" python3 -c '
import os, re, sys
target = os.environ["NCM_MAC"].lower()
cur = None
for line in sys.stdin:
    m = re.match(r"^([a-z0-9]+):\s+flags=", line)
    if m:
        cur = m.group(1)
        continue
    e = re.search(r"\bether\s+([0-9a-fA-F:]{11,17})", line)
    if e and cur:
        parts = [p.zfill(2).lower() for p in e.group(1).split(":")]
        if "".join(parts) == target:
            print(cur)
            raise SystemExit(0)
raise SystemExit(1)
' 2>/dev/null || true)"
        if [ -n "$found" ]; then
            printf '%s\n' "$found"
            return 0
        fi
    fi

    if [ -n "${MUYU_NCM_IOREG_CMD:-}" ]; then
        local raw
        raw="$(eval "$MUYU_NCM_IOREG_CMD" 2>/dev/null || true)"
        local found=""
        found="$(printf '%s\n' "$raw" | awk -F'"' '/"BSD Name" =/{print $4; exit}' || true)"
        if [ -n "$found" ]; then
            printf '%s\n' "$found"
            return 0
        fi
    elif command -v ioreg >/dev/null 2>&1; then
        local found=""
        found="$(ioreg -r -c PianoUsbNet -l 2>/dev/null | awk -F'"' '/"BSD Name" =/{print $4; exit}' || true)"
        if [ -n "$found" ]; then
            printf '%s\n' "$found"
            return 0
        fi
    fi
    return 1
}

check_sshd_listener() {
    local target_ip="$1"
    local raw=""
    if [ -n "${MUYU_NCM_NETSTAT_CMD:-}" ]; then
        raw="$(eval "$MUYU_NCM_NETSTAT_CMD" 2>/dev/null || true)"
    elif command -v netstat >/dev/null 2>&1; then
        raw="$(netstat -an -p tcp 2>/dev/null || true)"
    else
        echo "unknown"
        return 0
    fi
    if printf '%s\n' "$raw" | awk -v ip="$target_ip" '
        /LISTEN/ {
            if ($4 == "*.22" || $4 == "0.0.0.0.22" || $4 == "*:22" || $4 == "0.0.0.0:22" || $4 == ip ".22" || $4 == ip ":22") {
                found = 1
                exit
            }
        }
        END { exit(found ? 0 : 1) }
    '; then
        echo "listening"
    else
        echo "not-listening"
    fi
}

emit_json() {
    python3 - "$@" <<'PY'
import json, sys
ok, iface, ip, netmask, sshd_state, action, detail = sys.argv[1:8]
print(json.dumps({
    "ok": ok == "true",
    "role": "tablet",
    "interface": iface or None,
    "ip": ip,
    "netmask": netmask,
    "sshd": sshd_state,
    "action": action,
    "detail": detail,
}))
PY
}

if [ -z "$IFACE" ]; then
    IFACE="$(detect_interface 2>/dev/null || true)"
fi

if [ -z "$IFACE" ]; then
    if [ "$JSON_OUT" = "1" ]; then
        emit_json "false" "" "$TABLET_IP" "$NETMASK" "unknown" "detect" "PianoUsbNet interface not found (expected MAC ${DEVICE_MAC})"
    else
        echo "ERROR: PianoUsbNet interface not found (expected MAC ${DEVICE_MAC}); pass --interface enX" >&2
    fi
    exit 1
fi

sshd_state="$(check_sshd_listener "$TABLET_IP")"

if [ "$CHECK_SSHD" = "1" ]; then
    if [ "$sshd_state" = "listening" ]; then
        [ "$JSON_OUT" = "1" ] && emit_json "true" "$IFACE" "$TABLET_IP" "$NETMASK" "$sshd_state" "check-sshd" "sshd listening on all or ${TABLET_IP}:22" || echo "OK: sshd listening (${IFACE})"
        exit 0
    else
        [ "$JSON_OUT" = "1" ] && emit_json "false" "$IFACE" "$TABLET_IP" "$NETMASK" "$sshd_state" "check-sshd" "sshd not listening on * or ${TABLET_IP}:22" || echo "WARN: sshd state=${sshd_state} (enable Remote Login or add ListenAddress ${TABLET_IP})" >&2
        exit 1
    fi
fi

CFG_CMD=(ifconfig "$IFACE" "$TABLET_IP" netmask "$NETMASK" up)
if [ "$(id -u)" -ne 0 ] && command -v sudo >/dev/null 2>&1; then
    CFG_CMD=(sudo "${CFG_CMD[@]}")
fi

if [ "$DRY_RUN" = "1" ]; then
    if [ "$JSON_OUT" = "1" ]; then
        emit_json "true" "$IFACE" "$TABLET_IP" "$NETMASK" "$sshd_state" "dry-run" "${CFG_CMD[*]}"
    else
        echo "[dry-run] ${CFG_CMD[*]} (sshd=${sshd_state})"
    fi
    exit 0
fi

cur_ip=""
if command -v ifconfig >/dev/null 2>&1; then
    cur_ip="$(ifconfig "$IFACE" 2>/dev/null | awk '/inet /{print $2; exit}' || true)"
fi

action="configured"
if [ "$cur_ip" = "$TABLET_IP" ]; then
    action="already-configured"
else
    "${CFG_CMD[@]}"
fi

sshd_state="$(check_sshd_listener "$TABLET_IP")"
if [ "$JSON_OUT" = "1" ]; then
    emit_json "true" "$IFACE" "$TABLET_IP" "$NETMASK" "$sshd_state" "$action" "interface ${IFACE} -> ${TABLET_IP}/${NETMASK}"
else
    echo "OK: ${IFACE} ${action} as ${TABLET_IP} netmask ${NETMASK} (sshd=${sshd_state})"
fi
