/* SPDX-License-Identifier: MIT */
/* Pure adaptive backoff policy and telemetry helpers for the GPU mailbox poller (Scheme A).
 * Kept kernel-header-free for host unit testing.
 *
 * Worst-case additional wake latency equals max_ms (clamped to 1..64 ms; A/B levels: 1, 4, 16, 64 ms).
 * (最坏情况下的附加延迟等于 max_ms。) */
#pragma once

#include <stdint.h>

namespace native_adreno_mailbox {

constexpr uint32_t kMinBackoffMs = 1u;
constexpr uint32_t kMaxBackoffMsLimit = 64u;
constexpr uint32_t kDefaultBackoffMs = kMaxBackoffMsLimit; // 1..64 ms adaptive backoff (15.6 wakes/s idle vs 1000 wakes/s)

inline uint32_t clampBackoffMaxMs(int raw)
{
    if (raw <= int(kMinBackoffMs)) return kMinBackoffMs;
    if (raw >= int(kMaxBackoffMsLimit)) return kMaxBackoffMsLimit;
    return uint32_t(raw);
}

inline bool adaptiveEnabled(uint32_t maxMs)
{
    return clampBackoffMaxMs(int(maxMs)) > kMinBackoffMs;
}

struct Backoff {
    uint32_t currentMs = kMinBackoffMs;
    uint32_t idleRounds = 0u;
    uint64_t activeRequests = 0u;

    void reset()
    {
        currentMs = kMinBackoffMs;
        idleRounds = 0u;
    }

    uint32_t nextSleepMs(uint32_t maxMs) const
    {
        const uint32_t cap = maxMs <= kMinBackoffMs ? kMinBackoffMs
                           : maxMs >= kMaxBackoffMsLimit ? kMaxBackoffMsLimit
                           : maxMs;
        if (cap <= kMinBackoffMs) return kMinBackoffMs;
        return currentMs > cap ? cap : currentMs;
    }

    void onIdle(uint32_t maxMs)
    {
        const uint32_t cap = maxMs <= kMinBackoffMs ? kMinBackoffMs
                           : maxMs >= kMaxBackoffMsLimit ? kMaxBackoffMsLimit
                           : maxMs;
        if (cap <= kMinBackoffMs) {
            reset();
            return;
        }
        ++idleRounds;
        if (currentMs < cap) {
            const uint32_t doubled = currentMs > cap / 2u ? cap : currentMs * 2u;
            currentMs = doubled < kMinBackoffMs ? kMinBackoffMs : doubled;
        } else {
            currentMs = cap;
        }
    }

    // Called after an idle wait returns.
    // On early wakeup (IOLockWakeup), pending request, or owner change: reset to 1 ms and do NOT call onIdle().
    void onWaitDone(bool timedOut, bool hasNewRequest, bool ownerChanged, uint32_t maxMs)
    {
        if (!timedOut || hasNewRequest || ownerChanged) {
            reset();
            return;
        }
        onIdle(maxMs);
    }

    void onRequest()
    {
        ++activeRequests;
        reset();
    }
};

struct Stats {
    volatile uint64_t calls = 0u;
    volatile uint64_t maxLatUs = 0u;

    // Measurement scope: in-kernel mailbox request handling latency in microseconds,
    // from observing request != response until publishing words[2] = request (worst-case
    // added sleep latency before wakeup equals max_ms).
    void recordCall(uint64_t latUs)
    {
        __atomic_fetch_add(&calls, 1u, __ATOMIC_RELAXED);
        uint64_t cur = __atomic_load_n(&maxLatUs, __ATOMIC_RELAXED);
        while (latUs > cur &&
               !__atomic_compare_exchange_n(&maxLatUs, &cur, latUs, true,
                                             __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }

    uint64_t callCount() const { return __atomic_load_n(&calls, __ATOMIC_ACQUIRE); }
    uint64_t maxLatencyUs() const { return __atomic_load_n(&maxLatUs, __ATOMIC_ACQUIRE); }
};

} // namespace native_adreno_mailbox
