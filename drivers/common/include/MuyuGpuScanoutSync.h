// SPDX-License-Identifier: BSD-2-Clause-Patent
// Platform-function ABI for per-surface GPU <-> Display scanout fence sync between MuyuGpu and NativeGopDisplay.
// Neither kext links directly against the other; both include drivers/common/include/.
#pragma once
#include <stdint.h>

static constexpr const char *kMuyuGpuSurfaceFencesFunction = "native-adreno-surface-fences";
static constexpr const char *kMuyuGpuScanoutClaimFunction = "native-adreno-scanout-claim";

enum : uint32_t {
    kMuyuGpuSurfaceMaxKeys = 4u,
    kMuyuGpuSurfaceSyncOkSame = 1u,      // per-surface fence == global submitted
    kMuyuGpuSurfaceSyncOkEarlier = 2u,   // per-surface fence strictly earlier than global submitted (spurious wait elided!)
    kMuyuGpuSurfaceSyncTryLockBusy = 3u,
    kMuyuGpuSurfaceSyncAliasMixed = 4u,
    kMuyuGpuSurfaceSyncNotReady = 5u,
    kMuyuGpuSurfaceSyncBadKey = 6u,
    kMuyuGpuSurfaceSyncFallbackJob = 7u,
    kMuyuGpuSurfaceSyncRecoveryDrain = 8u,
    kMuyuGpuSurfaceSyncDiffExtent = 9u,
    kMuyuGpuSurfaceSyncNoProof = 10u,
    kMuyuGpuSurfaceSyncStatusMask = 0xffu,
    kMuyuGpuSurfaceSyncFlagPartialAlias = 0x100u,
};

struct MuyuGpuSurfaceKey {
    uint64_t firstPa = 0;
    uint64_t middlePa = 0;
    uint64_t lastPa = 0;
    uint32_t iova = 0;
    uint32_t pages = 0;
    uint64_t mapping = 0;
};

struct MuyuGpuSurfaceFenceQuery {
    uint32_t count = 0;
    uint32_t reserved = 0;
    MuyuGpuSurfaceKey keys[kMuyuGpuSurfaceMaxKeys]{};
    uint32_t issued = 0;
    uint32_t retired = 0;
    uint32_t status = 0;
    uint32_t recoveryEpoch = 0;
    bool ok = false;
};

enum : uint32_t {
    kMuyuGpuScanoutClaimOpTake = 0u,
    kMuyuGpuScanoutClaimOpPoll = 1u,
    kMuyuGpuScanoutClaimInvalid = 0u,
    kMuyuGpuScanoutClaimPending = 1u,
    kMuyuGpuScanoutClaimComplete = 2u,
};

struct MuyuGpuScanoutClaimFence {
    uint64_t faults = 0;
    uint64_t suspends = 0;
    uint32_t fence = 0;
    uint32_t ring = 0;
    uint64_t connection = 0;
};

struct MuyuGpuScanoutClaimQuery {
    uint32_t op = 0;
    uint32_t surface = 0;
    uint32_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pollState = 0;
    MuyuGpuScanoutClaimFence fence{};
    bool ok = false;
};
