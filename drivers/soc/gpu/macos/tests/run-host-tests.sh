#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host unit tests (ASan + UBSan by default) for Xiaomi Pad 7 Pro (muyu) Adreno 735 KMD helpers.
set -euo pipefail

TESTS_DIR=$(cd "$(dirname "$0")" && pwd)
GPU_DIR=$(cd "$TESTS_DIR/../.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

SAN_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer)
if [[ ${1:-} == --no-sanitize ]]; then
  SAN_FLAGS=()
fi

CXX=${CXX:-clang++}
CC=${CC:-clang}
WARN_FLAGS=(-Wall -Wextra -Werror)

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/package" \
  "$TESTS_DIR/muyu_gpu_dcvs_host.cpp" -o "$TMP/muyu_gpu_dcvs_host"
"$TMP/muyu_gpu_dcvs_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/package" \
  "$TESTS_DIR/muyu_gpu_llcc_host.cpp" -o "$TMP/muyu_gpu_llcc_host"
"$TMP/muyu_gpu_llcc_host"

"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$TESTS_DIR/stubs" -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/AdrenoPM4" \
  -c "$GPU_DIR/kits/AdrenoPM4/AdrenoPM4.c" -o "$TMP/AdrenoPM4.o"
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$TESTS_DIR/stubs" -I "$GPU_DIR/package" -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/AdrenoPM4" \
  "$TESTS_DIR/muyu_ifpc_pwrup_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPwrup.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoTimer.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoProfile.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  -o "$TMP/muyu_ifpc_pwrup_host"
"$TMP/muyu_ifpc_pwrup_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$TESTS_DIR/stubs" -I "$GPU_DIR/../../common/include" -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/AdrenoPM4" -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/muyu_submit_manifest_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoUserClient.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoSubmit.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoVm.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  -o "$TMP/muyu_submit_manifest_host"
"$TMP/muyu_submit_manifest_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$TESTS_DIR/stubs" -I "$GPU_DIR/../../common/include" -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/AdrenoPM4" -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/muyu_gl_broker_scanout_sync_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoUserClient.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoSubmit.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoVm.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoRing.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoPreempt.cpp" \
  "$TMP/AdrenoPM4.o" \
  -o "$TMP/muyu_gl_broker_scanout_sync_host"
"$TMP/muyu_gl_broker_scanout_sync_host"

"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/AdrenoFirmware" \
  -c "$GPU_DIR/kits/AdrenoFirmware/AdrenoHfi.c" -o "$TMP/AdrenoHfi.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/AdrenoFirmware" \
  -c "$GPU_DIR/kits/AdrenoFirmware/AdrenoHfiStartup.c" -o "$TMP/AdrenoHfiStartup.o"
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/AdrenoFirmware" \
  "$TESTS_DIR/muyu_hfi_startup_host.cpp" \
  "$TMP/AdrenoHfi.o" \
  "$TMP/AdrenoHfiStartup.o" \
  -o "$TMP/muyu_hfi_startup_host"
"$TMP/muyu_hfi_startup_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$TESTS_DIR/stubs_mem" -I "$GPU_DIR/drivers/Adreno740" \
  "$TESTS_DIR/muyu_cache_mode_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoCpu.cpp" \
  -o "$TMP/muyu_cache_mode_host"
"$TMP/muyu_cache_mode_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$TESTS_DIR/stubs_mem" -I "$GPU_DIR/drivers/Adreno740" \
  "$TESTS_DIR/muyu_memory_reassert_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoMemory.cpp" \
  -o "$TMP/muyu_memory_reassert_host"
"$TMP/muyu_memory_reassert_host"

"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KContext.c" -o "$TMP/ArmSmmu4KContext.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KProgram.c" -o "$TMP/ArmSmmu4KProgram.o"
"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KLive.c" -o "$TMP/ArmSmmu4KLive.o"
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$TESTS_DIR/stubs_mem" -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/muyu_smmu_table_pages_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoSmmuMemory.cpp" \
  "$TMP/ArmSmmu4KLive.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/muyu_smmu_table_pages_host"
"$TMP/muyu_smmu_table_pages_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/drivers/Adreno740" \
  "$TESTS_DIR/muyu_mailbox_backoff_host.cpp" \
  -o "$TMP/muyu_mailbox_backoff_host"
"$TMP/muyu_mailbox_backoff_host"

"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KStreams.c" -o "$TMP/ArmSmmu4KStreams.o"
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$TESTS_DIR/stubs_mem" -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/muyu_smmu_collapse_restore_host.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoSmmuContext.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoSmmuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoGmuContext.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoGmuMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoMemory.cpp" \
  "$GPU_DIR/drivers/Adreno740/NativeAdrenoVm.cpp" \
  "$TMP/ArmSmmu4KLive.o" \
  "$TMP/ArmSmmu4KStreams.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/muyu_smmu_collapse_restore_host"
"$TMP/muyu_smmu_collapse_restore_host"

"$CC" -std=c11 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -I "$GPU_DIR/kits/ArmSmmu4K" \
  -c "$GPU_DIR/kits/ArmSmmu4K/ArmSmmu4KPaged.c" -o "$TMP/ArmSmmu4KPaged.o"
"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$TESTS_DIR/stubs_turnip" -I "$TESTS_DIR/stubs_mem" -I "$GPU_DIR" -I "$GPU_DIR/core" -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/muyu_turnip_smmu_space_host.cpp" \
  "$GPU_DIR/core/GpuSpace.cpp" \
  "$GPU_DIR/core/GpuMemory.cpp" \
  "$TMP/ArmSmmu4KPaged.o" \
  "$TMP/ArmSmmu4KProgram.o" \
  "$TMP/ArmSmmu4KContext.o" \
  -o "$TMP/muyu_turnip_smmu_space_host"
"$TMP/muyu_turnip_smmu_space_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$TESTS_DIR/stubs_turnip" -I "$TESTS_DIR/stubs_mem" -I "$GPU_DIR" -I "$GPU_DIR/core" -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/AdrenoPM4" -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/muyu_turnip_core_governor_host.cpp" \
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
  -o "$TMP/muyu_turnip_core_governor_host"
"$TMP/muyu_turnip_core_governor_host"

"$CXX" -std=c++20 "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$TESTS_DIR/stubs_turnip" -I "$TESTS_DIR/stubs_mem" -I "$GPU_DIR" -I "$GPU_DIR/core" -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/AdrenoPM4" -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/muyu_turnip_preempt_s2idle_host.cpp" \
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
  -o "$TMP/muyu_turnip_preempt_s2idle_host"
"$TMP/muyu_turnip_preempt_s2idle_host"

"$CXX" -std=c++20 -pthread "${WARN_FLAGS[@]}" "${SAN_FLAGS[@]}" \
  -DMUYU_GPU_CORE_HOST_TEST=1 \
  -I "$TESTS_DIR/stubs_turnip" -I "$TESTS_DIR/stubs_mem" -I "$GPU_DIR" -I "$GPU_DIR/core" -I "$GPU_DIR/package" \
  -I "$GPU_DIR/drivers/Adreno740" -I "$GPU_DIR/kits/AdrenoPM4" -I "$GPU_DIR/kits/ArmSmmu4K" \
  "$TESTS_DIR/muyu_turnip_preempt_observability_host.cpp" \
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
  -o "$TMP/muyu_turnip_preempt_observability_host"
"$TMP/muyu_turnip_preempt_observability_host"
