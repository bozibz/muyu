// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <unordered_set>
#include <vector>

#include "../backend/cmd_pool.h"

int main() {
    using Pool = adreno::CommandBufferPool<uintptr_t, 4, 6>;
    Pool pool;

    uintptr_t nextId = 1;
    int allocs = 0, resets = 0, frees = 0;
    std::unordered_set<uintptr_t> live;

    auto alloc = [&]() {
        ++allocs;
        uintptr_t h = nextId++;
        live.insert(h);
        return h;
    };
    auto resetOk = [&](uintptr_t h) {
        ++resets;
        assert(live.contains(h));
        return true;
    };
    auto resetFail = [&](uintptr_t) {
        ++resets;
        return false;
    };
    auto destroy = [&](uintptr_t h) {
        ++frees;
        assert(live.erase(h) == 1);
    };

    // Level separation: primary and secondary do not cross-pollinate.
    uintptr_t p1 = pool.acquire(0, alloc);
    uintptr_t s1 = pool.acquire(1, alloc);
    assert(allocs == 2 && p1 != s1);
    assert(pool.recycle(0, p1, resetOk, destroy));
    assert(pool.size(0) == 1 && pool.size(1) == 0);
    uintptr_t s2 = pool.acquire(1, alloc);
    assert(allocs == 3 && s2 != p1);
    uintptr_t p1Reused = pool.acquire(0, alloc);
    assert(allocs == 3 && p1Reused == p1);
    assert(pool.recycle(0, p1Reused, resetOk, destroy));
    assert(pool.recycle(1, s1, resetOk, destroy));
    assert(pool.recycle(1, s2, resetOk, destroy));
    assert(resets == 4 && frees == 0);

    // Reset failure drops handle instead of pooling it.
    uintptr_t bad = pool.acquire(0, alloc);
    assert(!pool.recycle(0, bad, resetFail, destroy));
    assert(frees == 1);

    // Bounded cap enforcement on primary (cap=4).
    std::vector<uintptr_t> prim;
    for (int i = 0; i < 7; ++i) prim.push_back(pool.acquire(0, alloc));
    int pooled = 0, dropped = 0;
    for (uintptr_t h : prim) {
        if (pool.recycle(0, h, resetOk, destroy)) ++pooled;
        else ++dropped;
    }
    assert(pooled == 4 && dropped == 3);
    assert(pool.size(0) == 4);

    // Bounded cap enforcement on secondary (cap=6).
    std::vector<uintptr_t> sec;
    for (int i = 0; i < 9; ++i) sec.push_back(pool.acquire(1, alloc));
    pooled = 0;
    dropped = 0;
    for (uintptr_t h : sec) {
        if (pool.recycle(1, h, resetOk, destroy)) ++pooled;
        else ++dropped;
    }
    assert(pooled == 6 && dropped == 3);
    assert(pool.size(1) == 6);

    // Null recycle is a no-op.
    assert(!pool.recycle(0, 0, resetOk, destroy));

    // Clean teardown drains all pooled handles.
    pool.drain(destroy);
    assert(pool.size(0) == 0 && pool.size(1) == 0);
    assert(live.empty());

    // Multithreaded stress test.
    std::atomic<uintptr_t> mtNext{1000};
    std::atomic<int> mtFrees{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t]() {
            const unsigned lvl = t & 1;
            for (int i = 0; i < 200; ++i) {
                uintptr_t h = pool.acquire(lvl, [&]() { return mtNext.fetch_add(1); });
                pool.recycle(lvl, h, [](uintptr_t) { return true; }, [&](uintptr_t) { mtFrees.fetch_add(1); });
            }
        });
    }
    for (auto &th : threads) th.join();
    assert(pool.size(0) <= Pool::primaryCap);
    assert(pool.size(1) <= Pool::secondaryCap);
    pool.drain([&](uintptr_t) { mtFrees.fetch_add(1); });
    assert(pool.size(0) == 0 && pool.size(1) == 0);
    assert(static_cast<uintptr_t>(mtFrees.load()) == mtNext.load() - 1000);

    std::printf("PASS: test_cmd_pool (allocs=%d resets=%d frees=%d)\n", allocs, resets, frees);
    return 0;
}
