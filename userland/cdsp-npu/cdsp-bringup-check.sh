#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Portable SM8635 ("muyu") CDSP firmware validator and one-shot muyu-cdsp=1
# bring-up diagnostic helper. Strictly read-only: never modifies NVRAM, ESP,
# firmware files, or system services.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
MODE="all"
FW_DIR="${MUYU_CDSP_FW_DIR:-}"
SHELL_PATH="${MUYU_CDSP_SHELL_PATH:-}"
SHELL_EXPLICIT="0"
if [[ -n "$SHELL_PATH" ]]; then SHELL_EXPLICIT="1"; fi
PROBE_BIN="${MUYU_NPU_PROBE_BIN:-}"
ANE_TSV="${MUYU_ANE_TSV:-/var/db/muyu-ane/gate_status.tsv}"
NPUD_SOCK="${MUYU_NPUD_SOCK:-/var/run/muyu-npud.sock}"
BENCH_DTYPE="fp16"
BENCH_DIM="64"
BENCH_ITERS="10"
BENCH_HMX="0"
BENCH_MODULE=""
USE_USER_PD="0"

usage() {
  cat <<'EOF'
Usage: cdsp-bringup-check.sh [options]

Portable read-only SM8635 CDSP firmware check and one-shot muyu-cdsp=1 bring-up
verification helper.

Options:
  --mode <mode>       One of: check-fw | probe | ping | bench | all (default: all)
  --fw-dir <dir>      Directory to scan for cdsp.mbn / cdsp_dtb.mbn (or split .mdt/.b00
                      or muyu-cdsp.pack). Also configurable via MUYU_CDSP_FW_DIR.
  --shell <path>      Path to fastrpc_shell_unsigned_3 (default: MUYU_CDSP_SHELL_PATH or
                      /Library/Application Support/Muyu/firmware/cdsp/fastrpc_shell_unsigned_3)
  --probe <path>      Path to muyu-npu-probe binary (auto-detected if omitted)
  --ane-tsv <path>    Override gate_status.tsv path (default: /var/db/muyu-ane/gate_status.tsv)
  --user-pd           Use unsigned UserPD during --mode ping
  --bench-dtype <dt>  Benchmark dtype for bench mode: fp16 | int8 (default: fp16)
  --bench-dim <N>     Benchmark square matrix dimension 16..512 (default: 64)
  --bench-iters <N>   Benchmark iterations (default: 10)
  --hmx               Verify signed INT8 or split FP16 GEMM on HMX
  --module <path>     Trusted libmuyu_vector.so for bench/all (implies --hmx)
  -h, --help          Show this help

Examples:
  # Offline host check of extracted Android firmware directory:
  ./userland/cdsp-npu/cdsp-bringup-check.sh --mode check-fw --fw-dir /path/to/cdsp-fw

  # On-device check after one-shot muyu-cdsp=1 boot (using stock UFS modem_a/b):
  ./userland/cdsp-npu/cdsp-bringup-check.sh --mode all

One-shot bring-up boot-args (NEVER persist to default boot before live verification):
  Option A (zero-copy from stock Android UFS modem_a/modem_b partition):
    muyu-cdsp=1 muyu-cdsp-fw-path=modem:
  Option B (staged on macos_esp:/EFI/UniXNU/firmware/MuyuCdsp/):
    muyu-cdsp=1
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode)        MODE="${2:?missing value for --mode}"; shift 2 ;;
    --fw-dir)      FW_DIR="${2:?missing value for --fw-dir}"; shift 2 ;;
    --shell)       SHELL_PATH="${2:?missing value for --shell}"; SHELL_EXPLICIT="1"; shift 2 ;;
    --probe)       PROBE_BIN="${2:?missing value for --probe}"; shift 2 ;;
    --ane-tsv)     ANE_TSV="${2:?missing value for --ane-tsv}"; shift 2 ;;
    --user-pd)     USE_USER_PD="1"; shift ;;
    --bench-dtype) BENCH_DTYPE="${2:?missing value for --bench-dtype}"; shift 2 ;;
    --bench-dim)   BENCH_DIM="${2:?missing value for --bench-dim}"; shift 2 ;;
    --bench-iters) BENCH_ITERS="${2:?missing value for --bench-iters}"; shift 2 ;;
    --module)      BENCH_MODULE="${2:?missing value for --module}"; BENCH_HMX="1"; shift 2 ;;
    --hmx)         BENCH_HMX="1"; shift ;;
    -h|--help)     usage; exit 0 ;;
    *)             echo "Error: unknown option: $1" >&2; usage >&2; exit 1 ;;
  esac
done

case "$MODE" in
  check-fw|probe|ping|bench|all) ;;
  *) echo "Error: invalid --mode '$MODE' (expected check-fw|probe|ping|bench|all)" >&2; exit 1 ;;
esac

sha256_file() {
  local f="$1"
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$f" | awk '{print $1}'
  elif command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$f" | awk '{print $1}'
  else
    echo "unavailable"
  fi
}

check_elf_magic() {
  local f="$1"
  local magic
  magic="$(od -An -tx1 -N4 "$f" 2>/dev/null | tr -d ' \n')"
  [[ "$magic" == "7f454c46" ]]
}

file_size_bytes() {
  local f="$1"
  wc -c <"$f" | tr -d ' '
}

resolve_shell_candidate() {
  if [[ "$SHELL_EXPLICIT" == "1" ]]; then
    if [[ -f "$SHELL_PATH" ]]; then
      echo "$SHELL_PATH"
      return 0
    fi
    return 1
  fi
  local cand
  for cand in \
    "/Library/Application Support/Muyu/firmware/cdsp/fastrpc_shell_unsigned_3" \
    "/Volumes/MACOS_ESP/EFI/UniXNU/firmware/MuyuCdsp/fastrpc_shell_unsigned_3" \
    "/var/db/muyu-npu/fastrpc_shell_unsigned_3"; do
    if [[ -f "$cand" ]]; then
      echo "$cand"
      return 0
    fi
  done
  return 1
}

inspect_fw_dir() {
  local dir="$1"
  local ok_cdsp=0
  local ok_dtb=0
  local ok_pack=0

  echo "=== [1/2] CDSP Firmware Inspection ==="
  if [[ -z "$dir" ]]; then
    if [[ -d "/Library/Application Support/Muyu/firmware/cdsp" ]]; then
      dir="/Library/Application Support/Muyu/firmware/cdsp"
    fi
  fi

  if [[ -z "$dir" || ! -d "$dir" ]]; then
    echo "INFO: No local firmware directory configured/present (--fw-dir or MUYU_CDSP_FW_DIR)."
    echo "      On-device MuyuCdsp supports two firmware sources:"
    echo "        1. Stock Android UFS modem_a/modem_b (zero copy): muyu-cdsp=1 muyu-cdsp-fw-path=modem:"
    echo "        2. Staged on macos_esp:/EFI/UniXNU/firmware/MuyuCdsp/: cdsp.mbn + cdsp_dtb.mbn"
    echo "           (or split cdsp.mdt+cdsp.b00.. + cdsp_dtb.mdt+cdsp_dtb.b00.., or muyu-cdsp.pack)"
  else
    echo "Scanning firmware directory: $dir"
    if [[ -f "$dir/muyu-cdsp.pack" ]]; then
      ok_pack=1
      echo "  [OK] muyu-cdsp.pack ($(file_size_bytes "$dir/muyu-cdsp.pack") bytes, sha256=$(sha256_file "$dir/muyu-cdsp.pack"))"
    fi

    for stem in cdsp cdsp_dtb; do
      local found=0
      if [[ -f "$dir/${stem}.mbn" ]]; then
        found=1
        local elf_tag="NON-ELF"
        if check_elf_magic "$dir/${stem}.mbn"; then elf_tag="ELF/MBN"; fi
        echo "  [OK] ${stem}.mbn ($elf_tag, $(file_size_bytes "$dir/${stem}.mbn") bytes, sha256=$(sha256_file "$dir/${stem}.mbn"))"
      elif [[ -f "$dir/${stem}.mdt" && -f "$dir/${stem}.b00" ]]; then
        found=1
        local elf_tag="NON-ELF"
        if check_elf_magic "$dir/${stem}.mdt"; then elf_tag="ELF/MDT"; fi
        local n_pieces
        n_pieces="$(find "$dir" -maxdepth 1 -name "${stem}.b*" | wc -l | tr -d ' ')"
        echo "  [OK] ${stem}.mdt + ${n_pieces} split segments ($elf_tag, sha256=$(sha256_file "$dir/${stem}.mdt"))"
      else
        echo "  [MISSING] ${stem}.mbn (or ${stem}.mdt + ${stem}.b00..)"
      fi
      if [[ "$stem" == "cdsp" && "$found" == "1" ]]; then ok_cdsp=1; fi
      if [[ "$stem" == "cdsp_dtb" && "$found" == "1" ]]; then ok_dtb=1; fi
    done
  fi

  local detected_shell=""
  if detected_shell="$(resolve_shell_candidate)"; then
    local sh_tag="NON-ELF"
    if check_elf_magic "$detected_shell"; then sh_tag="ELF"; fi
    echo "  [OK] unsigned PD shell: $detected_shell ($sh_tag, $(file_size_bytes "$detected_shell") bytes, sha256=$(sha256_file "$detected_shell"))"
  else
    echo "  [MISSING] unsigned PD shell (optional for RootPD ping, required for UserPD/bench): checked /Library/Application Support/Muyu/firmware/cdsp, /Volumes/MACOS_ESP/EFI/UniXNU/firmware/MuyuCdsp, /var/db/muyu-npu"
  fi

  if [[ "$MODE" == "check-fw" ]]; then
    if [[ "$ok_pack" == "1" || ( "$ok_cdsp" == "1" && "$ok_dtb" == "1" ) ]]; then
      echo "PASS: CDSP firmware set is complete in $dir"
      return 0
    fi
    echo "NOTE: Local firmware set incomplete; either supply --fw-dir containing cdsp.mbn + cdsp_dtb.mbn,"
    echo "      or boot on-device with 'muyu-cdsp=1 muyu-cdsp-fw-path=modem:' to load directly from UFS modem_a/b."
    return 2
  fi
  return 0
}

find_probe_bin() {
  if [[ -n "$PROBE_BIN" ]]; then
    [[ -x "$PROBE_BIN" ]] || return 1
    echo "$PROBE_BIN"
    return 0
  fi
  local cand
  for cand in \
    "/Library/Application Support/Muyu/bin/muyu-npu-probe" \
    "$SCRIPT_DIR/../../out/cdsp-npu-arm64e/muyu-npu-probe" \
    "$(command -v muyu-npu-probe 2>/dev/null || true)"; do
    if [[ -n "$cand" && -x "$cand" ]]; then
      echo "$cand"
      return 0
    fi
  done
  return 1
}

run_device_checks() {
  echo "=== [2/2] MuyuCdsp Live Bring-Up Diagnostics ==="
  if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "Error: live MuyuCdsp checks require macOS (Darwin)." >&2
    return 1
  fi

  if command -v ioreg >/dev/null 2>&1; then
    local ioreg_out
    ioreg_out="$(ioreg -rc MuyuCdsp -d 1 2>/dev/null || true)"
    if [[ -z "$ioreg_out" ]]; then
      echo "INFO: MuyuCdsp IOService not present in IORegistry (running on host Mac or kext not in KC)."
      return 2
    fi
    local state
    state="$(printf '%s\n' "$ioreg_out" | awk -F'"' '/"muyu-cdsp-state"/{print $4; exit}')"
    echo "IORegistry MuyuCdsp state: ${state:-unknown}"
    if [[ "$state" == "disabled" ]]; then
      echo "SAFE DEFAULT-OFF VERIFIED: muyu-cdsp=0 (zero hardware touches)."
      echo "To run a one-shot live bring-up test, boot ONCE with:"
      echo "  muyu-cdsp=1 muyu-cdsp-fw-path=modem:"
      echo "or stage cdsp.mbn + cdsp_dtb.mbn on macos_esp:/EFI/UniXNU/firmware/MuyuCdsp/ and boot ONCE with:"
      echo "  muyu-cdsp=1"
      return 2
    fi
  fi

  local probe
  if ! probe="$(find_probe_bin)"; then
    echo "Error: muyu-npu-probe binary not found. Build it with ./userland/cdsp-npu/build-macos-arm64e.sh or pass --probe <path>." >&2
    return 1
  fi

  local args=(--ioreg --caps --ane --ane-tsv "$ANE_TSV")
  local detected_shell=""
  if [[ "$SHELL_EXPLICIT" == "1" ]]; then
    args+=(--shell "$SHELL_PATH")
    if [[ -f "$SHELL_PATH" ]]; then detected_shell="$SHELL_PATH"; fi
  elif detected_shell="$(resolve_shell_candidate)"; then
    :
  fi
  case "$MODE" in
    probe)
      ;;
    ping)
      args+=(--ping)
      if [[ "$USE_USER_PD" == "1" ]]; then args+=(--user-pd); fi
      ;;
    bench)
      args+=(--bench --dtype "$BENCH_DTYPE" --dim "$BENCH_DIM" --iters "$BENCH_ITERS")
      ;;
    all)
      args+=(--ping)
      if [[ "$USE_USER_PD" == "1" ]]; then args+=(--user-pd); fi
      if [[ -n "$detected_shell" ]]; then
        args+=(--bench --dtype "$BENCH_DTYPE" --dim "$BENCH_DIM" --iters "$BENCH_ITERS")
      else
        echo "INFO: Skipping --bench because unsigned PD shell is not staged yet"
      fi
      ;;
  esac

  if [[ "$BENCH_HMX" == "1" ]]; then
    if [[ "$MODE" != "bench" && "$MODE" != "all" ]]; then
      echo "Error: --hmx and --module require --mode bench or all" >&2
      return 1
    fi
    if [[ -z "$detected_shell" ]]; then
      echo "Error: HMX verification requires fastrpc_shell_unsigned_3" >&2
      return 4
    fi
    args+=(--hmx --module "${BENCH_MODULE:-/var/db/muyu-npu/libmuyu_vector.so}")
  fi
  echo "Running: $probe ${args[*]}"
  "$probe" "${args[@]}"
}

inspect_fw_dir "$FW_DIR"
if [[ "$MODE" != "check-fw" ]]; then
  run_device_checks
fi
