// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z45 ASan/UBSan host unit tests for driver crash hardening and performance primitives:
//   1. Bounded strong IOSurface LRU cache (id==0 bypass, 64-entry / 128 MiB cap, 2 s idle trim)
//   2. Intra-CB RenderPass merge eligibility (all positive and negative hazard/load/store/fence/query cases)
//   3. Multi-segment CB partial refusal retirement safety (never recycle live seg0 VkCommandBuffer)
//   4. CodedVariants concurrent dedup (condition_variable, single compile under race, OOM retry)
//   5. App UBWC 4.0 SurfacePixels layout math
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "../driver/PipelineVariants.h"
#include "../driver/Hazards.h"
#include "../driver/RenderPassMerge.h"
#include "../driver/Retirement.h"
#include "../driver/SurfaceCache.h"
#include "../../../drivers/common/include/SurfacePixels.h"

namespace {

struct FakeClock {
    using duration = std::chrono::milliseconds;
    using time_point = std::chrono::time_point<FakeClock, duration>;
};

void testSurfaceLruCache() {
    SurfaceLruCache<std::shared_ptr<int>, FakeClock> cache(64, 128ull << 20, std::chrono::milliseconds(2000));
    const auto t0 = FakeClock::time_point(std::chrono::milliseconds(0));

    // Local/unshared surfaces (id == 0) MUST bypass cache completely.
    auto local0 = std::make_shared<int>(100);
    auto ev0 = cache.touch(0, local0, 4096, t0);
    assert(ev0.empty() && cache.empty() && cache.totalBytes() == 0);
    assert(cache.lookup(0, t0) == nullptr);

    // Oversized single surface (> 128 MiB) bypasses cache without evicting existing entries.
    auto s1 = std::make_shared<int>(1);
    cache.touch(1, s1, 4 << 20, t0);
    auto huge = std::make_shared<int>(999);
    cache.touch(999, huge, 200ull << 20, t0);
    assert(cache.size() == 1 && cache.totalBytes() == (4ull << 20));
    assert(cache.lookup(999, t0) == nullptr);
    assert(cache.lookup(1, t0) == s1);

    // 64-entry cap evicts LRU (NOT recently looked-up entry 1!).
    for (uint32_t id = 2; id <= 64; id++) {
        auto ev = cache.touch(id, std::make_shared<int>(int(id)), 1 << 20, t0 + std::chrono::milliseconds(id));
        assert(ev.empty());
    }
    assert(cache.size() == 64);
    // Touch id=1 so id=2 becomes LRU.
    assert(cache.lookup(1, t0 + std::chrono::milliseconds(100)) == s1);
    auto evCap = cache.touch(65, std::make_shared<int>(65), 1 << 20, t0 + std::chrono::milliseconds(101));
    assert(evCap.size() == 1 && *evCap[0] == 2);
    assert(cache.size() == 64);
    assert(cache.lookup(2, t0 + std::chrono::milliseconds(102)) == nullptr);
    assert(cache.lookup(1, t0 + std::chrono::milliseconds(102)) == s1);

    // 128 MiB byte cap eviction.
    cache.clear();
    assert(cache.empty() && cache.totalBytes() == 0);
    for (uint32_t id = 1; id <= 4; id++) {
        auto ev = cache.touch(id, std::make_shared<int>(int(id)), 32ull << 20, t0 + std::chrono::milliseconds(id * 10));
        assert(ev.empty());
    }
    assert(cache.size() == 4 && cache.totalBytes() == (128ull << 20));
    auto evBytes = cache.touch(5, std::make_shared<int>(5), 64ull << 20, t0 + std::chrono::milliseconds(50));
    assert(evBytes.size() == 2 && *evBytes[0] == 1 && *evBytes[1] == 2);
    assert(cache.size() == 3 && cache.totalBytes() == (128ull << 20));

    // 2 s idle trim timer.
    bool nonEmpty = false;
    auto evNone = cache.trim(t0 + std::chrono::milliseconds(2029), &nonEmpty);
    assert(evNone.empty() && nonEmpty && cache.size() == 3);
    // At t=2030 ms: id=3 (touched at 30 ms) is exactly 2000 ms old -> evicted; id=4 (40 ms) & id=5 (50 ms) remain.
    auto evOne = cache.trim(t0 + std::chrono::milliseconds(2030), &nonEmpty);
    assert(evOne.size() == 1 && *evOne[0] == 3 && nonEmpty && cache.size() == 2);
    // At t=2050 ms: all remaining evicted.
    auto evAll = cache.trim(t0 + std::chrono::milliseconds(2050), &nonEmpty);
    assert(evAll.size() == 2 && !nonEmpty && cache.empty() && cache.totalBytes() == 0);

    // Orphan eviction (fixes memory.everything-comes-back 461.5 MiB growth):
    // 50 warmup + 1000 rounds of one-shot 1 MiB local IOSurfaces released by caller (orphan == true)
    // stay bounded to 8 entries / 8 MiB (0 bytes growth after warmup), while caller-held surfaces
    // (orphan == false) retain full 512-entry / 2 GiB capacity.
    struct MockSurface {
        uint32_t id;
        bool callerHeld;
    };
    SurfaceLruCache<std::shared_ptr<MockSurface>, FakeClock> fullCache;
    fullCache.configure(SurfaceLruCache<std::shared_ptr<MockSurface>, FakeClock>::policyForWorkingSet(7679ull << 20));
    assert(fullCache.maxEntries() == 512);

    // Keep 20 active caller-held surfaces (simulating WindowServer / WebKit.GPU IOSurfacePool).
    std::vector<std::shared_ptr<MockSurface>> activeHeld;
    for (uint32_t i = 1; i <= 20; ++i) {
        auto s = std::make_shared<MockSurface>(MockSurface{i, true});
        activeHeld.push_back(s);
        fullCache.touch(i, s, 4ull << 20, t0 + std::chrono::milliseconds(i));
    }
    auto isOrphan = [](const std::shared_ptr<MockSurface> &s) { return s && !s->callerHeld; };
    auto oneShotRound = [&](uint32_t id) {
        auto s = std::make_shared<MockSurface>(MockSurface{id, false});
        fullCache.touch(id, s, 1ull << 20, t0 + std::chrono::milliseconds(100 + id));
        fullCache.trimOrphans(8, 8ull << 20, isOrphan);
    };
    for (uint32_t i = 100; i < 150; ++i) oneShotRound(i);
    const size_t entriesAfterWarmup = fullCache.size();
    const uint64_t bytesAfterWarmup = fullCache.totalBytes();
    assert(entriesAfterWarmup == 28); // 20 active + 8 orphan cap
    assert(bytesAfterWarmup == (20ull * (4ull << 20)) + (8ull << 20));

    for (uint32_t i = 150; i < 1150; ++i) oneShotRound(i);
    assert(fullCache.size() == entriesAfterWarmup);
    assert(fullCache.totalBytes() == bytesAfterWarmup);
    // All 20 caller-held surfaces are still cached!
    for (uint32_t i = 1; i <= 20; ++i)
        assert(fullCache.lookup(i, t0 + std::chrono::milliseconds(2000)) == activeHeld[i - 1]);
}

void testRenderPassMerging() {
    using namespace renderpass;
    int texColor = 1, texColor2 = 2, texDepth = 3, texResolve = 4, visBuf1 = 5, visBuf2 = 6;

    auto makePass = [&]() {
        MergePassInfo p;
        p.width = 1920;
        p.height = 1080;
        p.layers = 1;
        p.samples = 1;
        p.colors = 1;
        p.color[0] = {.texture = &texColor, .load = LoadOp::Clear, .store = StoreOp::Store};
        p.depth = {.texture = &texDepth, .load = LoadOp::Clear, .store = StoreOp::Store};
        return p;
    };

    const auto noRead = [](const void *) { return false; };
    const auto noHazard = [] { return false; };

    // Valid: Clear+Store -> Load+Store.
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p2.color[0].load = LoadOp::Load;
        p2.depth.load = LoadOp::Load;
        assert(canMergePasses(p1, p2, noRead, noHazard));
    }
    // Valid: DontCare+DontCare -> DontCare+DontCare.
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p1.depth.store = StoreOp::DontCare;
        p2.color[0].load = LoadOp::Load;
        p2.depth.load = LoadOp::DontCare;
        p2.depth.store = StoreOp::DontCare;
        assert(canMergePasses(p1, p2, noRead, noHazard));
    }
    // Valid: Clear+Store -> Load+StoreAndMultisampleResolve (resolve happens at end of P2).
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p1.samples = p2.samples = 4;
        p1.color[0].resolveTexture = &texResolve;
        p2.color[0].load = LoadOp::Load;
        p2.color[0].store = StoreOp::StoreAndMultisampleResolve;
        p2.color[0].resolveTexture = &texResolve;
        p2.depth.load = LoadOp::Load;
        assert(canMergePasses(p1, p2, noRead, noHazard));
    }
    // Reject: P2 clears attachment.
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p2.depth.load = LoadOp::Load;
        assert(!canMergePasses(p1, p2, noRead, noHazard));
    }
    // Reject: P1 already resolved.
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p1.color[0].store = StoreOp::StoreAndMultisampleResolve;
        p1.color[0].resolveTexture = &texResolve;
        p2.color[0].load = LoadOp::Load;
        p2.depth.load = LoadOp::Load;
        assert(!canMergePasses(p1, p2, noRead, noHazard));
    }
    // Reject: P1 Store -> P2 DontCare+DontCare (would lose P1's Store!).
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p2.color[0].load = LoadOp::DontCare;
        p2.color[0].store = StoreOp::DontCare;
        p2.depth.load = LoadOp::Load;
        assert(!canMergePasses(p1, p2, noRead, noHazard));
    }
    // Reject: P1 DontCare -> P2 Load.
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p1.color[0].store = StoreOp::DontCare;
        p2.color[0].load = LoadOp::Load;
        p2.depth.load = LoadOp::Load;
        assert(!canMergePasses(p1, p2, noRead, noHazard));
    }
    // Reject: P2 samples/reads P1's color or depth attachment!
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p2.color[0].load = LoadOp::Load;
        p2.depth.load = LoadOp::Load;
        assert(!canMergePasses(p1, p2, [&](const void *t) { return t == &texColor; }, noHazard));
        assert(!canMergePasses(p1, p2, [&](const void *t) { return t == &texDepth; }, noHazard));
        assert(canMergePasses(p1, p2, [&](const void *t) { return t == &texColor2; }, noHazard));
    }
    // Non-attachment RAW / WAW / WAR hazards between P1 and P2 MUST refuse merge; pure RAR is safe!
    {
        struct FakeMem {
            bool _tracked = true;
            std::atomic<uint64_t> _place{0};
        };
        FakeMem ssbo, uniformBuf;
        auto p1 = makePass();
        auto p2 = makePass();
        p2.color[0].load = LoadOp::Load;
        p2.depth.load = LoadOp::Load;

        auto checkTables = [&](const AccessTable<FakeMem> &t1, const AccessTable<FakeMem> &t2) {
            auto hazard = [&] {
                for (const auto &e1 : t1.entries()) {
                    const Access *a2 = t2.lookup(e1.memory);
                    if (a2 && (e1.state.writes || a2->writes)) return true;
                }
                return false;
            };
            return canMergePasses(p1, p2, noRead, hazard);
        };

        // Pure RAR (both read uniformBuf) -> merge allowed.
        {
            AccessTable<FakeMem> t1, t2;
            t1[&uniformBuf].reads = bit(UnitFragment);
            t2[&uniformBuf].reads = bit(UnitVertex);
            assert(checkTables(t1, t2));
        }
        // RAW (P1 writes ssbo, P2 reads ssbo) -> merge MUST be refused!
        {
            AccessTable<FakeMem> t1, t2;
            t1[&ssbo].writes = bit(UnitFragment);
            t2[&ssbo].reads = bit(UnitFragment);
            assert(!checkTables(t1, t2));
        }
        // WAW (P1 writes ssbo, P2 writes ssbo) -> merge MUST be refused!
        {
            AccessTable<FakeMem> t1, t2;
            t1[&ssbo].writes = bit(UnitFragment);
            t2[&ssbo].writes = bit(UnitVertex);
            assert(!checkTables(t1, t2));
        }
        // WAR (P1 reads ssbo, P2 writes ssbo) -> merge MUST be refused!
        {
            AccessTable<FakeMem> t1, t2;
            t1[&ssbo].reads = bit(UnitVertex);
            t2[&ssbo].writes = bit(UnitFragment);
            assert(!checkTables(t1, t2));
        }
    }
    // Reject: promotesDepth16, copied attachment, fence update/wait, queries, visibilityBuffer mismatch,
    // PassPart::copies non-empty, indirect writes, dimension/texture mismatch.
    {
        auto p1 = makePass();
        auto p2 = makePass();
        p2.color[0].load = LoadOp::Load;
        p2.depth.load = LoadOp::Load;

        auto bad = p2;
        bad.promotesDepth16 = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));

        bad = p2;
        bad.color[0].copied = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));

        bad = p2;
        bad.hasFenceWaits = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));

        auto bad1 = p1;
        bad1.hasFenceUpdates = true;
        assert(!canMergePasses(bad1, p2, noRead, noHazard));

        bad = p2;
        bad.hasQueries = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));

        // Distinct non-null visibility buffers refused; identical visibility buffers (no queries) allowed.
        bad1 = p1;
        bad1.visibilityBuffer = &visBuf1;
        bad = p2;
        bad.visibilityBuffer = &visBuf2;
        assert(!canMergePasses(bad1, bad, noRead, noHazard));
        bad.visibilityBuffer = &visBuf1;
        assert(canMergePasses(bad1, bad, noRead, noHazard));

        // PassPart::copies non-empty refused (prevents hoisting P2 copies before P1 draws).
        bad = p2;
        bad.hasCopies = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));
        bad1 = p1;
        bad1.hasCopies = true;
        assert(!canMergePasses(bad1, p2, noRead, noHazard));

        // Bindless / indirect writes refused (preserves inter-pass barrier).
        bad = p2;
        bad.hasIndirectWrites = true;
        assert(!canMergePasses(p1, bad, noRead, noHazard));
        bad1 = p1;
        bad1.hasIndirectWrites = true;
        assert(!canMergePasses(bad1, p2, noRead, noHazard));

        bad = p2;
        bad.width = 1280;
        assert(!canMergePasses(p1, bad, noRead, noHazard));

        bad = p2;
        bad.color[0].texture = &texColor2;
        assert(!canMergePasses(p1, bad, noRead, noHazard));
    }
}

struct FakeTimeline {
    std::atomic<uint64_t> *completedValue;
    std::atomic<bool> *isLost;
    uint64_t completed() const { return completedValue->load(); }
    bool lost() const { return isLost->load(); }
    void sleep(uint64_t) const {}
    void ring() const {}
};

struct FakeSubmitted {
    uint64_t first = 0, value = 0;
    bool refused = false;
    bool *recycled = nullptr;
    void finish(const FakeTimeline &) {
        if (recycled) *recycled = true;
    }
};

void testMultiSegmentPartialRefusalRetirement() {
    std::atomic<uint64_t> completed{4};
    std::atomic<bool> lost{false};
    FakeTimeline timeline{&completed, &lost};
    Retirement<FakeTimeline, FakeSubmitted> retirement(timeline);

    // Exact Queue.mm formula: segment 0 accepted (_submitted = 5, one.first = 5), segment 1 refused (value = 0).
    uint64_t submitted = 5;
    const uint64_t seg0First = 5;
    const uint64_t seg1Value = 0;  // refused!
    const uint64_t doneValue = seg1Value ? seg1Value : (seg0First && submitted >= seg0First ? submitted : 0);
    assert(doneValue == 5);

    bool seg0Recycled = false;
    retirement.push({FakeSubmitted{.first = seg0First, .value = doneValue, .refused = true, .recycled = &seg0Recycled}});

    // GPU is still at job 4 (< 5): finishDone() MUST NOT recycle seg0's live VkCommandBuffer!
    retirement.finishDone();
    assert(!seg0Recycled);

    // Once GPU completes job 5: finishDone() safely recycles seg0!
    completed.store(5);
    retirement.finishDone();
    assert(seg0Recycled);

    // Segment 0 itself refused (first = 6, submitted still 5): doneValue == 0 -> finishes immediately without deadlock!
    const uint64_t seg0RefusedFirst = 6;
    const uint64_t doneValueRefused0 = 0 ? 0 : (seg0RefusedFirst && submitted >= seg0RefusedFirst ? submitted : 0);
    assert(doneValueRefused0 == 0);
    bool immediateDone = false;
    retirement.push({FakeSubmitted{.first = seg0RefusedFirst, .value = doneValueRefused0, .refused = true, .recycled = &immediateDone}});
    retirement.finishDone();
    assert(immediateDone);
}

void testCodedVariantsDedup() {
    PipelineVariants<int *> variants;
    std::atomic<int> compiles{0};
    int dummyPipeline = 42;

    constexpr int kThreads = 8;
    std::vector<std::thread> threads;
    std::vector<std::optional<int *>> results(kThreads);
    for (int i = 0; i < kThreads; i++) {
        threads.emplace_back([&, i] {
            results[i] = variants.find(0x1, [&]() -> std::optional<int *> {
                compiles.fetch_add(1);
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                return &dummyPipeline;
            });
        });
    }
    for (auto &t : threads) t.join();
    assert(compiles.load() == 1);
    assert(variants.size() == 1);
    for (int i = 0; i < kThreads; i++) assert(results[i].has_value() && *results[i] == &dummyPipeline);

    // Transient OOM (std::nullopt) must NOT be cached and must allow subsequent retry to succeed.
    std::atomic<int> oomCalls{0};
    int retryPipeline = 99;
    auto first = variants.find(0x2, [&]() -> std::optional<int *> {
        oomCalls.fetch_add(1);
        return std::nullopt;
    });
    assert(!first.has_value() && oomCalls.load() == 1 && variants.size() == 1);
    auto second = variants.find(0x2, [&]() -> std::optional<int *> {
        oomCalls.fetch_add(1);
        return &retryPipeline;
    });
    assert(second.has_value() && *second == &retryPipeline && oomCalls.load() == 2 && variants.size() == 2);
}

void testAppUbwcSurfaceLayout() {
    // 3200x2136 4 Bpp framebufferOnly swapchain UBWC 4.0 layout matches SurfacePixels.h.
    const uint64_t width = 3200, height = 2136;
    const uint64_t flagsRow = surfaceAlign(surfaceAlign(width, 16) / 16, 64);
    const uint64_t flagsBytes = surfaceAlign(flagsRow * surfaceAlign(surfaceAlign(height, 4) / 4, 16), 4096);
    const uint64_t row = surfaceAlign(width * 4, 256);
    const uint64_t tilesBytes = surfaceAlign(row * surfaceAlign(height, 16), 4096);
    const SurfacePixels p = surfacePixels({
        .offset = 0,
        .width = width,
        .height = height,
        .bytesPerRow = row,
        .bytesPerElement = 4,
        .elementPixels = 1,
        .compressionType = SurfaceCompressionAgx,
        .planes = 1,
        .surfaceBytes = flagsBytes + tilesBytes,
    });
    assert(p.flagsBytesPerRow == flagsRow && p.flagsBytes == flagsBytes && p.bytesPerRow == row && p.offset == flagsBytes);

    // Width < 64 stays plain (flagsBytesPerRow == 0).
    const SurfacePixels small = surfacePixels({
        .offset = 0,
        .width = 32,
        .height = 32,
        .bytesPerRow = 256,
        .bytesPerElement = 4,
        .elementPixels = 1,
        .compressionType = SurfaceCompressionAgx,
        .planes = 1,
        .surfaceBytes = 65536,
    });
    assert(small.flagsBytesPerRow == 0);
}

}  // namespace

int main() {
    testSurfaceLruCache();
    testRenderPassMerging();
    testMultiSegmentPartialRefusalRetirement();
    testCodedVariantsDedup();
    testAppUbwcSurfaceLayout();
    std::printf("PASS: test_metal_driver_hardening (SurfaceLRU, RenderPassMerge, MultiSegRefusal, CodedVariantsDedup, AppUBWC)\n");
    return 0;
}
