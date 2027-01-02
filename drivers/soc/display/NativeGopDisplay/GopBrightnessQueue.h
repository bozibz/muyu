// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gopbrightness {

// Producers publish a complete 16.16 request in one store. The gated swap
// work loop owns all retry state. Zero is a valid request, never a sentinel.
struct Queue {
    static constexpr int32_t none = -1;
    int32_t incoming = none;
    int32_t pending = none;
    uint64_t firstMs = 0, dueMs = 0;
    unsigned retries = 0;
    uint32_t deferred = 0, recovered = 0, abandoned = 0;

    void submit(int32_t fixed) { __atomic_store_n(&incoming, fixed, __ATOMIC_RELEASE); }

    bool hasWork() const {
        return pending != none || __atomic_load_n(&incoming, __ATOMIC_ACQUIRE) != none;
    }

    int32_t take(uint64_t now, int32_t accepted) {
        const int32_t fresh = __atomic_exchange_n(&incoming, none, __ATOMIC_ACQ_REL);
        if (fresh != none && fresh != pending) {
            pending = fresh == accepted ? none : fresh;
            firstMs = dueMs = now;
            retries = 0;
        }
        if (pending == none) return none;
        if (now < firstMs || now - firstMs > 2000) {
            // No late replay after a prolonged gap between active swaps.
            if (fresh == none) {
                ++abandoned;
                pending = none;
                return none;
            }
            firstMs = dueMs = now;
            retries = 0;
        }
        return now >= dueMs ? pending : none;
    }

    void complete(uint64_t now, bool accepted, bool transient) {
        if (accepted) {
            if (retries) ++recovered;
        } else if (transient && retries < 4) {
            // Retry only on an existing active swap. No timer or polling.
            dueMs = now + (16u << (2u * retries++));
            ++deferred;
            return;
        } else ++abandoned;
        pending = none;
    }
};

} // namespace gopbrightness
