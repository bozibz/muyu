#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host unit tests (ASan + UBSan by default) for Wave Z44 GPU KMD + DCVS + Track 3 items.
set -euo pipefail

TESTS_DIR=$(cd "$(dirname "$0")" && pwd)
GPU_DIR=$(cd "$TESTS_DIR/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

SAN_FLAGS=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
if [[ ${1:-} == --no-sanitize ]]; then
  SAN_FLAGS=(-O2)
fi

CC=${CC:-clang}
CXX=${CXX:-clang++}
WARN_FLAGS=(-Wall -Wextra -Werror)

"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KPaged.c" -o "$TMP/ArmSmmu4KPaged.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KProgram.c" -o "$TMP/ArmSmmu4KProgram.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KContext.c" -o "$TMP/ArmSmmu4KContext.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -c "$GPU_DIR/kits/AdrenoPM4/AdrenoPM4.c" -o "$TMP/AdrenoPM4.o"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_kmd_dcvs_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_kmd_dcvs_host"
"$TMP/gpu_kmd_dcvs_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_preempt_sched_l2block_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_preempt_sched_l2block_host"
"$TMP/gpu_preempt_sched_l2block_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  "$TESTS_DIR/gpu_cache_wc_host.cpp" \
  "$GPU_DIR/core/GpuCache.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  -o "$TMP/gpu_cache_wc_host"
"$TMP/gpu_cache_wc_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_sandbox_pin_host.cpp" \
  "$GPU_DIR/core/GpuCache.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_sandbox_pin_host"
"$TMP/gpu_sandbox_pin_host"

"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KStreams.c" -o "$TMP/ArmSmmu4KStreams.o"
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_suspend_smmu_host.cpp" \
  "$TMP/ArmSmmu4KStreams.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_suspend_smmu_host"
"$TMP/gpu_suspend_smmu_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_surface_pin_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_surface_pin_host"
"$TMP/gpu_surface_pin_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_pin_deep_cut_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_pin_deep_cut_host"
"$TMP/gpu_pin_deep_cut_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_s2idle_suspend_abort_lose_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_s2idle_suspend_abort_lose_host"
"$TMP/gpu_s2idle_suspend_abort_lose_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_pin_counters_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_pin_counters_host"
"$TMP/gpu_pin_counters_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_noncontig_tables_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_noncontig_tables_host"
"$TMP/gpu_noncontig_tables_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -DMUYU_GPU_HOST_TEST_EXACT_WAIT=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_kmd_isolation_sched_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_kmd_isolation_sched_host"
"$TMP/gpu_kmd_isolation_sched_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_fairshare_probe_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_fairshare_probe_host"
"$TMP/gpu_fairshare_probe_host"

"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/AdrenoFirmware" \
  -c "$GPU_DIR/kits/AdrenoFirmware/AdrenoHfi.c" -o "$TMP/AdrenoHfi.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/AdrenoFirmware" \
  -c "$GPU_DIR/kits/AdrenoFirmware/AdrenoHfiStartup.c" -o "$TMP/AdrenoHfiStartup.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/AdrenoFirmware" \
  -c "$GPU_DIR/kits/AdrenoFirmware/AdrenoHfiVotes.c" -o "$TMP/AdrenoHfiVotes.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/package" -I "$GPU_DIR/generated" -I "$GPU_DIR/kits/AdrenoFirmware" \
  -c "$GPU_DIR/package/ShengGmuVotes.c" -o "$TMP/ShengGmuVotes.o"
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/package" -I "$GPU_DIR/kits/AdrenoFirmware" \
  "$TESTS_DIR/gpu_gx_clock_acd_host.cpp" \
  "$TMP/ShengGmuVotes.o" \
  "$TMP/AdrenoHfiVotes.o" \
  "$TMP/AdrenoHfiStartup.o" \
  "$TMP/AdrenoHfi.o" \
  -o "$TMP/gpu_gx_clock_acd_host"
"$TMP/gpu_gx_clock_acd_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_llcc_mair_telemetry_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_llcc_mair_telemetry_host"
"$TMP/gpu_llcc_mair_telemetry_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" -pthread \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$GPU_DIR/macos/tests/stubs_turnip" \
  -I "$GPU_DIR/macos/tests/stubs_mem" \
  -I "$GPU_DIR" \
  -I "$GPU_DIR/core" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_huge2m_l2block_host.cpp" \
  "$GPU_DIR/core/GpuDevice.cpp" \
  "$GPU_DIR/core/GpuResidency.cpp" \
  "$GPU_DIR/core/GpuScheduler.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/gpu_huge2m_l2block_host"
"$TMP/gpu_huge2m_l2block_host"

"$CXX" -std=c++20 -pthread "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/macos/tests/stubs" \
  -I "$GPU_DIR/../../common/include" \
  -I "$GPU_DIR/drivers/Adreno740" \
  -I "$GPU_DIR/kits/AdrenoPM4" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/gpu_adreno740_parity_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoUserClient.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoSubmit.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoVm.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  -o "$TMP/gpu_adreno740_parity_host"
"$TMP/gpu_adreno740_parity_host"

"$CXX" -std=c++20 -pthread "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/macos/tests/stubs" \
  -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" \
  "$TESTS_DIR/gpu_s2idle_wake_reboot_fixes_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoTimer.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoProfile.cpp" \
  -o "$TMP/gpu_s2idle_wake_reboot_fixes_host"
"$TMP/gpu_s2idle_wake_reboot_fixes_host"
