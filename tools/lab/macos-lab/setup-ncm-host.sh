#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Configure the Mac host side of the Xiaomi Pad 7 Pro USB-NCM wired lab link (169.254.77.1/24).
# Auto-detects the CDC-NCM Ethernet interface by fixed host MAC (025049414e03) or
# networksetup hardware port name, assigns 169.254.77.1 netmask 255.255.255.0, and optionally
# probes TCP port 22 on the tablet (169.254.77.2).
#
# Usage:
#   ./setup-ncm-host.sh [--interface enX] [--ip 169.254.77.1] [--netmask 255.255.255.0]
#                       [--peer 169.254.77.2] [--port 22] [--timeout 1.5]
#                       [--check] [--dry-run] [--json]
set -euo pipefail

IFACE="${MUYU_NCM_IFACE:-}"
HOST_IP="${MUYU_NCM_HOST_IP:-169.254.77.1}"
NETMASK="${MUYU_NCM_NETMASK:-255.255.255.0}"
PEER_IP="${MUYU_NCM_HOST:-169.254.77.2}"
PEER_PORT="${MUYU_NCM_PORT:-22}"
TIMEOUT_S="1.5"
HOST_MAC="025049414e03"
CHECK_ONLY=0
DRY_RUN=0
JSON_OUT=0

while [ $# -gt 0 ]; do
    case "$1" in
        --interface|-i) IFACE="$2"; shift 2 ;;
        --ip) HOST_IP="$2"; shift 2 ;;
        --netmask) NETMASK="$2"; shift 2 ;;
        --peer) PEER_IP="$2"; shift 2 ;;
        --port) PEER_PORT="$2"; shift 2 ;;
        --timeout) TIMEOUT_S="$2"; shift 2 ;;
        --check) CHECK_ONLY=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --json) JSON_OUT=1; shift ;;
        -h|--help)
            sed -n '2,12p' "$0"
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
        found="$(printf '%s\n' "$if_out" | NCM_MAC="$HOST_MAC" python3 -c '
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

    if [ -z "${MUYU_NCM_IFCONFIG_CMD:-}" ] && command -v networksetup >/dev/null 2>&1; then
        local found=""
        found="$(networksetup -listallhardwareports 2>/dev/null | awk '
            /^Hardware Port:/ {
                port = tolower($0)
                match_port = (port ~ /piano network|piano macos debug|cdc[- ]?ncm|usb.*ethernet/)
            }
            match_port && /^Device:/ {
                print $2
                exit
            }
        ' || true)"
        if [ -n "$found" ]; then
            printf '%s\n' "$found"
            return 0
        fi
    fi
    return 1
}

probe_peer() {
    local host="$1" port="$2" timeout_s="$3"
    python3 - "$host" "$port" "$timeout_s" <<'PY'
import socket, sys
host, port, timeout_s = sys.argv[1], int(sys.argv[2]), float(sys.argv[3])
try:
    with socket.create_connection((host, port), timeout=timeout_s):
        raise SystemExit(0)
except OSError:
    raise SystemExit(1)
PY
}

emit_json() {
    python3 - "$@" <<'PY'
import json, sys
ok, iface, host_ip, netmask, peer_ip, peer_port, reachable, action, detail = sys.argv[1:10]
print(json.dumps({
    "ok": ok == "true",
    "role": "host",
    "interface": iface or None,
    "ip": host_ip,
    "netmask": netmask,
    "peer": peer_ip,
    "port": int(peer_port),
    "peer_reachable": reachable == "true",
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
        emit_json "false" "" "$HOST_IP" "$NETMASK" "$PEER_IP" "$PEER_PORT" "false" "detect" "USB-NCM interface not found (expected MAC ${HOST_MAC})"
    else
        echo "ERROR: USB-NCM interface not found (expected MAC ${HOST_MAC}); pass --interface enX" >&2
    fi
    exit 1
fi

if [ "$CHECK_ONLY" = "1" ]; then
    if probe_peer "$PEER_IP" "$PEER_PORT" "$TIMEOUT_S"; then
        if [ "$JSON_OUT" = "1" ]; then
            emit_json "true" "$IFACE" "$HOST_IP" "$NETMASK" "$PEER_IP" "$PEER_PORT" "true" "check" "peer TCP reachable"
        else
            echo "OK: ${IFACE} present; ${PEER_IP}:${PEER_PORT} is reachable"
        fi
        exit 0
    else
        if [ "$JSON_OUT" = "1" ]; then
            emit_json "false" "$IFACE" "$HOST_IP" "$NETMASK" "$PEER_IP" "$PEER_PORT" "false" "check" "peer TCP unreachable"
        else
            echo "WAIT: ${IFACE} present; ${PEER_IP}:${PEER_PORT} not reachable" >&2
        fi
        exit 1
    fi
fi

CFG_CMD=(ifconfig "$IFACE" "$HOST_IP" netmask "$NETMASK" up)
if [ "$(id -u)" -ne 0 ] && command -v sudo >/dev/null 2>&1; then
    CFG_CMD=(sudo "${CFG_CMD[@]}")
fi

if [ "$DRY_RUN" = "1" ]; then
    if [ "$JSON_OUT" = "1" ]; then
        emit_json "true" "$IFACE" "$HOST_IP" "$NETMASK" "$PEER_IP" "$PEER_PORT" "false" "dry-run" "${CFG_CMD[*]}"
    else
        echo "[dry-run] ${CFG_CMD[*]}"
    fi
    exit 0
fi

# Skip reconfiguration if the interface already holds the target IPv4.
cur_ip=""
if command -v ifconfig >/dev/null 2>&1; then
    cur_ip="$(ifconfig "$IFACE" 2>/dev/null | awk '/inet /{print $2; exit}' || true)"
fi

action="configured"
if [ "$cur_ip" = "$HOST_IP" ]; then
    action="already-configured"
else
    "${CFG_CMD[@]}"
fi

reachable="false"
if probe_peer "$PEER_IP" "$PEER_PORT" "$TIMEOUT_S"; then
    reachable="true"
fi

if [ "$JSON_OUT" = "1" ]; then
    emit_json "true" "$IFACE" "$HOST_IP" "$NETMASK" "$PEER_IP" "$PEER_PORT" "$reachable" "$action" "interface ${IFACE} -> ${HOST_IP}/${NETMASK}"
else
    echo "OK: ${IFACE} ${action} as ${HOST_IP} netmask ${NETMASK} (peer ${PEER_IP}:${PEER_PORT} reachable=${reachable})"
fi
