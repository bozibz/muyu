// SPDX-License-Identifier: BSD-2-Clause-Patent
// One tap user client's ownership of one backend reader count.
#pragma once
#include <stdint.h>

namespace muyuaudio {

class TapHold {
    enum : uint32_t { unused, opening, held, closed };
    uint32_t state_ = unused;

public:
    TapHold() = default;
    TapHold(const TapHold &) = delete;
    TapHold &operator=(const TapHold &) = delete;

    // The backend returns a positive reader count for a successful +1.
    // Until the second CAS succeeds only the opener can balance that +1.
    template<class Adjust>
    int acquire(Adjust &&adjust) {
        uint32_t expected = unused;
        if (!__atomic_compare_exchange_n(&state_, &expected, opening, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
        const int count = adjust(1);
        if (count <= 0) {
            __atomic_store_n(&state_, closed, __ATOMIC_RELEASE);
            return 0;
        }
        expected = opening;
        if (__atomic_compare_exchange_n(&state_, &expected, held, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return count;
        // close/stop arrived before ownership could be published.
        (void)adjust(-1);
        return 0;
    }

    // A close before publication cancels the open. Repeated closes and
    // failed opens do not change any other client's reader count.
    template<class Adjust>
    int release(Adjust &&adjust) {
        const auto old = __atomic_exchange_n(&state_, closed, __ATOMIC_ACQ_REL);
        return old == held ? adjust(-1) : -1;
    }
};

static_assert(sizeof(TapHold) == sizeof(uint32_t) && alignof(TapHold) == alignof(uint32_t));
} // namespace muyuaudio
