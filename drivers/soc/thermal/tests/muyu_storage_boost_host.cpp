// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for MuyuThermal.cpp StorageBoostPolicy ("muyu-storage-boost").
#define MUYU_THERMAL_POLICY_HOST_TEST 1
#include "../MuyuThermal.cpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

using namespace muyu_thermal_policy;

int main() {
    // 1. Default state is completely disengaged (zero residual draw).
    {
        StorageBoostPolicy p{};
        assert(p.activeUntilMs(0, false) == 0ull);
        assert(p.activeUntilMs(1000, false) == 0ull);
        for (unsigned d = 0; d < 3u; ++d) {
            assert(p.floorKhz(d, 1000, 0, false) == 0u);
            assert(p.floorPct(d, 1000, 0, false) == 0u);
        }
        assert(p.engages == 0ull && p.releases == 0ull && p.expiries == 0ull);
    }

    // 2. SM8635 storage-boost floors are modest (APC1 SRB=1 safe knees, strictly below max OPP).
    {
        static constexpr uint32_t kMaxKhz[3] = {2016000u, 2803200u, 3014400u};
        for (unsigned d = 0; d < 3u; ++d) {
            assert(kStorageBoostFloorKhz[d] > 0u);
            assert(kStorageBoostFloorKhz[d] < kMaxKhz[d]);
            assert(kStorageBoostFloorPct[d] >= 50u && kStorageBoostFloorPct[d] <= 75u);
        }
    }

    // 3. Engage, query active floors, thermal cap clamping, and explicit release.
    {
        StorageBoostPolicy p{};
        assert(p.engage(1000, false, 0));   // transition disengaged -> engaged (default 500 ms)
        assert(!p.engage(1100, false, 0));  // refresh while active returns false
        assert(p.activeUntilMs(1100, false) == 1600ull);
        assert(p.floorKhz(0, 1100, 0, false) == kStorageBoostFloorKhz[0]);
        assert(p.floorKhz(1, 1100, 0, false) == kStorageBoostFloorKhz[1]);
        assert(p.floorKhz(2, 1100, 0, false) == kStorageBoostFloorKhz[2]);
        assert(p.floorKhz(3, 1100, 0, false) == 0u); // invalid domain

        // Thermal cap strictly wins over storage-boost floor.
        assert(p.floorKhz(1, 1100, 1200000u, false) == 1200000u);
        assert(p.floorKhz(1, 1100, 2600000u, false) == kStorageBoostFloorKhz[1]);
        assert(p.floorPct(0, 1100, 48u, false) == 48u);
        assert(p.floorPct(0, 1100, 100u, false) == kStorageBoostFloorPct[0]);
        assert(p.floorPct(3, 1100, 100u, false) == 0u);

        // Explicit release clears immediately with zero residual draw.
        assert(p.release());
        assert(!p.release()); // idempotent
        assert(p.activeUntilMs(1100, false) == 0ull);
        assert(p.floorKhz(0, 1100, 0, false) == 0u);
        assert(p.engages == 2ull && p.releases == 1ull && p.expiries == 0ull);
    }

    // 4. Idle timeout expiry clears state automatically and records expiries.
    {
        StorageBoostPolicy p{};
        assert(p.engage(2000, false, 150));
        assert(p.activeUntilMs(2149, false) == 2150ull);
        assert(p.activeUntilMs(2150, false) == 0ull);
        assert(p.untilMs == 0ull);
        assert(p.expiries == 1ull);
        assert(p.floorKhz(2, 2200, 0, false) == 0u);

        // Timeout clamps to kStorageBoostMaxTimeoutMs.
        assert(p.engage(5000, false, 999999));
        assert(p.activeUntilMs(5000, false) == 5000ull + kStorageBoostMaxTimeoutMs);
        assert(p.release());
    }

    // 5. Sleep / s2idle / darkPark / disabled block engagement and force-clear active boost.
    {
        StorageBoostPolicy p{};
        assert(!p.engage(1000, true, 0));
        assert(p.rejectedSleep == 1ull);
        assert(p.untilMs == 0ull);

        assert(p.engage(1000, false, 0));
        assert(p.activeUntilMs(1050, true) == 0ull); // cleared on entering dark/sleep
        assert(p.untilMs == 0ull);
        assert(p.releases == 1ull);
        assert(p.floorKhz(0, 1050, 0, false) == 0u);
    }

    // 6. Edge cases: nowMs == 0 and UINT64_MAX overflow.
    {
        StorageBoostPolicy p{};
        assert(p.engage(0, false, 1));
        assert(p.activeUntilMs(0, false) == 1ull);
        assert(p.activeUntilMs(1, false) == 0ull);

        assert(p.engage(UINT64_MAX - 10ull, false, 500));
        assert(p.activeUntilMs(UINT64_MAX - 1ull, false) == UINT64_MAX);
        assert(p.activeUntilMs(UINT64_MAX, false) == 0ull);
    }

    // 7. Concurrent engage / release / expiry stress (no races under ASan/UBSan).
    {
        StorageBoostPolicy p{};
        std::atomic<uint64_t> clockMs{1000};
        std::vector<std::thread> threads;
        for (int t = 0; t < 6; ++t) {
            threads.emplace_back([&p, &clockMs, t]() {
                for (int i = 0; i < 4000; ++i) {
                    const uint64_t now = clockMs.fetch_add(1, std::memory_order_relaxed);
                    if ((i + t) % 3 == 0) {
                        p.engage(now, false, 20);
                    } else if ((i + t) % 3 == 1) {
                        (void)p.floorKhz(unsigned(i % 3), now, 0, false);
                    } else {
                        p.release();
                    }
                }
            });
        }
        for (auto &th : threads) th.join();
        p.release();
        assert(p.untilMs == 0ull);
        assert(p.activeUntilMs(clockMs.load() + 10000ull, false) == 0ull);
    }

    std::puts("muyu_storage_boost_host: ok");
    return 0;
}
