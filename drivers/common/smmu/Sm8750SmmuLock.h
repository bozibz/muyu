// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <stdint.h>

extern "C" volatile uint32_t sm8750_apps_smmu_owner;
extern "C" volatile uint32_t sm8750_gcc_vote_owner;

inline bool sm8750AppsSmmuAcquire(uint32_t tag, uint32_t stepUs = 5, uint32_t maxSteps = 500000)
{
    if (!tag || !maxSteps) return false;
    const uint64_t totalBudgetUs = static_cast<uint64_t>(stepUs) * static_cast<uint64_t>(maxSteps);
    // Short spin phase (~200 us) for uncontended / fast handoffs, then yield
    // via IOSleep(1) so contention never burns 100% CPU for up to 2.5 s.
    const uint32_t spinUs = stepUs ? stepUs : 1u;
    const uint64_t spinLimitUs = (totalBudgetUs < 200u) ? totalBudgetUs : 200u;
    uint64_t waitedUs = 0;
    while (waitedUs < spinLimitUs) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_apps_smmu_owner, &expected, tag, false,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return true;
        }
        IODelay(spinUs);
        waitedUs += spinUs;
    }
    if (waitedUs >= totalBudgetUs) {
        uint32_t expected = 0;
        return __atomic_compare_exchange_n(&sm8750_apps_smmu_owner, &expected, tag, false,
                                           __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    }
    while (waitedUs < totalBudgetUs) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_apps_smmu_owner, &expected, tag, false,
                                          __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return true;
        }
        IOSleep(1);
        waitedUs += 1000u;
    }
    return false;
}

inline bool sm8750AppsSmmuRelease(uint32_t tag)
{
    if (!tag) return false;
    uint32_t expected = tag;
    return __atomic_compare_exchange_n(&sm8750_apps_smmu_owner, &expected, 0u, false,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// Legacy untagged overload kept temporarily for external callers outside drivers/common/.
inline void sm8750AppsSmmuRelease()
{
    __atomic_store_n(&sm8750_apps_smmu_owner, 0u, __ATOMIC_RELEASE);
}

struct Sm8750AppsSmmuGuard {
    uint32_t ownerTag = 0;
    bool held = false;
    explicit Sm8750AppsSmmuGuard(uint32_t tag, uint32_t stepUs = 5, uint32_t maxSteps = 500000)
        : ownerTag(tag), held(sm8750AppsSmmuAcquire(tag, stepUs, maxSteps)) {}
    ~Sm8750AppsSmmuGuard() { release(); }
    void release() {
        if (held) {
            sm8750AppsSmmuRelease(ownerTag);
            held = false;
        }
    }
    Sm8750AppsSmmuGuard(const Sm8750AppsSmmuGuard &) = delete;
    Sm8750AppsSmmuGuard &operator=(const Sm8750AppsSmmuGuard &) = delete;
};
