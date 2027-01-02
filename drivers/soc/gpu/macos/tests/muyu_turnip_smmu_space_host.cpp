/* SPDX-License-Identifier: MIT */
/* Host unit tests (ASan/UBSan) for ArmSmmu4KPaged (16 KiB -> 4x4 KiB split),
 * GpuSpace (39-bit TTBR0, 64 KiB PoolAlign, 4 GiB boundary guard, deferred TLB settle,
 * coherent vs non-coherent table publish), and 16 KiB XNU GpuMemory guards. */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "ArmSmmu4KPaged.h"
#include "ArmSmmu4KProgram.h"
#include "GpuMemory.h"
#include "GpuSpace.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"

/* ---- Configurable host stubs for GpuMemory / GpuCache / GpuSched ---- */

task_t kernel_task = nullptr;
static size_t gHostCpuPage = 16384;
static uint32_t gCacheMaintainCalls = 0;
static uint32_t gCacheMaintainPhysCalls = 0;
static uint32_t gSetWcCalls = 0;
static uint32_t gReassertWcCalls = 0;
static uint32_t gRestoreDefCalls = 0;
static bool gForceReassertDirty = false;
static bool gForcePagesUncached = false;

size_t GpuCpuPageBytes() { return gHostCpuPage; }
bool GpuCpuPagesFit() { return gHostCpuPage == 4096 || gHostCpuPage == 16384; }

IOReturn GpuCacheMaintain(void *mapping, size_t bytes, GpuCacheOperation)
{
    if (!mapping || !bytes || (uintptr_t(mapping) | bytes) % GpuPageSize)
        return kIOReturnBadArgument;
    ++gCacheMaintainCalls;
    return kIOReturnSuccess;
}
IOReturn GpuCacheMaintainPhysical(const GpuSpan *spans, size_t count, GpuCacheOperation)
{
    if (!spans || !count)
        return kIOReturnBadArgument;
    ++gCacheMaintainPhysCalls;
    return kIOReturnSuccess;
}
static bool gLastUniqueCpuPages = false;
IOReturn GpuCacheSetWriteCombined(const GpuSpan *spans, size_t count, bool, bool unique)
{
    if (!spans || !count)
        return kIOReturnBadArgument;
    gLastUniqueCpuPages = unique;
    ++gSetWcCalls;
    return kIOReturnSuccess;
}
IOReturn GpuCacheReassertWriteCombined(const GpuSpan *spans, size_t count, uint32_t *reset, bool unique)
{
    if (!spans || !count || !reset)
        return kIOReturnBadArgument;
    gLastUniqueCpuPages = unique;
    ++gReassertWcCalls;
    if (gForceReassertDirty)
        *reset += 1;
    return kIOReturnSuccess;
}
IOReturn GpuCacheRestoreDefault(const GpuSpan *spans, size_t count, bool unique)
{
    if (!spans || !count)
        return kIOReturnBadArgument;
    gLastUniqueCpuPages = unique;
    ++gRestoreDefCalls;
    return kIOReturnSuccess;
}
bool GpuPagesUncached(const GpuSpan *, size_t) { return gForcePagesUncached; }

/* Minimal IOBufferMemoryDescriptor / IOMemoryDescriptor host implementation */
static uint64_t gNextPhys = 0x100000000ull;

struct HostMemDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t pa = 0;
    uint32_t refs = 1;
    bool prepared = false;
    IOOptionBits purge_state = kIOMemoryPurgeableNonVolatile;

    HostMemDesc(size_t bytes, size_t align)
    {
        len = bytes;
        size_t a = align < 4096 ? 4096 : align;
        int rc = posix_memalign(reinterpret_cast<void **>(&buf), a, bytes);
        assert(rc == 0 && buf != nullptr);
        memset(buf, 0, bytes);
        pa = (gNextPhys + a - 1) & ~uint64_t(a - 1);
        gNextPhys = pa + bytes + 0x10000;
    }
    ~HostMemDesc() override { free(buf); }
    void retain() override { ++refs; }
    void release() override { if (--refs == 0) delete this; }
    IOReturn prepare(IODirection) override { prepared = true; return kIOReturnSuccess; }
    IOReturn complete(IODirection) override { prepared = false; return kIOReturnSuccess; }
    void *getBytesNoCopy() override { return buf; }
    size_t getLength() const override { return len; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (offset >= len) return 0;
        if (length) *length = len - offset;
        return pa + offset;
    }
    IOReturn setPurgeable(IOOptionBits newState, IOOptionBits *oldState) override
    {
        if (oldState) *oldState = purge_state;
        if (newState != kIOMemoryPurgeableKeepCurrent)
            purge_state = newState;
        return kIOReturnSuccess;
    }
};

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
    task_t, IOOptionBits, size_t capacity, uint64_t mask)
{
    size_t align = 4096;
    if ((mask & 0x3fff) == 0)
        align = 16384;
    return new HostMemDesc(capacity, align);
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(
    task_t, IOOptionBits, size_t capacity, size_t alignment)
{
    return new HostMemDesc(capacity, alignment);
}
IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t)
{
    return new HostMemDesc(len, gHostCpuPage);
}

/* ---- Test 1: ArmSmmu4KPaged 16 KiB host page -> 4x4 KiB SMMU PTE split ---- */

namespace {
struct PagedPool {
    struct Page { uint64_t words[512]; uint64_t pa; bool used; };
    std::vector<Page *> pages;
    uint64_t next_pa = 0x80000000ull;
    uint32_t published = 0;

    ~PagedPool() { for (Page *p : pages) free(p); }

    static int allocFn(void *c, uint64_t *pa, volatile uint64_t **cpu)
    {
        auto *self = static_cast<PagedPool *>(c);
        for (Page *p : self->pages) {
            if (!p->used) {
                p->used = true;
                *pa = p->pa;
                *cpu = p->words;
                return 0;
            }
        }
        Page *p = nullptr;
        if (posix_memalign(reinterpret_cast<void **>(&p), 4096, sizeof(Page)) != 0 || !p)
            return 1;
        memset(p, 0, sizeof(Page));
        p->pa = self->next_pa;
        self->next_pa += 4096;
        p->used = true;
        self->pages.push_back(p);
        *pa = p->pa;
        *cpu = p->words;
        return 0;
    }
    static void releaseFn(void *c, uint64_t pa, volatile uint64_t *)
    {
        auto *self = static_cast<PagedPool *>(c);
        for (Page *p : self->pages) {
            if (p->pa == pa) {
                assert(p->used);
                p->used = false;
                return;
            }
        }
        assert(false && "released unknown page");
    }
    static volatile uint64_t *cpuFn(void *c, uint64_t pa)
    {
        auto *self = static_cast<PagedPool *>(c);
        for (Page *p : self->pages)
            if (p->pa == pa) return p->words;
        return nullptr;
    }
    static int publishFn(void *c, volatile uint64_t *, size_t)
    {
        ++static_cast<PagedPool *>(c)->published;
        return 0;
    }
    static int ownsFn(void *c, uint64_t pa, uint64_t bytes)
    {
        auto *self = static_cast<PagedPool *>(c);
        for (Page *p : self->pages)
            if (p->pa >= pa && p->pa < pa + bytes) return 1;
        return 0;
    }
    size_t livePages() const
    {
        size_t n = 0;
        for (const Page *p : pages) if (p->used) ++n;
        return n;
    }
};

struct Host16KRuns {
    const uint64_t *host_pages;
    size_t count;
    static int runFn(void *c, uint64_t offset, uint64_t *pa, uint64_t *bytes)
    {
        auto *self = static_cast<Host16KRuns *>(c);
        size_t idx = size_t(offset / 16384);
        if (idx >= self->count) return 1;
        uint64_t within = offset % 16384;
        *pa = self->host_pages[idx] + within;
        *bytes = 16384 - within;
        return 0;
    }
};

void testArmSmmu4KPaged16KSplit()
{
    PagedPool pool;
    ArmSmmu4KPagedSpace space{};
    ArmSmmu4KPagedConfig cfg{39, 40, 0, UINT64_C(1) << 39};
    ArmSmmu4KPagedPages hooks{&pool, PagedPool::allocFn, PagedPool::releaseFn, PagedPool::cpuFn, PagedPool::publishFn, PagedPool::ownsFn};
    assert(ArmSmmu4KPagedInit(&space, &cfg, &hooks) == ArmSmmu4KSuccess);
    assert(pool.livePages() == 1);

    /* Map 3 non-contiguous 16 KiB host pages (48 KiB total -> 12x4 KiB SMMU leaves) at 4 GiB. */
    const uint64_t host_pas[3] = {0x90000000ull, 0x90020000ull, 0x90054000ull};
    Host16KRuns run_ctx{host_pas, 3};
    ArmSmmu4KPagedRuns runs{&run_ctx, Host16KRuns::runFn};
    ArmSmmu4KPagedAttrs attrs{ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};

    size_t need = 0;
    const uint64_t iova = 0x100000000ull;
    const uint64_t bytes = 3u * 16384u;
    assert(ArmSmmu4KPagedNeed(&space, iova, bytes, &need) == ArmSmmu4KSuccess);
    assert(need == 2); /* L2 + L3 */

    ArmSmmu4KPagedReservation res{};
    assert(ArmSmmu4KPagedReserve(&space, need, &res) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedPlan plan{};
    assert(ArmSmmu4KPagedMap(&space, &res, iova, bytes, &runs, &attrs, &plan) == ArmSmmu4KSuccess);
    assert(plan.kind == ArmSmmu4KPagedTlbNone);
    assert(plan.leaves == 12);
    assert(plan.tables_new == 2);
    assert(res.pages == 0);

    /* Verify every single 4 KiB SMMU leaf PTE maps to the exact 4 KiB slice of its 16 KiB host page! */
    for (size_t hp = 0; hp < 3; ++hp) {
        for (size_t sub = 0; sub < 4; ++sub) {
            uint64_t desc = 0;
            const uint64_t va = iova + hp * 16384ull + sub * 4096ull;
            assert(ArmSmmu4KPagedLookup(&space, va, &desc) == ArmSmmu4KSuccess);
            const uint64_t expected = ArmSmmu4KPagedLeaf(&attrs, host_pas[hp] + sub * 4096ull);
            assert(desc == expected);
        }
    }

    /* Full tree audit must pass. */
    ArmSmmu4KPagedRecord rec{iova, bytes, attrs, &runs};
    ArmSmmu4KPagedAuditResult audit{};
    assert(ArmSmmu4KPagedAudit(&space, &rec, 1, &audit) == ArmSmmu4KSuccess);
    assert(audit.why == ArmSmmu4KPagedAuditOk);
    assert(audit.leaves == 12);
    assert(audit.tables == 3);

    /* Overlap refusal before any write. */
    assert(ArmSmmu4KPagedNeed(&space, iova + 4096, 4096, &need) == ArmSmmu4KOverlap);

    /* B16: Unmap with capacity == 0 skips the 512-entry table_empty() scan! */
    const uint64_t reads_before = space.counters.descriptor_reads;
    ArmSmmu4KPagedPlan uplan0{};
    assert(ArmSmmu4KPagedUnmap(&space, iova, bytes, &attrs, nullptr, 0, &uplan0) == ArmSmmu4KSuccess);
    const uint64_t reads_cap0 = space.counters.descriptor_reads - reads_before;
    assert(reads_cap0 < 64u); /* check_walk reads 2 + 12 = 14 descriptors; ZERO 512-entry table_empty() scan! */
    assert(uplan0.kind == ArmSmmu4KPagedTlbPages && uplan0.tlb_stride == 4096u);

    /* Re-map, then unmap with capacity=8 to retire emptied L2+L3 tables -> ASID + walk plan. */
    assert(ArmSmmu4KPagedMap(&space, &res, iova, bytes, &runs, &attrs, &plan) == ArmSmmu4KSuccess);
    uint64_t retired[8] = {};
    ArmSmmu4KPagedPlan uplan{};
    assert(ArmSmmu4KPagedUnmap(&space, iova, bytes, &attrs, retired, 8, &uplan) == ArmSmmu4KSuccess);
    assert(uplan.kind == ArmSmmu4KPagedTlbAsid);
    assert(uplan.walk == 1);
    assert(uplan.retired == 2);
    assert(uplan.leaves == 12);
    ArmSmmu4KPagedRelease(&space, retired, uplan.retired);
    assert(pool.livePages() == 1); /* only root remains */

    assert(ArmSmmu4KPagedTeardown(&space) == ArmSmmu4KSuccess);
    assert(pool.livePages() == 0);
}

/* ---- Test 2: GpuSpace 39-bit TTBR0, 64 KiB PoolAlign, 4 GiB line guard, deferred settle ---- */

struct FakeSmmuHw {
    uint32_t tlbival_writes = 0;
    uint32_t tlbiasid_writes = 0;
    uint32_t tlbsync_writes = 0;
    uint32_t faults = 0;
    bool awake = true;
    bool suspended = false;

    static int rd32(void *, size_t off, uint32_t *v)
    {
        /* TLBSTATUS (+0x7f4): bit 0 = 0 (done). */
        if ((off & 0xfff) == 0x7f4) { *v = 0; return 0; }
        *v = 0;
        return 0;
    }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0; return 0; }
    static int wr32(void *c, size_t off, uint32_t)
    {
        auto *hw = static_cast<FakeSmmuHw *>(c);
        if ((off & 0xfff) == 0x610) ++hw->tlbiasid_writes;
        else if ((off & 0xfff) == 0x7f0) ++hw->tlbsync_writes;
        return 0;
    }
    static int wr64(void *c, size_t off, uint64_t)
    {
        auto *hw = static_cast<FakeSmmuHw *>(c);
        if ((off & 0xfff) == 0x620) ++hw->tlbival_writes;
        return 0;
    }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *c, unsigned) { ++static_cast<FakeSmmuHw *>(c)->faults; return kIOReturnSuccess; }
    static bool pwrBegin(void *c) { return static_cast<FakeSmmuHw *>(c)->awake; }
    static void pwrEnd(void *) {}
    static bool pwrStill(void *c) { return static_cast<FakeSmmuHw *>(c)->suspended; }
};

void testGpuSpace4GiBAndDeferredTlb()
{
    gHostCpuPage = 16384;
    gCacheMaintainCalls = 0;
    FakeSmmuHw hw;
    ArmSmmu4KIo io{&hw, 0x40000, FakeSmmuHw::rd32, FakeSmmuHw::rd64, FakeSmmuHw::wr32, FakeSmmuHw::wr64, FakeSmmuHw::bar};

    GpuSpace space;
    GpuSpaceConfig cfg{};
    cfg.input_bits = 39;
    cfg.output_bits = 40;
    cfg.bytes = UINT64_C(1) << 39;
    cfg.pool_start = 0x100000000ull; /* 4 GiB */
    cfg.pool_end = UINT64_C(1) << 39; /* 512 GiB */
    cfg.walk_coherent = false;

    uint64_t root = 0;
    assert(space.prepare(cfg, &root) == kIOReturnSuccess);
    assert(root != 0 && (root % 4096) == 0);
    /* Non-coherent walk must have published root via GpuCacheMaintain. */
    assert(gCacheMaintainCalls > 0);

    GpuSmmuBinding binding{{&hw, &io, FakeSmmuHw::verify, FakeSmmuHw::fault}, 0, 2, 0x20000};
    assert(space.attach(binding) == kIOReturnSuccess);
    space.setPower({&hw, FakeSmmuHw::pwrBegin, FakeSmmuHw::pwrEnd, FakeSmmuHw::pwrStill});

    /* Fixed kernel buffer reservation below 4 GiB. */
    GpuRange kbuf{};
    assert(space.reserveAt(&kbuf, 0x100000, 0x13000) == kIOReturnSuccess);
    assert(kbuf.iova == 0x100000 && kbuf.bytes == 0x13000);
    assert(space.reserveAt(&kbuf, 0x100000, 0x1000) == kIOReturnBadArgument);

    /* 4 GiB boundary test: occupy up to 0x1ffff0000, then reserve 0x20000 (128 KiB).
     * Must NOT cross 0x200000000 — must jump cleanly to 0x200000000! */
    GpuRange blocker{};
    assert(space.reserveAt(&blocker, 0x100000000ull, 0x0ffff0000ull) == kIOReturnSuccess);
    GpuRange across{};
    assert(space.reserve(&across, 0x20000) == kIOReturnSuccess);
    assert(across.iova == 0x200000000ull);
    assert((across.iova & 0xffffull) == 0); /* 64 KiB PoolAlign */
    assert(((across.iova) ^ (across.iova + across.bytes - 1)) < (UINT64_C(1) << 32));

    /* Map 32 KiB (2x16 KiB host pages -> 8x4 KiB SMMU leaves) with walk_coherent=true -> zero extra GpuCacheMaintain. */
    space.setWalkCoherent(true);
    const uint32_t maint_before = gCacheMaintainCalls;
    GpuMemory mem;
    assert(mem.allocate(32768, 40, false) == kIOReturnSuccess);
    const uint32_t maint_after_alloc = gCacheMaintainCalls;
    assert(maint_after_alloc > maint_before); /* allocate() cleans its own buffer */

    GpuRange r{};
    r.owner = 7;
    assert(space.reserve(&r, 32768) == kIOReturnSuccess);
    assert(space.map(&r, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    /* Coherent walk: mapping table pages called zero additional GpuCacheMaintain! */
    assert(gCacheMaintainCalls == maint_after_alloc);
    assert(space.readable(7, r.iova, 32768));
    assert(!space.readable(8, r.iova, 32768));
    assert(space.ownerAt(r.iova + 16384) == 7);

    /* Awake unmap -> TLBIVAL of 8x4 KiB leaves + 1 TLBSYNC. */
    hw.tlbival_writes = hw.tlbiasid_writes = hw.tlbsync_writes = 0;
    space.unmap(&r);
    assert(hw.tlbival_writes == 8);
    assert(hw.tlbiasid_writes == 0);
    assert(hw.tlbsync_writes == 1);

    /* Suspended unmap -> deferred to settle() (ASID invalidation on wake). */
    assert(space.map(&r, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    hw.awake = false;
    hw.suspended = true;
    hw.tlbival_writes = hw.tlbiasid_writes = hw.tlbsync_writes = 0;
    space.unmap(&r);
    assert(hw.tlbival_writes == 0 && hw.tlbiasid_writes == 0 && hw.tlbsync_writes == 0);
    hw.awake = true;
    hw.suspended = false;
    space.settle();
    assert(hw.tlbiasid_writes == 1 && hw.tlbsync_writes == 1);
    assert(!space.dead() && hw.faults == 0);

    space.release(&r);
    space.release(&across);
    space.release(&blocker);
    space.release(&kbuf);
    mem.release();
}

/* ---- Test 3: 16 KiB XNU GpuMemory rounding & WC reassert/restore ---- */

void test16KMemoryGuards()
{
    gHostCpuPage = 16384;
    gCacheMaintainCalls = gCacheMaintainPhysCalls = gSetWcCalls = gReassertWcCalls = gRestoreDefCalls = 0;
    gForceReassertDirty = true;

    /* Kernel allocate(4096) on 16K host rounds internal backing to 16384 B and aligns to 16 KiB. */
    GpuMemory kmem;
    assert(kmem.allocate(4096, 40, true) == kIOReturnSuccess);
    assert(kmem.bytes() == 4096);
    assert((uintptr_t(kmem.mapping()) % 16384) == 0);
    assert((kmem.spans()[0].physical % 16384) == 0);
    assert(kmem.makeWriteCombined() == kIOReturnSuccess);
    assert(gSetWcCalls == 1);
    kmem.release();
    assert(gSetWcCalls == 2); /* restored default on release */

    /* Pageable create() refuses sub-16K size on 16K host; accepts 16K multiple, reasserts WC via O(N) unique path,
     * skips redundant full-buffer GpuCacheMaintainPhysical (GpuCacheReassertWriteCombined cleans drifted pages directly). */
    GpuMemory umem;
    assert(umem.create(4096, 40, false) == kIOReturnBadArgument);
    assert(umem.create(16384, 40, false) == kIOReturnSuccess);
    assert(umem.wire() == kIOReturnSuccess);
    assert(gReassertWcCalls == 1);
    assert(gLastUniqueCpuPages);
    assert(gCacheMaintainPhysCalls == 0); /* no redundant full-buffer DC CIVAC sweep! */
    umem.unwire();
    assert(gRestoreDefCalls == 1); /* restored VM_WIMG_USE_DEFAULT before unwire */
    umem.release();

    /* Already-WC pages (reset == 0): zero restore needed on unwire, zero redundant GpuCacheMaintainPhysical. */
    gForceReassertDirty = false;
    GpuMemory umem2;
    assert(umem2.create(16384, 40, false) == kIOReturnSuccess);
    assert(umem2.wire() == kIOReturnSuccess);
    assert(gReassertWcCalls == 2);
    assert(gCacheMaintainPhysCalls == 0);
    umem2.unwire();
    assert(gRestoreDefCalls == 1);
    umem2.release();
}

}  // namespace

int main()
{
    testArmSmmu4KPaged16KSplit();
    testGpuSpace4GiBAndDeferredTlb();
    test16KMemoryGuards();
    printf("muyu_turnip_smmu_space_host: ALL PASSED\n");
    return 0;
}
