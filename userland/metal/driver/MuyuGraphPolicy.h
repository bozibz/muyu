// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace muyu {
enum class Route : uint8_t { GPU, Probe, Neural, Disabled };
enum class Observation : uint8_t { Skipped, Valid, Failed, Mismatch, Timeout };
struct Trial {
    Observation outcome = Observation::Skipped;
    uint64_t ns = 0;
};
struct Order {
    bool gpu, neural, neuralFirst;
};

// One instance lives with one immutable weight set, provider and device.
// The caller always validates the selected result, even between probes.
class GraphPolicy {
    static constexpr unsigned pairs = 8;
    static constexpr unsigned reviewInterval = 32;
    using Wide = unsigned __int128;
    std::array<uint64_t, pairs> gpu{}, neural{};
    unsigned seen = 0, delay = 0;
    bool warmed = false, review = false;
    unsigned reviews = 0;
    Route choice;

    static uint64_t median(std::array<uint64_t, pairs> a) {
        std::sort(a.begin(), a.end());
        return a[3] + (a[4] - a[3]) / 2;
    }

    void restart(unsigned after) {
        seen = 0;
        delay = after;
        warmed = false;
        review = false;
        gpuMedian = neuralMedian = 0;
        choice = after ? Route::GPU : Route::Probe;
    }

  public:
    explicit GraphPolicy(bool enabled = false) : choice(enabled ? Route::Probe : Route::Disabled) {}
    uint64_t gpuMedian = 0, neuralMedian = 0;
    unsigned decisions = 0;
    Route state() const { return choice; }
    unsigned samples() const { return seen; }
    Order order() const {
        if (choice == Route::Disabled) return {true, false, false};
        if (review) return {true, true, (reviews & 1u) != 0};
        if (choice == Route::Probe) return {true, true, warmed && (seen & 1u)};
        return {choice == Route::GPU, choice == Route::Neural, choice == Route::Neural};
    }

    void observe(Trial g, Trial n) {
        if (choice == Route::Disabled) return;
        if (n.outcome == Observation::Mismatch || n.outcome == Observation::Timeout ||
            g.outcome == Observation::Timeout) {
            choice = Route::Disabled;
            return;
        }
        if (n.outcome == Observation::Failed) {
            restart(reviewInterval);
            return;
        }
        if (review) {
            // Do one fresh paired check rather than repeatedly paying for
            // a whole window when the relative performance is unchanged.
            ++reviews;
            bool valid = g.outcome == Observation::Valid && n.outcome == Observation::Valid && g.ns && n.ns;
            bool faster = Wide(n.ns) * 100 <= Wide(g.ns) * 95;
            if (!valid || faster != (choice == Route::Neural)) {
                restart(0);
            } else {
                review = false;
                delay = reviewInterval;
            }
            return;
        }
        if (choice != Route::Probe) {
            if (choice == Route::Neural && n.outcome == Observation::Valid && n.ns > gpuMedian &&
                n.ns - gpuMedian > gpuMedian) {
                restart(0);
                return;
            }
            if (--delay == 0) {
                if (seen == pairs)
                    review = true;
                else
                    restart(0); // retry after an unavailable provider
            }
            return;
        }
        if (g.outcome != Observation::Valid || n.outcome != Observation::Valid || !g.ns || !n.ns) {
            restart(reviewInterval);
            return;
        }
        if (!warmed) {
            warmed = true;
            return;
        }
        gpu[seen] = g.ns;
        neural[seen] = n.ns;
        if (++seen != pairs) return;
        gpuMedian = median(gpu);
        neuralMedian = median(neural);
        unsigned wins = 0;
        for (unsigned i = 0; i < pairs; ++i)
            wins += neural[i] < gpu[i];
        bool faster = Wide(neuralMedian) * 100 <= Wide(gpuMedian) * 95 && wins >= 6;
        bool bounded = Wide(*std::max_element(neural.begin(), neural.end())) * 100 <=
                       Wide(*std::max_element(gpu.begin(), gpu.end())) * 120;
        choice = faster && bounded ? Route::Neural : Route::GPU;
        delay = reviewInterval;
        ++decisions;
    }
};
} // namespace muyu
