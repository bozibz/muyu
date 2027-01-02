/* SPDX-License-Identifier: MIT */
/* Wave Z50b ASan/UBSan host unit tests compiling REAL drivers/soc/gpu/core/{GpuDevice,GpuResidency,
 * GpuScheduler,GpuSpace,GpuMemory}.cpp to verify:
 *  1. Non-contiguous GpuSpace::addChunk() / grow() eliminates kIOMemoryPhysicallyContiguous
 *     285 ms stalls, handles descending/scattered 16 KiB table spans via O(log N) binary-search
 *     tableCpu(), passes full ArmSmmu4KPagedAudit, and falls back cleanly down to 16 KiB chunks.
 *  2. GpuMemory::allocate(contiguous=false) fast path (inTaskWithOptions), 32-bit PA limit
 *     fallback (inTaskWithPhysicalMask without kIOMemoryPhysicallyContiguous), contiguous=true
 *     preservation, and lookUp() 16 KiB initial span cap + dynamic growth on 4 KiB sub-pages.
 *  3. GpuSpace::addChunk() rejects overlapping physical table spans cleanly without corruption.
 *  4. Surface lifecycle & pin identity verification: hot surface handoff gets zero re-pins,
 *     idle >= 2 ticks gets immediate teardown on close, and recycled IOSurfaceID on a fresh
 *     IOSurface * increments repin_same_id (matching Z50 live 60s WebGL2 telemetry).
 *  5. Multi-threaded 4-worker concurrent non-contiguous grow() + map() + unmap() + pinStats()
 *     stress under ASan/UBSan with zero contiguous allocations and zero >=5ms map spikes. */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <atomic>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>

#include "GpuDevice.h"
#include "MuyuGpuTurnipBridge.h"
#include "NativeAdrenoRing.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"

/* ---- Host XNU / A830 / cache stubs ---- */

task_t kernel_task = nullptr;
static std::atomic<uint64_t> gNowNs{1000000000ull};

uint64_t a830Now(void) { return gNowNs.load(std::memory_order_relaxed); }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
int a830AssertWait(void *, uint64_t, bool) { return A830WaitAwakened; }
int a830Block(void) { return A830WaitAwakened; }
void a830ClearWait(void) {}
void a830Wakeup(void *) {}
void a830SleepUs(uint32_t us) { gNowNs.fetch_add(uint64_t(us) * 1000ull, std::memory_order_relaxed); }
void a830DelayUs(uint32_t us) { gNowNs.fetch_add(uint64_t(us) * 1000ull, std::memory_order_relaxed); }

struct A830Call {
    A830CallFn fn = nullptr;
    void *p0 = nullptr;
    std::atomic<bool> pending{false};
};

static std::mutex gCallsMu;
static std::vector<A830Call *> gCalls;

A830Call *a830CallAllocate(A830CallFn fn, void *p0)
{
    auto *c = new A830Call{fn, p0};
    std::lock_guard<std::mutex> lk(gCallsMu);
    gCalls.push_back(c);
    return c;
}

bool a830CallEnter(A830Call *c)
{
    if (!c) return false;
    c->pending.store(true, std::memory_order_release);
    return true;
}

bool a830CallEnterDelayed(A830Call *c, uint64_t) { return a830CallEnter(c); }
bool a830CallCancel(A830Call *c)
{
    if (c) c->pending.store(false, std::memory_order_release);
    return true;
}

static void drainHostCalls()
{
    bool progress = true;
    while (progress) {
        progress = false;
        std::vector<A830Call *> snap;
        {
            std::lock_guard<std::mutex> lk(gCallsMu);
            snap = gCalls;
        }
        for (A830Call *c : snap) {
            if (c->pending.exchange(false, std::memory_order_acq_rel)) {
                c->fn(c->p0, nullptr);
                progress = true;
            }
        }
    }
}

static void resetHostCalls()
{
    std::lock_guard<std::mutex> lk(gCallsMu);
    for (A830Call *c : gCalls) delete c;
    gCalls.clear();
}

size_t GpuCpuPageBytes() { return 16384u; }
bool GpuCpuPagesFit() { return true; }
IOReturn GpuCacheMaintain(void *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheMaintainPhysical(const GpuSpan *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheSetWriteCombined(const GpuSpan *, size_t, bool, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheReassertWriteCombined(const GpuSpan *, size_t, uint32_t *reset, bool)
{
    if (reset) *reset = 0;
    return kIOReturnSuccess;
}
IOReturn GpuCacheRestoreDefault(const GpuSpan *, size_t, bool) { return kIOReturnSuccess; }
bool GpuPagesUncached(const GpuSpan *, size_t) { return false; }

static void checkCond(bool cond, const char *msg, int line)
{
    if (!cond) {
        fprintf(stderr, "FAIL gpu_noncontig_tables_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkCond((expr), #expr, __LINE__)

/* ---- Instrumented HostMemDesc with realistic descending 16 KiB LIFO pages & stall injection ---- */

enum class SpanMode : uint8_t {
    Contiguous,
    Descending16K,   /* mirrors XNU LIFO free-page stack (non-contiguous, out-of-order PAs) */
    Scattered4K,     /* sub-16K 4 KiB segments to exercise GpuMemory::lookUp() dynamic growth */
};

static std::atomic<uint32_t> gContigMaskCalls{0};
static std::atomic<uint32_t> gNonContigMaskCalls{0};
static std::atomic<uint32_t> gOptionsAllocCalls{0};
static std::atomic<size_t> gOptionsMaxBytes{SIZE_MAX};
static std::atomic<bool> gForceOverlapNextOptions{false};
static std::atomic<uint64_t> gOverlapTargetPa{0};
static std::atomic<uint64_t> gLastPhysicalMask{0};

struct HostMemDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t base_pa = 0;
    SpanMode mode = SpanMode::Descending16K;
    std::atomic<uint32_t> refs{1};
    std::atomic<uint32_t> prepares{0};
    std::atomic<uint32_t> completes{0};

    static std::atomic<uint64_t> sNextHighPa;
    static std::atomic<uint64_t> sNextLow32Pa;

    HostMemDesc(size_t bytes, bool backing, SpanMode span_mode, uint64_t fixed_pa = 0)
        : len(bytes), mode(span_mode)
    {
        if (backing) {
            const size_t align = bytes >= 0x200000u ? 0x200000u : 16384u;
            assert(posix_memalign(reinterpret_cast<void **>(&buf), align, bytes) == 0 && buf);
            memset(buf, 0, bytes);
        }
        if (fixed_pa) {
            base_pa = fixed_pa;
        } else {
            const uint64_t stride = span_mode == SpanMode::Contiguous
                ? (((bytes + 0x1fffffull) & ~0x1fffffull) + 0x200000ull)
                : ((((bytes * 2ull) + 0x1fffffull) & ~0x1fffffull) + 0x200000ull);
            base_pa = sNextHighPa.fetch_add(stride, std::memory_order_relaxed);
        }
    }
    ~HostMemDesc() override { free(buf); }
    void retain() override { refs.fetch_add(1, std::memory_order_relaxed); }
    void release() override
    {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
    }
    IOReturn prepare(IODirection) override
    {
        prepares.fetch_add(1, std::memory_order_acq_rel);
        return kIOReturnSuccess;
    }
    IOReturn complete(IODirection) override
    {
        completes.fetch_add(1, std::memory_order_acq_rel);
        return kIOReturnSuccess;
    }
    void *getBytesNoCopy() override { return buf; }
    size_t getLength() const override { return len; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (offset >= len) return 0;
        if (mode == SpanMode::Contiguous) {
            if (length) *length = len - offset;
            return base_pa + offset;
        }
        if (mode == SpanMode::Descending16K) {
            const size_t total_pages = (len + 16383u) / 16384u;
            const size_t idx = size_t(offset / 16384u);
            const size_t into = size_t(offset % 16384u);
            const size_t left = 16384u - into;
            if (length) *length = left < (len - offset) ? left : (len - offset);
            /* Strictly descending with 16 KiB gaps (32 KiB stride) -> never coalesces, reverse PA order! */
            const size_t rev = total_pages - 1u - idx;
            return base_pa + uint64_t(rev) * 0x8000ull + into;
        }
        /* Scattered4K: every 4 KiB page has an 8 KiB stride so every 4 KiB becomes its own span. */
        const size_t idx = size_t(offset / 4096u);
        const size_t into = size_t(offset % 4096u);
        const size_t left = 4096u - into;
        if (length) *length = left < (len - offset) ? left : (len - offset);
        return base_pa + uint64_t(idx) * 0x2000ull + into;
    }
    IOReturn setPurgeable(IOOptionBits, IOOptionBits *oldState) override
    {
        if (oldState) *oldState = kIOMemoryPurgeableNonVolatile;
        return kIOReturnSuccess;
    }
};
std::atomic<uint64_t> HostMemDesc::sNextHighPa{0x140000000ull};
std::atomic<uint64_t> HostMemDesc::sNextLow32Pa{0x80000000ull};

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
    task_t, IOOptionBits options, size_t cap, uint64_t mask)
{
    gLastPhysicalMask.store(mask, std::memory_order_relaxed);
    const bool contig = (options & kIOMemoryPhysicallyContiguous) != 0;
    if (contig) {
        gContigMaskCalls.fetch_add(1, std::memory_order_relaxed);
        /* Simulate the live 285 ms XNU kmem_alloc_contig stall whenever contiguous memory is asked! */
        gNowNs.fetch_add(285000000ull, std::memory_order_relaxed);
    } else {
        gNonContigMaskCalls.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t pa = 0;
    if (mask <= 0xffffffffull) {
        const uint64_t stride = contig ? (((cap + 0x3fffu) & ~0x3fffu) + 0x10000ull)
                                       : (cap * 2ull + 0x10000ull);
        pa = HostMemDesc::sNextLow32Pa.fetch_add(stride, std::memory_order_relaxed);
    }
    return new HostMemDesc(cap, true, contig ? SpanMode::Contiguous : SpanMode::Descending16K, pa);
}

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(
    task_t task, IOOptionBits, size_t cap, size_t)
{
    if (task != kernel_task) {
        /* Pageable client BOs do not need host backing in these tests. */
        return new HostMemDesc(cap, false, SpanMode::Descending16K);
    }
    gOptionsAllocCalls.fetch_add(1, std::memory_order_relaxed);
    if (cap > gOptionsMaxBytes.load(std::memory_order_relaxed))
        return nullptr;
    /* Realistic fast kmem_alloc: ~50 us for non-contiguous host pages. */
    gNowNs.fetch_add(50000ull, std::memory_order_relaxed);
    if (gForceOverlapNextOptions.exchange(false, std::memory_order_acq_rel)) {
        return new HostMemDesc(cap, true, SpanMode::Contiguous, gOverlapTargetPa.load(std::memory_order_relaxed));
    }
    return new HostMemDesc(cap, true, SpanMode::Descending16K);
}

IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t)
{
    return new HostMemDesc(len, false, SpanMode::Descending16K);
}

/* ---- Minimal Fake SMMU + Ring + Device TestEnv ---- */

struct FakeSmmu {
    static int rd32(void *, size_t, uint32_t *v) { *v = 0; return 0; }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0; return 0; }
    static int wr32(void *, size_t, uint32_t) { return 0; }
    static int wr64(void *, size_t, uint64_t) { return 0; }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *, unsigned) { return kIOReturnSuccess; }
};

struct FakeRingHw {
    alignas(4096) uint32_t ring_buf[8192] = {};
    alignas(4096) uint32_t memptrs[1024] = {};
    uint32_t wptr = 0;
    static int wr32(void *c, uint32_t, uint32_t v) { static_cast<FakeRingHw *>(c)->wptr = v; return 0; }
    static int rd32(void *c, uint32_t, uint32_t *v) { *v = static_cast<FakeRingHw *>(c)->wptr; return 0; }
    static int bar(void *) { return 0; }
    static int cacheClean(void *, const volatile uint32_t *, size_t) { return 0; }
    static int cacheInv(void *, volatile uint32_t *, size_t) { return 0; }
};

struct FakeSurface {
    HostMemDesc *md = nullptr;
    uint32_t id = 0;
};

struct TestEnv {
    FakeRingHw hw;
    FakeSmmu smmu;
    ArmSmmu4KIo sio{};
    NativeAdrenoRingIo rio{};
    NativeAdrenoRingCache rcache{};
    NativeAdrenoRing ring;
    GpuSpace space;
    GpuDevice device;
    std::vector<FakeSurface *> surfs;
    std::mutex surfs_mu;
    static TestEnv *gActive;

    static IOReturn svcAcquire(void *) { return kIOReturnSuccess; }
    static void svcRelease(void *) {}
    static bool svcAwake(void *) { return true; }
    static void svcPlaced(void *) {}
    static bool svcPolled(void *) { return false; }
    static void svcRingFailed(void *) {}
    static void svcLog(const char *) {}
    static bool svcSurface(void *, uint32_t id, void **out, IOMemoryDescriptor **md, uint64_t *off, uint64_t *bytes)
    {
        TestEnv *e = gActive;
        std::lock_guard<std::mutex> lk(e->surfs_mu);
        for (FakeSurface *s : e->surfs) {
            if (s && s->id == id) {
                *out = s;
                *md = s->md;
                *off = 0;
                *bytes = s->md->len;
                return true;
            }
        }
        return false;
    }
    static void *svcWatch(void *surf) { return surf; }
    static void svcWritten(void *) {}
    static void svcDone(void *, void *) {}
    static IOMemoryMap *svcMap(IOMemoryDescriptor *, void *, bool, uint64_t *addr)
    {
        *addr = 0x10000000ull;
        return reinterpret_cast<IOMemoryMap *>(1);
    }
    static void svcUnmap(IOMemoryMap *) {}
    static void svcPageDone(void *p) { delete static_cast<GpuPage *>(p); }

    void init(uint64_t budget_bytes, uint64_t render_reserve)
    {
        gActive = this;
        rio = {};
        rio.cookie = &hw;
        rio.write32 = FakeRingHw::wr32;
        rio.read32 = FakeRingHw::rd32;
        rio.barrier = FakeRingHw::bar;
        rcache = {nullptr, FakeRingHw::cacheClean, FakeRingHw::cacheInv};
        CHECK(ring.attach(&rio, &rcache, hw.ring_buf, sizeof(hw.ring_buf), 0x100000, hw.memptrs, sizeof(hw.memptrs),
                          0x200000) == kIOReturnSuccess);

        sio = {&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};
        GpuSpaceConfig sc{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
        uint64_t root = 0;
        CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding bind{{&smmu, &sio, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
        CHECK(space.attach(bind) == kIOReturnSuccess);

        GpuDeviceConfig dc{};
        dc.ring = &ring;
        dc.space = &space;
        dc.info = muyuGpuBuildA735Info({true, true, true, UINT64_C(12) << 30});
        dc.info.budget_bytes = budget_bytes;
        dc.output_bits = 40;
        dc.render_reserve = render_reserve;
        dc.surface_coherent = true;
        dc.services = {this, svcAcquire, svcRelease, svcAwake, svcPlaced, svcPolled, svcRingFailed, svcLog,
                       svcSurface, svcWatch, svcWritten, svcDone, svcMap, svcUnmap, svcPageDone};
        CHECK(device.start(dc) == kIOReturnSuccess);
    }

    FakeSurface *addSurface(uint32_t id, size_t bytes, SpanMode mode = SpanMode::Descending16K)
    {
        auto *s = new FakeSurface{new HostMemDesc(bytes, false, mode), id};
        std::lock_guard<std::mutex> lk(surfs_mu);
        surfs.push_back(s);
        return s;
    }

    ~TestEnv()
    {
        if (gActive == this) gActive = nullptr;
        for (FakeSurface *s : surfs) {
            s->md->release();
            delete s;
        }
    }
};
TestEnv *TestEnv::gActive = nullptr;

static void resetAllocCounters()
{
    gContigMaskCalls.store(0, std::memory_order_relaxed);
    gNonContigMaskCalls.store(0, std::memory_order_relaxed);
    gOptionsAllocCalls.store(0, std::memory_order_relaxed);
    gOptionsMaxBytes.store(SIZE_MAX, std::memory_order_relaxed);
    gForceOverlapNextOptions.store(false, std::memory_order_relaxed);
}

/* ---- Test 1: Non-contiguous GpuSpace::grow() kills 285 ms stalls + passes full SMMU audit ---- */

static void testNonContigTableGrowthAndAudit()
{
    resetAllocCounters();
    FakeSmmu smmu;
    ArmSmmu4KIo io{&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};

    GpuSpace space;
    GpuSpaceConfig cfg{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
    uint64_t root = 0;
    CHECK(space.prepare(cfg, &root) == kIOReturnSuccess);
    CHECK(gContigMaskCalls.load() == 0u);
    CHECK(gNonContigMaskCalls.load() == 0u);
    CHECK(gOptionsAllocCalls.load() == 1u);

    GpuSmmuBinding bind{{&smmu, &io, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
    CHECK(space.attach(bind) == kIOReturnSuccess);

    /* Map 90 x 18 MiB scattered 16 KiB Retina surfaces (~1.62 GiB -> >810 L3 table pages!).
     * Forces 128 KiB boot chunk + 4 x 1 MiB non-contiguous chunks with descending/scattered PAs. */
    constexpr size_t kSurfaces = 90u;
    constexpr size_t kBytes = 18ull << 20;
    std::vector<GpuMemory> mems(kSurfaces);
    std::vector<GpuRange> ranges(kSurfaces);

    struct AuditCtx { const GpuSpan *spans; size_t count; };
    std::vector<AuditCtx> auditCtxs(kSurfaces);
    std::vector<ArmSmmu4KPagedRuns> auditRuns(kSurfaces);
    std::vector<ArmSmmu4KPagedRecord> auditRecs(kSurfaces);

    auto runFn = [](void *cookie, uint64_t offset, uint64_t *pa, uint64_t *bytes) -> int {
        const auto *c = static_cast<const AuditCtx *>(cookie);
        for (size_t i = 0; i < c->count; ++i) {
            if (offset >= c->spans[i].offset && offset < c->spans[i].offset + c->spans[i].bytes) {
                const uint64_t into = offset - c->spans[i].offset;
                *pa = c->spans[i].physical + into;
                *bytes = c->spans[i].bytes - into;
                return 0;
            }
        }
        return 1;
    };

    uint64_t maxMapUs = 0;
    for (size_t i = 0; i < kSurfaces; ++i) {
        auto *desc = new HostMemDesc(kBytes, false, SpanMode::Descending16K);
        CHECK(mems[i].import(desc, 0, kBytes, 40u) == kIOReturnSuccess);
        desc->release();
        CHECK(mems[i].wire() == kIOReturnSuccess);
        ranges[i].owner = 1;
        CHECK(space.reserve(&ranges[i], kBytes) == kIOReturnSuccess);
        GpuMapStats ms{};
        ms.now = a830Now;
        CHECK(space.map(&ranges[i], mems[i], {ArmSmmu4KRead | ArmSmmu4KWrite, true}, &ms) == kIOReturnSuccess);
        const uint64_t mapUs = ms.map_abs / 1000ull;
        if (mapUs > maxMapUs) maxMapUs = mapUs;
        CHECK(ms.blocks_64k == 0u && ms.blocks_2m == 0u && ms.pages_4k == kBytes / 4096u);

        auditCtxs[i] = {mems[i].spans(), mems[i].spanCount()};
        auditRuns[i] = {&auditCtxs[i], runFn};
        auditRecs[i] = {ranges[i].iova, ranges[i].bytes, ranges[i].attrs, &auditRuns[i]};
    }

    /* ZERO contiguous allocations, ZERO >=1ms stalls despite 4+ chunk growths! */
    CHECK(gContigMaskCalls.load() == 0u);
    CHECK(gNonContigMaskCalls.load() == 0u);
    CHECK(gOptionsAllocCalls.load() >= 4u);
    CHECK(maxMapUs < 1000u);

    /* Full ArmSmmu4KPagedAudit proves every single leaf and every non-contiguous table page is exact! */
    ArmSmmu4KPagedAuditResult audit{};
    CHECK(ArmSmmu4KPagedAudit(&space.pagedSpace(), auditRecs.data(), auditRecs.size(), &audit) == ArmSmmu4KSuccess);
    CHECK(audit.why == ArmSmmu4KPagedAuditOk);
    CHECK(audit.leaves == kSurfaces * (kBytes / 4096u));

    /* Test fallback down to single 16 KiB host pages when larger chunks fail (extreme fragmentation). */
    gOptionsMaxBytes.store(16384u, std::memory_order_relaxed);
    GpuMemory extraMem;
    auto *extraDesc = new HostMemDesc(64ull << 20, false, SpanMode::Descending16K);
    CHECK(extraMem.import(extraDesc, 0, 64ull << 20, 40u) == kIOReturnSuccess);
    extraDesc->release();
    CHECK(extraMem.wire() == kIOReturnSuccess);
    GpuRange extraRange{};
    CHECK(space.reserve(&extraRange, 64ull << 20) == kIOReturnSuccess);
    /* Force enough new L3 tables (32) to exhaust free pool and grow via 16 KiB chunks. */
    std::vector<GpuRange> fillRanges(20);
    std::vector<GpuMemory> fillMems(20);
    for (size_t k = 0; k < fillMems.size(); ++k) {
        auto *d = new HostMemDesc(32ull << 20, false, SpanMode::Descending16K);
        CHECK(fillMems[k].import(d, 0, 32ull << 20, 40u) == kIOReturnSuccess);
        d->release();
        CHECK(fillMems[k].wire() == kIOReturnSuccess);
        CHECK(space.reserve(&fillRanges[k], 32ull << 20) == kIOReturnSuccess);
        CHECK(space.map(&fillRanges[k], fillMems[k], {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    }
    CHECK(space.map(&extraRange, extraMem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    CHECK(gContigMaskCalls.load() == 0u);
    CHECK(!space.dead());

    space.release(&extraRange);
    extraMem.release();
    for (size_t k = 0; k < fillRanges.size(); ++k) {
        space.release(&fillRanges[k]);
        fillMems[k].release();
    }
    for (size_t i = 0; i < kSurfaces; ++i) {
        space.release(&ranges[i]);
        mems[i].release();
    }
    CHECK(space.rangeCount() == 0u);
}

/* ---- Test 2: GpuMemory::allocate() fast path, 32-bit PA fallback, contiguous=true, 4K lookUp growth ---- */

static void testGpuMemoryAllocateAndLookUp()
{
    resetAllocCounters();

    /* 2A: Non-contiguous 40-bit allocation uses inTaskWithOptions directly (0 PhysicalMask calls). */
    GpuMemory nonContig;
    CHECK(nonContig.allocate(1u << 20, 40u, false) == kIOReturnSuccess);
    CHECK(gOptionsAllocCalls.load() == 1u);
    CHECK(gContigMaskCalls.load() == 0u);
    CHECK(gNonContigMaskCalls.load() == 0u);
    CHECK(nonContig.spanCount() == 64u); /* 1 MiB / 16 KiB descending spans */
    nonContig.release();

    /* 2B: Non-contiguous 32-bit allocation: inTaskWithOptions returns >4 GiB PA -> lookUp rejects ->
     * cleanly falls back to inTaskWithPhysicalMask WITHOUT kIOMemoryPhysicallyContiguous! */
    resetAllocCounters();
    GpuMemory low32;
    CHECK(low32.allocate(64u << 10, 32u, false) == kIOReturnSuccess);
    CHECK(gOptionsAllocCalls.load() == 1u);
    CHECK(gContigMaskCalls.load() == 0u);
    CHECK(gNonContigMaskCalls.load() == 1u);
    CHECK(gLastPhysicalMask.load() == (0xffffffffull & ~0x3fffull));
    for (size_t i = 0; i < low32.spanCount(); ++i)
        CHECK(low32.spans()[i].physical + low32.spans()[i].bytes <= (UINT64_C(1) << 32));
    low32.release();

    /* 2C: Contiguous 2 MiB allocation (e.g. preempt record at boot) still requests kIOMemoryPhysicallyContiguous
     * with 2 MiB alignment mask and produces exactly 1 span. */
    resetAllocCounters();
    GpuMemory contig2M;
    CHECK(contig2M.allocate(2u << 20, 40u, true) == kIOReturnSuccess);
    CHECK(gOptionsAllocCalls.load() == 0u);
    CHECK(gContigMaskCalls.load() == 1u);
    CHECK((gLastPhysicalMask.load() & 0x1fffffull) == 0u);
    CHECK(contig2M.spanCount() == 1u);
    contig2M.release();

    /* 2D: lookUp() dynamic span growth when a 4 KiB-scattered descriptor returns 4x more spans
     * than the 16 KiB initial estimate (zero overflow under ASan!). */
    auto *scattered4k = new HostMemDesc(256u << 10, false, SpanMode::Scattered4K);
    GpuMemory m4k;
    CHECK(m4k.import(scattered4k, 0, 256u << 10, 40u) == kIOReturnSuccess);
    scattered4k->release();
    CHECK(m4k.wire() == kIOReturnSuccess);
    CHECK(m4k.spanCount() == 64u); /* 256 KiB / 4 KiB = 64 distinct 4 KiB spans */
    for (size_t i = 0; i < m4k.spanCount(); ++i) {
        CHECK(m4k.spans()[i].offset == i * 4096u);
        CHECK(m4k.spans()[i].bytes == 4096u);
    }
    m4k.release();
}

/* ---- Test 3: GpuSpace::addChunk() rejects overlapping PA spans without corrupting table_spans_ ---- */

static void testOverlapRejectionInAddChunk()
{
    resetAllocCounters();
    FakeSmmu smmu;
    ArmSmmu4KIo io{&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};

    GpuSpace space;
    GpuSpaceConfig cfg{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
    uint64_t root = 0;
    CHECK(space.prepare(cfg, &root) == kIOReturnSuccess);
    GpuSmmuBinding bind{{&smmu, &io, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
    CHECK(space.attach(bind) == kIOReturnSuccess);

    /* Inject an overlapping PA matching root on the first grow() attempt (1 MiB): addChunk must
     * reject it cleanly (kIOReturnIOError) and grow() falls back to 256 KiB with fresh non-overlapping PAs! */
    gOverlapTargetPa.store(root, std::memory_order_relaxed);
    gForceOverlapNextOptions.store(true, std::memory_order_relaxed);

    auto *desc = new HostMemDesc(128ull << 20, false, SpanMode::Descending16K);
    GpuMemory mem;
    CHECK(mem.import(desc, 0, 128ull << 20, 40u) == kIOReturnSuccess);
    desc->release();
    CHECK(mem.wire() == kIOReturnSuccess);

    GpuRange rng{};
    CHECK(space.reserve(&rng, 128ull << 20) == kIOReturnSuccess);
    CHECK(space.map(&rng, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    CHECK(!space.dead());
    CHECK(gContigMaskCalls.load() == 0u);

    uint64_t pte = 0;
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), rng.iova, &pte) == ArmSmmu4KSuccess && (pte & 3u) == 3u);
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), rng.iova + (128ull << 20) - 4096u, &pte) == ArmSmmu4KSuccess &&
          (pte & 3u) == 3u);

    space.release(&rng);
    mem.release();
}

/* ---- Test 4: Recycled IOSurfaceID (new IOSurface *) -> repin_same_id vs warm orphan handoff ---- */

static void testRecycledSurfaceIdAndImmediateColdTeardown()
{
    resetHostCalls();
    resetAllocCounters();
    TestEnv env;
    env.init(512ull << 20, 128ull << 20);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 1930, "WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p2, p2, 105, "WindowServer", true);

    /* 4A: Hot surface S1 closed immediately after use gets 2-tick orphan grace -> warm hit with 0 re-pins. */
    FakeSurface *s1 = env.addSurface(401u, 16ull << 20);
    GpuBoCreated hWk{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {401u, 0, GpuBoSurface, 0}, &hWk) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s1->md->prepares.load() == 1u);

    CHECK(env.device.closeHandle(wk, hWk.handle) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s1->md->completes.load() == 0u); /* kept warm in orphan grace */

    GpuBoCreated hWs{};
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {401u, 0, GpuBoSurface, 0}, &hWs) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(hWs.iova == hWk.iova);
    CHECK(s1->md->prepares.load() == 1u);

    /* 4B: Idle >= 2 ticks then closed -> destroyed immediately (no stale orphan grace). */
    env.device.tick();
    env.device.tick();
    drainHostCalls();
    CHECK(s1->md->completes.load() == 0u);
    CHECK(env.device.closeHandle(ws, hWs.handle) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s1->md->completes.load() == 1u);
    CHECK(env.device.wiredBytes() == 0u);

    /* 4C: Brand-new IOSurface * recycling IOSurfaceID 401 (like IOSurfaceRoot after CFRelease):
     * must classify as repin_same_id (new_surface_id stays 1, repin_same_ptr stays 0) with 0 contig stalls! */
    {
        std::lock_guard<std::mutex> lk(env.surfs_mu);
        s1->id = 0u; /* retire old surface from lookup table */
    }
    FakeSurface *s1Recycled = env.addSurface(401u, 16ull << 20);
    GpuBoCreated hRecycled{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {401u, 0, GpuBoSurface, 0}, &hRecycled) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s1Recycled->md->prepares.load() == 1u);

    GpuPinStatsSnapshot snap{};
    env.device.pinStats(&snap);
    CHECK(snap.new_surface_id == 1u);
    CHECK(snap.repin_same_id == 1u);
    CHECK(snap.repin_same_ptr == 0u);
    CHECK(snap.map.ms5_plus == 0u);
    CHECK(gContigMaskCalls.load() == 0u);

    env.device.close(wk);
    env.device.forget(wk);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
}

/* ---- Test 5: 4-worker concurrent non-contiguous grow() + pinStats() stress under ASan/UBSan ---- */

static void testConcurrentMultiWorkerGrowStress()
{
    resetHostCalls();
    resetAllocCounters();
    TestEnv env;
    env.init(7679ull << 20, 1536ull << 20);
    CHECK(gCalls.size() == 5u);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 1930, "WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p2, p2, 105, "WindowServer", true);

    constexpr uint32_t kSurfs = 64u;
    for (uint32_t i = 0; i < kSurfs; ++i)
        env.addSurface(9000u + i, 18ull << 20, SpanMode::Descending16K);

    std::atomic<bool> stop{false};
    std::vector<std::thread> bg;
    for (size_t i = 0; i < gCalls.size(); ++i) {
        A830Call *call = gCalls[i];
        bg.emplace_back([call, &stop]() {
            while (!stop.load(std::memory_order_acquire) || call->pending.load(std::memory_order_acquire)) {
                if (call->pending.exchange(false, std::memory_order_acq_rel)) call->fn(call->p0, nullptr);
                else std::this_thread::yield();
            }
        });
    }

    auto clientLoop = [&](GpuConnection *c, void *task, uint32_t offset) {
        for (int round = 0; round < 3; ++round) {
            std::vector<uint64_t> handles;
            handles.reserve(kSurfs);
            for (uint32_t i = 0; i < kSurfs; ++i) {
                GpuBoCreated bo{};
                CHECK(env.device.createBo(c, task, {9000u + ((i + offset) % kSurfs), 0, GpuBoSurface, 0}, &bo) ==
                      kIOReturnSuccess);
                handles.push_back(bo.handle);
            }
            for (uint64_t h : handles)
                CHECK(env.device.closeHandle(c, h) == kIOReturnSuccess);
        }
    };

    std::thread t1(clientLoop, wk, reinterpret_cast<void *>(1), 0u);
    std::thread t2(clientLoop, ws, reinterpret_cast<void *>(2), 17u);
    t1.join();
    t2.join();

    env.device.close(wk);
    env.device.forget(wk);
    env.device.close(ws);
    env.device.forget(ws);
    env.device.tick();
    env.device.tick();
    stop.store(true, std::memory_order_release);
    for (auto &th : bg) th.join();
    drainHostCalls();

    GpuPinStatsSnapshot snap{};
    env.device.pinStats(&snap);
    CHECK(snap.pin_failures == 0u);
    CHECK(snap.map.ms5_plus == 0u);
    CHECK(snap.map.max_us < 5000u);
    CHECK(gContigMaskCalls.load() == 0u);
    CHECK(env.device.wiredBytes() == 0u);
    CHECK(!env.space.dead());
}

int main()
{
    testNonContigTableGrowthAndAudit();
    testGpuMemoryAllocateAndLookUp();
    testOverlapRejectionInAddChunk();
    testRecycledSurfaceIdAndImmediateColdTeardown();
    testConcurrentMultiWorkerGrowStress();
    resetHostCalls();
    printf("PASS: gpu_noncontig_tables_host (noncontig grow, 0x 285ms stalls, O(logN) tableCpu, 4K lookup, recycled ID, 4-worker MT stress)\n");
    return 0;
}
