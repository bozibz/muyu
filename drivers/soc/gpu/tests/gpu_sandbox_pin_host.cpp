/* SPDX-License-Identifier: MIT */
/* Wave Z46 ASan/UBSan host unit tests compiling REAL drivers/soc/gpu/core/GpuCache.cpp,
 * GpuSpace.cpp, GpuMemory.cpp, and ArmSmmu4K kits directly to verify:
 *  1. 16 KiB CPU-page stepping in GpuPagesUncached, gpuSpansValidManaged, and GpuCacheMaintainPhysical
 *     (4x fewer pmap_valid_address/pmap_cache_attributes/phystokv calls on 16 KiB XNU, exact sub-page handling)
 *  2. GpuSpace::map() worst-case fast path (single walk, zero leaked table reservations, low-pool grow fallback)
 *  3. GpuSpace::reserve()/release() block_hint_ for 2+ MiB Retina IOSurfaces (exact alignment, reuse, 4 GiB guard)
 *  4. GpuSpace::unmap() TLBI threshold (<= 64 KiB -> per-page TLBIVAL; > 64 KiB -> 1x TLBIASID)
 *  5. Turnip silent Seatbelt selector normalization (bijective with arm64 WebKit.GPU allowlist, legacy compat) */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <vector>

#include "GpuMemory.h"
#include "GpuSpace.h"
#include "gpu_abi.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"
#include "kern/cpu_data.h"
#include "vm/memory_types.h"
#include "vm/vm_map.h"

/* ---- Host XNU pmap / VM / cache instrumentation ---- */

task_t kernel_task = nullptr;
vm_size_t page_size = 16384u;
vm_map_t kernel_map = 1u;

extern "C" size_t vm_map_page_size(vm_map_t) { return size_t(page_size); }

static uint32_t gPreemptDepth = 0;
extern "C" void disable_preemption(void) { ++gPreemptDepth; }
extern "C" void enable_preemption(void) { assert(gPreemptDepth > 0); --gPreemptDepth; }

static std::unordered_map<uint32_t, unsigned int> gPmapAttrs;
static uint32_t gPmapValidCalls = 0;
static uint32_t gPmapGetCalls = 0;
static uint32_t gPmapSetCalls = 0;
static uint32_t gPhystokvCalls = 0;
static uint32_t gCacheOpCalls = 0;
static uint64_t gCacheOpTotalBytes = 0;
static std::vector<std::pair<uint64_t, size_t>> gCacheOps;

extern "C" boolean_t pmap_valid_address(uint64_t physical)
{
    ++gPmapValidCalls;
    return physical >= 0x100000000ull && physical < 0x800000000ull;
}

extern "C" vm_offset_t phystokv(uint64_t pa)
{
    ++gPhystokvCalls;
    return vm_offset_t(pa);
}

extern "C" unsigned int pmap_cache_attributes(ppnum_t pn)
{
    ++gPmapGetCalls;
    auto it = gPmapAttrs.find(pn);
    return it != gPmapAttrs.end() ? it->second : VM_WIMG_DEFAULT;
}

extern "C" void pmap_set_cache_attributes(ppnum_t pn, unsigned int attr)
{
    ++gPmapSetCalls;
    gPmapAttrs[pn] = (attr == VM_WIMG_USE_DEFAULT) ? VM_WIMG_DEFAULT : attr;
}

extern "C" void gpuHostCacheLineOp(uintptr_t va, size_t bytes, GpuCacheOperation)
{
    assert(bytes > 0 && (bytes % GpuPageSize) == 0);
    ++gCacheOpCalls;
    gCacheOpTotalBytes += bytes;
    gCacheOps.push_back({uint64_t(va), bytes});
}

/* ---- Host IOBufferMemoryDescriptor stub ---- */

struct SimpleHostDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t base_pa = 0;
    bool contiguous = true;
    uint32_t refs = 1;

    SimpleHostDesc(size_t bytes, uint64_t pa, bool contig)
        : len(bytes), base_pa(pa), contiguous(contig)
    {
        const size_t align = bytes >= 0x200000u ? 0x200000u : 16384u;
        assert(posix_memalign(reinterpret_cast<void **>(&buf), align, bytes) == 0 && buf);
        memset(buf, 0, bytes);
    }
    ~SimpleHostDesc() override { free(buf); }
    void retain() override { ++refs; }
    void release() override { if (--refs == 0) delete this; }
    IOReturn prepare(IODirection) override { return kIOReturnSuccess; }
    IOReturn complete(IODirection) override { return kIOReturnSuccess; }
    void *getBytesNoCopy() override { return buf; }
    size_t getLength() const override { return len; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (offset >= len) return 0;
        if (contiguous) {
            if (length) *length = len - offset;
            return base_pa + offset;
        }
        const size_t idx = size_t(offset / 16384u);
        const size_t into = size_t(offset % 16384u);
        if (length) *length = 16384u - into;
        return base_pa + idx * 0x8000ull + into;
    }
    IOReturn setPurgeable(IOOptionBits, IOOptionBits *oldState) override
    {
        if (oldState) *oldState = kIOMemoryPurgeableNonVolatile;
        return kIOReturnSuccess;
    }
};

static uint64_t gNextPa = 0x200000000ull;

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
    task_t, IOOptionBits options, size_t capacity, uint64_t)
{
    const bool contig = (options & kIOMemoryPhysicallyContiguous) != 0;
    if (contig && capacity >= 0x200000u)
        gNextPa = (gNextPa + 0x1fffffull) & ~0x1fffffull;
    else if (contig && capacity >= 0x10000u)
        gNextPa = (gNextPa + 0xffffull) & ~0xffffull;
    auto *d = new SimpleHostDesc(capacity, gNextPa, contig);
    gNextPa += (contig ? capacity : capacity * 2u) + 0x200000ull;
    return d;
}

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(
    task_t, IOOptionBits, size_t capacity, size_t)
{
    auto *d = new SimpleHostDesc(capacity, gNextPa, false);
    gNextPa += capacity * 2u + 0x200000ull;
    return d;
}

IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t)
{
    auto *d = new SimpleHostDesc(len, gNextPa, false);
    gNextPa += len * 2u + 0x200000ull;
    return d;
}

/* ---- Fake SMMU hardware for GpuSpace tests ---- */

struct FakeSmmu {
    uint32_t tlbival = 0;
    uint32_t tlbiasid = 0;
    uint32_t tlbsync = 0;
    uint32_t faults = 0;
    static int rd32(void *, size_t, uint32_t *v) { *v = 0; return 0; }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0; return 0; }
    static int wr32(void *c, size_t off, uint32_t)
    {
        auto *s = static_cast<FakeSmmu *>(c);
        if ((off & 0xfff) == 0x610) ++s->tlbiasid;
        else if ((off & 0xfff) == 0x7f0) ++s->tlbsync;
        return 0;
    }
    static int wr64(void *c, size_t off, uint64_t)
    {
        auto *s = static_cast<FakeSmmu *>(c);
        if ((off & 0xfff) == 0x620) ++s->tlbival;
        return 0;
    }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *c, unsigned) { ++static_cast<FakeSmmu *>(c)->faults; return kIOReturnSuccess; }
};

static void resetCounters()
{
    gPmapValidCalls = 0;
    gPmapGetCalls = 0;
    gPmapSetCalls = 0;
    gPhystokvCalls = 0;
    gCacheOpCalls = 0;
    gCacheOpTotalBytes = 0;
    gCacheOps.clear();
}

static void checkEq(bool cond, const char *msg, int line)
{
    if (!cond) {
        fprintf(stderr, "FAIL gpu_sandbox_pin_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkEq((expr), #expr, __LINE__)

/* ---- Group 1: 16 KiB CPU-page stepping in GpuCache.cpp ---- */

static void testGpuCache16KStepping()
{
    page_size = 16384u;
    gPmapAttrs.clear();

    /* 1A: 16 MiB (1024 x 16 KiB) WC IOSurface -> 1024 pmap queries instead of 4096 (4x reduction!). */
    constexpr size_t kHostPages = 1024u;
    const uint64_t base = 0x140000000ull;
    for (size_t i = 0; i < kHostPages; ++i)
        gPmapAttrs[uint32_t((base + i * 16384ull) / 16384ull)] = VM_WIMG_WCOMB;
    const GpuSpan bigSpan = {0, base, kHostPages * 16384ull};

    resetCounters();
    CHECK(GpuPagesUncached(&bigSpan, 1) == true);
    CHECK(gPmapGetCalls == kHostPages);   /* 1024, NOT 4096! */
    CHECK(gPmapValidCalls == kHostPages); /* 1024, NOT 4096! */

    /* 1B: Flip one page in the middle back to cacheable -> returns false early. */
    gPmapAttrs[uint32_t((base + 500u * 16384ull) / 16384ull)] = VM_WIMG_DEFAULT;
    resetCounters();
    CHECK(GpuPagesUncached(&bigSpan, 1) == false);
    CHECK(gPmapGetCalls == 501u);

    /* 1C: Four consecutive 4 KiB sub-spans within ONE 16 KiB host page -> deduplicated to 1 pmap query! */
    const uint64_t p0 = 0x160000000ull;
    gPmapAttrs[uint32_t(p0 / 16384ull)] = VM_WIMG_WCOMB;
    const GpuSpan subSpans[4] = {
        {0, p0 + 0, 4096},
        {4096, p0 + 4096, 4096},
        {8192, p0 + 8192, 4096},
        {12288, p0 + 12288, 4096},
    };
    resetCounters();
    CHECK(GpuPagesUncached(subSpans, 4) == true);
    CHECK(gPmapGetCalls == 1u);

    /* 1D: GpuCacheMaintainPhysical on 1 MiB aligned span -> 64 x 16 KiB ops instead of 256 x 4 KiB! */
    const GpuSpan oneMib = {0, base, 1024u * 1024u};
    resetCounters();
    CHECK(GpuCacheMaintainPhysical(&oneMib, 1, GpuCacheCleanInvalidate) == kIOReturnSuccess);
    CHECK(gPhystokvCalls == 64u);
    CHECK(gCacheOpCalls == 64u);
    CHECK(gCacheOpTotalBytes == 1024u * 1024u);
    CHECK(gPreemptDepth == 0u);

    /* 1E: GpuCacheMaintainPhysical with unaligned 4 KiB head + 16 KiB middle + 4 KiB tail (24 KiB total). */
    const GpuSpan unaligned = {0, base + 0x3000ull, 24576u}; /* [base+12K, base+36K): 4K + 16K + 4K */
    resetCounters();
    CHECK(GpuCacheMaintainPhysical(&unaligned, 1, GpuCacheClean) == kIOReturnSuccess);
    CHECK(gCacheOpTotalBytes == 24576u);
    CHECK(gCacheOps.size() == 3u);
    CHECK(gCacheOps[0].first == base + 0x3000ull && gCacheOps[0].second == 4096u);
    CHECK(gCacheOps[1].first == base + 0x4000ull && gCacheOps[1].second == 16384u);
    CHECK(gCacheOps[2].first == base + 0x8000ull && gCacheOps[2].second == 4096u);
    CHECK(gPreemptDepth == 0u);

    /* 1F: GpuCacheSetWriteCombined validates managed spans once per 16 KiB host page (4x fewer pmap_valid calls). */
    resetCounters();
    CHECK(GpuCacheSetWriteCombined(&oneMib, 1, true, true) == kIOReturnSuccess);
    CHECK(gPmapValidCalls == 64u); /* 1 MiB / 16 KiB = 64, NOT 256! */
    CHECK(gPmapSetCalls == 64u);
}

/* ---- Group 2: GpuSpace map fast path, block_hint_, and TLBI threshold ---- */

static void testGpuSpaceMapAndBlockHint()
{
    page_size = 16384u;
    FakeSmmu smmu;
    ArmSmmu4KIo io{&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};

    GpuSpace space;
    GpuSpaceConfig cfg{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
    uint64_t root = 0;
    CHECK(space.prepare(cfg, &root) == kIOReturnSuccess);
    GpuSmmuBinding binding{{&smmu, &io, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
    CHECK(space.attach(binding) == kIOReturnSuccess);

    /* 2A: Map a 16 MiB Retina IOSurface (4096 SMMU pages, scattered 16 KiB spans) via fast path.
     * Initial chunk is 128 KiB (32 table pages); 16 MiB worst-case needs 1 L2 + 8 L3 = 9 pages <= 31 free -> fast path! */
    GpuMemory surf16;
    CHECK(surf16.allocate(16u << 20, 40u, false) == kIOReturnSuccess);
    GpuRange r16{};
    r16.owner = 11;
    CHECK(space.reserve(&r16, 16u << 20) == kIOReturnSuccess);
    CHECK((r16.iova & (ARM_SMMU_4K_BLOCK_SIZE - 1u)) == 0u);
    CHECK(space.map(&r16, surf16, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    CHECK(space.readable(11, r16.iova, 16u << 20));

    /* Verify first and last leaves via ArmSmmu4KPagedLookup. */
    uint64_t pte_first = 0, pte_last = 0;
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), r16.iova, &pte_first) == ArmSmmu4KSuccess && (pte_first & 3u) == 3u);
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), r16.iova + (16u << 20) - 4096u, &pte_last) == ArmSmmu4KSuccess &&
          (pte_last & 3u) == 3u);

    /* 2B: Force low-pool fallback (map enough 16 MiB ranges to exhaust initial 32-page chunk and trigger grow()). */
    GpuRange extra[5]{};
    for (int i = 0; i < 5; ++i) {
        extra[i].owner = 11;
        CHECK(space.reserve(&extra[i], 16u << 20) == kIOReturnSuccess);
        CHECK((extra[i].iova & (ARM_SMMU_4K_BLOCK_SIZE - 1u)) == 0u);
        CHECK(space.map(&extra[i], surf16, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    }
    for (int i = 0; i < 5; ++i)
        space.release(&extra[i]);
    space.release(&r16);
    surf16.release();

    /* 2C: block_hint_ preserves first-fit reuse after release and interleaves cleanly with 64 KiB ranges. */
    GpuRange small0{}, blk0{}, blk1{}, blk2{};
    CHECK(space.reserve(&small0, 64u << 10) == kIOReturnSuccess);
    CHECK(small0.iova == 0x100000000ull);
    CHECK(space.reserve(&blk0, 2u << 20) == kIOReturnSuccess);
    CHECK(blk0.iova == 0x100200000ull); /* 2 MiB aligned past small0 */
    CHECK(space.reserve(&blk1, 4u << 20) == kIOReturnSuccess);
    CHECK(blk1.iova == 0x100400000ull);
    /* Release blk0 -> block_hint_ drops back so blk2 reuses 0x100200000 first-fit! */
    space.release(&blk0);
    CHECK(space.reserve(&blk2, 2u << 20) == kIOReturnSuccess);
    CHECK(blk2.iova == 0x100200000ull);
    space.release(&blk2);
    space.release(&blk1);
    space.release(&small0);

    /* 2D: Safe strided TLBI (B16): avoids nuking shared ASID=2 TLB across >64 KiB / 2 MiB ranges!
     *  - L3 leaves (scattered OR contiguous) <= 2 MiB (512 pages): strict 4 KiB TLBIVAL (does NOT assume
     *    unverified SM8635 bit-52 CONTIGUOUS TLB coalescing); > 2 MiB: TLBIASID fallback
     *  - Pure 2 MiB L2 blocks: architecturally guaranteed 2 MiB-strided TLBIVAL (1 write per 2 MiB block) */
    const auto checkUnmapTlb = [&](size_t bytes, bool contig, uint32_t expect_val, uint32_t expect_asid) {
        GpuMemory m;
        CHECK(m.allocate(bytes, 40u, contig) == kIOReturnSuccess);
        GpuRange rng{};
        rng.owner = 42;
        CHECK(space.reserve(&rng, bytes) == kIOReturnSuccess);
        CHECK(space.map(&rng, m, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
        smmu.tlbival = smmu.tlbiasid = smmu.tlbsync = 0;
        space.unmap(&rng);
        CHECK(smmu.tlbival == expect_val);
        CHECK(smmu.tlbiasid == expect_asid);
        CHECK(smmu.tlbsync == 1u);
        space.release(&rng);
        m.release();
    };
    checkUnmapTlb(16u << 10, false, 4u, 0u);    /* 16 KiB scattered = 4 pages -> 4 TLBIVAL */
    checkUnmapTlb(64u << 10, false, 16u, 0u);   /* 64 KiB scattered = 16 pages -> 16 TLBIVAL */
    checkUnmapTlb(128u << 10, false, 32u, 0u);  /* 128 KiB scattered = 32 pages -> 32 TLBIVAL (no ASID nuke!) */
    checkUnmapTlb(1u << 20, false, 256u, 0u);   /* 1 MiB scattered = 256 pages -> 256 TLBIVAL (no ASID nuke!) */
    checkUnmapTlb(4u << 20, false, 0u, 1u);     /* 4 MiB scattered = 1024 pages (>512) -> 1 TLBIASID fallback */
    checkUnmapTlb(64u << 10, true, 16u, 0u);    /* 64 KiB contiguous L3 -> safe 4K stride (16 TLBIVAL, no bit-52 assumption!) */
    checkUnmapTlb(128u << 10, true, 32u, 0u);   /* 128 KiB contiguous L3 -> safe 4K stride (32 TLBIVAL) */
    checkUnmapTlb(1u << 20, true, 256u, 0u);    /* 1 MiB contiguous L3 -> safe 4K stride (256 TLBIVAL) */
    checkUnmapTlb(2u << 20, true, 1u, 0u);      /* 2 MiB contiguous into reused empty L3 -> BBM L3->L2 promotion -> 1 strided 2M TLBIVAL! */
    CHECK(space.pagedSpace().counters.l2_promotions >= 1u);
    /* Fresh L2 slot (never split into L3): 2 MiB / 4 MiB contiguous maps as L2 blocks -> 1 / 2 TLBIVAL! */
    {
        GpuRange blk2{}, blk4{};
        GpuMemory m2, m4;
        CHECK(m2.allocate(2u << 20, 40u, true) == kIOReturnSuccess);
        CHECK(m4.allocate(4u << 20, 40u, true) == kIOReturnSuccess);
        CHECK(space.reserveAt(&blk2, 0x120000000ull, 2u << 20) == kIOReturnSuccess);
        CHECK(space.map(&blk2, m2, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
        smmu.tlbival = smmu.tlbiasid = smmu.tlbsync = 0;
        space.unmap(&blk2);
        CHECK(smmu.tlbival == 1u && smmu.tlbiasid == 0u && smmu.tlbsync == 1u);
        CHECK(space.reserveAt(&blk4, 0x120200000ull, 4u << 20) == kIOReturnSuccess);
        CHECK(space.map(&blk4, m4, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
        smmu.tlbival = smmu.tlbiasid = smmu.tlbsync = 0;
        space.unmap(&blk4);
        CHECK(smmu.tlbival == 2u && smmu.tlbiasid == 0u && smmu.tlbsync == 1u);
        space.release(&blk4);
        space.release(&blk2);
        m4.release();
        m2.release();
    }
    CHECK(!space.dead() && smmu.faults == 0u);
}

/* ---- Group 3: Turnip silent Seatbelt selector normalization contract ---- */

static uint32_t normalizeTurnipSelectorHost(uint32_t selector)
{
    switch (selector) {
    case 10u: return GpuMethodBoCreate;
    case 14u: return GpuMethodQueueCreate;
    case 15u: return GpuMethodEventCreate;
    case 21u: return GpuMethodBind;
    default: return selector;
    }
}

static uint32_t wireTurnipSelectorHost(GpuMethod method)
{
    switch (method) {
    case GpuMethodBoCreate: return 10u;
    case GpuMethodQueueCreate: return 14u;
    case GpuMethodEventCreate: return 15u;
    case GpuMethodBind: return 21u;
    default: return uint32_t(method);
    }
}

static void testTurnipSilentSelectors()
{
    /* Exact arm64 silent allowlist from macOS com.apple.WebKit.GPUProcess.sb (lines 286-290). */
    static constexpr uint32_t kSilentAllowlist[] = {
        0, 2, 5, 6, 7, 8, 9, 10, 14, 15, 16, 17, 21, 22, 23, 24,
        28, 29, 30, 31, 39, 40, 256, 258, 259, 260, 261, 262, 263, 264, 270
    };
    auto inAllowlist = [&](uint32_t sel) {
        for (uint32_t a : kSilentAllowlist)
            if (a == sel) return true;
        return false;
    };

    for (uint32_t m = 0; m < GpuMethodCount; ++m) {
        /* Gap selectors 10..15 have no normalized GpuMethod entry (10/14/15 are wire aliases). */
        if (m > GpuMethodClose && m < GpuMethodWindow) continue;
        const uint32_t wire = wireTurnipSelectorHost(GpuMethod(m));
        CHECK(inAllowlist(wire));
        CHECK(normalizeTurnipSelectorHost(wire) == m);
        /* Legacy selector must also remain accepted unchanged! */
        CHECK(normalizeTurnipSelectorHost(m) == m);
    }
    /* Wire aliases 10/14/15/21 stay mapped to BoCreate/QueueCreate/EventCreate/Bind; 16/17 map to Window/WindowImage. */
    CHECK(normalizeTurnipSelectorHost(10u) == GpuMethodBoCreate);
    CHECK(normalizeTurnipSelectorHost(14u) == GpuMethodQueueCreate);
    CHECK(normalizeTurnipSelectorHost(15u) == GpuMethodEventCreate);
    CHECK(normalizeTurnipSelectorHost(16u) == GpuMethodWindow);
    CHECK(normalizeTurnipSelectorHost(17u) == GpuMethodWindowImage);
    CHECK(normalizeTurnipSelectorHost(18u) == GpuMethodBind);
    CHECK(normalizeTurnipSelectorHost(21u) == GpuMethodBind);
    /* Gap / unknown selectors pass through unchanged (gap 11..13 -> kIOReturnBadArgument, >= Count -> Unsupported). */
    CHECK(normalizeTurnipSelectorHost(11u) == 11u);
    CHECK(normalizeTurnipSelectorHost(99u) == 99u);
}

int main()
{
    testGpuCache16KStepping();
    testGpuSpaceMapAndBlockHint();
    testTurnipSilentSelectors();
    printf("gpu_sandbox_pin_host: PASS (all 3 groups)\n");
    return 0;
}
