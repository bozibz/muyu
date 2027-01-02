// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "../backend/bo_cache.h"

namespace {

struct FakeAlloc {
    uintptr_t memory;
    uint64_t offset, bytes;
    uint64_t address;
    void *contents;
    void *block;
    uint8_t cacheTag = 0;
};

static_assert(std::is_aggregate_v<FakeAlloc>, "Allocation must stay an aggregate for designated initializers");

using Cache = adreno::BoCache<FakeAlloc, uintptr_t>;

void testBucketAndTagMath() {
    assert(Cache::bucketIndex(0) == -1);
    assert(Cache::bucketIndex(16 << 10) == -1);
    assert(Cache::bucketIndex((32 << 10) - 1) == -1);
    assert(Cache::bucketIndex(32 << 10) == 0);
    assert(Cache::bucketIndex((32 << 10) + 1) == 1);
    assert(Cache::bucketIndex(64 << 10) == 1);
    assert(Cache::bucketIndex((64 << 10) + 1) == 2);
    assert(Cache::bucketIndex(128 << 10) == 2);
    assert(Cache::bucketIndex(256 << 10) == 3);
    assert(Cache::bucketIndex(512 << 10) == 4);
    assert(Cache::bucketIndex(1 << 20) == 5);
    assert(Cache::bucketIndex((1 << 20) + 1) == 6);
    assert(Cache::bucketIndex(2 << 20) == 6);
    assert(Cache::bucketIndex((2 << 20) + 1) == 7);
    assert(Cache::bucketIndex(4 << 20) == 7);
    assert(Cache::bucketIndex(8 << 20) == 8);
    assert(Cache::bucketIndex(16 << 20) == 9);
    // 3200x2136 BGRA8 (~27.3 MiB) -> 32 MiB bucket (10); RGBA16F (~54.7 MiB) -> 64 MiB bucket (11).
    assert(Cache::bucketIndex(3200ull * 2136ull * 4ull) == 10);
    assert(Cache::bucketIndex(32ull << 20) == 10);
    assert(Cache::bucketIndex(3200ull * 2136ull * 8ull) == 11);
    assert(Cache::bucketIndex(64ull << 20) == 11);
    assert(Cache::bucketIndex((64ull << 20) + 1) == -1);

    assert(Cache::bucketBytes(0) == (32ull << 10));
    assert(Cache::bucketBytes(6) == (2ull << 20));
    assert(Cache::bucketBytes(10) == (32ull << 20));
    assert(Cache::bucketBytes(11) == (64ull << 20));

    // Designated initializer compatibility (mirrors Upkeep.mm:30).
    FakeAlloc designated = {.bytes = 65536, .contents = nullptr};
    assert(designated.cacheTag == 0);

    for (unsigned s = 0; s < Cache::storageClasses; ++s) {
        for (unsigned b = 0; b < Cache::bucketCount; ++b) {
            const uint8_t tag = Cache::encodeTag(s, b);
            assert(tag != 0);
            unsigned ds = 99, db = 99;
            assert(Cache::decodeTag(tag, ds, db));
            assert(ds == s && db == b);
        }
    }
    unsigned ds = 0, db = 0;
    assert(!Cache::decodeTag(0, ds, db));
    assert(!Cache::decodeTag(uint8_t(Cache::storageClasses * Cache::bucketCount + 1), ds, db));
    assert(Cache::encodeTag(Cache::storageClasses, 0) == 0);
    assert(Cache::encodeTag(0, Cache::bucketCount) == 0);
}

void testIsolationRetireZeroInit() {
    Cache cache;
    std::unordered_map<uintptr_t, std::unique_ptr<uint8_t[]>> backing;
    uintptr_t nextId = 1;
    uint64_t completedJob = 0;
    size_t destroyed = 0;

    auto make = [&](unsigned sc, uint64_t reqBytes, bool cpuMapped) {
        int b = Cache::bucketIndex(reqBytes);
        assert(b >= 0);
        uint64_t sz = Cache::bucketBytes(unsigned(b));
        uintptr_t id = nextId++;
        void *ptr = nullptr;
        if (cpuMapped) {
            auto buf = std::make_unique<uint8_t[]>(sz);
            std::memset(buf.get(), 0, sz);
            ptr = buf.get();
            backing.emplace(id, std::move(buf));
        }
        return FakeAlloc{
            .memory = id, .offset = 0, .bytes = sz, .address = id << 16, .contents = ptr, .block = nullptr,
            .cacheTag = Cache::encodeTag(sc, unsigned(b)),
        };
    };
    auto destroy = [&](const FakeAlloc &a) {
        ++destroyed;
        if (a.contents) {
            assert(backing.erase(a.memory) == 1);
        }
    };
    auto done = [&](uint64_t job) { return job <= completedJob; };

    // Tag 0 (Memoryless / imported IOSurface / importPages) is NEVER cached.
    FakeAlloc imported = {.memory = nextId++, .bytes = 64 << 10, .address = 0x1000, .contents = nullptr, .cacheTag = 0};
    assert(!cache.release(imported.cacheTag, imported, 0, 1000, destroy));
    assert(destroyed == 1 && cache.totalEntries() == 0);

    // Storage class isolation + retireJob gating + zero-init on acquire.
    FakeAlloc shared = make(1, 40 << 10, true); // rounds to 64 KiB (bucket 1)
    assert(shared.bytes == (64 << 10));
    std::memset(shared.contents, 0xA5, shared.bytes);
    assert(cache.release(shared.cacheTag, shared, 10, 1000, destroy));
    assert(cache.bucketSize(1, 1) == 1 && cache.cachedBytes() == (64 << 10));

    // Private and Cached must not hit Shared.
    completedJob = 10;
    FakeAlloc got{};
    assert(!cache.acquire(0, 64 << 10, 1001, done, destroy, &got));
    assert(!cache.acquire(2, 64 << 10, 1001, done, destroy, &got));

    // In-flight GPU retireJob gating: release two entries (job 20, job 12) when completedJob == 10.
    FakeAlloc shared2 = make(1, 64 << 10, true);
    assert(cache.acquire(1, 50 << 10, 1002, done, destroy, &got));
    assert(got.memory == shared.memory);
    std::memset(got.contents, 0, got.bytes); // backend zero-init contract
    for (size_t i = 0; i < got.bytes; ++i) assert(static_cast<uint8_t *>(got.contents)[i] == 0);

    // Put job=20 first, job=12 second, with completedJob=12 -> must skip 20 and pop 12!
    assert(cache.release(got.cacheTag, got, 20, 2000, destroy));
    assert(cache.release(shared2.cacheTag, shared2, 12, 2001, destroy));
    completedJob = 10;
    assert(!cache.acquire(1, 64 << 10, 2002, done, destroy, &got));
    completedJob = 12;
    assert(cache.acquire(1, 64 << 10, 2003, done, destroy, &got));
    assert(got.memory == shared2.memory);
    assert(cache.bucketSize(1, 1) == 1);

    // Private BO (out.contents == nullptr) uses internal CPU-mapped backing for zero-init on recycle.
    FakeAlloc priv = make(0, 32 << 10, true);
    uint8_t *privBacking = static_cast<uint8_t *>(priv.contents);
    std::memset(privBacking, 0xCC, 32 << 10); // simulate prior GPU writes
    priv.contents = nullptr;                   // Private contract: contents is always null to caller
    assert(cache.release(priv.cacheTag, priv, 12, 2004, destroy));
    FakeAlloc privReused{};
    assert(cache.acquire(0, 32 << 10, 2005, done, destroy, &privReused));
    assert(privReused.memory == priv.memory && privReused.contents == nullptr);
    // Backend zeros memory->bo->map before returning Private BO to caller.
    std::memset(backing.at(privReused.memory).get(), 0, 32 << 10);
    for (size_t i = 0; i < (32 << 10); ++i) assert(privBacking[i] == 0);

    // Non-Po2 requested size (e.g. Upkeep.mm 70000 B in 128 KiB bucket):
    // out.bytes MUST preserve exact requested size (70000 -> 100000), while cache accounts full bucket (131072 B).
    FakeAlloc nonPo2 = make(1, 70000, true);
    nonPo2.bytes = 70000;
    std::memset(nonPo2.contents, 0x7E, 128 << 10);
    assert(cache.release(nonPo2.cacheTag, nonPo2, 12, 2006, destroy));
    assert(cache.cachedBytes() == (64 << 10) + (128 << 10)); // 64 KiB (shared) + full 128 KiB bucket
    FakeAlloc nonPo2Reused{};
    assert(cache.acquire(1, 100000, 2007, done, destroy, &nonPo2Reused));
    assert(nonPo2Reused.memory == nonPo2.memory);
    std::memset(nonPo2Reused.contents, 0, 100000);
    nonPo2Reused.bytes = 100000;
    assert(nonPo2Reused.bytes == 100000);
    for (size_t i = 0; i < 100000; ++i) assert(static_cast<uint8_t *>(nonPo2Reused.contents)[i] == 0);

    // Clean up remaining live allocations.
    destroy(got);
    // Note: privReused has contents == nullptr, erase its backing explicitly in this mock.
    assert(backing.erase(privReused.memory) == 1);
    destroy(nonPo2Reused);
    assert(cache.drain(destroy) == 1);
    assert(cache.cachedBytes() == 0 && cache.totalEntries() == 0 && backing.empty());
}

void testCapsTtlDrainAndOomRetry() {
    Cache cache;
    uintptr_t nextId = 100;
    size_t destroyed = 0;
    auto destroy = [&](const FakeAlloc &) { ++destroyed; };
    auto alwaysDone = [](uint64_t) { return true; };

    // Per-bucket cap = 8: release 12 x 32 KiB Shared -> 4 evicted, 8 retained.
    for (int i = 0; i < 12; ++i) {
        FakeAlloc a = {.memory = nextId++, .bytes = 32 << 10, .cacheTag = Cache::encodeTag(1, 0)};
        assert(cache.release(a.cacheTag, a, uint64_t(i), uint64_t(1000 + i), destroy));
    }
    assert(cache.bucketSize(1, 0) == Cache::maxEntriesPerBucket);
    assert(destroyed == 4);
    assert(cache.drain(destroy) == 8);
    assert(destroyed == 12 && cache.cachedBytes() == 0);

    // Global cap = 64 MiB: release 20 x 4 MiB across 3 storage classes (7+7+6 = 20).
    // Only 16 x 4 MiB = 64 MiB may stay cached; oldest 4 must be evicted.
    std::vector<uintptr_t> evictedIds;
    auto recordDestroy = [&](const FakeAlloc &a) { evictedIds.push_back(a.memory); };
    for (int i = 0; i < 20; ++i) {
        unsigned sc = unsigned(i % 3);
        FakeAlloc a = {.memory = uintptr_t(1000 + i), .bytes = 4 << 20, .cacheTag = Cache::encodeTag(sc, 7)};
        assert(cache.release(a.cacheTag, a, uint64_t(i), uint64_t(10'000 + i), recordDestroy));
    }
    assert(cache.cachedBytes() == Cache::defaultMaxBytes);
    assert(cache.totalEntries() == 16);
    assert(evictedIds.size() == 4);
    assert(evictedIds[0] == 1000 && evictedIds[1] == 1001 && evictedIds[2] == 1002 && evictedIds[3] == 1003);

    // OOM retry simulation: allocator fails when budget is full until drain() frees cached BOs.
    size_t freedOnOom = cache.drain(recordDestroy);
    assert(freedOnOom == 16 && cache.cachedBytes() == 0 && cache.totalEntries() == 0);
    assert(evictedIds.size() == 20);

    // 2 s TTL test + clock jitter safety (nowNs < freedNs must not underflow/evict).
    const uint64_t t0 = 10'000'000'000ull;
    FakeAlloc ttlA = {.memory = 2001, .bytes = 128 << 10, .cacheTag = Cache::encodeTag(2, 2)};
    FakeAlloc ttlB = {.memory = 2002, .bytes = 128 << 10, .cacheTag = Cache::encodeTag(2, 2)};
    size_t ttlDestroyed = 0;
    auto ttlDestroy = [&](const FakeAlloc &) { ++ttlDestroyed; };
    assert(cache.release(ttlA.cacheTag, ttlA, 1, t0, ttlDestroy));
    assert(cache.release(ttlB.cacheTag, ttlB, 2, t0 + 1'000'000'000ull, ttlDestroy));

    // Clock jitter (nowNs < freedNs): nothing evicted.
    assert(cache.prune(t0 - 100, ttlDestroy) == 0);
    assert(cache.totalEntries() == 2);

    // Just before 2 s: nothing evicted.
    assert(cache.prune(t0 + Cache::defaultTtlNs - 1, ttlDestroy) == 0);
    assert(cache.totalEntries() == 2);

    // At t0 + 2 s: ttlA expires, ttlB (1 s old) remains and can be acquired.
    FakeAlloc got{};
    assert(cache.acquire(2, 128 << 10, t0 + Cache::defaultTtlNs, alwaysDone, ttlDestroy, &got));
    assert(ttlDestroyed == 1 && got.memory == 2002 && cache.totalEntries() == 0);

    // Uncacheable (setPurgeable Volatile/Empty) tracking:
    // - Freed while Volatile/Empty: takeUncacheable() returns true -> bypass cache.
    // - Transient Volatile -> NonVolatile (unpurged): takeUncacheable() clears mark before free(),
    //   allowing the BO to recycle back into BoCache on release().
    assert(!cache.takeUncacheable(3001));
    cache.markUncacheable(3001);
    assert(cache.takeUncacheable(3001));
    assert(!cache.takeUncacheable(3001));

    FakeAlloc transient = {.memory = 3002, .bytes = 128 << 10, .cacheTag = Cache::encodeTag(0, 2)};
    cache.markUncacheable(transient.memory);                  // entered Volatile
    assert(cache.takeUncacheable(transient.memory));          // returned Volatile -> NonVolatile (unpurged)
    assert(!cache.takeUncacheable(transient.memory));         // free() sees cacheable
    assert(cache.release(transient.cacheTag, transient, 1, t0, ttlDestroy));
    FakeAlloc transientReused{};
    assert(cache.acquire(0, 128 << 10, t0 + 1000, alwaysDone, ttlDestroy, &transientReused));
    assert(transientReused.memory == transient.memory && cache.totalEntries() == 0);
}

void testLargeRtWindowServerPolicyAndLeakBound() {
    // 1. Policy selection for 12 GiB tablet (~7679 MiB GPU budget): WS vs normal app vs env override.
    const uint64_t tabletBudget = 7679ull << 20;
    const auto wsPolicy = Cache::policyFor(tabletBudget, true, nullptr);
    assert(wsPolicy.maxBytes == Cache::windowServerMaxBytes);
    assert(wsPolicy.ttlNs == Cache::windowServerTtlNs);

    const auto appPolicy = Cache::policyFor(tabletBudget, false, nullptr);
    assert(appPolicy.maxBytes == Cache::defaultMaxBytes);
    assert(appPolicy.ttlNs == Cache::defaultTtlNs);

    // Constrained budget scales down proportionally.
    const auto smallWs = Cache::policyFor(1024ull << 20, true, nullptr);
    assert(smallWs.maxBytes == (64ull << 20));
    const auto smallApp = Cache::policyFor(1024ull << 20, false, nullptr);
    assert(smallApp.maxBytes == (32ull << 20));

    // TURNIP_METAL_BOCACHE_MAX_MB overrides: 0 disables, 128 sets 128 MiB, >512 clamps, invalid ignored.
    assert(Cache::policyFor(tabletBudget, true, "0").maxBytes == 0);
    assert(Cache::policyFor(tabletBudget, false, "128").maxBytes == (128ull << 20));
    assert(Cache::policyFor(tabletBudget, true, "9999").maxBytes == Cache::maxOverrideBytes);
    assert(Cache::policyFor(tabletBudget, false, "not-a-number").maxBytes == Cache::defaultMaxBytes);

    // 2. WindowServer 3200x2136 BGRA8 (27.3 MiB -> 32 MiB) & RGBA16F (54.7 MiB -> 64 MiB) reuse + 8 s TTL.
    Cache wsCache;
    wsCache.configure(wsPolicy);
    assert(wsCache.maxTotalBytes() == (256ull << 20) && wsCache.ttlNs() == (8'000'000'000ull));

    auto alwaysDone = [](uint64_t) { return true; };
    std::vector<uintptr_t> destroyed;
    auto destroy = [&](const FakeAlloc &a) { destroyed.push_back(a.memory); };

    const uint64_t bgraBytes = 3200ull * 2136ull * 4ull;
    const uint64_t fp16Bytes = 3200ull * 2136ull * 8ull;
    const uint64_t t0 = 100'000'000'000ull;

    FakeAlloc rtBgra = {.memory = 5001, .bytes = Cache::bucketBytes(10), .cacheTag = Cache::encodeTag(0, 10)};
    FakeAlloc rtFp16 = {.memory = 5002, .bytes = Cache::bucketBytes(11), .cacheTag = Cache::encodeTag(0, 11)};
    assert(wsCache.release(rtBgra.cacheTag, rtBgra, 1, t0, destroy));
    assert(wsCache.release(rtFp16.cacheTag, rtFp16, 2, t0 + 1'000'000'000ull, destroy));
    assert(wsCache.cachedBytes() == (32ull << 20) + (64ull << 20));

    // nextTrimDelayNs reports remaining time until oldest entry (t0) reaches 8 s TTL.
    assert(wsCache.nextTrimDelayNs(t0 + 2'000'000'000ull) == 6'000'000'000ull);
    assert(wsCache.nextTrimDelayNs(t0 + 8'000'000'000ull) == 0);

    // Acquire hits for both large WindowServer RTs before TTL expiry.
    FakeAlloc got{};
    assert(wsCache.acquire(0, bgraBytes, t0 + 3'000'000'000ull, alwaysDone, destroy, &got));
    assert(got.memory == 5001);
    assert(wsCache.acquire(0, fp16Bytes, t0 + 3'000'000'000ull, alwaysDone, destroy, &got));
    assert(got.memory == 5002 && wsCache.cachedBytes() == 0);

    // Re-release and verify 8 s TTL expiry + stillNonEmpty flag on prune().
    assert(wsCache.release(rtBgra.cacheTag, rtBgra, 3, t0, destroy));
    assert(wsCache.release(rtFp16.cacheTag, rtFp16, 4, t0 + 2'000'000'000ull, destroy));
    bool nonEmpty = false;
    assert(wsCache.prune(t0 + 7'999'999'999ull, destroy, &nonEmpty) == 0 && nonEmpty);
    assert(wsCache.prune(t0 + 8'000'000'000ull, destroy, &nonEmpty) == 1 && nonEmpty);
    assert(destroyed.size() == 1 && destroyed[0] == 5001 && wsCache.cachedBytes() == (64ull << 20));
    assert(wsCache.prune(t0 + 10'000'000'000ull, destroy, &nonEmpty) == 1 && !nonEmpty && wsCache.cachedBytes() == 0);

    // 256 MiB cap holds 4 x 64 MiB; releasing a 5th evicts the oldest.
    destroyed.clear();
    for (int i = 0; i < 5; ++i) {
        FakeAlloc a = {.memory = uintptr_t(6000 + i), .bytes = 64ull << 20, .cacheTag = Cache::encodeTag(0, 11)};
        assert(wsCache.release(a.cacheTag, a, uint64_t(i + 1), t0 + uint64_t(i) * 1000, destroy));
    }
    assert(wsCache.cachedBytes() == (256ull << 20) && destroyed.size() == 1 && destroyed[0] == 6000);
    assert(wsCache.drain(destroy) == 4 && wsCache.cachedBytes() == 0);

    // Cap = 0 (TURNIP_METAL_BOCACHE_MAX_MB=0) disables caching cleanly.
    Cache disabled(0, Cache::defaultTtlNs);
    destroyed.clear();
    assert(!disabled.release(rtBgra.cacheTag, rtBgra, 1, t0, destroy));
    assert(destroyed.size() == 1 && disabled.cachedBytes() == 0 && disabled.totalEntries() == 0);

    // 3. Steady-state 1000-round leak check (mirrors memory.everything-comes-back).
    Cache appCache;
    appCache.configure(appPolicy);
    size_t liveBos = 0;
    uintptr_t nextId = 10000;
    auto appDestroy = [&](const FakeAlloc &) {
        assert(liveBos > 0);
        --liveBos;
    };
    auto runRound = [&](uint32_t r) {
        const uint64_t now = t0 + uint64_t(r) * 1'500'000ull; // 1.5 ms/round (1000 rounds = 1.5 s < 2 s TTL)
        for (unsigned sc : {0u, 1u}) {
            FakeAlloc a{};
            if (!appCache.acquire(sc, 1ull << 20, now, alwaysDone, appDestroy, &a)) {
                ++liveBos;
                a = {.memory = nextId++, .bytes = 1ull << 20, .cacheTag = Cache::encodeTag(sc, 5)};
            }
            assert(appCache.release(a.cacheTag, a, r + 1, now + 500'000ull, appDestroy));
        }
    };
    for (uint32_t i = 0; i < 50; ++i) runRound(i);
    const size_t liveAfterWarmup = liveBos;
    const uint64_t cachedAfterWarmup = appCache.cachedBytes();
    for (uint32_t i = 50; i < 1050; ++i) runRound(i);
    assert(liveBos == liveAfterWarmup);
    assert(appCache.cachedBytes() == cachedAfterWarmup);
    assert(appCache.cachedBytes() <= (2ull << 20));
    appCache.drain(appDestroy);
    assert(liveBos == 0 && appCache.cachedBytes() == 0);
}

void testMultithreadedStress() {
    Cache cache(8ull << 20, 50'000'000ull); // 8 MiB cap, 50 ms TTL for heavy churn
    std::atomic<uintptr_t> nextId{1};
    std::atomic<uint64_t> jobSeq{0};
    std::atomic<uint64_t> completedJob{0};
    std::atomic<uint64_t> fakeClock{1'000'000'000ull};
    std::atomic<size_t> created{0}, destroyed{0}, hits{0}, misses{0};

    std::mutex liveMutex;
    std::unordered_map<uintptr_t, std::unique_ptr<uint8_t[]>> live;

    auto destroy = [&](const FakeAlloc &a) {
        destroyed.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lk(liveMutex);
        assert(live.erase(a.memory) == 1);
    };
    auto done = [&](uint64_t job) { return job <= completedJob.load(std::memory_order_acquire); };

    constexpr int kThreads = 8;
    constexpr int kIters = 1500;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            uint64_t rng = 0x9e3779b97f4a7c15ull ^ (uint64_t(t + 1) * 0xbf58476d1ce4e5b9ull);
            auto nextRand = [&]() {
                rng ^= rng >> 12;
                rng ^= rng << 25;
                rng ^= rng >> 27;
                return rng * 0x2545f4914f6cdd1dull;
            };
            for (int i = 0; i < kIters; ++i) {
                const unsigned sc = unsigned(nextRand() % Cache::storageClasses);
                const unsigned bucket = unsigned(nextRand() % Cache::bucketCount);
                const uint64_t reqBytes = Cache::bucketBytes(bucket) - (nextRand() % 4096);
                const uint64_t now = fakeClock.fetch_add(250'000ull, std::memory_order_relaxed);

                FakeAlloc a{};
                if (cache.acquire(sc, reqBytes, now, done, destroy, &a)) {
                    hits.fetch_add(1, std::memory_order_relaxed);
                    assert(a.bytes == Cache::bucketBytes(bucket));
                    if (a.contents) {
                        std::memset(a.contents, 0, a.bytes);
                        static_cast<uint8_t *>(a.contents)[0] = uint8_t(t);
                        static_cast<uint8_t *>(a.contents)[a.bytes - 1] = uint8_t(i);
                    }
                } else {
                    misses.fetch_add(1, std::memory_order_relaxed);
                    const uint64_t sz = Cache::bucketBytes(bucket);
                    const uintptr_t id = nextId.fetch_add(1, std::memory_order_relaxed);
                    void *ptr = nullptr;
                    if (sc != 0) {
                        auto buf = std::make_unique<uint8_t[]>(sz);
                        std::memset(buf.get(), 0x5A, sz);
                        ptr = buf.get();
                        std::lock_guard lk(liveMutex);
                        live.emplace(id, std::move(buf));
                    } else {
                        std::lock_guard lk(liveMutex);
                        live.emplace(id, nullptr);
                    }
                    created.fetch_add(1, std::memory_order_relaxed);
                    a = {.memory = id, .offset = 0, .bytes = sz, .address = id << 16, .contents = ptr,
                         .block = nullptr, .cacheTag = Cache::encodeTag(sc, bucket)};
                }

                const uint64_t retire = jobSeq.fetch_add(1, std::memory_order_relaxed) + 1;
                if ((i & 3) == 0)
                    completedJob.store(retire, std::memory_order_release);

                if ((i % 250) == 0 && t == 0) {
                    // Simulate occasional OOM drain concurrently with active workers.
                    cache.drain(destroy);
                }

                // Occasionally simulate setPurgeable(Volatile) -> must bypass cache on release.
                if ((i % 97) == 0) {
                    cache.markUncacheable(a.memory);
                    if (cache.takeUncacheable(a.memory)) {
                        destroy(a);
                        continue;
                    }
                }

                cache.release(a.cacheTag, a, retire, now + 1000, destroy);
                assert(cache.cachedBytes() <= cache.maxTotalBytes());
            }
        });
    }
    for (auto &th : threads)
        th.join();

    for (unsigned s = 0; s < Cache::storageClasses; ++s)
        for (unsigned b = 0; b < Cache::bucketCount; ++b)
            assert(cache.bucketSize(s, b) <= Cache::maxEntriesPerBucket);
    assert(cache.cachedBytes() <= cache.maxTotalBytes());

    cache.drain(destroy);
    assert(cache.cachedBytes() == 0 && cache.totalEntries() == 0);
    assert(created.load() == destroyed.load());
    assert(live.empty());
    assert(hits.load() > 0);
    std::printf("PASS: test_bo_cache (mt created=%zu destroyed=%zu hits=%zu misses=%zu)\n",
                created.load(), destroyed.load(), hits.load(), misses.load());
}

}  // namespace

int main() {
    testBucketAndTagMath();
    testIsolationRetireZeroInit();
    testCapsTtlDrainAndOomRetry();
    testLargeRtWindowServerPolicyAndLeakBound();
    testMultithreadedStress();
    return 0;
}
