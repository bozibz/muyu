#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# On-device safe BOOT.BIN updater for Xiaomi Pad 7 Pro (muyu).
# Validates input SHA-256 and Darwin BOOT.BIN / ELF / PE header sanity,
# atomically backs up existing BOOT.BIN -> BOOT.PREV.BIN, stages & atomically
# replaces BOOT.BIN, and verifies write-back SHA-256 (auto-rolling back on error).
set -eu

TARGET_DIR=""
INPUT_FILE=""
EXPECTED_SHA=""
SHA_FILE=""
FORMAT="auto"
DO_BACKUP=1
DRY_RUN=0
DO_ROLLBACK=0

usage() {
    cat <<'EOF'
usage:
  muyu-boot-update.sh <input-file> --target-dir <dir> [options]
  muyu-boot-update.sh --rollback --target-dir <dir> [--dry-run]

options:
  --target-dir <dir>         Directory containing BOOT.BIN (e.g. /Volumes/EFI/EFI/DARWIN)
  --sha256 <hex>             Expected 64-char hex SHA-256 digest of input image
  --sha256-file <file>       File containing expected SHA-256 digest (first hex token)
  --format auto|bootbin|elf|pe  Header sanity check mode (default: auto)
  --no-backup                Skip backing up existing BOOT.BIN to BOOT.PREV.BIN
  --rollback                 Atomically restore BOOT.PREV.BIN -> BOOT.BIN after header check
  --dry-run                  Validate inputs and print planned operations without writing
  -h, --help                 Show this help message
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --target-dir)
            [ "$#" -ge 2 ] || { echo "muyu-boot-update: missing value for --target-dir" >&2; exit 2; }
            TARGET_DIR="$2"
            shift 2
            ;;
        --sha256)
            [ "$#" -ge 2 ] || { echo "muyu-boot-update: missing value for --sha256" >&2; exit 2; }
            EXPECTED_SHA="$2"
            shift 2
            ;;
        --sha256-file)
            [ "$#" -ge 2 ] || { echo "muyu-boot-update: missing value for --sha256-file" >&2; exit 2; }
            SHA_FILE="$2"
            shift 2
            ;;
        --format)
            [ "$#" -ge 2 ] || { echo "muyu-boot-update: missing value for --format" >&2; exit 2; }
            FORMAT="$2"
            shift 2
            ;;
        --no-backup)
            DO_BACKUP=0
            shift
            ;;
        --rollback)
            DO_ROLLBACK=1
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            echo "muyu-boot-update: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
        *)
            if [ -n "$INPUT_FILE" ]; then
                echo "muyu-boot-update: unexpected extra argument: $1" >&2
                exit 2
            fi
            INPUT_FILE="$1"
            shift
            ;;
    esac
done

case "$FORMAT" in
    auto|bootbin|elf|pe) ;;
    *)
        echo "muyu-boot-update: invalid --format '$FORMAT' (expected auto|bootbin|elf|pe)" >&2
        exit 2
        ;;
esac

if [ -z "$TARGET_DIR" ]; then
    echo "muyu-boot-update: --target-dir is required" >&2
    usage >&2
    exit 2
fi

if [ ! -d "$TARGET_DIR" ]; then
    echo "muyu-boot-update: target directory does not exist: $TARGET_DIR" >&2
    exit 1
fi

compute_sha256() {
    file="$1"
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$file" | awk '{print tolower($1)}'
    elif command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$file" | awk '{print tolower($1)}'
    else
        python3 - "$file" <<'PY'
import hashlib, pathlib, sys
h = hashlib.sha256()
with pathlib.Path(sys.argv[1]).open("rb") as fh:
    for chunk in iter(lambda: fh.read(1024 * 1024), b""):
        h.update(chunk)
print(h.hexdigest())
PY
    fi
}

validate_header() {
    file="$1"
    mode="$2"
    python3 - "$file" "$mode" <<'PY'
import pathlib, struct, sys

path = pathlib.Path(sys.argv[1])
mode = sys.argv[2]
size = path.stat().st_size
if size < 64:
    raise SystemExit(f"{path}: image too small ({size} bytes)")

with path.open("rb") as fh:
    head = fh.read(512)

def is_elf() -> bool:
    return (
        len(head) >= 64
        and head[:4] == b"\x7fELF"
        and head[4] in (1, 2)
        and head[5] in (1, 2)
    )

def is_pe() -> bool:
    if len(head) < 64 or head[:2] != b"MZ":
        return False
    pe_off = struct.unpack_from("<I", head, 0x3C)[0]
    if pe_off < 64 or pe_off + 24 > size:
        return False
    with path.open("rb") as fh:
        fh.seek(pe_off)
        sig = fh.read(4)
    return sig == b"PE\x00\x00"

def is_bootbin() -> bool:
    # Darwin BOOT.BIN bundle header: <4Q256s (288 bytes)
    #   kc_len, adt_len, seed_len, trust_len, cmd_raw[256]
    if size < 288 or len(head) < 288:
        return False
    kc_len, adt_len, seed_len, trust_len, cmd_raw = struct.unpack_from("<4Q256s", head, 0)
    if kc_len == 0 or adt_len == 0:
        return False
    total = 288 + kc_len + adt_len + seed_len + trust_len
    if total > size:
        return False
    cmd_part = cmd_raw.split(b"\x00", 1)[0]
    for b in cmd_part:
        if b < 0x20 or b >= 0x7F:
            return False
    return True

detected = None
if mode == "elf":
    if is_elf():
        detected = "elf"
elif mode == "pe":
    if is_pe():
        detected = "pe"
elif mode == "bootbin":
    if is_bootbin():
        detected = "bootbin"
else:
    if is_elf():
        detected = "elf"
    elif is_pe():
        detected = "pe"
    elif is_bootbin():
        detected = "bootbin"

if not detected:
    raise SystemExit(f"{path}: header sanity check failed for format={mode}")
print(detected)
PY
}

BOOT_DST="$TARGET_DIR/BOOT.BIN"
PREV_DST="$TARGET_DIR/BOOT.PREV.BIN"
PID_TAG="$$"

cleanup_tmps() {
    rm -f "$TARGET_DIR/BOOT.BIN.tmp.$PID_TAG" "$TARGET_DIR/BOOT.PREV.BIN.tmp.$PID_TAG" 2>/dev/null || true
}
trap cleanup_tmps EXIT

if [ "$DO_ROLLBACK" -eq 1 ]; then
    if [ -n "$INPUT_FILE" ]; then
        echo "muyu-boot-update: --rollback cannot be combined with an input file" >&2
        exit 2
    fi
    if [ ! -f "$PREV_DST" ] || [ ! -r "$PREV_DST" ]; then
        echo "muyu-boot-update: backup image not found: $PREV_DST" >&2
        exit 1
    fi
    DETECTED=$(validate_header "$PREV_DST" "$FORMAT")
    PREV_SHA=$(compute_sha256 "$PREV_DST")
    if [ "$DRY_RUN" -eq 1 ]; then
        echo "dry-run: rollback $PREV_DST -> $BOOT_DST (format=$DETECTED sha256=$PREV_SHA)"
        exit 0
    fi
    TMP_DST="$TARGET_DIR/BOOT.BIN.tmp.$PID_TAG"
    cp "$PREV_DST" "$TMP_DST"
    STAGED_SHA=$(compute_sha256 "$TMP_DST")
    if [ "$STAGED_SHA" != "$PREV_SHA" ]; then
        echo "muyu-boot-update: rollback staging SHA-256 mismatch ($STAGED_SHA != $PREV_SHA)" >&2
        exit 1
    fi
    sync
    mv -f "$TMP_DST" "$BOOT_DST"
    sync
    FINAL_SHA=$(compute_sha256 "$BOOT_DST")
    if [ "$FINAL_SHA" != "$PREV_SHA" ]; then
        echo "muyu-boot-update: rollback write-back SHA-256 mismatch ($FINAL_SHA != $PREV_SHA)" >&2
        exit 1
    fi
    echo "ok: rolled back BOOT.BIN from BOOT.PREV.BIN (format=$DETECTED sha256=$FINAL_SHA)"
    exit 0
fi

if [ -z "$INPUT_FILE" ]; then
    echo "muyu-boot-update: input image path is required" >&2
    usage >&2
    exit 2
fi

if [ ! -f "$INPUT_FILE" ] || [ ! -r "$INPUT_FILE" ]; then
    echo "muyu-boot-update: input image not readable: $INPUT_FILE" >&2
    exit 1
fi

if [ -n "$SHA_FILE" ]; then
    if [ -n "$EXPECTED_SHA" ]; then
        echo "muyu-boot-update: specify --sha256 or --sha256-file, not both" >&2
        exit 2
    fi
    if [ ! -f "$SHA_FILE" ] || [ ! -r "$SHA_FILE" ]; then
        echo "muyu-boot-update: sha256 file not readable: $SHA_FILE" >&2
        exit 1
    fi
    EXPECTED_SHA=$(awk 'NF {print tolower($1); exit}' "$SHA_FILE")
fi

if [ -n "$EXPECTED_SHA" ]; then
    EXPECTED_SHA=$(printf '%s' "$EXPECTED_SHA" | tr '[:upper:]' '[:lower:]')
    case "$EXPECTED_SHA" in
        *[!0-9a-f]*)
            echo "muyu-boot-update: invalid --sha256 hex digest" >&2
            exit 2
            ;;
    esac
    if [ "${#EXPECTED_SHA}" -ne 64 ]; then
        echo "muyu-boot-update: --sha256 must be 64 hex characters" >&2
        exit 2
    fi
fi

SRC_SHA=$(compute_sha256 "$INPUT_FILE")
if [ -n "$EXPECTED_SHA" ] && [ "$SRC_SHA" != "$EXPECTED_SHA" ]; then
    echo "muyu-boot-update: input SHA-256 mismatch (got $SRC_SHA, expected $EXPECTED_SHA)" >&2
    exit 1
fi

DETECTED=$(validate_header "$INPUT_FILE" "$FORMAT")

if [ "$DRY_RUN" -eq 1 ]; then
    BACKUP_NOTE="none"
    if [ "$DO_BACKUP" -eq 1 ] && [ -f "$BOOT_DST" ]; then
        BACKUP_NOTE="$PREV_DST"
    fi
    echo "dry-run: install $INPUT_FILE -> $BOOT_DST (format=$DETECTED sha256=$SRC_SHA backup=$BACKUP_NOTE)"
    exit 0
fi

BACKED_UP=0
if [ "$DO_BACKUP" -eq 1 ] && [ -f "$BOOT_DST" ]; then
    ORIG_SHA=$(compute_sha256 "$BOOT_DST")
    TMP_PREV="$TARGET_DIR/BOOT.PREV.BIN.tmp.$PID_TAG"
    cp "$BOOT_DST" "$TMP_PREV"
    PREV_STAGED_SHA=$(compute_sha256 "$TMP_PREV")
    if [ "$PREV_STAGED_SHA" != "$ORIG_SHA" ]; then
        echo "muyu-boot-update: backup SHA-256 mismatch ($PREV_STAGED_SHA != $ORIG_SHA)" >&2
        exit 1
    fi
    sync
    mv -f "$TMP_PREV" "$PREV_DST"
    sync
    BACKED_UP=1
fi

TMP_DST="$TARGET_DIR/BOOT.BIN.tmp.$PID_TAG"
cp "$INPUT_FILE" "$TMP_DST"
STAGED_SHA=$(compute_sha256 "$TMP_DST")
if [ "$STAGED_SHA" != "$SRC_SHA" ]; then
    echo "muyu-boot-update: staged write SHA-256 mismatch ($STAGED_SHA != $SRC_SHA)" >&2
    exit 1
fi
sync
mv -f "$TMP_DST" "$BOOT_DST"
sync

FINAL_SHA=$(compute_sha256 "$BOOT_DST")
if [ "$FINAL_SHA" != "$SRC_SHA" ]; then
    echo "muyu-boot-update: write-back SHA-256 mismatch ($FINAL_SHA != $SRC_SHA)" >&2
    if [ "$BACKED_UP" -eq 1 ] && [ -f "$PREV_DST" ]; then
        cp "$PREV_DST" "$TMP_DST" && sync && mv -f "$TMP_DST" "$BOOT_DST" && sync || true
        echo "muyu-boot-update: restored previous BOOT.BIN from BOOT.PREV.BIN" >&2
    fi
    exit 1
fi

echo "ok: updated $BOOT_DST (format=$DETECTED sha256=$FINAL_SHA backup=$BACKED_UP)"
