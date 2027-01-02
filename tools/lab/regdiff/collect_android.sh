#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read-only Android root register snapshot collector for SM8635 (muyu).
# STRICTLY READ-ONLY: only invokes devmem with a single address argument (never writes).
# Run manually on a rooted Android device; never executed automatically by host tooling.
set -eu

MANIFEST="${1:-manifest.json}"
OUT="${2:-android-regdump.json}"
ALLOW_UNVERIFIED="${ALLOW_UNVERIFIED:-0}"

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: root required for read-only /dev/mem snapshot" >&2
    exit 1
fi

if ! command -v devmem >/dev/null 2>&1 && ! command -v busybox >/dev/null 2>&1; then
    echo "ERROR: devmem (or busybox devmem) not found" >&2
    exit 1
fi

read_u32() {
    addr="$1"
    if command -v devmem >/dev/null 2>&1; then
        devmem "$addr" 32
    else
        busybox devmem "$addr" 32
    fi
}

if [ ! -f "$MANIFEST" ]; then
    echo "ERROR: manifest not found: $MANIFEST" >&2
    exit 1
fi

# Emit JSON via POSIX awk/shell using a simple pre-flattened TSV generated on host if needed,
# or read an optional flat list "NAME<TAB>ADDR<TAB>VERIFIED" passed as MANIFEST.
ts="$(date -u +%Y-%m-%dT%H:%M:%SZ)"
tmp="$(mktemp)"
trap 'rm -f "$tmp"' EXIT

{
    printf '{\n'
    printf '  "schema_version": 1,\n'
    printf '  "platform": "sm8635-muyu",\n'
    printf '  "source": "android-stock-ro",\n'
    printf '  "timestamp": "%s",\n' "$ts"
    printf '  "registers": {\n'
    first=1
    while IFS="$(printf '\t')" read -r name addr verified; do
        case "$name" in
            ""|\#*) continue ;;
        esac
        case "$addr" in
            logical:*) continue ;;
        esac
        if [ "$verified" != "1" ] && [ "$ALLOW_UNVERIFIED" != "1" ]; then
            val_json='"value": null, "raw_ok": false, "reason": "unverified_skipped"'
        else
            if raw="$(read_u32 "$addr" 2>/dev/null)"; then
                val_json="\"value\": \"$raw\", \"raw_ok\": true"
            else
                val_json='"value": null, "raw_ok": false, "reason": "read_failed"'
            fi
        fi
        if [ "$first" -eq 0 ]; then
            printf ',\n'
        fi
        first=0
        printf '    "%s": {"addr": "%s", %s}' "$name" "$addr" "$val_json"
    done < "$MANIFEST"
    printf '\n  }\n}\n'
} > "$tmp"

mv "$tmp" "$OUT"
echo "Wrote read-only snapshot to $OUT"
