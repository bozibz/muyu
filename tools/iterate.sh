#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host-side single-command iteration loop for xiaomipad7pro-macos:
#   --kext-fast build -> deploy -> reboot -> loader (fastboot boot or USB-free normal reboot) -> health -> bench -> verdict
#
# Records wall-clock elapsed_ms for every step and total, emitting JSON report + pass/fail exit code.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
VERDICT_PY="${SCRIPT_DIR}/lab/macos-lab/verdict.py"
DELTA_PY="${SCRIPT_DIR}/lab/macos-lab/delta.py"
MUYU_LAB_LOCAL="${SCRIPT_DIR}/lab/macos-lab/muyu-lab"

TAG="iter-$(date +%Y%m%dT%H%M%S)"
NCM_HOST="${MUYU_NCM_HOST:-169.254.77.2}"
NCM_MAC="${MUYU_NCM_MAC:-2:50:49:41:4e:2}"
WIFI_HOST="${MUYU_HOST:-}"
PROBE_TIMEOUT_S="${MUYU_PROBE_TIMEOUT_S:-1.0}"
HOST=""
HOST_EXPLICIT=0
ENDPOINT_KIND="wifi"
USER_NAME="${MUYU_USER:-muyu}"
OUTPUT_DIR="${MUYU_BUILD_DIR:-$HOME/muyu-build/latest}"
BOOT_IMG=""
BOOT_BIN=""
BASE_BOOT_BIN="${MUYU_BASE_BOOT_BIN:-}"
USE_DELTA=1
ESP_LABEL="${MUYU_ESP_LABEL:-MACOS_ESP}"
BOOT_MODE="auto"
CP1_READY=0
ROUNDS="${MUYU_ROUNDS:-3}"
MIN_FPS="55.0"
MAX_LONG_PCT="15.0"
MAX_SOC_C="80.0"
WAIT_SSH_S=180
WAIT_FASTBOOT_S=90
KEXT_BASE=""
KEXT_NAMES=()
SKIP_BUILD=0
SKIP_DEPLOY=0
SKIP_REBOOT=0
SKIP_BENCH=0
DRY_RUN=0
JSON_OUT=""
ESP_MODE=0
PROVENANCE=1

if [ "${MUYU_CP1_READY:-0}" = "1" ]; then
    CP1_READY=1
fi

while [ $# -gt 0 ]; do
    case "$1" in
        --tag) TAG="$2"; shift 2 ;;
        --host) HOST="$2"; HOST_EXPLICIT=1; shift 2 ;;
        --probe-timeout) PROBE_TIMEOUT_S="$2"; shift 2 ;;
        --user) USER_NAME="$2"; shift 2 ;;
        --output) OUTPUT_DIR="$2"; shift 2 ;;
        --boot-img) BOOT_IMG="$2"; shift 2 ;;
        --boot-bin) BOOT_BIN="$2"; shift 2 ;;
        --base-boot-bin) BASE_BOOT_BIN="$2"; shift 2 ;;
        --delta) USE_DELTA=1; shift ;;
        --no-delta|--full-deploy) USE_DELTA=0; shift ;;
        --esp-label) ESP_LABEL="$2"; shift 2 ;;
        --boot-mode) BOOT_MODE="$2"; shift 2 ;;
        --cp1-ready) CP1_READY=1; shift ;;
        --esp) ESP_MODE=1; shift ;;
        --kext-base) KEXT_BASE="$2"; shift 2 ;;
        --kext-name) KEXT_NAMES+=("$2"); shift 2 ;;
        --rounds) ROUNDS="$2"; shift 2 ;;
        --min-fps) MIN_FPS="$2"; shift 2 ;;
        --max-long-pct) MAX_LONG_PCT="$2"; shift 2 ;;
        --max-soc-c) MAX_SOC_C="$2"; shift 2 ;;
        --wait-ssh) WAIT_SSH_S="$2"; shift 2 ;;
        --wait-fastboot) WAIT_FASTBOOT_S="$2"; shift 2 ;;
        --skip-build) SKIP_BUILD=1; shift ;;
        --skip-deploy) SKIP_DEPLOY=1; shift ;;
        --skip-reboot) SKIP_REBOOT=1; shift ;;
        --skip-bench) SKIP_BENCH=1; shift ;;
        --no-provenance) PROVENANCE=0; shift ;;
        --json-out) JSON_OUT="$2"; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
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

[ -n "$BOOT_IMG" ] || BOOT_IMG="${OUTPUT_DIR}/boot.img"
[ -n "$BOOT_BIN" ] || BOOT_BIN="${OUTPUT_DIR}/BOOT.BIN"

WORK_DIR="${OUTPUT_DIR}/iterate/${TAG}"
mkdir -p "$WORK_DIR"
[ -n "$JSON_OUT" ] || JSON_OUT="${WORK_DIR}/iterate-${TAG}.json"
STEPS_JSON="${WORK_DIR}/steps.json"
HEALTH_JSON="${WORK_DIR}/health.json"
BENCH_JSON="${WORK_DIR}/bench.json"

SSH_OPTS="-o StrictHostKeyChecking=no -o ConnectTimeout=15 -o ServerAliveInterval=10"
REMOTE_LAB="${MUYU_REMOTE_LAB:-/usr/local/libexec/muyu-lab/muyu-lab}"

now_ms() {
    python3 -c 'import time; print(int(time.time() * 1000))'
}

record_step() {
    local name="$1" status="$2" elapsed_ms="$3" detail="$4"
    STEPS_JSON="$STEPS_JSON" STEP_NAME="$name" STEP_STATUS="$status" STEP_MS="$elapsed_ms" STEP_DETAIL="$detail" python3 - <<'PY'
import json, os
from pathlib import Path
p = Path(os.environ["STEPS_JSON"])
data = json.loads(p.read_text(encoding="utf-8")) if p.is_file() else {}
data[os.environ["STEP_NAME"]] = {
    "status": os.environ["STEP_STATUS"],
    "elapsed_ms": int(os.environ["STEP_MS"]),
    "detail": os.environ["STEP_DETAIL"],
}
p.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
PY
    printf '[iterate] %-10s %-4s %6dms  %s\n' "$name" "$status" "$elapsed_ms" "$detail" >&2
}

ssh_run() {
    # shellcheck disable=SC2086
    ssh $SSH_OPTS "${USER_NAME}@${HOST}" "$1"
}

scp_put() {
    # shellcheck disable=SC2086
    scp $SSH_OPTS "$1" "${USER_NAME}@${HOST}:$2"
}

select_endpoint() {
    if [ "$HOST_EXPLICIT" = "1" ]; then
        ENDPOINT_KIND="explicit"
        return 0
    fi
    # Prefer live USB-NCM link-local peer discovered via ARP when MUYU_NCM_HOST is not explicitly overridden.
    if [ -z "${MUYU_NCM_HOST:-}" ] && [ "$DRY_RUN" != "1" ] && command -v arp >/dev/null 2>&1; then
        local ncm_dyn
        ncm_dyn="$(arp -a 2>/dev/null | awk -v mac="$NCM_MAC" 'index($0, mac) {gsub(/[()]/, "", $2); print $2; exit}' || true)"
        if [ -n "$ncm_dyn" ] && nc -z -w 1 "$ncm_dyn" 22 >/dev/null 2>&1; then
            HOST="$ncm_dyn"
            ENDPOINT_KIND="usb-ncm"
            return 0
        fi
    fi
    if [ -x "$MUYU_LAB_LOCAL" ]; then
        local sel_json
        if sel_json="$("$MUYU_LAB_LOCAL" select-host --ncm-host "$NCM_HOST" --wifi-host "$WIFI_HOST" --timeout "$PROBE_TIMEOUT_S" --json 2>/dev/null)"; then
            local parsed
            parsed="$(SEL_JSON="$sel_json" python3 -c 'import json,os; d=json.loads(os.environ["SEL_JSON"]); print(d["host"], d["kind"])' 2>/dev/null || true)"
            if [ -n "$parsed" ]; then
                read -r HOST ENDPOINT_KIND <<< "$parsed"
                return 0
            fi
        fi
    fi
    HOST="$WIFI_HOST"
    ENDPOINT_KIND="wifi"
}

select_endpoint
if [ -z "$HOST" ]; then
    printf '[iterate] error: USB-NCM (%s) unreachable and MUYU_HOST is unset\n' "$NCM_HOST" >&2
    exit 1
fi
printf '[iterate] endpoint=%s (kind=%s ncm=%s wifi=%s)\n' "$HOST" "$ENDPOINT_KIND" "$NCM_HOST" "$WIFI_HOST" >&2

# Initialize empty steps map
printf '{}\n' > "$STEPS_JSON"
ITER_START_MS="$(now_ms)"
FAILED=0
ESP_DEPLOYED=0

sha256_local() {
    local f="$1"
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$f" | awk '{print $1}' | tr 'A-F' 'a-f'
    elif command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$f" | awk '{print $1}' | tr 'A-F' 'a-f'
    else
        echo ""
    fi
}

snapshot_boot_bin() {
    local src="$1" dst="$2"
    [ -f "$src" ] || return 0
    cp -c -f "$src" "$dst" 2>/dev/null || cp -f "$src" "$dst" 2>/dev/null || true
}

# --- Step 1: --kext-fast build (+ optional provenance) ---
s_ms="$(now_ms)"
if [ "$SKIP_BUILD" = "1" ]; then
    record_step "build" "skip" 0 "skipped via --skip-build"
else
    build_cmd=("${REPO_ROOT}/tools/build" "boot" "--kext-fast" "--output" "$OUTPUT_DIR")
    [ "$ESP_MODE" = "1" ] && build_cmd+=("--esp")
    [ -n "$KEXT_BASE" ] && build_cmd+=("--kext-base" "$KEXT_BASE")
    for kn in "${KEXT_NAMES[@]+"${KEXT_NAMES[@]}"}"; do
        build_cmd+=("--kext-name" "$kn")
    done
    if [ "$DRY_RUN" = "1" ]; then
        record_step "build" "pass" "$(( $(now_ms) - s_ms ))" "dry-run: ${build_cmd[*]}"
    else
        if [ -f "$BOOT_BIN" ]; then
            snapshot_boot_bin "$BOOT_BIN" "${OUTPUT_DIR}/BOOT.BIN.prev"
        fi
        if "${build_cmd[@]}" >"${WORK_DIR}/build.log" 2>&1; then
            if [ "$PROVENANCE" = "1" ] && [ -x "${REPO_ROOT}/tools/record-build-provenance.py" ]; then
                python3 "${REPO_ROOT}/tools/record-build-provenance.py" "$TAG" \
                    --output "$OUTPUT_DIR" --out-file "${WORK_DIR}/provenance.json" >/dev/null 2>&1 || true
            fi
            record_step "build" "pass" "$(( $(now_ms) - s_ms ))" "kext-fast build ok"
        else
            record_step "build" "fail" "$(( $(now_ms) - s_ms ))" "build failed (see ${WORK_DIR}/build.log)"
            FAILED=1
        fi
    fi
fi

# --- Step 2: deploy BOOT.BIN to device ESP (4 KB gzipped delta by default, full fallback) ---
s_ms="$(now_ms)"
if [ "$FAILED" = "1" ]; then
    record_step "deploy" "skip" 0 "skipped after build failure"
elif [ "$SKIP_DEPLOY" = "1" ]; then
    record_step "deploy" "skip" 0 "skipped via --skip-deploy"
else
    if [ "$DRY_RUN" = "1" ]; then
        if [ "$USE_DELTA" = "1" ]; then
            record_step "deploy" "pass" "$(( $(now_ms) - s_ms ))" "dry-run: delta deploy (fallback full) ${BOOT_BIN}"
        else
            record_step "deploy" "pass" "$(( $(now_ms) - s_ms ))" "dry-run: stage & atomic deploy ${BOOT_BIN}"
        fi
        [ "$ESP_MODE" = "1" ] && ESP_DEPLOYED=1
    else
        if [ -f "$BOOT_BIN" ]; then
            HOST_BOOT_SHA="$(sha256_local "$BOOT_BIN")"
            deploy_done=0
            deploy_detail=""
            if [ -n "$HOST_BOOT_SHA" ] && [ "$USE_DELTA" = "1" ] && [ -f "$DELTA_PY" ]; then
                REMOTE_BOOT_PATH="/Volumes/${ESP_LABEL}/EFI/DARWIN/BOOT.BIN"
                # Auto-mount the ESP before hashing when it is not yet mounted at /Volumes/<label>.
                REMOTE_BASE_SHA="$(ssh_run "if [ ! -f ${REMOTE_BOOT_PATH} ]; then sudo diskutil mount ${ESP_LABEL} >/dev/null 2>&1 || true; fi; shasum -a 256 ${REMOTE_BOOT_PATH} 2>/dev/null | awk '{print \$1}'" 2>/dev/null | tr 'A-F' 'a-f' | tr -d ' \t\r\n' || true)"
                if [[ "$REMOTE_BASE_SHA" =~ ^[0-9a-f]{64}$ ]]; then
                    MATCHED_BASE=""
                    for cand in "$BASE_BOOT_BIN" "${OUTPUT_DIR}/BOOT.BIN.last-deployed" "${OUTPUT_DIR}/BOOT.PREV.BIN" "${OUTPUT_DIR}/BOOT.BIN.prev"; do
                        if [ -n "$cand" ] && [ -f "$cand" ]; then
                            cand_sha="$(sha256_local "$cand")"
                            if [ "$cand_sha" = "$REMOTE_BASE_SHA" ]; then
                                MATCHED_BASE="$cand"
                                break
                            fi
                        fi
                    done
                    if [ -n "$MATCHED_BASE" ]; then
                        DELTA_PATCH="${WORK_DIR}/boot.delta.gz"
                        if python3 "$DELTA_PY" generate "$MATCHED_BASE" "$BOOT_BIN" "$DELTA_PATCH" >"${WORK_DIR}/delta.json" 2>"${WORK_DIR}/delta.err"; then
                            DELTA_BYTES="$(wc -c < "$DELTA_PATCH" | tr -d ' \t\r\n')"
                            if scp_put "$DELTA_PATCH" "/tmp/BOOT.BIN.delta.gz" >/dev/null 2>"${WORK_DIR}/deploy.err" \
                                && ssh_run "sudo ${REMOTE_LAB} deploy --legacy-swap --delta /tmp/BOOT.BIN.delta.gz --expect-sha256 ${HOST_BOOT_SHA}" >"${WORK_DIR}/deploy.json" 2>>"${WORK_DIR}/deploy.err"; then
                                deploy_done=1
                                deploy_detail="delta ESP deploy verified (patch=${DELTA_BYTES}B sha256=${HOST_BOOT_SHA:0:12})"
                            else
                                printf '[iterate] delta deploy failed; falling back to full BOOT.BIN stream\n' >&2
                            fi
                            ssh_run "rm -f /tmp/BOOT.BIN.delta.gz" >/dev/null 2>&1 || true
                        else
                            printf '[iterate] delta generation failed; falling back to full BOOT.BIN stream\n' >&2
                        fi
                    else
                        printf '[iterate] no local base BOOT.BIN matches tablet sha256=%s; falling back to full stream\n' "${REMOTE_BASE_SHA:0:12}" >&2
                    fi
                else
                    printf '[iterate] could not read tablet BOOT.BIN sha256; falling back to full stream\n' >&2
                fi
            fi

            if [ "$deploy_done" = "0" ]; then
                if [ -n "$HOST_BOOT_SHA" ] && scp_put "$BOOT_BIN" "/tmp/BOOT.BIN.stage" >/dev/null 2>&1 \
                    && ssh_run "sudo ${REMOTE_LAB} deploy --legacy-swap --boot-bin /tmp/BOOT.BIN.stage --expect-sha256 ${HOST_BOOT_SHA}" >"${WORK_DIR}/deploy.json" 2>"${WORK_DIR}/deploy.err"; then
                    deploy_done=1
                    deploy_detail="atomic ESP deploy verified (full sha256=${HOST_BOOT_SHA:0:12})"
                fi
                ssh_run "rm -f /tmp/BOOT.BIN.stage" >/dev/null 2>&1 || true
            fi

            if [ "$deploy_done" = "1" ]; then
                snapshot_boot_bin "$BOOT_BIN" "${OUTPUT_DIR}/BOOT.BIN.last-deployed"
                ESP_DEPLOYED=1
                record_step "deploy" "pass" "$(( $(now_ms) - s_ms ))" "$deploy_detail"
            else
                record_step "deploy" "fail" "$(( $(now_ms) - s_ms ))" "deploy failed (see ${WORK_DIR}/deploy.err)"
                FAILED=1
            fi
        else
            record_step "deploy" "fail" "$(( $(now_ms) - s_ms ))" "missing BOOT.BIN: ${BOOT_BIN}"
            FAILED=1
        fi
    fi
fi

# --- Determine effective boot mode (fastboot vs USB-free normal reboot) ---
bm_args=(boot-mode --requested "$BOOT_MODE")
[ "$CP1_READY" = "1" ] && bm_args+=(--cp1-ready)
[ "$ESP_DEPLOYED" = "1" ] && bm_args+=(--esp-deployed)
[ -f "$HEALTH_JSON" ] && bm_args+=(--health-json "$HEALTH_JSON")
EFFECTIVE_BOOT_MODE="$(python3 "$VERDICT_PY" "${bm_args[@]}")"
printf '[iterate] effective_boot_mode=%s (requested=%s cp1_ready=%s esp_deployed=%s)\n' \
    "$EFFECTIVE_BOOT_MODE" "$BOOT_MODE" "$CP1_READY" "$ESP_DEPLOYED" >&2

# --- Step 3: reboot ---
s_ms="$(now_ms)"
if [ "$FAILED" = "1" ]; then
    record_step "reboot" "skip" 0 "skipped after prior failure"
elif [ "$SKIP_REBOOT" = "1" ]; then
    record_step "reboot" "skip" 0 "skipped via --skip-reboot"
elif [ "$DRY_RUN" = "1" ]; then
    record_step "reboot" "pass" "$(( $(now_ms) - s_ms ))" "dry-run: trigger reboot (mode=${EFFECTIVE_BOOT_MODE})"
else
    if ssh_run "sudo /sbin/reboot" >/dev/null 2>"${WORK_DIR}/reboot.err"; then
        sleep 3
        record_step "reboot" "pass" "$(( $(now_ms) - s_ms ))" "reboot triggered (mode=${EFFECTIVE_BOOT_MODE})"
    else
        record_step "reboot" "fail" "$(( $(now_ms) - s_ms ))" "reboot SSH failed (see ${WORK_DIR}/reboot.err)"
        FAILED=1
    fi
fi

# --- Step 4: loader (fastboot boot OR USB-free normal wait) ---
s_ms="$(now_ms)"
if [ "$FAILED" = "1" ]; then
    record_step "loader" "skip" 0 "skipped after prior failure"
elif [ "$SKIP_REBOOT" = "1" ]; then
    record_step "loader" "skip" 0 "skipped via --skip-reboot"
elif [ "$EFFECTIVE_BOOT_MODE" = "normal" ]; then
    record_step "loader" "skip" 0 "USB-free normal reboot (CP1 ESP boot chain)"
elif [ "$DRY_RUN" = "1" ]; then
    record_step "loader" "pass" "$(( $(now_ms) - s_ms ))" "dry-run: fastboot boot ${BOOT_IMG}"
else
    waited=0
    fb_ok=0
    while [ "$waited" -lt "$WAIT_FASTBOOT_S" ]; do
        if fastboot devices 2>/dev/null | grep -q fastboot; then
            if fastboot boot "$BOOT_IMG" >"${WORK_DIR}/fastboot.log" 2>&1; then
                fb_ok=1
            fi
            break
        fi
        sleep 2
        waited=$((waited + 2))
    done
    if [ "$fb_ok" = "1" ]; then
        record_step "loader" "pass" "$(( $(now_ms) - s_ms ))" "fastboot boot ok (${BOOT_IMG})"
    else
        record_step "loader" "fail" "$(( $(now_ms) - s_ms ))" "fastboot boot failed or timed out"
        FAILED=1
    fi
fi

# --- Step 5: health ---
s_ms="$(now_ms)"
if [ "$FAILED" = "1" ]; then
    record_step "health" "skip" 0 "skipped after prior failure"
elif [ "$DRY_RUN" = "1" ]; then
    cat >"$HEALTH_JSON" <<'EOF'
{"ok":true,"command":"health","dry_run":true,"windowserver":{"pid":100},"thermal":{"soc_c":40.0}}
EOF
    record_step "health" "pass" "$(( $(now_ms) - s_ms ))" "dry-run: health ok"
else
    waited=0
    h_ok=0
    while [ "$waited" -lt "$WAIT_SSH_S" ]; do
        if [ "$HOST_EXPLICIT" != "1" ]; then
            select_endpoint
        fi
        if ssh_run "${REMOTE_LAB} health" >"$HEALTH_JSON" 2>"${WORK_DIR}/health.err" && [ -s "$HEALTH_JSON" ]; then
            h_ok=1
            break
        fi
        sleep 5
        waited=$((waited + 5))
    done
    if [ "$h_ok" = "1" ]; then
        record_step "health" "pass" "$(( $(now_ms) - s_ms ))" "health collected"
    else
        record_step "health" "fail" "$(( $(now_ms) - s_ms ))" "health timed out waiting for ${HOST}"
        FAILED=1
    fi
fi

# --- Step 6: bench ---
s_ms="$(now_ms)"
if [ "$FAILED" = "1" ]; then
    record_step "bench" "skip" 0 "skipped after prior failure"
elif [ "$SKIP_BENCH" = "1" ]; then
    record_step "bench" "skip" 0 "skipped via --skip-bench"
elif [ "$DRY_RUN" = "1" ]; then
    cat >"$BENCH_JSON" <<'EOF'
{"ok":true,"command":"bench","dry_run":true,"results":[{"avg_fps":120.0,"long_frame_pct":0.5,"dpu_work_p50_us":950.0,"peak_soc_c":46.0}]}
EOF
    record_step "bench" "pass" "$(( $(now_ms) - s_ms ))" "dry-run: bench ok"
else
    if ssh_run "sudo ${REMOTE_LAB} bench --mode local --tag ${TAG} --rounds ${ROUNDS}" >"$BENCH_JSON" 2>"${WORK_DIR}/bench.err"; then
        record_step "bench" "pass" "$(( $(now_ms) - s_ms ))" "bench ${ROUNDS} rounds ok"
    else
        record_step "bench" "fail" "$(( $(now_ms) - s_ms ))" "bench failed (see ${WORK_DIR}/bench.err)"
        FAILED=1
    fi
fi

# --- Step 7: verdict ---
verdict_args=(
    evaluate
    --steps-json "$STEPS_JSON"
    --min-fps "$MIN_FPS"
    --max-long-pct "$MAX_LONG_PCT"
    --max-soc-c "$MAX_SOC_C"
    --out "$JSON_OUT"
)
[ -f "$HEALTH_JSON" ] && verdict_args+=(--health-json "$HEALTH_JSON")
[ -f "$BENCH_JSON" ] && verdict_args+=(--bench-json "$BENCH_JSON")
[ "$SKIP_BENCH" = "1" ] && verdict_args+=(--no-require-bench)

VERDICT_RC=0
python3 "$VERDICT_PY" "${verdict_args[@]}" || VERDICT_RC=$?
TOTAL_MS="$(( $(now_ms) - ITER_START_MS ))"
printf '[iterate] total_wall_ms=%d boot_mode=%s report=%s\n' "$TOTAL_MS" "$EFFECTIVE_BOOT_MODE" "$JSON_OUT" >&2
exit "$VERDICT_RC"
