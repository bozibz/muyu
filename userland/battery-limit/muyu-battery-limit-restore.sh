#!/bin/sh
# SPDX-License-Identifier: MIT
# Re-apply persistent battery charge limit at boot via muyu-battery-limit.
set -eu

CONFIG="/Library/Application Support/Muyu/battery-limit.conf"
BIN="/usr/local/bin/muyu-battery-limit"
DRY_RUN=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        --config)
            [ "$#" -ge 2 ] || { echo "muyu-battery-limit-restore: missing --config value" >&2; exit 2; }
            CONFIG="$2"
            shift 2
            ;;
        --bin)
            [ "$#" -ge 2 ] || { echo "muyu-battery-limit-restore: missing --bin value" >&2; exit 2; }
            BIN="$2"
            shift 2
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        -h|--help)
            echo "usage: muyu-battery-limit-restore.sh [--config FILE] [--bin PATH] [--dry-run]"
            exit 0
            ;;
        *)
            echo "muyu-battery-limit-restore: unknown option: $1" >&2
            exit 2
            ;;
    esac
done

if [ ! -f "$CONFIG" ]; then
    exit 0
fi

LIMIT=""
while IFS= read -r line || [ -n "$line" ]; do
    trimmed=$(printf '%s' "$line" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
    case "$trimmed" in
        ""|\#*) continue ;;
        limit=*) LIMIT="${trimmed#limit=}" ;;
        charge_limit=*) LIMIT="${trimmed#charge_limit=}" ;;
        [0-9]*) LIMIT="$trimmed" ;;
        *)
            echo "muyu-battery-limit-restore: ignoring invalid config line in $CONFIG" >&2
            exit 1
            ;;
    esac
done < "$CONFIG"

if [ -z "$LIMIT" ]; then
    exit 0
fi

case "$LIMIT" in
    *[!0-9]*)
        echo "muyu-battery-limit-restore: non-numeric limit '$LIMIT'" >&2
        exit 1
        ;;
esac

if [ "$LIMIT" -ne 0 ] && { [ "$LIMIT" -lt 50 ] || [ "$LIMIT" -gt 100 ]; }; then
    echo "muyu-battery-limit-restore: unsafe limit '$LIMIT' (expected 0 or 50..100)" >&2
    exit 1
fi

if [ "$DRY_RUN" -eq 1 ]; then
    exec "$BIN" --dry-run "$LIMIT"
fi
exec "$BIN" "$LIMIT"
