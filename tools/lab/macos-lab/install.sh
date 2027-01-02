#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Idempotent installer for the muyu-lab launchd device agent.
#
# Usage:
#   ./install.sh [--prefix /usr/local/libexec/muyu-lab] [--plist-dir /Library/LaunchDaemons] [--with-ncm] [--dry-run] [--uninstall]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PREFIX="/usr/local/libexec/muyu-lab"
PLIST_DIR="/Library/LaunchDaemons"
LABEL="com.muyu.lab"
STATE_DIR="${MUYU_LAB_STATE_DIR:-/private/var/db/muyu-lab}"
LOG_DIR="${MUYU_LAB_LOG_DIR:-/private/var/log/muyu-lab}"
DRY_RUN=0
UNINSTALL=0
WITH_NCM=0

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) PREFIX="$2"; shift 2 ;;
        --plist-dir) PLIST_DIR="$2"; shift 2 ;;
        --state-dir) STATE_DIR="$2"; shift 2 ;;
        --log-dir) LOG_DIR="$2"; shift 2 ;;
        --with-ncm) WITH_NCM=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --uninstall) UNINSTALL=1; shift ;;
        -h|--help)
            sed -n '2,6p' "$0"
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            exit 2
            ;;
    esac
done

PLIST_DST="${PLIST_DIR}/${LABEL}.plist"

run_cmd() {
    if [ "$DRY_RUN" = "1" ]; then
        printf '[dry-run]'
        printf ' %q' "$@"
        printf '\n'
    else
        "$@"
    fi
}

if [ "$UNINSTALL" = "1" ]; then
    case "$PREFIX" in
        ""|"/"|"/usr"|"/usr/local"|"/usr/local/libexec"|"/Library"|"/private"|"/private/var"|"/System"|"/bin"|"/sbin"|"/var"|"/tmp")
            echo "ERROR: refusing unsafe --prefix for uninstall: '${PREFIX}'" >&2
            exit 2
            ;;
    esac
    echo "Uninstalling ${LABEL}..."
    if [ "$DRY_RUN" = "1" ]; then
        echo "[dry-run] launchctl bootout system/${LABEL}"
    else
        launchctl bootout "system/${LABEL}" >/dev/null 2>&1 || true
    fi
    run_cmd rm -f "$PLIST_DST"
    run_cmd rm -rf "$PREFIX"
    echo "Uninstalled ${LABEL}."
    exit 0
fi

echo "Installing ${LABEL} into ${PREFIX}..."
run_cmd mkdir -p "$PREFIX" "$PLIST_DIR" "$STATE_DIR" "$LOG_DIR"
run_cmd install -m 755 "${SCRIPT_DIR}/muyu-lab" "${PREFIX}/muyu-lab"
run_cmd install -m 755 "${SCRIPT_DIR}/verdict.py" "${PREFIX}/verdict.py"
run_cmd install -m 755 "${SCRIPT_DIR}/setup-ncm-tablet.sh" "${PREFIX}/setup-ncm-tablet.sh"
run_cmd install -m 644 "${SCRIPT_DIR}/ocr-frames.swift" "${PREFIX}/ocr-frames.swift"

if command -v swiftc >/dev/null 2>&1; then
    echo "Compiling ocr-frames helper with swiftc..."
    run_cmd swiftc -O "${SCRIPT_DIR}/ocr-frames.swift" -o "${PREFIX}/ocr-frames"
else
    echo "WARN: swiftc not found; ui-smoke will fall back to 'swift ocr-frames.swift'"
fi

tmp_plist="$(mktemp "${TMPDIR:-/tmp}/${LABEL}.XXXXXX.plist")"
trap 'rm -f "$tmp_plist"' EXIT
sed \
    -e "s|/usr/local/libexec/muyu-lab|${PREFIX}|g" \
    -e "s|/private/var/db/muyu-lab|${STATE_DIR}|g" \
    -e "s|/private/var/log/muyu-lab|${LOG_DIR}|g" \
    "${SCRIPT_DIR}/${LABEL}.plist" > "$tmp_plist"

if command -v plutil >/dev/null 2>&1; then
    plutil -lint "$tmp_plist"
fi

run_cmd install -m 644 "$tmp_plist" "$PLIST_DST"
if [ "$DRY_RUN" = "1" ]; then
    echo "[dry-run] launchctl bootout system/${LABEL} (ignore if absent)"
    echo "[dry-run] launchctl bootstrap system ${PLIST_DST}"
else
    launchctl bootout "system/${LABEL}" >/dev/null 2>&1 || true
    launchctl bootstrap system "$PLIST_DST"
fi
echo "Installed ${LABEL} (plist: ${PLIST_DST})."

if [ "$WITH_NCM" = "1" ]; then
    NCM_LABEL="com.muyu.ncm"
    NCM_PLIST_DST="${PLIST_DIR}/${NCM_LABEL}.plist"
    tmp_ncm="$(mktemp "${TMPDIR:-/tmp}/${NCM_LABEL}.XXXXXX.plist")"
    sed \
        -e "s|/usr/local/libexec/muyu-lab|${PREFIX}|g" \
        -e "s|/private/var/log/muyu-lab|${LOG_DIR}|g" \
        "${SCRIPT_DIR}/${NCM_LABEL}.plist" > "$tmp_ncm"
    if command -v plutil >/dev/null 2>&1; then
        plutil -lint "$tmp_ncm"
    fi
    run_cmd install -m 644 "$tmp_ncm" "$NCM_PLIST_DST"
    rm -f "$tmp_ncm"
    if [ "$DRY_RUN" = "1" ]; then
        echo "[dry-run] launchctl bootout system/${NCM_LABEL} (ignore if absent)"
        echo "[dry-run] launchctl bootstrap system ${NCM_PLIST_DST}"
    else
        launchctl bootout "system/${NCM_LABEL}" >/dev/null 2>&1 || true
        launchctl bootstrap system "$NCM_PLIST_DST"
    fi
    echo "Installed ${NCM_LABEL} (plist: ${NCM_PLIST_DST})."
fi
