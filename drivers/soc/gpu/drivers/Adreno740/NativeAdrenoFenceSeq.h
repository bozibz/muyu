/* SPDX-License-Identifier: MIT */
/* Ported from Snapdragon8Elite-Hackintosh TASK-BO-LIFETIME-001 (MIT). */
#ifndef NATIVE_ADRENO_FENCE_SEQ_H
#define NATIVE_ADRENO_FENCE_SEQ_H

#include <stdint.h>

/* ABI v2 reserves zero as the not-issued / no-fence sentinel. Sequence
 * comparisons are valid while the live interval is shorter than 2^31. */
constexpr uint32_t NativeAdrenoNextFence(uint32_t fence)
{
    return fence == UINT32_MAX ? 1u : fence + 1u;
}

constexpr bool NativeAdrenoFenceAfter(uint32_t a, uint32_t b)
{
    if (a == 0u || b == 0u) return false;
    const uint32_t distance = a - b;
    return distance != 0u && distance < 0x80000000u;
}

constexpr bool NativeAdrenoFenceAtOrAfter(uint32_t a, uint32_t b)
{
    return a != 0u && b != 0u && (a - b) < 0x80000000u;
}

/* Count sequence steps over the reserved zero hole. */
constexpr uint32_t NativeAdrenoFenceDistance(uint32_t from, uint32_t to)
{
    return to - from - uint32_t(to < from);
}

constexpr uint32_t NativeAdrenoFenceBack(uint32_t fence, uint32_t steps)
{
    return fence - steps - uint32_t(fence <= steps);
}

#endif /* NATIVE_ADRENO_FENCE_SEQ_H */
