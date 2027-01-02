/* SPDX-License-Identifier: MIT */
/* Host unit test (ASan + UBSan) for Wave z83c GpuMemory allocateHuge2m() + SMMU 2 MiB L2 block
 * map/unmap/TLBIVAL/BBM + stall-backoff/budget-cap/pageable-fallback + adaptive WS reserve. */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "GpuDevice.h"
#include "MuyuGpuTurnipBridge.h"
#include "NativeAdrenoRing.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ---- Deterministic host stubs ---- */

task_t kernel_task = nullptr;
static uint64_t gNowNs = 1000000000ull;
static uint64_t gHugeNowUs = 1000000ull;
static uint64_t gPhysAllocStallUs = 0ull;
static bool gFailNextPhysAlloc = false;
static bool gMisalignNextPhysAlloc = false;
static uint32_t gLiveDescriptors = 0u;

uint64_t a830Now(void) { return gNowNs; }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
int a830AssertWait(void *, uint64_t, bool) { return A830WaitAwakened; }
int a830Block(void) { return A830WaitAwakened; }
void a830ClearWait(void) {}
void a830Wakeup(void *) {}

struct A830Call {
    A830CallFn fn;
    void *p0;
    bool pending;
};
static std::vector<A830Call *> gCalls;
A830Call *a830CallAllocate(A830CallFn fn, void *p0)
{
    auto *c = new A830Call{fn, p0, false};
    gCalls.push_back(c);
    return c;
}
bool a830CallEnter(A830Call *c) { if (c) c->pending = true; return true; }
bool a830CallEnterDelayed(A830Call *c, uint64_t) { if (c) c->pending = true; return true; }
bool a830CallCancel(A830Call *c) { if (c) c->pending = false; return true; }
void a830SleepUs(uint32_t) {}
void a830DelayUs(uint32_t) {}

static void drainHostCalls()
{
    for (int pass = 0; pass < 8; ++pass) {
        bool ran = false;
        for (A830Call *c : gCalls) {
            if (c->pending) {
                c->pending = false;
                c->fn(c->p0, nullptr);
                ran = true;
            }
        }
        if (!ran) break;
    }
}

static uint64_t hostHugeNowUs(void) { return gHugeNowUs; }

static uint32_t gCacheCleanCalls = 0u;

size_t GpuCpuPageBytes() { return 16384u; }
bool GpuCpuPagesFit() { return true; }
IOReturn GpuCacheMaintain(void *, size_t, GpuCacheOperation op)
{
    if (op == GpuCacheClean) ++gCacheCleanCalls;
    return kIOReturnSuccess;
}
IOReturn GpuCacheMaintainPhysical(const GpuSpan *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheSetWriteCombined(const GpuSpan *, size_t, bool, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheReassertWriteCombined(const GpuSpan *, size_t, uint32_t *, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheRestoreDefault(const GpuSpan *, size_t, bool) { return kIOReturnSuccess; }
bool GpuPagesUncached(const GpuSpan *, size_t) { return false; }

static uint64_t gNextPhys = 0x200000000ull;

/* Mock descriptor supporting both 2 MiB contiguous allocations and scattered 16 KiB pageable allocations. */
struct HostMemDesc final : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t pa = 0;
    bool scattered = false;
    uint32_t refs = 1;
    uint32_t prepared = 0;
    IOOptionBits purge_state = kIOMemoryPurgeableNonVolatile;

    HostMemDesc(size_t bytes, size_t align, bool is_scattered)
    {
        ++gLiveDescriptors;
        len = bytes;
        scattered = is_scattered;
        const size_t a = align < 4096u ? 4096u : align;
        const int rc = posix_memalign(reinterpret_cast<void **>(&buf), a > 16384u ? 16384u : a, bytes);
        CHECK(rc == 0 && buf != nullptr);
        memset(buf, 0x5a, bytes); /* non-zero poison to verify zero-fill! */
        pa = (gNextPhys + a - 1u) & ~uint64_t(a - 1u);
        gNextPhys = pa + bytes + 0x200000ull;
    }
    ~HostMemDesc() override
    {
        CHECK(prepared == 0u);
        --gLiveDescriptors;
        free(buf);
    }
    void retain() override { ++refs; }
    void release() override { if (--refs == 0) delete this; }
    IOReturn prepare(IODirection) override { ++prepared; return kIOReturnSuccess; }
    IOReturn complete(IODirection) override { CHECK(prepared > 0u); --prepared; return kIOReturnSuccess; }
    void *getBytesNoCopy() override { return buf; }
    size_t getLength() const override { return len; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (offset >= len) return 0;
        if (scattered) {
            /* Return non-contiguous 16 KiB pages so pageable BOs never accidentally coalesce into 2 MiB blocks. */
            const size_t page_idx = offset / 16384u;
            const size_t page_off = offset % 16384u;
            const size_t rem = 16384u - page_off;
            if (length) *length = rem < (len - offset) ? rem : (len - offset);
            return pa + uint64_t(page_idx) * 0x10000ull + page_off;
        }
        if (length) *length = len - offset;
        return pa + offset;
    }
    IOReturn setPurgeable(IOOptionBits newState, IOOptionBits *oldState) override
    {
        if (oldState) *oldState = purge_state;
        if (newState != kIOMemoryPurgeableKeepCurrent) purge_state = newState;
        return kIOReturnSuccess;
    }
};

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
    task_t, IOOptionBits options, size_t capacity, uint64_t mask)
{
    if (gPhysAllocStallUs) {
        gHugeNowUs += gPhysAllocStallUs;
    }
    if (gFailNextPhysAlloc) {
        gFailNextPhysAlloc = false;
        return nullptr;
    }
    size_t align = 4096u;
    if ((mask & 0x1fffffull) == 0ull) align = 0x200000u;
    else if ((mask & 0x3fffull) == 0ull) align = 16384u;
    if (gMisalignNextPhysAlloc && (options & kIOMemoryPhysicallyContiguous)) {
        gMisalignNextPhysAlloc = false;
        auto *d = new HostMemDesc(capacity, 16384u, false);
        d->pa += 16384u; /* deliberately misaligned for 2 MiB! */
        return d;
    }
    return new HostMemDesc(capacity, align, false);
}

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(
    task_t, IOOptionBits options, size_t capacity, size_t alignment)
{
    const bool scattered = (options & kIOMemoryPhysicallyContiguous) == 0u;
    return new HostMemDesc(capacity, alignment, scattered);
}

IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t)
{
    return new HostMemDesc(len, 16384u, true);
}

/* ---- Spy SMMU tracking TLBIVAL / TLBIASID / TLBSYNC ---- */

struct SpySmmu {
    uint32_t tlbi_val = 0;
    uint32_t tlbi_asid = 0;
    uint32_t tlb_sync = 0;
    std::vector<uint64_t> tlbi_vals;

    void reset() { tlbi_val = tlbi_asid = tlb_sync = 0; tlbi_vals.clear(); }

    static int rd32(void *, size_t, uint32_t *v) { *v = 0u; return 0; }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0ull; return 0; }
    static int wr32(void *c, size_t off, uint32_t)
    {
        auto *s = static_cast<SpySmmu *>(c);
        const size_t reg = off & 0xfffu;
        if (reg == 0x610u) ++s->tlbi_asid;
        else if (reg == 0x7f0u) ++s->tlb_sync;
        return 0;
    }
    static int wr64(void *c, size_t off, uint64_t val)
    {
        auto *s = static_cast<SpySmmu *>(c);
        const size_t reg = off & 0xfffu;
        if (reg == 0x620u) {
            ++s->tlbi_val;
            s->tlbi_vals.push_back(val);
        }
        return 0;
    }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *, unsigned) { return kIOReturnSuccess; }
};

struct FakeRingHw {
    alignas(4096) uint32_t ring_buf[8192] = {};
    alignas(4096) uint32_t memptrs[1024] = {};
    static int wr32(void *, uint32_t, uint32_t) { return 0; }
    static int rd32(void *, uint32_t, uint32_t *v) { *v = 0; return 0; }
    static int bar(void *) { return 0; }
    static int pub(void *, const volatile uint32_t *, size_t) { return 0; }
    static int acq(void *, volatile uint32_t *, size_t) { return 0; }
};

struct TestEnv {
    SpySmmu smmu_hw;
    ArmSmmu4KIo smmu_io{&smmu_hw, 0x40000, SpySmmu::rd32, SpySmmu::rd64, SpySmmu::wr32, SpySmmu::wr64, SpySmmu::bar};
    FakeRingHw ring_hw;
    NativeAdrenoRing ring;
    GpuSpace space;
    GpuDevice device;

    static IOReturn svcAcquire(void *) { return kIOReturnSuccess; }
    static void svcRelease(void *) {}
    static bool svcAwake(void *) { return true; }
    static void svcPlaced(void *) {}
    static bool svcPolled(void *) { return false; }
    static void svcRingFailed(void *) {}
    static void svcLog(const char *) {}
    static bool svcSurface(void *, uint32_t, void **, IOMemoryDescriptor **, uint64_t *, uint64_t *) { return false; }
    static void *svcWatch(void *s) { return s; }
    static void svcWritten(void *) {}
    static void svcDone(void *, void *) {}
    inline static IOMemoryDescriptor *sLastMappedDesc = nullptr;
    static IOMemoryMap *svcMap(IOMemoryDescriptor *md, void *, bool, uint64_t *addr)
    {
        CHECK(md != nullptr);
        sLastMappedDesc = md;
        *addr = 0x700000000ull;
        return reinterpret_cast<IOMemoryMap *>(uintptr_t(0x1234));
    }
    static void svcUnmap(IOMemoryMap *) {}
    static void svcPageDone(void *p) { delete static_cast<GpuPage *>(p); }

    void init(uint64_t ram_bytes, uint32_t mem_cap_mib = 0u, uint32_t ws_reserve_mib = 0u)
    {
        const NativeAdrenoRingIo rio{&ring_hw, FakeRingHw::wr32, FakeRingHw::rd32, FakeRingHw::bar, nullptr, nullptr};
        const NativeAdrenoRingCache rcache{&ring_hw, FakeRingHw::pub, FakeRingHw::acq};
        CHECK(ring.attach(&rio, &rcache, ring_hw.ring_buf, sizeof(ring_hw.ring_buf), 0x200000,
                          ring_hw.memptrs, sizeof(ring_hw.memptrs), 0x300000) == kIOReturnSuccess);

        GpuSpaceConfig sc{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
        uint64_t root = 0;
        CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding binding{{&smmu_hw, &smmu_io, SpySmmu::verify, SpySmmu::fault}, 0, 2, 0x20000};
        CHECK(space.attach(binding) == kIOReturnSuccess);

        MuyuGpuTurnipInfoParams ip{true, true, true, ram_bytes, mem_cap_mib, ws_reserve_mib};
        uint64_t reserve = 0;
        GpuInfo info = muyuGpuBuildA735Info(ip, &reserve);

        GpuDeviceConfig dc{};
        dc.ring = &ring;
        dc.space = &space;
        dc.info = info;
        dc.output_bits = 40;
        dc.render_reserve = reserve;
        dc.surface_coherent = true;
        dc.services = {this, svcAcquire, svcRelease, svcAwake, svcPlaced, svcPolled, svcRingFailed, svcLog,
                       svcSurface, svcWatch, svcWritten, svcDone, svcMap, svcUnmap, svcPageDone};
        CHECK(device.start(dc) == kIOReturnSuccess);
    }
};

/* ---- Group 1: Direct GpuMemory huge2m + GpuSpace 2 MiB L2 blocks + strided TLBIVAL ---- */
static void testHuge2mL2BlockMapUnmapTlbival()
{
    GpuMemory::configureHuge2m(true, UINT64_C(16) << 20, hostHugeNowUs);
    GpuMemory::resetHuge2mStatsForTest();

    SpySmmu smmu;
    ArmSmmu4KIo io{&smmu, 0x40000, SpySmmu::rd32, SpySmmu::rd64, SpySmmu::wr32, SpySmmu::wr64, SpySmmu::bar};
    GpuSpace space;
    uint64_t root = 0;
    CHECK(space.prepare({39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true}, &root) == kIOReturnSuccess);
    CHECK(space.attach({{&smmu, &io, SpySmmu::verify, SpySmmu::fault}, 0, 2, 0x20000}) == kIOReturnSuccess);

    /* A. 6 MiB cacheable BO -> 3x 2 MiB aligned chunks -> 3 L2 block PTEs, 0 L3 tables! */
    GpuMemory mem6m;
    CHECK(mem6m.create(6ull << 20, 40, /*cached=*/true, /*allow_huge2m=*/true) == kIOReturnSuccess);
    CHECK(mem6m.isHuge2m() && mem6m.wired());
    CHECK(mem6m.descriptor() != nullptr);
    CHECK(mem6m.spanCount() == 3u);
    for (size_t i = 0; i < 3u; ++i) {
        CHECK(mem6m.spans()[i].bytes == GpuMemory::kHuge2mBytes);
        CHECK((mem6m.spans()[i].physical & (GpuMemory::kHuge2mBytes - 1u)) == 0u);
    }
    /* Verify zero-fill cleared poison bytes on chunk 0. */
    auto *p0 = static_cast<const uint8_t *>(mem6m.descriptor()->getBytesNoCopy());
    CHECK(p0[0] == 0 && p0[4096] == 0 && p0[(2u << 20) - 1u] == 0);

    GpuRange r6m{};
    CHECK(space.reserve(&r6m, 6ull << 20, 0) == kIOReturnSuccess);
    CHECK((r6m.iova & (GpuMemory::kHuge2mBytes - 1u)) == 0u);
    GpuMapStats ms{};
    CHECK(space.map(&r6m, mem6m, {ArmSmmu4KRead | ArmSmmu4KWrite, true, false}, &ms) == kIOReturnSuccess);
    CHECK(ms.blocks_2m == 3u && ms.blocks_64k == 0u && ms.pages_4k == 0u);
    CHECK(space.pagedSpace().counters.blocks == 3u);
    CHECK(space.pagedSpace().counters.level_pages[3] == 0u);

    /* Unmap pure 6 MiB L2 blocks -> EXACTLY 3 TLBIVALs (2 MiB stride, 512x fewer!), 0 TLBIASID, 1 TLBSYNC! */
    smmu.reset();
    space.unmap(&r6m);
    CHECK(smmu.tlbi_val == 3u && smmu.tlbi_asid == 0u && smmu.tlb_sync == 1u);
    CHECK(smmu.tlbi_vals[0] == ((r6m.iova >> 12) | (2ull << 48)));
    CHECK(smmu.tlbi_vals[1] == (((r6m.iova + (2ull << 20)) >> 12) | (2ull << 48)));
    CHECK(smmu.tlbi_vals[2] == (((r6m.iova + (4ull << 20)) >> 12) | (2ull << 48)));
    CHECK(space.pagedSpace().counters.blocks == 0u && space.pagedSpace().counters.leaves == 0u);

    /* B. Purge Volatile -> Keep + Empty -> Keep + unwire/wire cycle on huge2m BO! */
    mem6m.unwire();
    CHECK(!mem6m.wired() && mem6m.spanCount() == 0u);
    CHECK(mem6m.purge(GpuPurge::Volatile) == GpuPurge::Keep);
    CHECK(mem6m.purge(GpuPurge::Keep) == GpuPurge::Volatile);
    CHECK(mem6m.wire() == kIOReturnSuccess);
    CHECK(mem6m.wired() && mem6m.spanCount() == 3u);
    CHECK(space.map(&r6m, mem6m, {ArmSmmu4KRead | ArmSmmu4KWrite, true, false}) == kIOReturnSuccess);
    CHECK(space.pagedSpace().counters.blocks == 3u);
    space.unmap(&r6m);
    mem6m.unwire();
    auto *p0w = static_cast<uint8_t *>(mem6m.descriptor()->getBytesNoCopy());
    memset(p0w, 0xA5, 4096u);
    CHECK(mem6m.purge(GpuPurge::Empty) == GpuPurge::Keep);
    /* Mirror GpuDevice::setBoState(Empty -> Keep): purge(Keep) runs BEFORE wire()! */
    CHECK(mem6m.purge(GpuPurge::Keep) == GpuPurge::Empty);
    const uint32_t cleansBefore = gCacheCleanCalls;
    CHECK(mem6m.wire() == kIOReturnSuccess);
    CHECK(gCacheCleanCalls >= cleansBefore + 3u);
    CHECK(p0w[0] == 0u && p0w[2048] == 0u && p0w[4095] == 0u);
    space.release(&r6m);
    mem6m.release();
    CHECK(GpuMemory::huge2mStats().live_bytes == 0u);

    /* C. Mixed 5 MiB BO (2 x 2 MiB L2 blocks + 1 MiB non-contiguous L3 tail) -> 2 L2 blocks + 1 L3 table! */
    GpuMemory mem5m;
    CHECK(mem5m.create(5ull << 20, 40, true, true) == kIOReturnSuccess);
    CHECK(mem5m.isHuge2m() && mem5m.wired());
    CHECK(mem5m.spanCount() > 3u); /* 2x 2 MiB contiguous + scattered 16 KiB tail spans */
    GpuRange r5m{};
    CHECK(space.reserve(&r5m, 5ull << 20, 0) == kIOReturnSuccess);
    GpuMapStats ms5{};
    CHECK(space.map(&r5m, mem5m, {ArmSmmu4KRead | ArmSmmu4KWrite, true, false}, &ms5) == kIOReturnSuccess);
    CHECK(ms5.blocks_2m == 2u);
    CHECK(space.pagedSpace().counters.blocks == 2u);
    CHECK(space.pagedSpace().counters.level_pages[3] == 1u);
    smmu.reset();
    space.release(&r5m);
    CHECK(smmu.tlbi_asid == 1u && smmu.tlb_sync == 1u);
    CHECK(space.pagedSpace().counters.blocks == 0u && space.pagedSpace().counters.leaves == 0u);
    mem5m.release();
    CHECK(GpuMemory::huge2mStats().live_bytes == 0u);

    space.release();
}

/* ---- Group 2: Admission filters, budget cap, stall backoff, misaligned/OOM clean pageable fallback ---- */
static void testHuge2mFiltersBudgetBackoffAndFallbacks()
{
    gHugeNowUs = 10000000ull;
    gPhysAllocStallUs = 0ull;
    gFailNextPhysAlloc = false;
    gMisalignNextPhysAlloc = false;

    /* 1. muyu-gpu-pt-2m=0 rollback disables huge2m completely -> pageable 4K fallback. */
    GpuMemory::configureHuge2m(false, UINT64_C(512) << 20, hostHugeNowUs);
    GpuMemory::resetHuge2mStatsForTest();
    {
        GpuMemory m;
        CHECK(m.create(4ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(!m.isHuge2m() && !m.wired());
        CHECK(m.wire() == kIOReturnSuccess);
        m.release();
    }
    CHECK(GpuMemory::huge2mStats().tries == 0u && GpuMemory::huge2mStats().live_bytes == 0u);

    /* 2. Enable with 6 MiB budget to test WC skip, unbacked skip, size skip, and budget exhaustion. */
    GpuMemory::configureHuge2m(true, UINT64_C(6) << 20, hostHugeNowUs);
    GpuMemory::resetHuge2mStatsForTest();

    /* WC (!cached) BO >= 2 MiB -> skipped (skip_wc), pageable fallback. */
    {
        GpuMemory wc;
        CHECK(wc.create(4ull << 20, 40, /*cached=*/false, true) == kIOReturnSuccess);
        CHECK(!wc.isHuge2m());
        wc.release();
        CHECK(GpuMemory::huge2mStats().skip_wc == 1u);
    }

    /* Unbacked (allow_huge2m=false) BO >= 2 MiB -> skipped (skip_unbacked), pageable fallback. */
    {
        GpuMemory unb;
        CHECK(unb.create(4ull << 20, 40, /*cached=*/true, /*allow_huge2m=*/false) == kIOReturnSuccess);
        CHECK(!unb.isHuge2m());
        unb.release();
        CHECK(GpuMemory::huge2mStats().skip_unbacked == 1u);
    }

    /* Size < 2 MiB or > 64 MiB -> skipped (skip_size), pageable fallback. */
    {
        GpuMemory small;
        CHECK(small.create(1ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(!small.isHuge2m());
        small.release();
        GpuMemory huge;
        CHECK(huge.create(66ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(!huge.isHuge2m());
        huge.release();
        CHECK(GpuMemory::huge2mStats().skip_size == 2u);
    }

    /* Budget cap (6 MiB): 4 MiB succeeds, next 4 MiB hits skip_budget -> clean pageable fallback;
     * after freeing first 4 MiB, next 4 MiB succeeds again! */
    {
        GpuMemory a, b;
        CHECK(a.create(4ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(a.isHuge2m() && GpuMemory::huge2mStats().live_bytes == (4ull << 20));
        CHECK(b.create(4ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(!b.isHuge2m()); /* clean pageable fallback! */
        CHECK(GpuMemory::huge2mStats().skip_budget == 1u && GpuMemory::huge2mStats().fallbacks == 1u);
        a.release();
        b.release();
        CHECK(GpuMemory::huge2mStats().live_bytes == 0u);

        GpuMemory c;
        CHECK(c.create(4ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(c.isHuge2m());
        c.release();
        CHECK(GpuMemory::huge2mStats().live_bytes == 0u);
    }

    /* Misaligned PA from inTaskWithPhysicalMask -> rejected, zero live_bytes leak, clean pageable fallback! */
    {
        gMisalignNextPhysAlloc = true;
        GpuMemory mis;
        CHECK(mis.create(2ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(!mis.isHuge2m() && !mis.wired());
        CHECK(GpuMemory::huge2mStats().live_bytes == 0u);
        mis.release();
    }

    /* OOM (null descriptor) -> clean pageable fallback + triggers 2 s stall backoff! */
    {
        const uint64_t fb0 = GpuMemory::huge2mStats().fallbacks;
        gFailNextPhysAlloc = true;
        GpuMemory oom;
        CHECK(oom.create(2ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(!oom.isHuge2m());
        CHECK(GpuMemory::huge2mStats().fallbacks == fb0 + 1u);
        CHECK(GpuMemory::huge2mStats().live_bytes == 0u);
        oom.release();

        /* Immediate retry during 2 s backoff skips allocation (skip_backoff) and falls back cleanly. */
        gHugeNowUs += 500000ull; /* +0.5 s < 2 s */
        GpuMemory bo;
        CHECK(bo.create(2ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(!bo.isHuge2m());
        CHECK(GpuMemory::huge2mStats().skip_backoff == 1u);
        bo.release();

        /* Past 2 s backoff -> huge2m works again! */
        gHugeNowUs += 2000000ull;
        GpuMemory ok;
        CHECK(ok.create(2ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(ok.isHuge2m());
        ok.release();
    }

    /* Slow (> 2 ms) allocation triggers 2 s backoff even though the slow BO itself succeeded! */
    {
        gPhysAllocStallUs = 3000ull; /* 3 ms > 2 ms stall threshold */
        GpuMemory slow;
        CHECK(slow.create(2ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(slow.isHuge2m());
        gPhysAllocStallUs = 0ull;

        const uint64_t sb0 = GpuMemory::huge2mStats().skip_backoff;
        GpuMemory backedOff;
        CHECK(backedOff.create(2ull << 20, 40, true, true) == kIOReturnSuccess);
        CHECK(!backedOff.isHuge2m());
        CHECK(GpuMemory::huge2mStats().skip_backoff == sb0 + 1u);
        backedOff.release();
        slow.release();
        CHECK(GpuMemory::huge2mStats().live_bytes == 0u);
    }
}

/* ---- Group 3: End-to-end GpuDevice createBo + 2 MiB L2 blocks + adaptive 8 GiB / 12 GiB WS reserve ---- */
static void testEndToEndGpuDeviceHuge2mAndAdaptiveReserve()
{
    gHugeNowUs = 50000000ull;
    GpuMemory::configureHuge2m(true, muyuGpuDefaultHuge2mBudgetBytes(UINT64_C(8) << 30), hostHugeNowUs);
    GpuMemory::resetHuge2mStatsForTest();

    TestEnv env;
    env.init(UINT64_C(8) << 30); /* 8 GiB tablet: budget=6144 MiB, ws_reserve=1024 MiB */
    CHECK(env.device.budgetBytes() == (UINT64_C(6144) << 20));
    CHECK(env.device.renderReserve() == (UINT64_C(1024) << 20));

    auto *appPage = new GpuPage{};
    auto *wsPage = new GpuPage{};
    GpuConnection *app = env.device.open(appPage, appPage, 100, "App8G", false);
    GpuConnection *ws = env.device.open(wsPage, wsPage, 2, "WindowServer", true);
    CHECK(app && ws);

    GpuInfo appInfo{}, wsInfo{};
    env.device.info(app, &appInfo);
    env.device.info(ws, &wsInfo);
    /* 8 GiB tablet with adaptive 1024 MiB WS reserve gives apps 4096 MiB (vs old 3072 MiB)! */
    CHECK(appInfo.budget_bytes == (UINT64_C(4096) << 20));
    CHECK(wsInfo.budget_bytes == (UINT64_C(6144) << 20));

    /* Create 4 MiB Private (GpuBoNoCpu -> cached WB-IS) and 2 MiB CPU-mapped Cached BO -> both get 2 MiB L2 blocks! */
    GpuBoCreated priv4m{}, cpu2m{}, wc4m{}, unb4m{};
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {0, 4ull << 20, GpuBoNew, GpuBoNoCpu}, &priv4m) == kIOReturnSuccess);
    TestEnv::sLastMappedDesc = nullptr;
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 2ull << 20, GpuBoNew, GpuBoCached}, &cpu2m) == kIOReturnSuccess);
    IOMemoryDescriptor *const cpu2mDesc = TestEnv::sLastMappedDesc;
    CHECK(cpu2mDesc != nullptr);
    auto *const cpu2mBytes = static_cast<uint8_t *>(static_cast<HostMemDesc *>(cpu2mDesc)->getBytesNoCopy());
    CHECK(cpu2mBytes != nullptr);
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 4ull << 20, GpuBoNew, 0u}, &wc4m) == kIOReturnSuccess);
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 4ull << 20, GpuBoNew, GpuBoUnbacked | GpuBoNoCpu}, &unb4m) == kIOReturnSuccess);

    CHECK(env.space.pagedSpace().counters.blocks == 3u); /* 2 blocks (4M) + 1 block (2M); WC & unbacked use 0 L2 blocks */
    CHECK(GpuMemory::huge2mStats().live_bytes == (6ull << 20));
    CHECK(GpuMemory::huge2mStats().ok == 2u);
    CHECK(GpuMemory::huge2mStats().skip_wc == 1u);
    CHECK(GpuMemory::huge2mStats().skip_unbacked == 1u);

    /* End-to-end GpuDevice::setBoState(Empty -> Keep) on huge2m BO:
     * poison backing pages, transition Keep -> Empty (sweeper unwires + purge(Empty)),
     * then Empty -> Keep (setBoState calls purge(Keep) BEFORE back()->wire());
     * verify non-zero poison bytes are zero-filled and cache-cleaned! */
    memset(cpu2mBytes, 0xCC, 2ull << 20);
    uint32_t before = 0u;
    CHECK(env.device.setBoState(app, {cpu2m.handle, GpuBoEmpty, 0u}, &before) == kIOReturnSuccess);
    CHECK(before == GpuBoKeep);
    drainHostCalls();
    CHECK(env.space.pagedSpace().counters.blocks == 2u); /* cpu2m unwired & unmapped */

    const uint32_t cleansBeforeKeep = gCacheCleanCalls;
    before = 0u;
    CHECK(env.device.setBoState(app, {cpu2m.handle, GpuBoKeep, 0u}, &before) == kIOReturnSuccess);
    CHECK(before == GpuBoEmpty);
    CHECK(env.space.pagedSpace().counters.blocks == 3u); /* cpu2m re-wired & remapped as 2 MiB L2 block */
    CHECK(gCacheCleanCalls > cleansBeforeKeep);
    for (size_t off : {size_t(0), size_t(4096), size_t(1u << 20), size_t((2u << 20) - 1u)}) {
        CHECK(cpu2mBytes[off] == 0u);
    }

    /* Volatile -> Keep on huge2m BO preserves contents (does not spuriously zero). */
    cpu2mBytes[0] = 0x5Au;
    cpu2mBytes[(2u << 20) - 1u] = 0xA5u;
    CHECK(env.device.setBoState(app, {cpu2m.handle, GpuBoVolatile, 0u}, &before) == kIOReturnSuccess);
    CHECK(before == GpuBoKeep);
    drainHostCalls();
    CHECK(env.device.setBoState(app, {cpu2m.handle, GpuBoKeep, 0u}, &before) == kIOReturnSuccess);
    CHECK(before == GpuBoVolatile);
    CHECK(cpu2mBytes[0] == 0x5Au && cpu2mBytes[(2u << 20) - 1u] == 0xA5u);

    /* Verify describe() reports ws_reserve and huge2m stats cleanly. */
    char desc[2048] = {};
    const size_t len = env.device.describe(desc, sizeof desc);
    CHECK(len > 0u);
    CHECK(strstr(desc, "ws_reserve 1024 MiB") != nullptr);
    CHECK(strstr(desc, "huge2m: on=1 live=6/512 MiB") != nullptr);
    CHECK(strstr(desc, "l2b=3") != nullptr);

    /* Close all handles -> drain sweeper -> 0 wired bytes, 0 L2 blocks, 0 huge2m live bytes! */
    CHECK(env.device.closeHandle(ws, priv4m.handle) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(app, cpu2m.handle) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(app, wc4m.handle) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(app, unb4m.handle) == kIOReturnSuccess);
    drainHostCalls();

    CHECK(env.device.wiredBytes() == 0u);
    CHECK(env.space.pagedSpace().counters.blocks == 0u);
    CHECK(GpuMemory::huge2mStats().live_bytes == 0u);

    env.device.close(app);
    env.device.forget(app);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    env.space.release();
}

int main()
{
    testHuge2mL2BlockMapUnmapTlbival();
    testHuge2mFiltersBudgetBackoffAndFallbacks();
    testEndToEndGpuDeviceHuge2mAndAdaptiveReserve();
    for (A830Call *c : gCalls) delete c;
    gCalls.clear();
    GpuMemory::configureHuge2m(false, UINT64_C(512) << 20, nullptr);
    CHECK(gLiveDescriptors == 0u);
    printf("gpu_huge2m_l2block_host: PASS (all 3 groups, 0 descriptor leaks)\n");
    return 0;
}
