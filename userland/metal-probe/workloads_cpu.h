// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fixed total working set. Standalone diagnostic data, never a leaderboard score.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <queue>
#include <thread>
#include <vector>

namespace muyu::workloads {
using Clock = std::chrono::steady_clock;
inline double micros(Clock::time_point start) {
    return std::chrono::duration<double,std::micro>(Clock::now() - start).count();
}

struct Grid {
    static constexpr unsigned side = 128, count = side * side;
    std::array<uint8_t, count> free{};
    static constexpr unsigned start = 0, goal = count - 1;

    explicit Grid(unsigned seed) {
        // Leave a winding route, including an off-axis passage through each wall.
        uint32_t state = seed;
        for (unsigned i = 0; i < count; ++i) {
            state = 1664525u * state + 1013904223u;
            const unsigned x = i % side, y = i / side;
            free[i] = (state >> 24) >= 47 || y == 0 || y == side-1 || x % 16 == 0 || x % 16 == 2;
            if (x % 16 == 1) free[i] = (x / 16 % 2 ? y == 0 : y == side-1);
        }
    }

    template<class Fn> void neighbors(unsigned p, Fn fn) const {
        if (p >= side && free[p-side]) fn(p-side);
        if (p+side < count && free[p+side]) fn(p+side);
        if (p % side && free[p-1]) fn(p-1);
        if ((p+1) % side && free[p+1]) fn(p+1);
    }
    static constexpr unsigned unreachable = ~0u;
    // Independent breadth-first oracle for the uniform edge costs.
    unsigned shortest() const {
        std::vector<unsigned> distance(count, unreachable);
        std::queue<unsigned> q;
        distance[start] = 0;
        q.push(start);
        while (!q.empty()) {
            const auto p = q.front();
            q.pop();
            if (p == goal) return distance[p];
            neighbors(p, [&](unsigned next) {
                if (distance[next] != unreachable) return;
                distance[next] = distance[p] + 1;
                q.push(next);
            });
        }
        return unreachable;
    }
    struct Search { unsigned length, expanded; };
    Search search() const {
        struct Entry {
            unsigned estimate, cost, pos;
            bool operator<(const Entry &r) const {
                return estimate != r.estimate ? estimate > r.estimate : pos > r.pos;
            }
        };
        std::priority_queue<Entry> open;
        std::vector<unsigned> costs(count, unreachable);
        auto push = [&](unsigned pos, unsigned cost) {
            const unsigned h = 2 * (side - 1) - (pos / side + pos % side);
            costs[pos] = cost;
            open.push({cost+h,cost,pos});
        };
        push(start,0);
        unsigned expanded = 0;
        while (!open.empty()) {
            const auto e = open.top();
            open.pop();
            if (costs[e.pos] != e.cost) continue;
            ++expanded;
            if (e.pos == goal) return {e.cost,expanded};
            neighbors(e.pos, [&](unsigned next) {
                if (costs[next] > e.cost+1) push(next,e.cost+1);
            });
        }
        return {unreachable,expanded};
    }
};

struct Measurement {
    uint64_t operations = 0;
    std::vector<double> times;
    bool valid = true;
};

// All weights, inputs and exact reference results fit a binary float.
template <typename Observer>
inline Measurement triadObserved(unsigned workers, unsigned samples, size_t elements, Observer &&observe) {
    Measurement m{};
    if (!workers || workers > 8 || !samples || samples > 512 || elements < workers || elements > 16u*1024u*1024u) {
        m.valid = false;
        return m;
    }
    std::vector<float> a(elements), b(elements), c(elements);
    for (size_t i = 0; i < elements; i++) {
        b[i] = float(i % 1021);
        c[i] = float(i % 509);
    }
    // Launch once. The release/acquire barrier includes dispatch in each
    // wall time. Workers write disjoint ranges, including the final remainder.
    std::atomic<unsigned> epoch{0}, ready{0}, done{0};
    std::vector<std::thread> pool;
    constexpr unsigned warm = 3;
    const auto rounds = warm + samples;
    for (unsigned w = 0; w < workers; ++w) {
        pool.emplace_back([&,w] {
            const size_t lo = w*elements/workers, hi = (w+1)*elements/workers;
            ready.fetch_add(1, std::memory_order_release);
            for (unsigned r = 1; r <= rounds; ++r) {
                epoch.wait(r - 1, std::memory_order_acquire);
                const float factor = (r & 1u) ? 3.0f : -2.0f;
                for (size_t j = lo; j < hi; ++j) a[j] = b[j] + factor*c[j];
                if (done.fetch_add(1, std::memory_order_acq_rel) + 1 == r*workers) done.notify_one();
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != workers) std::this_thread::yield();
    // The optional observer runs on the coordinator after each barrier.
    // Keep its time out of every wall sample, including the first.
    observe(0, 0.);
    for (unsigned r = 1; r <= rounds; ++r) {
        const auto start = Clock::now();
        epoch.store(r,std::memory_order_release);
        epoch.notify_all();
        unsigned completed = done.load(std::memory_order_acquire);
        while (completed < workers*r) {
            done.wait(completed,std::memory_order_acquire);
            completed = done.load(std::memory_order_acquire);
        }
        const double us = micros(start);
        if (r > warm) m.times.push_back(us);
        observe(r, us);
    }
    for (auto &thread : pool) thread.join();
    const float factor = (rounds & 1u) ? 3.0f : -2.0f;
    for (size_t j = 0; j < elements; ++j)
        if (a[j] != float(j%1021) + factor*float(j%509)) m.valid = false;
    m.operations = elements*3*sizeof(float);
    return m;
}

inline Measurement triad(unsigned workers, unsigned samples, size_t elements) {
    return triadObserved(workers, samples, elements, [](unsigned, double){});
}

inline Measurement astar(unsigned samples) {
    Measurement m{};
    std::vector<Grid> grids;
    std::array<unsigned, 6> expected{};
    for (unsigned i = 0; i < expected.size(); ++i) {
        grids.emplace_back(0x735u + 17*i);
        expected[i] = grids.back().shortest();
        if (expected[i] == Grid::unreachable) m.valid = false;
    }
    for (unsigned r = 0; r < samples+2; ++r) {
        unsigned expanded = 0;
        auto start = Clock::now();
        for (unsigned i = 0; i < grids.size(); ++i) {
            const unsigned j = (i+r) % grids.size();
            const auto result = grids[j].search();
            expanded += result.expanded;
            if (result.length != expected[j]) m.valid = false;
        }
        const auto elapsed = micros(start);
        if (r && m.operations != expanded) m.valid = false;
        m.operations = expanded;
        if (r >= 2) m.times.push_back(elapsed);
    }
    return m;
}
} // namespace muyu::workloads
