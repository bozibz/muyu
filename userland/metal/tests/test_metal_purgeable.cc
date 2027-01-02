// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z82B ASan/UBSan host unit tests for Metal MTLPurgeableState fast paths & BoCache eligibility:
//   1. Zero-syscall fast paths: KeepCurrent on NonVolatile/Empty, idempotent NonVolatile->NonVolatile,
//      idempotent Empty->Empty, and Empty->Volatile (cannot resurrect discarded pages as Volatile).
//   2. Full 3x4 MTLPurgeableState transition matrix, including async XNU Volatile->Empty purging,
//      Empty->NonVolatile re-back verification, and OOM givenUp handling + recovery.
//   3. BoCache eligibility via memory.cc purgeableCacheAction():
//      - Transient NonVolatile -> Volatile -> NonVolatile (unpurged) recycles into BoCache on free().
//      - Freed while Volatile or Empty is rejected from BoCache (destroyed immediately).
//      - Purged (Volatile -> XNU Empty -> NonVolatile) or explicit Empty -> NonVolatile stays
//        uncacheable even after Memory.mm's post-Empty Keep probe.
//      - Kernel OOM on Volatile -> NonVolatile stays uncacheable.
#define TURNIP_METAL_PURGEABLE_HOST_TEST 1
#define TURNIP_METAL_MEMORY_HOST_TEST 1

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>

#include "../backend/bo_cache.h"
#include "../backend/memory.cc"
#include "../driver/Memory.mm"

namespace {

using turnip_memory_policy::KernelPurgeable;
using turnip_memory_policy::PurgeableState;
using turnip_memory_policy::PurgeableTracker;
using turnip_memory_policy::applyPurgeableTransition;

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

using MockCache = adreno::BoCache<MockAlloc, uintptr_t>;

// Models drivers/soc/gpu/core/GpuResidency.cpp setBoState() + XNU IOBufferMemoryDescriptor purge semantics
// wired to adreno::BoCache and adreno::purgeableCacheAction() exactly like memory.cc.
struct FakeKernelEnv {
    struct KernelBo {
        adreno::Purgeable state = adreno::Purgeable::Keep;
        bool destroyed = false;
    };

    MockCache cache;
    std::unordered_map<uintptr_t, KernelBo> bos;
    uintptr_t nextHandle = 1;
    uint64_t syscalls = 0;
    bool oomOnReback = false;
    size_t destroyedCount = 0;

    MockAlloc allocate(uint64_t bytes = 1ull << 20, unsigned storageClass = 0) {
        MockAlloc out{};
        auto alwaysDone = [](uint64_t) { return true; };
        auto destroy = [&](const MockAlloc &a) { destroyBo(a); };
        if (cache.acquire(storageClass, bytes, 1'000'000, alwaysDone, destroy, &out)) {
            assert(!bos.at(out.memory).destroyed);
            assert(bos.at(out.memory).state == adreno::Purgeable::Keep);
            out.bytes = bytes;
            out.recycled = adreno::shouldMarkRecycledAllocation(true, false);
            return out;
        }
        const int bucket = MockCache::bucketIndex(bytes);
        assert(bucket >= 0);
        const uintptr_t handle = nextHandle++;
        bos.emplace(handle, KernelBo{});
        return MockAlloc{
            .memory = handle,
            .offset = 0,
            .bytes = bytes,
            .address = handle << 20,
            .contents = nullptr,
            .block = nullptr,
            .cacheTag = MockCache::encodeTag(storageClass, unsigned(bucket)),
            .recycled = adreno::shouldMarkRecycledAllocation(false, false),
        };
    }

    void destroyBo(const MockAlloc &a) {
        auto &bo = bos.at(a.memory);
        assert(!bo.destroyed);
        bo.destroyed = true;
        ++destroyedCount;
    }

    // Mirrors memory.cc adreno::free() for whole BOs.
    bool freeBo(const MockAlloc &a) {
        const bool uncacheable = cache.takeUncacheable(a.memory);
        if (!uncacheable && a.cacheTag) {
            // Invariant: only pinned NonVolatile (Keep) BOs may ever enter BoCache!
            assert(bos.at(a.memory).state == adreno::Purgeable::Keep);
            auto destroy = [&](const MockAlloc &evicted) { destroyBo(evicted); };
            return cache.release(a.cacheTag, a, 1, 2'000'000, destroy);
        }
        destroyBo(a);
        return false;
    }

    // Simulate XNU asynchronously purging a Volatile BO under memory pressure.
    void asyncXnuPurge(uintptr_t handle) {
        auto &bo = bos.at(handle);
        assert(bo.state == adreno::Purgeable::Volatile);
        bo.state = adreno::Purgeable::Empty;
    }

    // Mirrors memory.cc adreno::setPurgeable() + GpuResidency.cpp GpuDevice::setBoState().
    adreno::Purgeable kernelSetPurgeable(const MockAlloc &a, adreno::Purgeable wanted) {
        ++syscalls;
        auto &bo = bos.at(a.memory);
        assert(!bo.destroyed);

        bool ok = true;
        adreno::Purgeable before = bo.state;

        if (wanted == adreno::Purgeable::Keep && bo.state != adreno::Purgeable::Keep && oomOnReback) {
            ok = false;
        } else if (wanted == adreno::Purgeable::Volatile && bo.state == adreno::Purgeable::Empty) {
            // XNU VM_PURGABLE_SET_STATE(VOLATILE) on EMPTY leaves it EMPTY and reports EMPTY.
            bo.state = adreno::Purgeable::Empty;
        } else {
            bo.state = wanted;
        }

        const adreno::Purgeable reportedBefore = ok ? before : adreno::Purgeable::Empty;
        switch (adreno::purgeableCacheAction(wanted, ok, reportedBefore)) {
        case adreno::PurgeableCacheAction::MarkUncacheable:
            cache.markUncacheable(a.memory);
            break;
        case adreno::PurgeableCacheAction::ClearUncacheable:
            (void)cache.takeUncacheable(a.memory);
            break;
        case adreno::PurgeableCacheAction::KeepAsIs:
            break;
        }
        return reportedBefore;
    }

    PurgeableState setPurgeableState(PurgeableTracker &tracker, const MockAlloc &a, PurgeableState requested) {
        return applyPurgeableTransition(tracker, requested, [&](KernelPurgeable wanted) {
            return KernelPurgeable(kernelSetPurgeable(a, adreno::Purgeable(wanted)));
        });
    }
};

void testZeroSyscallFastPaths() {
    FakeKernelEnv env;
    MockAlloc a = env.allocate();
    PurgeableTracker tracker{};

    // 1. Fresh NonVolatile: KeepCurrent and repeated NonVolatile->NonVolatile issue 0 syscalls.
    assert(env.setPurgeableState(tracker, a, PurgeableState::KeepCurrent) == PurgeableState::NonVolatile);
    assert(env.syscalls == 0);
    for (int i = 0; i < 100; ++i) {
        assert(env.setPurgeableState(tracker, a, PurgeableState::NonVolatile) == PurgeableState::NonVolatile);
    }
    assert(env.syscalls == 0);
    assert(tracker.state == PurgeableState::NonVolatile && !tracker.givenUp);

    // Invalid enum values are treated safely as KeepCurrent (0 syscalls on NonVolatile).
    assert(env.setPurgeableState(tracker, a, PurgeableState(0)) == PurgeableState::NonVolatile);
    assert(env.setPurgeableState(tracker, a, PurgeableState(99)) == PurgeableState::NonVolatile);
    assert(env.syscalls == 0);

    // 2. Empty state: KeepCurrent, Empty->Empty, and Empty->Volatile all issue 0 syscalls and stay Empty.
    assert(env.setPurgeableState(tracker, a, PurgeableState::Empty) == PurgeableState::NonVolatile);
    assert(env.syscalls == 1);
    assert(tracker.state == PurgeableState::Empty && !tracker.givenUp);

    assert(env.setPurgeableState(tracker, a, PurgeableState::KeepCurrent) == PurgeableState::Empty);
    assert(env.setPurgeableState(tracker, a, PurgeableState::Empty) == PurgeableState::Empty);
    assert(env.setPurgeableState(tracker, a, PurgeableState::Empty) == PurgeableState::Empty);
    assert(env.setPurgeableState(tracker, a, PurgeableState::Volatile) == PurgeableState::Empty);
    assert(env.setPurgeableState(tracker, a, PurgeableState::KeepCurrent) == PurgeableState::Empty);
    assert(env.syscalls == 1);
    assert(tracker.state == PurgeableState::Empty);

    assert(!env.freeBo(a));
    assert(env.bos.at(a.memory).destroyed);
}

void testVolatileTransitionsAndAsyncPurge() {
    FakeKernelEnv env;

    // A. Volatile -> KeepCurrent (unpurged) -> Volatile (unpurged) -> NonVolatile (unpurged).
    {
        MockAlloc a = env.allocate();
        PurgeableTracker tracker{};
        env.syscalls = 0;

        assert(env.setPurgeableState(tracker, a, PurgeableState::Volatile) == PurgeableState::NonVolatile);
        assert(env.syscalls == 1 && tracker.state == PurgeableState::Volatile);

        // KeepCurrent on Volatile MUST query kernel (1 syscall) because XNU may purge asynchronously.
        assert(env.setPurgeableState(tracker, a, PurgeableState::KeepCurrent) == PurgeableState::Volatile);
        assert(env.syscalls == 2 && tracker.state == PurgeableState::Volatile);

        // Volatile -> Volatile MUST query kernel (1 syscall).
        assert(env.setPurgeableState(tracker, a, PurgeableState::Volatile) == PurgeableState::Volatile);
        assert(env.syscalls == 3 && tracker.state == PurgeableState::Volatile);

        // Volatile -> NonVolatile (unpurged) takes exactly 1 syscall (no post-Empty probe) and restores fast path!
        assert(env.setPurgeableState(tracker, a, PurgeableState::NonVolatile) == PurgeableState::Volatile);
        assert(env.syscalls == 4 && tracker.state == PurgeableState::NonVolatile && !tracker.givenUp);

        // Back in NonVolatile: KeepCurrent & NonVolatile->NonVolatile are zero-syscall again!
        assert(env.setPurgeableState(tracker, a, PurgeableState::KeepCurrent) == PurgeableState::NonVolatile);
        assert(env.setPurgeableState(tracker, a, PurgeableState::NonVolatile) == PurgeableState::NonVolatile);
        assert(env.syscalls == 4);

        // Freed after unpurged Volatile -> NonVolatile: MUST recycle into BoCache!
        assert(env.freeBo(a));
        assert(!env.bos.at(a.memory).destroyed && env.cache.totalEntries() == 1);
        env.cache.drain([&](const MockAlloc &evicted) { env.destroyBo(evicted); });
    }

    // B. Volatile -> async XNU purge -> KeepCurrent discovers Empty and caches Empty.
    {
        MockAlloc a = env.allocate();
        PurgeableTracker tracker{};
        env.syscalls = 0;

        assert(env.setPurgeableState(tracker, a, PurgeableState::Volatile) == PurgeableState::NonVolatile);
        assert(env.syscalls == 1);

        env.asyncXnuPurge(a.memory);

        // KeepCurrent queries kernel -> sees Empty -> advances cached state to Empty!
        assert(env.setPurgeableState(tracker, a, PurgeableState::KeepCurrent) == PurgeableState::Empty);
        assert(env.syscalls == 2 && tracker.state == PurgeableState::Empty);

        // Subsequent KeepCurrent / Empty / Volatile require 0 syscalls because Empty is now cached!
        assert(env.setPurgeableState(tracker, a, PurgeableState::KeepCurrent) == PurgeableState::Empty);
        assert(env.setPurgeableState(tracker, a, PurgeableState::Empty) == PurgeableState::Empty);
        assert(env.setPurgeableState(tracker, a, PurgeableState::Volatile) == PurgeableState::Empty);
        assert(env.syscalls == 2 && tracker.state == PurgeableState::Empty);

        // Empty -> NonVolatile re-backs pages (2 syscalls: Keep + Keep probe), returns previous Empty.
        assert(env.setPurgeableState(tracker, a, PurgeableState::NonVolatile) == PurgeableState::Empty);
        assert(env.syscalls == 4 && tracker.state == PurgeableState::NonVolatile && !tracker.givenUp);

        // Because it was purged (Empty), free() MUST reject it from BoCache!
        assert(!env.freeBo(a));
        assert(env.bos.at(a.memory).destroyed && env.cache.totalEntries() == 0);
    }

    // C. Volatile -> async XNU purge -> Volatile->NonVolatile directly (without KeepCurrent first).
    {
        MockAlloc a = env.allocate();
        PurgeableTracker tracker{};
        env.syscalls = 0;

        assert(env.setPurgeableState(tracker, a, PurgeableState::Volatile) == PurgeableState::NonVolatile);
        env.asyncXnuPurge(a.memory);

        assert(env.setPurgeableState(tracker, a, PurgeableState::NonVolatile) == PurgeableState::Empty);
        assert(env.syscalls == 3); // 1 (Volatile) + 1 (Keep) + 1 (Keep verification probe)
        assert(tracker.state == PurgeableState::NonVolatile && !tracker.givenUp);

        // Must remain uncacheable because it was purged!
        assert(!env.freeBo(a));
        assert(env.bos.at(a.memory).destroyed && env.cache.totalEntries() == 0);
    }

    // D. Volatile -> Empty (both unpurged and already purged).
    {
        MockAlloc a = env.allocate();
        PurgeableTracker tracker{};
        env.syscalls = 0;

        assert(env.setPurgeableState(tracker, a, PurgeableState::Volatile) == PurgeableState::NonVolatile);
        assert(env.setPurgeableState(tracker, a, PurgeableState::Empty) == PurgeableState::Volatile);
        assert(env.syscalls == 2 && tracker.state == PurgeableState::Empty);
        assert(!env.freeBo(a));
        assert(env.bos.at(a.memory).destroyed);

        MockAlloc b = env.allocate();
        PurgeableTracker tb{};
        env.syscalls = 0;
        assert(env.setPurgeableState(tb, b, PurgeableState::Volatile) == PurgeableState::NonVolatile);
        env.asyncXnuPurge(b.memory);
        assert(env.setPurgeableState(tb, b, PurgeableState::Empty) == PurgeableState::Empty);
        assert(env.syscalls == 2 && tb.state == PurgeableState::Empty);
        assert(!env.freeBo(b));
        assert(env.bos.at(b.memory).destroyed);
    }
}

void testOomGivenUpAndRecovery() {
    FakeKernelEnv env;
    MockAlloc a = env.allocate();
    PurgeableTracker tracker{};

    assert(env.setPurgeableState(tracker, a, PurgeableState::Empty) == PurgeableState::NonVolatile);
    env.oomOnReback = true;

    // Empty -> NonVolatile under OOM: returns Empty, sets givenUp=true, stays Empty!
    assert(env.setPurgeableState(tracker, a, PurgeableState::NonVolatile) == PurgeableState::Empty);
    assert(tracker.givenUp && tracker.state == PurgeableState::Empty);

    // KeepCurrent/Empty/Volatile while givenUp stay 0-syscall and keep givenUp=true!
    const uint64_t callsBefore = env.syscalls;
    assert(env.setPurgeableState(tracker, a, PurgeableState::KeepCurrent) == PurgeableState::Empty);
    assert(env.setPurgeableState(tracker, a, PurgeableState::Empty) == PurgeableState::Empty);
    assert(env.setPurgeableState(tracker, a, PurgeableState::Volatile) == PurgeableState::Empty);
    assert(env.syscalls == callsBefore && tracker.givenUp && tracker.state == PurgeableState::Empty);

    // Retry NonVolatile once memory pressure clears: re-back succeeds, givenUp clears!
    env.oomOnReback = false;
    assert(env.setPurgeableState(tracker, a, PurgeableState::NonVolatile) == PurgeableState::Empty);
    assert(!tracker.givenUp && tracker.state == PurgeableState::NonVolatile);

    // Was Empty -> still uncacheable on free().
    assert(!env.freeBo(a));
    assert(env.bos.at(a.memory).destroyed && env.cache.totalEntries() == 0);

    // Also test OOM directly on Volatile -> NonVolatile (unpurged in XNU, but charge() fails):
    MockAlloc b = env.allocate();
    PurgeableTracker tb{};
    assert(env.setPurgeableState(tb, b, PurgeableState::Volatile) == PurgeableState::NonVolatile);
    env.oomOnReback = true;
    assert(env.setPurgeableState(tb, b, PurgeableState::NonVolatile) == PurgeableState::Empty);
    assert(tb.givenUp && tb.state == PurgeableState::Empty);
    // Freed while failed/unbacked -> MUST NOT enter BoCache!
    assert(!env.freeBo(b));
    assert(env.bos.at(b.memory).destroyed && env.cache.totalEntries() == 0);
}

void testBoCacheRecyclingPolicy() {
    // 1. Unit-test adreno::purgeableCacheAction() truth table directly.
    using adreno::Purgeable;
    using adreno::PurgeableCacheAction;
    assert(adreno::purgeableCacheAction(Purgeable::Volatile, true, Purgeable::Keep) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Volatile, true, Purgeable::Volatile) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Volatile, true, Purgeable::Empty) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Empty, true, Purgeable::Keep) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Empty, true, Purgeable::Volatile) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Empty, true, Purgeable::Empty) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Keep, false, Purgeable::Empty) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Keep, false, Purgeable::Volatile) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Keep, true, Purgeable::Empty) == PurgeableCacheAction::MarkUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Keep, true, Purgeable::Volatile) == PurgeableCacheAction::ClearUncacheable);
    assert(adreno::purgeableCacheAction(Purgeable::Keep, true, Purgeable::Keep) == PurgeableCacheAction::KeepAsIs);

    // 2. QuartzCore Liquid Glass scratch texture scenario:
    //    alloc -> NonVolatile (0 syscalls) -> Volatile -> NonVolatile (unpurged) -> multiple cycles -> free -> REUSED!
    FakeKernelEnv env;
    MockAlloc tex1 = env.allocate(4ull << 20, 0);
    assert(!tex1.recycled);
    PurgeableTracker t1{};
    for (int cycle = 0; cycle < 5; ++cycle) {
        assert(env.setPurgeableState(t1, tex1, PurgeableState::NonVolatile) == PurgeableState::NonVolatile);
        assert(env.setPurgeableState(t1, tex1, PurgeableState::Volatile) == PurgeableState::NonVolatile);
        assert(env.setPurgeableState(t1, tex1, PurgeableState::NonVolatile) == PurgeableState::Volatile);
        assert(env.setPurgeableState(t1, tex1, PurgeableState::NonVolatile) == PurgeableState::NonVolatile);
    }
    // 5 cycles x (1 Volatile + 1 NonVolatile) = 10 syscalls total (all 10 idempotent NonVolatile calls skipped!).
    assert(env.syscalls == 10);
    assert(env.freeBo(tex1));
    assert(env.cache.totalEntries() == 1 && !env.bos.at(tex1.memory).destroyed);

    // Next 4 MiB Private texture allocation MUST reuse tex1's BO from BoCache with recycled == true!
    MockAlloc tex2 = env.allocate(4ull << 20, 0);
    assert(tex2.memory == tex1.memory && tex2.recycled);
    assert(env.cache.totalEntries() == 0);

    // If tex2 is freed WHILE STILL Volatile -> MUST NOT enter BoCache!
    PurgeableTracker t2{};
    assert(env.setPurgeableState(t2, tex2, PurgeableState::Volatile) == PurgeableState::NonVolatile);
    assert(!env.freeBo(tex2));
    assert(env.bos.at(tex2.memory).destroyed && env.cache.totalEntries() == 0);

    // Next allocation gets a fresh BO (not the destroyed Volatile one).
    MockAlloc tex3 = env.allocate(4ull << 20, 0);
    assert(tex3.memory != tex2.memory && !tex3.recycled);
    assert(env.freeBo(tex3));
    env.cache.drain([&](const MockAlloc &evicted) { env.destroyBo(evicted); });
}

void testSourceInvariants() {
    const std::string memMm = readFile("userland/metal/driver/Memory.mm");
    assert(memMm.find("os_unfair_lock _purgeableLock;") != std::string::npos);
    assert(memMm.find("if (_surface || _bytes || _memoryless || _sparse || _allocation.block) return MTLPurgeableStateNonVolatile;") != std::string::npos);
    assert(memMm.find("turnip_memory_policy::applyPurgeableTransition(") != std::string::npos);

    const std::string memCc = readFile("userland/metal/backend/memory.cc");
    assert(memCc.find("switch (purgeableCacheAction(wanted, ok, before))") != std::string::npos);
    assert(memCc.find("state(d).boCache.markUncacheable(allocation.memory);") != std::string::npos);
    assert(memCc.find("(void)state(d).boCache.takeUncacheable(allocation.memory);") != std::string::npos);
}

}  // namespace

int main() {
    testZeroSyscallFastPaths();
    testVolatileTransitionsAndAsyncPurge();
    testOomGivenUpAndRecovery();
    testBoCacheRecyclingPolicy();
    testSourceInvariants();
    std::printf("PASS: test_metal_purgeable (ZeroSyscallFastPaths, VolatileAndAsyncPurge, OomRecovery, BoCacheRecyclePolicy, SourceInvariants)\n");
    return 0;
}
