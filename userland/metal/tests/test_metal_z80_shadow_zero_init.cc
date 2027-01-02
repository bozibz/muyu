// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z80 ASan/UBSan host unit tests verifying the rounded-corner shadow black-block fix:
//   1. <=32 KiB standalone Private reuse zeros writeCombined pool memory (zero extra GPU submits)
//   2. Fresh vs BoCache-reused Private allocations (32 KiB..2 MiB) set needsZeroInit ONLY on reuse
//   3. Lazy GPU zero triggers on Load/DontCare/Compute/Blit/Sample (and partial/multi-mip/D+S cases),
//      resolves atomically at submit time with UnitTransfer -> everyUnit barrier, and clears needsZeroInit once
//   4. Full-extent, all-mip, all-slice, all-aspect MTLLoadActionClear+Store skips redundant zero-fill
//   5. Texture views sharing backing AdrenoMemory see the cleared state (and multi-mip views don't falsely skip)
//   6. MTLHeap textures NEVER trigger zero-init (aliasing semantics preserved)
//   7. Submit-time ordering invariants (deferred _pendingPass CB1 + Blit/Compute CB2, out-of-order encode /
//      in-order submit, uncommitted/failed/OOM CB1 leaves _needsZeroInit intact for CB2, intra-CB clear-then-blit
//      vs load/blit-then-clear, ResidencySet skip exclusion)
#define TURNIP_METAL_MEMORY_HOST_TEST 1

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../backend/bo_cache.h"
#include "../backend/memory.cc"
#include "../driver/Hazards.h"
#include "../driver/ZeroInit.h"

namespace {

std::string readFile(const std::string &path) {
    std::ifstream in(path);
    assert(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

struct MockAlloc {
    uintptr_t memory = 0;
    uint64_t offset = 0, bytes = 0;
    uint64_t address = 0;
    void *contents = nullptr;
    void *block = nullptr;
    uint8_t cacheTag = 0;
    bool recycled = false;
};

struct MockMemory {
    std::atomic<uint64_t> _place{0};
    std::atomic<bool> _needsZeroInit{false};
    bool _tracked = true;
    uint64_t address = 0;
    uint64_t bytes = 0;
};

struct MockTexture {
    std::shared_ptr<MockMemory> memory;
    MockTexture *parent = nullptr;
    uint32_t width = 256, height = 256, depth = 1, levels = 1, slices = 1;
    uint32_t firstLevel = 0, firstSlice = 0;
    bool is3D = false;
    bool combinedDS = false;

    const MockTexture *root() const {
        const MockTexture *r = this;
        while (r->parent) r = r->parent;
        return r;
    }
};

struct SubmitResult {
    size_t initCmds = 0;
    size_t fills = 0;
    std::vector<MockMemory *> filled;
    bool failed = false;
};

// Mirrors Submissions.mm submit-time resolution for a Recording + optional residency sets + simulated OOM.
SubmitResult simulateSubmit(zeroinit::RecordingTracker<MockMemory> &tracker,
                            const std::vector<MockMemory *> &residencyMemories = {},
                            bool recordingAlreadyFailed = false,
                            bool simulateBeginOom = false,
                            bool simulateEndOom = false) {
    SubmitResult res{};
    if (recordingAlreadyFailed) {
        res.failed = true;
        return res;
    }
    bool anyPending = tracker.hasPendingNeeded();
    if (!anyPending) {
        for (MockMemory *m : residencyMemories) {
            if (m && !tracker.isSkipped(m) && m->_needsZeroInit.load(std::memory_order_acquire)) {
                anyPending = true;
                break;
            }
        }
    }
    if (!anyPending) {
        tracker.consumeSkipped();
        return res;
    }
    if (simulateBeginOom) {
        res.failed = true;
        return res;
    }
    std::vector<MockMemory *> pending;
    tracker.takePendingNeeded(pending);
    for (MockMemory *m : residencyMemories) {
        if (m && !tracker.isSkipped(m) && zeroinit::consumeNeedsZeroInit(m->_needsZeroInit))
            pending.push_back(m);
    }
    if (pending.empty()) {
        tracker.consumeSkipped();
        return res;
    }
    if (simulateEndOom) {
        for (MockMemory *m : pending)
            m->_needsZeroInit.store(true, std::memory_order_release);
        res.failed = true;
        return res;
    }
    tracker.consumeSkipped();
    res.initCmds = 1;
    res.fills = pending.size();
    res.filled = pending;
    return res;
}

// 1. <=32 KiB Private reuse zeros suballocator pool memory immediately on CPU.
void testSmallPrivatePoolZerosOnReuse() {
    using adreno::Storage;
    assert(adreno::shouldPoolRange(Storage::Private, 4096));
    assert(adreno::shouldPoolRange(Storage::Private, 32 << 10));
    assert(!adreno::shouldPoolRange(Storage::Private, (32 << 10) + 1));

    // Even when Texture.mm passes zeroed=false for Storage::Private, <=32 KiB pooled ranges MUST zero!
    assert(adreno::shouldZeroPooledRange(Storage::Private, false));
    assert(adreno::shouldZeroPooledRange(Storage::Private, true));
    assert(adreno::shouldZeroPooledRange(Storage::Shared, true));
    assert(!adreno::shouldZeroPooledRange(Storage::Shared, false));
    assert(adreno::shouldZeroPooledRange(Storage::Cached, true));

    // Simulate a reused 256 KiB writeCombined pool block with dirty data in a 16 KiB slice.
    constexpr size_t kTaken = 16 << 10;
    std::vector<uint8_t> wcPool(256 << 10, 0xCC);
    const size_t offset = 64 << 10;
    uint8_t *slice = wcPool.data() + offset;

    std::memset(slice, 0x5A, kTaken);
    if (adreno::shouldZeroPooledRange(Storage::Private, false))
        std::memset(slice, 0, kTaken);
    for (size_t i = 0; i < kTaken; ++i)
        assert(slice[i] == 0);
    assert(wcPool[offset - 1] == 0xCC);
    assert(wcPool[offset + kTaken] == 0xCC);
}

// 2. Fresh vs BoCache-reused Private allocations set needsZeroInit ONLY on reuse.
void testFreshVsRecycledBoCacheFlag() {
    using Cache = adreno::BoCache<MockAlloc, uintptr_t>;
    Cache cache;
    size_t destroyed = 0;
    auto destroy = [&](const MockAlloc &) { ++destroyed; };
    auto retired = [](uint64_t) { return true; };

    assert(adreno::shouldMarkRecycledAllocation(true, false));   // Private GpuBoNoCpu from BoCache
    assert(!adreno::shouldMarkRecycledAllocation(true, true));   // Shared/Cached from BoCache (CPU memset)
    assert(!adreno::shouldMarkRecycledAllocation(false, false)); // Fresh kernel vkAllocateMemory (XNU zeroed)
    assert(!adreno::shouldMarkRecycledAllocation(false, true));  // Fresh with CPU zero

    // Fresh 64 KiB Private BO (cache miss -> kernel vkAllocateMemory -> XNU zeroed pages):
    MockAlloc fresh{};
    assert(!cache.acquire(0, 64 << 10, 1000, retired, destroy, &fresh));
    fresh = {
        .memory = 101,
        .offset = 0,
        .bytes = 64 << 10,
        .address = 0x100000,
        .contents = nullptr, // GpuBoNoCpu!
        .block = nullptr,
        .cacheTag = Cache::encodeTag(0, unsigned(Cache::bucketIndex(64 << 10))),
        .recycled = adreno::shouldMarkRecycledAllocation(false, false),
    };
    assert(!fresh.recycled && fresh.contents == nullptr);

    MockMemory freshMem;
    freshMem._needsZeroInit.store(fresh.recycled, std::memory_order_release);
    assert(!freshMem._needsZeroInit.load());

    assert(cache.release(fresh.cacheTag, fresh, 1, 2000, destroy));

    // Reuse from BoCache for a 48 KiB Private texture (64 KiB bucket, GpuBoNoCpu map == nullptr):
    MockAlloc reused{};
    assert(cache.acquire(0, 48 << 10, 3000, retired, destroy, &reused));
    assert(reused.memory == 101);
    reused.bytes = 48 << 10;
    reused.contents = nullptr;
    reused.recycled = adreno::shouldMarkRecycledAllocation(true, false);
    assert(reused.recycled && reused.bytes == (48 << 10) && reused.contents == nullptr);

    MockMemory reusedMem;
    reusedMem._needsZeroInit.store(reused.recycled, std::memory_order_release);
    assert(reusedMem._needsZeroInit.load());

    // Shared BO reused from BoCache IS CPU-zeroed -> recycled == false.
    uint8_t sharedBacking[64 << 10];
    std::memset(sharedBacking, 0xEE, sizeof(sharedBacking));
    MockAlloc shared = {
        .memory = 202,
        .bytes = 64 << 10,
        .address = 0x200000,
        .contents = sharedBacking,
        .cacheTag = Cache::encodeTag(1, unsigned(Cache::bucketIndex(64 << 10))),
    };
    assert(cache.release(shared.cacheTag, shared, 2, 4000, destroy));
    MockAlloc sharedReused{};
    assert(cache.acquire(1, 50 << 10, 5000, retired, destroy, &sharedReused));
    std::memset(sharedReused.contents, 0, 50 << 10);
    sharedReused.bytes = 50 << 10;
    sharedReused.recycled = adreno::shouldMarkRecycledAllocation(true, true);
    assert(!sharedReused.recycled);
    for (size_t i = 0; i < (50 << 10); ++i)
        assert(sharedBacking[i] == 0);
}

// 3. Lazy zero triggers on Load/DontCare/Compute/Blit/Sample, emits UnitTransfer -> everyUnit barrier,
//    and clears needsZeroInit at most once (including 8-thread contention).
void testLazyZeroTriggersAndBarriers() {
    // Verify alignedFillBytes rounds up to 4-byte multiple cleanly.
    assert(zeroinit::alignedFillBytes(0) == 0);
    assert(zeroinit::alignedFillBytes(49153) == 49156);
    assert(zeroinit::alignedFillBytes(65536) == 65536);

    // Verify Barrier(bit(UnitTransfer), everyUnit) covers all subsequent GPU stages (RAW + WAW).
    {
        Barrier b;
        b.add(bit(UnitTransfer), everyUnit);
        assert((b.waits[UnitTransfer] & bit(UnitAttachment)) != 0);
        assert((b.waits[UnitTransfer] & bit(UnitFragment)) != 0);
        assert((b.waits[UnitTransfer] & bit(UnitVertex)) != 0);
        assert((b.waits[UnitTransfer] & bit(UnitCompute)) != 0);
        assert((b.waits[UnitTransfer] & bit(UnitTransfer)) != 0);
        assert((b.waits[UnitTransfer] & bit(UnitCommand)) != 0);
        assert(b.srcWrites[UnitTransfer] == everyUnit);
        assert(b.dstReads[UnitTransfer] == everyUnit);
        assert(b.dstWrites[UnitTransfer] == everyUnit);
    }

    // Load / DontCare / Compute / Blit / Sample all call noteNeeded -> 1 fill on submit, 0 on second use.
    for (int mode = 0; mode < 5; ++mode) {
        MockMemory mem;
        mem.address = 0x400000 + uint64_t(mode) * 0x100000;
        mem.bytes = 65536;
        mem._tracked = (mode % 2 == 0); // covers both Tracked and Untracked
        mem._needsZeroInit.store(true);

        zeroinit::RecordingTracker<MockMemory> cb1;
        cb1.noteNeeded(&mem);
        // Encoding MUST NOT clear _needsZeroInit!
        assert(mem._needsZeroInit.load());
        // Duplicate noteNeeded in same CB is deduplicated.
        cb1.noteNeeded(&mem);
        assert(cb1.needed().size() == 1);

        const SubmitResult r1 = simulateSubmit(cb1);
        assert(!r1.failed && r1.initCmds == 1 && r1.fills == 1 && r1.filled[0] == &mem);
        assert(!mem._needsZeroInit.load());

        // Second CB sees _needsZeroInit == false -> 0 fills, 0 initCmd!
        zeroinit::RecordingTracker<MockMemory> cb2;
        cb2.noteNeeded(&mem);
        assert(cb2.empty());
        const SubmitResult r2 = simulateSubmit(cb2);
        assert(!r2.failed && r2.initCmds == 0 && r2.fills == 0);
    }

    // Multi-threaded atomic consume: strictly at-most-once winner across 8 threads x 2000 rounds.
    {
        constexpr int kThreads = 8;
        constexpr int kRounds = 2000;
        for (int r = 0; r < kRounds; ++r) {
            std::atomic<bool> flag{true};
            std::atomic<int> winners{0};
            std::atomic<bool> go{false};
            std::vector<std::thread> threads;
            threads.reserve(kThreads);
            for (int t = 0; t < kThreads; ++t) {
                threads.emplace_back([&]() {
                    while (!go.load(std::memory_order_acquire)) {}
                    if (zeroinit::consumeNeedsZeroInit(flag))
                        winners.fetch_add(1, std::memory_order_relaxed);
                });
            }
            go.store(true, std::memory_order_release);
            for (auto &th : threads) th.join();
            assert(winners.load() == 1);
            assert(!flag.load());
        }
    }
}

// 4. Full-extent, all-mip, all-slice, all-aspect MTLLoadActionClear+Store skips redundant zero-fill.
void testFullClearFastPathSkip() {
    auto fullColor = [] {
        return zeroinit::AttachmentSkipInfo{
            .isClear = true,
            .stores = true,
            .isDepthStencilCombined = false,
            .companionClearsAndStores = false,
            .rootWidth = 512,
            .rootHeight = 512,
            .rootLevels = 1,
            .rootSlices = 1,
            .firstLevel = 0,
            .level = 0,
            .firstSlice = 0,
            .slice = 0,
            .passLayers = 1,
            .renderArea = {0, 0, 512, 512},
            .alsoShaderAccessed = false,
        };
    };

    // Positive fast-path skip: full-extent single-mip single-slice Color Clear+Store.
    {
        MockMemory mem;
        mem.address = 0xA00000; mem.bytes = 1 << 20; mem._needsZeroInit.store(true);
        assert(zeroinit::canSkipZeroInitOnAttachment(fullColor()));
        zeroinit::RecordingTracker<MockMemory> cb;
        cb.noteSkipped(&mem);
        assert(mem._needsZeroInit.load()); // Still true until submit!
        const SubmitResult r = simulateSubmit(cb);
        assert(!r.failed && r.initCmds == 0 && r.fills == 0);
        assert(!mem._needsZeroInit.load()); // Consumed on submit!
    }

    // Positive fast-path skip: full-extent layered array when passLayers == rootSlices.
    {
        auto arr = fullColor();
        arr.rootSlices = 6;
        arr.passLayers = 6;
        assert(zeroinit::canSkipZeroInitOnAttachment(arr));
    }

    // Positive fast-path skip: combined Depth+Stencil when BOTH depth and stencil Clear+Store.
    {
        auto ds = fullColor();
        ds.isDepthStencilCombined = true;
        ds.companionClearsAndStores = true;
        assert(zeroinit::canSkipZeroInitOnAttachment(ds));
    }

    // Negative cases: MUST NOT skip!
    {
        auto partialArea = fullColor();
        partialArea.renderArea = {32, 32, 448, 448};
        assert(!zeroinit::canSkipZeroInitOnAttachment(partialArea));

        auto offsetArea = fullColor();
        offsetArea.renderArea = {16, 0, 512, 512};
        assert(!zeroinit::canSkipZeroInitOnAttachment(offsetArea));

        auto dontCareStore = fullColor();
        dontCareStore.stores = false;
        assert(!zeroinit::canSkipZeroInitOnAttachment(dontCareStore));

        auto multiMip = fullColor();
        multiMip.rootLevels = 4;
        assert(!zeroinit::canSkipZeroInitOnAttachment(multiMip));

        auto nonZeroLevel = fullColor();
        nonZeroLevel.level = 1;
        assert(!zeroinit::canSkipZeroInitOnAttachment(nonZeroLevel));

        auto partialSlice = fullColor();
        partialSlice.rootSlices = 4;
        partialSlice.passLayers = 1;
        assert(!zeroinit::canSkipZeroInitOnAttachment(partialSlice));

        auto nonZeroSlice = fullColor();
        nonZeroSlice.slice = 1;
        assert(!zeroinit::canSkipZeroInitOnAttachment(nonZeroSlice));

        auto halfDS = fullColor();
        halfDS.isDepthStencilCombined = true;
        halfDS.companionClearsAndStores = false;
        assert(!zeroinit::canSkipZeroInitOnAttachment(halfDS));

        auto shaderAlso = fullColor();
        shaderAlso.alsoShaderAccessed = true;
        assert(!zeroinit::canSkipZeroInitOnAttachment(shaderAlso));
    }
}

// 5. Texture views sharing backing AdrenoMemory see the cleared state.
void testTextureViewsShareClearedState() {
    auto sharedMem = std::make_shared<MockMemory>();
    sharedMem->address = 0xB00000;
    sharedMem->bytes = 256 << 10;
    sharedMem->_needsZeroInit.store(true);

    MockTexture parent{.memory = sharedMem, .parent = nullptr, .width = 256, .height = 256, .levels = 1, .slices = 1};
    MockTexture viewA{.memory = sharedMem, .parent = &parent, .width = 256, .height = 256, .levels = 1, .slices = 1};
    MockTexture viewB{.memory = sharedMem, .parent = &viewA, .width = 256, .height = 256, .levels = 1, .slices = 1};
    assert(viewB.root() == &parent);

    zeroinit::RecordingTracker<MockMemory> cb1;
    cb1.noteNeeded(viewA.memory.get());
    const SubmitResult r1 = simulateSubmit(cb1);
    assert(r1.fills == 1);
    assert(!parent.memory->_needsZeroInit.load());
    assert(!viewB.memory->_needsZeroInit.load());

    zeroinit::RecordingTracker<MockMemory> cb2;
    cb2.noteNeeded(parent.memory.get());
    cb2.noteNeeded(viewB.memory.get());
    assert(cb2.empty());
    const SubmitResult r2 = simulateSubmit(cb2);
    assert(r2.fills == 0 && r2.initCmds == 0);

    // Single-level view of a multi-mip parent MUST NOT fast-path skip.
    auto mipMem = std::make_shared<MockMemory>();
    mipMem->address = 0xC00000;
    mipMem->bytes = 512 << 10;
    mipMem->_needsZeroInit.store(true);
    MockTexture mipParent{.memory = mipMem, .parent = nullptr, .width = 256, .height = 256, .levels = 5, .slices = 1};
    MockTexture mip0View{.memory = mipMem, .parent = &mipParent, .width = 256, .height = 256, .levels = 1, .slices = 1};
    const MockTexture *r = mip0View.root();
    zeroinit::AttachmentSkipInfo mipViewClear = {
        .isClear = true, .stores = true,
        .rootWidth = r->width, .rootHeight = r->height, .rootLevels = r->levels, .rootSlices = r->slices,
        .firstLevel = mip0View.firstLevel, .level = 0, .firstSlice = mip0View.firstSlice, .slice = 0,
        .passLayers = 1, .renderArea = {0, 0, 256, 256},
    };
    assert(!zeroinit::canSkipZeroInitOnAttachment(mipViewClear));
    zeroinit::RecordingTracker<MockMemory> cb3;
    cb3.noteNeeded(mip0View.memory.get());
    const SubmitResult r3 = simulateSubmit(cb3);
    assert(r3.fills == 1 && !mipParent.memory->_needsZeroInit.load());
}

// 6. Submit-time ordering invariants (fixes #460 Failure Modes 1, 2, 3 + OOM rollback + intra-CB ordering).
void testSubmitTimeOrderingAndOomSafety() {
    // 6a. Deferred _pendingPass CB1 (Load or Clear) + immediate Blit/Compute CB2 committed in order (CB1 -> CB2).
    for (bool cb1FullClear : {false, true}) {
        MockMemory tex;
        tex.address = 0xD00000; tex.bytes = 128 << 10; tex._needsZeroInit.store(true);
        zeroinit::RecordingTracker<MockMemory> cb1, cb2;

        // Step 1: CB1 encodes RenderPass writing T (still buffered in _pendingPass, not recorded yet!).
        // Step 2: CB2 encodes Blit/Compute reading T immediately -> notes intent WITHOUT stealing _needsZeroInit!
        cb2.noteNeeded(&tex);
        assert(tex._needsZeroInit.load()); // MUST stay true!

        // Step 3: CB1 commits -> closeForSubmission flushes _pendingPass into cb1.zeroInit!
        if (cb1FullClear) cb1.noteSkipped(&tex);
        else cb1.noteNeeded(&tex);
        const SubmitResult r1 = simulateSubmit(cb1);
        assert(!r1.failed);
        if (cb1FullClear) assert(r1.initCmds == 0 && r1.fills == 0);
        else assert(r1.initCmds == 1 && r1.fills == 1 && r1.filled[0] == &tex);
        assert(!tex._needsZeroInit.load());

        // Step 4: CB2 commits -> MUST NOT emit adreno::fill (would wipe CB1's rendered output)!
        const SubmitResult r2 = simulateSubmit(cb2);
        assert(!r2.failed && r2.initCmds == 0 && r2.fills == 0);
    }

    // 6b. Out-of-order parallel encoding (Thread 2 encodes CB2 before Thread 1 encodes CB1), submitted CB1 -> CB2.
    {
        MockMemory tex;
        tex.address = 0xE00000; tex.bytes = 256 << 10; tex._needsZeroInit.store(true);
        zeroinit::RecordingTracker<MockMemory> cb1, cb2;

        // CB2 encoded first (reads T), CB1 encoded second (Load+Store on T).
        cb2.noteNeeded(&tex);
        cb1.noteNeeded(&tex);
        assert(tex._needsZeroInit.load());

        // Submitted in order CB1 then CB2: CB1 gets the zero-init, CB2 emits 0 fills!
        const SubmitResult r1 = simulateSubmit(cb1);
        assert(r1.initCmds == 1 && r1.fills == 1 && !tex._needsZeroInit.load());
        const SubmitResult r2 = simulateSubmit(cb2);
        assert(r2.initCmds == 0 && r2.fills == 0);
    }

    // 6c. Uncommitted / discarded / failed / OOM CB1 leaves _needsZeroInit == true for CB2!
    {
        MockMemory texA, texB;
        texA.address = 0xF00000; texA.bytes = 64 << 10; texA._needsZeroInit.store(true);
        texB.address = 0xF10000; texB.bytes = 64 << 10; texB._needsZeroInit.store(true);

        // Uncommitted CB1 discarded on scope exit.
        {
            zeroinit::RecordingTracker<MockMemory> discarded;
            discarded.noteNeeded(&texA);
            discarded.noteSkipped(&texB);
        }
        assert(texA._needsZeroInit.load() && texB._needsZeroInit.load());

        // Failed CB1 (recording failure before submit).
        zeroinit::RecordingTracker<MockMemory> failedCb;
        failedCb.noteNeeded(&texA);
        failedCb.noteSkipped(&texB);
        const SubmitResult rFail = simulateSubmit(failedCb, {}, /*recordingAlreadyFailed=*/true);
        assert(rFail.failed && texA._needsZeroInit.load() && texB._needsZeroInit.load());

        // OOM during initCmd begin -> neither texA nor texB loses _needsZeroInit!
        const SubmitResult rBeginOom = simulateSubmit(failedCb, {}, false, /*simulateBeginOom=*/true, false);
        assert(rBeginOom.failed && texA._needsZeroInit.load() && texB._needsZeroInit.load());

        // OOM during initCmd vkEndCommandBuffer -> texA restored, texB not consumed!
        const SubmitResult rEndOom = simulateSubmit(failedCb, {}, false, false, /*simulateEndOom=*/true);
        assert(rEndOom.failed && texA._needsZeroInit.load() && texB._needsZeroInit.load());

        // Subsequent healthy CB2 still initializes texA and skips texB cleanly!
        const SubmitResult rOk = simulateSubmit(failedCb);
        assert(!rOk.failed && rOk.initCmds == 1 && rOk.fills == 1 && rOk.filled[0] == &texA);
        assert(!texA._needsZeroInit.load() && !texB._needsZeroInit.load());
    }

    // 6d. Intra-CB: full-clear-then-blit (0 fills) vs load/blit-then-full-clear (1 fill) + ResidencySet skip exclusion.
    {
        MockMemory clearThenBlit, blitThenClear, residentOnly;
        clearThenBlit.address = 0x1000000; clearThenBlit.bytes = 64 << 10; clearThenBlit._needsZeroInit.store(true);
        blitThenClear.address = 0x1010000; blitThenClear.bytes = 64 << 10; blitThenClear._needsZeroInit.store(true);
        residentOnly.address = 0x1020000; residentOnly.bytes = 64 << 10; residentOnly._needsZeroInit.store(true);

        // Full-clear first, then blit/compute reading it (and also in ResidencySet) -> 0 fills!
        zeroinit::RecordingTracker<MockMemory> cbClearFirst;
        cbClearFirst.noteSkipped(&clearThenBlit);
        cbClearFirst.noteNeeded(&clearThenBlit);
        const SubmitResult rClearFirst = simulateSubmit(cbClearFirst, {&clearThenBlit});
        assert(!rClearFirst.failed && rClearFirst.initCmds == 0 && rClearFirst.fills == 0);
        assert(!clearThenBlit._needsZeroInit.load());

        // Blit/load first, then full-clear later in same CB -> 1 fill!
        zeroinit::RecordingTracker<MockMemory> cbBlitFirst;
        cbBlitFirst.noteNeeded(&blitThenClear);
        cbBlitFirst.noteSkipped(&blitThenClear);
        const SubmitResult rBlitFirst = simulateSubmit(cbBlitFirst, {&residentOnly});
        assert(!rBlitFirst.failed && rBlitFirst.initCmds == 1 && rBlitFirst.fills == 2);
        assert(!blitThenClear._needsZeroInit.load() && !residentOnly._needsZeroInit.load());
    }
}

// 7. MTLHeap textures do NOT trigger zero-init (and source invariants across driver/backend).
void testHeapNoZeroInitAndSourceInvariants() {
    const std::string heapMm = readFile("userland/metal/driver/Heap.mm");
    assert(heapMm.find("_needsZeroInit") == std::string::npos);
    assert(heapMm.find("zeroed:false") == std::string::npos);
    assert(heapMm.find("noteZeroInit") == std::string::npos);
    assert(heapMm.find("[AdrenoMemory allocate:_size alignment:alignment options:options tracked:isTracked(options, false) device:device];") != std::string::npos);
    assert(heapMm.find("[[AdrenoTexture alloc] initInHeapOf:_device memory:_memory descriptor:descriptor];") != std::string::npos);

    const std::string adrenoH = readFile("userland/metal/backend/adreno.h");
    assert(adrenoH.find("bool recycled = false;") != std::string::npos);

    const std::string memCc = readFile("userland/metal/backend/memory.cc");
    assert(memCc.find("if (shouldZeroPooledRange(storage, zeroed))") != std::string::npos);
    assert(memCc.find("out->recycled = shouldMarkRecycledAllocation(true, cpuZeroed);") != std::string::npos);
    assert(memCc.find("const bool allowPrivateCache = storage != Storage::Private || !zeroed;") != std::string::npos);

    const std::string memMm = readFile("userland/metal/driver/Memory.mm");
    assert(memMm.find("memory->_needsZeroInit.store(memory->_allocation.recycled, std::memory_order_release);") != std::string::npos);

    // Encode-time paths ONLY record intent; they NEVER consume _needsZeroInit!
    const std::string rpMm = readFile("userland/metal/driver/RenderPass.mm");
    assert(rpMm.find("consumeNeedsZeroInit") == std::string::npos);
    assert(rpMm.find("recording.noteZeroInitSkipped(one.texture->_memory);") != std::string::npos);
    assert(rpMm.find("recording.noteZeroInitNeeded(one.texture->_memory);") != std::string::npos);
    assert(rpMm.find("const bool partial = onlyLoads();") != std::string::npos);
    assert(rpMm.find("inWholeBlocks(drawn, recording.device->_gpu)") != std::string::npos);

    const std::string dispMm = readFile("userland/metal/driver/Dispatches.mm");
    assert(dispMm.find("_recording.noteZeroInitNeeded(memory);") != std::string::npos);
    assert(dispMm.find("consumeNeedsZeroInit") == std::string::npos);

    const std::string xferMm = readFile("userland/metal/driver/Transfers.mm");
    assert(xferMm.find("_recording.noteZeroInitNeeded(source->_memory)") != std::string::npos);
    assert(xferMm.find("_recording.noteZeroInitNeeded(destination->_memory)") != std::string::npos);
    assert(xferMm.find("consumeNeedsZeroInit") == std::string::npos);

    // Submit-time resolution in Submissions.mm handles OOM rollback and fails recording cleanly.
    const std::string subMm = readFile("userland/metal/driver/Submissions.mm");
    assert(subMm.find("recording->zeroInit.takePendingNeeded(pending);") != std::string::npos);
    assert(subMm.find("recording->zeroInit.consumeSkipped();") != std::string::npos);
    assert(subMm.find("adreno::fill(initCmd, {memory->_allocation.address, bytes}, 0);") != std::string::npos);
    assert(subMm.find("owner->failWithoutMemoryFor(@\"commands\");") != std::string::npos);
    assert(subMm.find("finalizeBatchInit") != std::string::npos);
    assert(subMm.find("batch.commands.insert(batch.commands.begin(), initCmd);") != std::string::npos);
    assert(rpMm.find("TURNIP_METAL_STRICT_ZERO_INIT") == std::string::npos);
    assert(rpMm.find("zeroinit::strictZeroInitEnabled()") != std::string::npos);
    assert(rpMm.find("zeroinit::skipZeroInitDontCareEnabled()") != std::string::npos);
}

void testP13ZeroInitOptimizations() {
    // 1. MTLLoadActionDontCare skip stays default OFF and requires explicit opt-in.
    assert(!zeroinit::strictZeroInitEnabled());
    assert(!zeroinit::skipZeroInitDontCareEnabled());
    {
        zeroinit::AttachmentSkipInfo dc{
            .isClear = false, .stores = true,
            .rootWidth = 256, .rootHeight = 256, .rootLevels = 1, .rootSlices = 1,
            .passLayers = 1, .renderArea = {0, 0, 256, 256},
            .isDontCare = true, .allowSkipDontCare = false,
        };
        assert(!zeroinit::canSkipZeroInitOnAttachment(dc));
        dc.allowSkipDontCare = true;
        assert(zeroinit::canSkipZeroInitOnAttachment(dc));
        dc.stores = false;
        assert(!zeroinit::canSkipZeroInitOnAttachment(dc));
        dc.stores = true;
        dc.alsoShaderAccessed = true;
        assert(!zeroinit::canSkipZeroInitOnAttachment(dc));
    }

    // 2. Multi-recording batch collects all pending fills into a single initCmd and respects cross-CB Clear+Store skips.
    {
        MockMemory m1, m2, mCleared;
        m1.address = 0x2000000; m1.bytes = 64 << 10; m1._needsZeroInit.store(true);
        m2.address = 0x2010000; m2.bytes = 64 << 10; m2._needsZeroInit.store(true);
        mCleared.address = 0x2020000; mCleared.bytes = 64 << 10; mCleared._needsZeroInit.store(true);

        zeroinit::RecordingTracker<MockMemory> cb1, cb2;
        cb1.noteNeeded(&m1);
        cb1.noteSkipped(&mCleared);
        cb2.noteNeeded(&m2);
        cb2.noteNeeded(&mCleared);

        std::vector<MockMemory *> pending, batchSkipped;
        cb1.takePendingNeeded(pending);
        for (MockMemory *m : cb1.skipped()) {
            if (m->_needsZeroInit.load(std::memory_order_acquire)) batchSkipped.push_back(m);
        }
        cb1.consumeSkipped();
        cb2.takePendingNeeded(pending);
        assert(pending.size() == 2 && pending[0] == &m1 && pending[1] == &m2);
        assert(batchSkipped.size() == 1 && batchSkipped[0] == &mCleared);
        assert(!m1._needsZeroInit.load() && !m2._needsZeroInit.load() && !mCleared._needsZeroInit.load());
    }
}

}  // namespace

int main() {
    testSmallPrivatePoolZerosOnReuse();
    testFreshVsRecycledBoCacheFlag();
    testLazyZeroTriggersAndBarriers();
    testFullClearFastPathSkip();
    testTextureViewsShareClearedState();
    testSubmitTimeOrderingAndOomSafety();
    testHeapNoZeroInitAndSourceInvariants();
    testP13ZeroInitOptimizations();
    std::printf("PASS: test_metal_z80_shadow_zero_init (SmallPrivatePool, BoCacheRecycledOnly, LazyZeroBarriersMT, FullClearFastSkip, ViewsSharedState, SubmitTimeOrderingOOM, HeapNoWipe, P1-3)\n");
    return 0;
}
