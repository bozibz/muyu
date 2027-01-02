/* SPDX-License-Identifier: MIT */
/* Wave Z50 ASan/UBSan host unit tests compiling REAL drivers/soc/gpu/core/{GpuDevice,GpuResidency,
 * GpuScheduler,GpuSpace,GpuMemory}.cpp + MuyuGpuTurnipBridge.h to verify:
 *  1. GpuSeenSurfaceIds bounded 512-entry FIFO hash set (exact window, ID 0, collision/eviction)
 *  2. Surface pin identity counters: new_surface_id vs repin_same_id vs repin_same_ptr vs pin_failures
 *  3. Per-phase latency breakdown (lock_wait_us, prepare_us, segments_us, map_us) + 1-5ms/>=5ms/max
 *  4. Exact SMMU granularity accounting (pages_4k, blocks_64k, blocks_2m) incl. L2->L3 fallback
 *  5. GpuDevice::describe() + muyuGpuTurnipFormatPinStats() formatting, boundary truncation, and
 *     multi-threaded lock-free reader/writer concurrency stress under ASan/UBSan */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>
#include <mutex>

#include "GpuDevice.h"
#include "MuyuGpuTurnipBridge.h"
#include "NativeAdrenoRing.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"

/* ---- Host XNU / A830 / cache stubs ---- */

task_t kernel_task = nullptr;
static std::atomic<uint64_t> gNowNs{1000000000ull};
static std::atomic<uint64_t> gCacheMaintainDelayNs{0ull};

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
IOReturn GpuCacheMaintainPhysical(const GpuSpan *, size_t, GpuCacheOperation)
{
    const uint64_t d = gCacheMaintainDelayNs.load(std::memory_order_relaxed);
    if (d) gNowNs.fetch_add(d, std::memory_order_relaxed);
    return kIOReturnSuccess;
}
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
        fprintf(stderr, "FAIL gpu_pin_counters_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkCond((expr), #expr, __LINE__)

/* ---- HostMemDesc with configurable layout, injected phase delays, and failure injection ---- */

enum class PhysLayout : uint8_t {
    Contiguous2M,
    Runs64K,
    Scattered16K,
};

struct HostMemDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t base_pa = 0;
    PhysLayout layout = PhysLayout::Contiguous2M;
    uint64_t prepare_delay_ns = 0;
    uint64_t segment_delay_ns = 0;
    bool fail_prepare = false;
    std::atomic<uint32_t> refs{1};
    std::atomic<uint32_t> prepares{0};
    std::atomic<uint32_t> completes{0};

    static std::atomic<uint64_t> sNextPa;

    HostMemDesc(size_t bytes, bool backing, PhysLayout phys_layout = PhysLayout::Contiguous2M)
        : len(bytes), layout(phys_layout)
    {
        if (backing) {
            const size_t align = bytes >= 0x200000u ? 0x200000u : 16384u;
            assert(posix_memalign(reinterpret_cast<void **>(&buf), align, bytes) == 0 && buf);
            memset(buf, 0, bytes);
        }
        const uint64_t stride = phys_layout == PhysLayout::Contiguous2M
            ? (((bytes + 0x1fffffull) & ~0x1fffffull) + 0x200000ull)
            : ((((bytes * 2ull) + 0x1fffffull) & ~0x1fffffull) + 0x200000ull);
        base_pa = sNextPa.fetch_add(stride, std::memory_order_relaxed);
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
        if (prepare_delay_ns) gNowNs.fetch_add(prepare_delay_ns, std::memory_order_relaxed);
        return fail_prepare ? kIOReturnNoMemory : kIOReturnSuccess;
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
        if (segment_delay_ns && offset == 0) gNowNs.fetch_add(segment_delay_ns, std::memory_order_relaxed);
        if (layout == PhysLayout::Contiguous2M) {
            if (length) *length = len - offset;
            return base_pa + offset;
        }
        if (layout == PhysLayout::Runs64K) {
            const size_t idx = size_t(offset / 65536u);
            const size_t into = size_t(offset % 65536u);
            const size_t left = 65536u - into;
            if (length) *length = left < (len - offset) ? left : (len - offset);
            return base_pa + uint64_t(idx) * 0x20000ull + into;
        }
        const size_t idx = size_t(offset / 16384u);
        const size_t into = size_t(offset % 16384u);
        const size_t left = 16384u - into;
        if (length) *length = left < (len - offset) ? left : (len - offset);
        return base_pa + uint64_t(idx) * 0x8000ull + into;
    }
    IOReturn setPurgeable(IOOptionBits, IOOptionBits *oldState) override
    {
        if (oldState) *oldState = kIOMemoryPurgeableNonVolatile;
        return kIOReturnSuccess;
    }
};
std::atomic<uint64_t> HostMemDesc::sNextPa{0x120000000ull};

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(task_t, IOOptionBits, size_t cap, uint64_t)
{
    return new HostMemDesc(cap, true, PhysLayout::Contiguous2M);
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(task_t, IOOptionBits, size_t cap, size_t)
{
    return new HostMemDesc(cap, false, PhysLayout::Contiguous2M);
}
IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t)
{
    return new HostMemDesc(len, false, PhysLayout::Scattered16K);
}

/* ---- Minimal Fake Ring + SMMU + Device TestEnv ---- */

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

    void init(uint64_t budget_bytes, uint64_t render_reserve, bool surface_coherent = true, bool walk_coherent = true)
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
        GpuSpaceConfig sc{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, walk_coherent};
        uint64_t root = 0;
        CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding bind{{&smmu, &sio, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
        CHECK(space.attach(bind) == kIOReturnSuccess);

        GpuDeviceConfig dc{};
        dc.ring = &ring;
        dc.space = &space;
        dc.info = muyuGpuBuildA735Info({true, true, surface_coherent, UINT64_C(12) << 30});
        dc.info.budget_bytes = budget_bytes;
        dc.output_bits = 40;
        dc.render_reserve = render_reserve;
        dc.surface_coherent = surface_coherent;
        dc.services = {this, svcAcquire, svcRelease, svcAwake, svcPlaced, svcPolled, svcRingFailed, svcLog,
                       svcSurface, svcWatch, svcWritten, svcDone, svcMap, svcUnmap, svcPageDone};
        CHECK(device.start(dc) == kIOReturnSuccess);
    }

    FakeSurface *addSurface(uint32_t id, size_t bytes, PhysLayout layout = PhysLayout::Contiguous2M)
    {
        auto *s = new FakeSurface{new HostMemDesc(bytes, false, layout), id};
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

static MuyuGpuTurnipPinStats toBridgePinStats(bool active, const GpuPinStatsSnapshot &snap)
{
    MuyuGpuTurnipPinStats out{};
    out.turnip_active = active ? 1u : 0u;
    out.new_surface_id = snap.new_surface_id;
    out.repin_same_id = snap.repin_same_id;
    out.repin_same_ptr = snap.repin_same_ptr;
    out.pin_failures = snap.pin_failures;
    out.lock_wait_us = snap.lock_wait.total_us;
    out.lock_wait_count = snap.lock_wait.count;
    out.lock_wait_1_5ms = snap.lock_wait.ms1_5;
    out.lock_wait_5ms = snap.lock_wait.ms5_plus;
    out.lock_wait_max_us = snap.lock_wait.max_us;
    out.prepare_us = snap.prepare.total_us;
    out.prepare_count = snap.prepare.count;
    out.prepare_1_5ms = snap.prepare.ms1_5;
    out.prepare_5ms = snap.prepare.ms5_plus;
    out.prepare_max_us = snap.prepare.max_us;
    out.segments_us = snap.segments.total_us;
    out.segments_count = snap.segments.count;
    out.segments_1_5ms = snap.segments.ms1_5;
    out.segments_5ms = snap.segments.ms5_plus;
    out.segments_max_us = snap.segments.max_us;
    out.map_us = snap.map.total_us;
    out.map_count = snap.map.count;
    out.map_1_5ms = snap.map.ms1_5;
    out.map_5ms = snap.map.ms5_plus;
    out.map_max_us = snap.map.max_us;
    out.pages_4k = snap.pages_4k;
    out.blocks_64k = snap.blocks_64k;
    out.blocks_2m = snap.blocks_2m;
    return out;
}

/* ---- Test 1: GpuSeenSurfaceIds bounded 512-entry FIFO hash set ---- */

static void testSeenSurfaceIdRing()
{
    GpuSeenSurfaceIds set;
    /* Insert 0..511 (including ID 0): every first insert returns false, repeat returns true. */
    for (uint32_t i = 0; i < GpuSeenSurfaceIds::kRingSize; ++i) {
        CHECK(!set.contains(i));
        CHECK(!set.see(i));
        CHECK(set.contains(i));
        CHECK(set.see(i));
    }
    /* Evict oldest (0) by inserting 512; verify 0 is gone and 1..512 remain. */
    CHECK(!set.see(512u));
    CHECK(!set.contains(0u));
    CHECK(set.contains(1u));
    CHECK(set.contains(512u));

    /* Re-seeing evicted 0 returns false and evicts 1. */
    CHECK(!set.see(0u));
    CHECK(set.contains(0u));
    CHECK(!set.contains(1u));
    CHECK(set.contains(2u));

    /* Stress 5,000 inserts with heavy probe chains (same low bits / stride multiples) verifying exact 512 window. */
    GpuSeenSurfaceIds stress;
    constexpr uint32_t kTotal = 5000u;
    for (uint32_t i = 0; i < kTotal; ++i) {
        const uint32_t id = i * 1024u + 7u;
        CHECK(!stress.see(id));
        CHECK(stress.see(id));
        if (i >= GpuSeenSurfaceIds::kRingSize) {
            const uint32_t evictedId = (i - GpuSeenSurfaceIds::kRingSize) * 1024u + 7u;
            CHECK(!stress.contains(evictedId));
        }
    }
    for (uint32_t i = kTotal - GpuSeenSurfaceIds::kRingSize; i < kTotal; ++i) {
        const uint32_t id = i * 1024u + 7u;
        CHECK(stress.contains(id));
    }
}

/* ---- Test 2: new_surface_id vs repin_same_id vs repin_same_ptr vs pin_failures ---- */

static void testPinIdentityClassification()
{
    resetHostCalls();
    TestEnv env;
    env.init(4096ull << 20, 1024ull << 20);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 1930, "WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p2, p2, 105, "WindowServer", true);

    FakeSurface *s1 = env.addSurface(101u, 2ull << 20);
    FakeSurface *s2 = env.addSurface(102u, 2ull << 20);
    FakeSurface *s3 = env.addSurface(103u, 2ull << 20);
    FakeSurface *sFail = env.addSurface(104u, 2ull << 20);
    FakeSurface *sDead = env.addSurface(105u, 2ull << 20);
    sFail->md->fail_prepare = true;

    GpuBoCreated b1{}, b2{}, b3{}, bFail{}, bDead{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {101u, 0, GpuBoSurface, 0}, &b1) == kIOReturnSuccess);
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {102u, 0, GpuBoSurface, 0}, &b2) == kIOReturnSuccess);
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {103u, 0, GpuBoSurface, 0}, &b3) == kIOReturnSuccess);
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {104u, 0, GpuBoSurface, 0}, &bFail) == kIOReturnSuccess);
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {105u, 0, GpuBoSurface, 0}, &bDead) == kIOReturnSuccess);
    /* Close sDead BEFORE worker drains -> skipped_dead path must not count as a pin or failure. */
    CHECK(env.device.closeHandle(wk, bDead.handle) == kIOReturnSuccess);
    drainHostCalls();

    GpuPinStatsSnapshot snap{};
    env.device.pinStats(&snap);
    CHECK(snap.new_surface_id == 3u);
    CHECK(snap.repin_same_id == 0u);
    CHECK(snap.repin_same_ptr == 0u);
    CHECK(snap.pin_failures == 1u);
    CHECK(sDead->md->prepares.load() == 0u);

    /* Cross-process warm import of s1 while Wired -> ZERO extra pins! */
    GpuBoCreated b1Ws{};
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {101u, 0, GpuBoSurface, 0}, &b1Ws) == kIOReturnSuccess);
    drainHostCalls();
    env.device.pinStats(&snap);
    CHECK(snap.new_surface_id == 3u && snap.repin_same_id == 0u && snap.repin_same_ptr == 0u);
    CHECK(env.device.closeHandle(ws, b1Ws.handle) == kIOReturnSuccess);

    /* Close b3 (s3 becomes orphan) and advance 8 ticks:
     * - s3 is destroyed after OrphanTicks (2 ticks) -> evicted from surfaces_!
     * - s1 and s2 stay in surfaces_ (handles==1) and are unpinned to Cold at tick 8! */
    CHECK(env.device.closeHandle(wk, b3.handle) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(wk, bFail.handle) == kIOReturnSuccess);
    for (int t = 0; t < 8; ++t) {
        env.device.tick();
        drainHostCalls();
    }
    CHECK(s1->md->completes.load() == 1u);
    CHECK(s2->md->completes.load() == 1u);
    CHECK(s3->md->completes.load() == 1u);

    /* Re-import s2 while still tracked in surfaces_ (same IOSurface * / GpuSurface *) -> repin_same_ptr! */
    GpuBoCreated b2Ws{};
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {102u, 0, GpuBoSurface, 0}, &b2Ws) == kIOReturnSuccess);
    drainHostCalls();
    env.device.pinStats(&snap);
    CHECK(snap.new_surface_id == 3u);
    CHECK(snap.repin_same_id == 0u);
    CHECK(snap.repin_same_ptr == 1u);

    /* Re-import s3 after eviction/destruction (new GpuSurface, previously-seen IOSurfaceID 103) -> repin_same_id! */
    GpuBoCreated b3Again{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {103u, 0, GpuBoSurface, 0}, &b3Again) == kIOReturnSuccess);
    drainHostCalls();
    env.device.pinStats(&snap);
    CHECK(snap.new_surface_id == 3u);
    CHECK(snap.repin_same_id == 1u);
    CHECK(snap.repin_same_ptr == 1u);
    CHECK(snap.pin_failures == 1u);

    env.device.close(wk);
    env.device.forget(wk);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
}

/* ---- Test 3: Exact per-phase timing breakdown + 1-5ms / >=5ms / max_us buckets + describe() ---- */

static void testPhaseTimingBucketsAndDescribe()
{
    resetHostCalls();
    gCacheMaintainDelayNs.store(0ull, std::memory_order_relaxed);
    TestEnv env;
    /* surface_coherent = false so GpuCacheMaintainPhysical runs and contributes to segments_us! */
    env.init(4096ull << 20, 1024ull << 20, false, true);

    auto *p1 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 1930, "WebKit.GPU", false);

    /* Surface A: prepare=400us (<1ms), segments=1200us (1-5ms), cache=300us -> total segments=1500us (1-5ms). */
    FakeSurface *sA = env.addSurface(201u, 2ull << 20);
    sA->md->prepare_delay_ns = 400ull * 1000ull;
    sA->md->segment_delay_ns = 1200ull * 1000ull;
    gCacheMaintainDelayNs.store(300ull * 1000ull, std::memory_order_relaxed);

    GpuBoCreated bA{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {201u, 0, GpuBoSurface, 0}, &bA) == kIOReturnSuccess);
    drainHostCalls();

    /* Surface B: prepare=2500us (1-5ms), segments=5200us (>=5ms), cache=800us -> total segments=6000us (>=5ms). */
    FakeSurface *sB = env.addSurface(202u, 2ull << 20);
    sB->md->prepare_delay_ns = 2500ull * 1000ull;
    sB->md->segment_delay_ns = 5200ull * 1000ull;
    gCacheMaintainDelayNs.store(800ull * 1000ull, std::memory_order_relaxed);

    GpuBoCreated bB{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {202u, 0, GpuBoSurface, 0}, &bB) == kIOReturnSuccess);
    drainHostCalls();

    /* Surface C: prepare=6100us (>=5ms), segments=100us (<1ms), cache=0us -> total segments=100us. */
    FakeSurface *sC = env.addSurface(203u, 2ull << 20);
    sC->md->prepare_delay_ns = 6100ull * 1000ull;
    sC->md->segment_delay_ns = 100ull * 1000ull;
    gCacheMaintainDelayNs.store(0ull, std::memory_order_relaxed);

    GpuBoCreated bC{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {203u, 0, GpuBoSurface, 0}, &bC) == kIOReturnSuccess);
    drainHostCalls();

    GpuPinStatsSnapshot snap{};
    env.device.pinStats(&snap);
    CHECK(snap.new_surface_id == 3u);
    CHECK(snap.lock_wait.count == 3u);
    CHECK(snap.prepare.count == 3u);
    CHECK(snap.prepare.total_us == 400u + 2500u + 6100u);
    CHECK(snap.prepare.ms1_5 == 1u);
    CHECK(snap.prepare.ms5_plus == 1u);
    CHECK(snap.prepare.max_us == 6100u);

    CHECK(snap.segments.count == 3u);
    CHECK(snap.segments.total_us == 1500u + 6000u + 100u);
    CHECK(snap.segments.ms1_5 == 1u);
    CHECK(snap.segments.ms5_plus == 1u);
    CHECK(snap.segments.max_us == 6000u);

    CHECK(snap.map.count == 3u);

    /* Verify GpuPinPhaseStats bucket boundaries directly (999us vs 1000us vs 4999us vs 5000us). */
    GpuPinPhaseStats phase{};
    phase.add(999u);
    phase.add(1000u);
    phase.add(4999u);
    phase.add(5000u);
    CHECK(phase.count == 4u);
    CHECK(phase.total_us == 999u + 1000u + 4999u + 5000u);
    CHECK(phase.ms1_5 == 2u);
    CHECK(phase.ms5_plus == 1u);
    CHECK(phase.max_us == 5000u);

    /* Verify GpuDevice::describe() includes pin ids + pin phases lines with exact counts. */
    char desc[4096] = {};
    const size_t n = env.device.describe(desc, sizeof desc);
    CHECK(n > 0u && n < sizeof desc);
    CHECK(strstr(desc, "pin ids: new=3 repin_id=0 repin_ptr=0 fail=0 | smmu: 4k=0 64k=0 2m=3\n") != nullptr);
    CHECK(strstr(desc, "prep=9000/3/1/1/6100 seg=7600/3/1/1/6000 ") != nullptr);

    env.device.close(wk);
    env.device.forget(wk);
    drainHostCalls();
}

/* ---- Test 4: Exact SMMU granularity (pages_4k, blocks_64k, blocks_2m) + L2->L3 fallback ---- */

static void testSmmuGranularityCounters()
{
    resetHostCalls();
    TestEnv env;
    env.init(4096ull << 20, 1024ull << 20);

    auto *p1 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 1930, "WebKit.GPU", false);

    /* 4A: 18 MiB contiguous 2 MiB-aligned -> 9 x 2 MiB blocks, 0 x 64K, 0 x 4K. */
    env.addSurface(301u, 18ull << 20, PhysLayout::Contiguous2M);
    GpuBoCreated b1{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {301u, 0, GpuBoSurface, 0}, &b1) == kIOReturnSuccess);
    drainHostCalls();

    GpuPinStatsSnapshot snap{};
    env.device.pinStats(&snap);
    CHECK(snap.blocks_2m == 9u && snap.blocks_64k == 0u && snap.pages_4k == 0u);

    /* 4B: Retina 2648x1776x4 (18,812,928 B = 287 * 64K + 1 * 4K) backed by 64 KiB runs -> 287 x 64K + 1 x 4K. */
    constexpr size_t kRetinaBytes = ((2648u * 1776u * 4u) + 4095u) & ~size_t(4095u);
    env.addSurface(302u, kRetinaBytes, PhysLayout::Runs64K);
    GpuBoCreated b2{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {302u, 0, GpuBoSurface, 0}, &b2) == kIOReturnSuccess);
    drainHostCalls();

    env.device.pinStats(&snap);
    CHECK(snap.blocks_2m == 9u && snap.blocks_64k == 287u && snap.pages_4k == 1u);

    /* 4C: 2 MiB scattered 16 KiB host pages -> 512 x 4K pages. */
    env.addSurface(303u, 2ull << 20, PhysLayout::Scattered16K);
    GpuBoCreated b3{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {303u, 0, GpuBoSurface, 0}, &b3) == kIOReturnSuccess);
    drainHostCalls();

    env.device.pinStats(&snap);
    CHECK(snap.blocks_2m == 9u && snap.blocks_64k == 287u && snap.pages_4k == 513u);

    /* 4D: Wave S1 BBM L3->L2 promotion + L3 64K fallback check directly on GpuSpace::map():
     * 1. Map & unmap 64 KiB at a 2 MiB-aligned IOVA so an empty L3 table stays linked at that L2 slot.
     *    Then map a 2 MiB Contiguous2M surface at that exact IOVA: BBM promotes empty L3 -> 2 MiB L2 block
     *    (blocks_2m == 1, blocks_64k == 0, pages_4k == 0, l2_promotions == 1)!
     * 2. Map a 2 MiB Runs64K (non-2M-contiguous) surface at a 2 MiB-aligned IOVA: descends into L3 with
     *    64 KiB Contiguous bit-52 groups -> blocks_2m == 0, blocks_64k == 32, pages_4k == 0! */
    GpuSpace space;
    FakeSmmu smmu;
    ArmSmmu4KIo sio{&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};
    GpuSpaceConfig sc{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
    uint64_t root = 0;
    CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
    CHECK(space.attach({{&smmu, &sio, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000}) == kIOReturnSuccess);

    auto *smallDesc = new HostMemDesc(64ull << 10, false, PhysLayout::Runs64K);
    GpuMemory smallMem;
    CHECK(smallMem.import(smallDesc, 0, 64ull << 10, 40u) == kIOReturnSuccess);
    smallDesc->release();
    CHECK(smallMem.wire() == kIOReturnSuccess);
    GpuRange rSmall{};
    CHECK(space.reserveAt(&rSmall, 0x100200000ull, 64ull << 10) == kIOReturnSuccess);
    CHECK(space.map(&rSmall, smallMem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
    space.release(&rSmall); /* unmaps leaves; empty L3 table stays linked at 0x100200000 */
    smallMem.release();

    auto *bigDesc = new HostMemDesc(2ull << 20, false, PhysLayout::Contiguous2M);
    GpuMemory bigMem;
    CHECK(bigMem.import(bigDesc, 0, 2ull << 20, 40u) == kIOReturnSuccess);
    bigDesc->release();
    CHECK(bigMem.wire() == kIOReturnSuccess);
    GpuRange rBig{};
    CHECK(space.reserveAt(&rBig, 0x100200000ull, 2ull << 20) == kIOReturnSuccess);
    GpuMapStats ms{};
    ms.now = a830Now;
    CHECK(space.map(&rBig, bigMem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}, &ms) == kIOReturnSuccess);
    CHECK(ms.blocks_2m == 1u);
    CHECK(ms.blocks_64k == 0u);
    CHECK(ms.pages_4k == 0u);
    CHECK(space.pagedSpace().counters.l2_promotions == 1u);
    space.release(&rBig);
    bigMem.release();

    auto *runs64Desc = new HostMemDesc(2ull << 20, false, PhysLayout::Runs64K);
    GpuMemory runs64Mem;
    CHECK(runs64Mem.import(runs64Desc, 0, 2ull << 20, 40u) == kIOReturnSuccess);
    runs64Desc->release();
    CHECK(runs64Mem.wire() == kIOReturnSuccess);
    GpuRange rRuns64{};
    CHECK(space.reserveAt(&rRuns64, 0x100400000ull, 2ull << 20) == kIOReturnSuccess);
    GpuMapStats ms64{};
    ms64.now = a830Now;
    CHECK(space.map(&rRuns64, runs64Mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}, &ms64) == kIOReturnSuccess);
    CHECK(ms64.blocks_2m == 0u);
    CHECK(ms64.blocks_64k == 32u);
    CHECK(ms64.pages_4k == 0u);
    space.release(&rRuns64);
    runs64Mem.release();

    env.device.close(wk);
    env.device.forget(wk);
    drainHostCalls();
}

/* ---- Test 5: pin_stats formatting, truncation boundaries, and multi-threaded lock-free stress ---- */

static void testFormattingAndConcurrentStress()
{
    /* 5A: Exact formatting for inactive (turnip=0) and populated (turnip=1). */
    char buf[1024] = {};
    MuyuGpuTurnipPinStats zero{};
    size_t n = muyuGpuTurnipFormatPinStats(zero, buf, sizeof buf);
    const char *wantZero =
        "turnip=0 new_surface_id=0 repin_same_id=0 repin_same_ptr=0 pin_fail=0 "
        "lock_wait_us=0 lock_wait_n=0 lock_wait_1_5ms=0 lock_wait_5ms=0 lock_wait_max_us=0 "
        "prepare_us=0 prepare_n=0 prepare_1_5ms=0 prepare_5ms=0 prepare_max_us=0 "
        "segments_us=0 segments_n=0 segments_1_5ms=0 segments_5ms=0 segments_max_us=0 "
        "map_us=0 map_n=0 map_1_5ms=0 map_5ms=0 map_max_us=0 "
        "pages_4k=0 blocks_64k=0 blocks_2m=0";
    CHECK(strcmp(buf, wantZero) == 0);
    CHECK(n == strlen(wantZero));

    MuyuGpuTurnipPinStats pop{};
    pop.turnip_active = 1u;
    pop.new_surface_id = 4526u;
    pop.repin_same_id = 12u;
    pop.repin_same_ptr = 3u;
    pop.pin_failures = 1u;
    pop.lock_wait_us = 1234u;
    pop.lock_wait_count = 4542u;
    pop.lock_wait_1_5ms = 2u;
    pop.lock_wait_5ms = 0u;
    pop.lock_wait_max_us = 1800u;
    pop.prepare_us = 9876543ull;
    pop.prepare_count = 4542u;
    pop.prepare_1_5ms = 4400u;
    pop.prepare_5ms = 27u;
    pop.prepare_max_us = 8200u;
    pop.segments_us = 543210ull;
    pop.segments_count = 4541u;
    pop.segments_1_5ms = 11u;
    pop.segments_5ms = 1u;
    pop.segments_max_us = 5100u;
    pop.map_us = 321000ull;
    pop.map_count = 4541u;
    pop.map_1_5ms = 5u;
    pop.map_5ms = 0u;
    pop.map_max_us = 1400u;
    pop.pages_4k = 1024u;
    pop.blocks_64k = 65536u;
    pop.blocks_2m = 4096u;
    n = muyuGpuTurnipFormatPinStats(pop, buf, sizeof buf);
    CHECK(n > 0u && n < sizeof buf && buf[n] == '\0' && strlen(buf) == n);
    CHECK(strstr(buf, "turnip=1 new_surface_id=4526 repin_same_id=12 repin_same_ptr=3 pin_fail=1 ") != nullptr);
    CHECK(strstr(buf, "prepare_us=9876543 prepare_n=4542 prepare_1_5ms=4400 prepare_5ms=27 prepare_max_us=8200 ") != nullptr);
    CHECK(strstr(buf, "pages_4k=1024 blocks_64k=65536 blocks_2m=4096") != nullptr);

    /* 5B: Boundary & truncation safety under ASan/UBSan. */
    CHECK(muyuGpuTurnipFormatPinStats(pop, nullptr, 128u) == 0u);
    char tiny[1] = {'X'};
    CHECK(muyuGpuTurnipFormatPinStats(pop, tiny, 0u) == 0u && tiny[0] == 'X');
    CHECK(muyuGpuTurnipFormatPinStats(pop, tiny, 1u) == 0u && tiny[0] == '\0');
    for (size_t cap : {2u, 16u, 64u, 128u, 256u, 512u, 1024u}) {
        std::vector<char> b(cap, 'Z');
        const size_t written = muyuGpuTurnipFormatPinStats(pop, b.data(), b.size());
        CHECK(written < cap);
        CHECK(b[written] == '\0');
        CHECK(strlen(b.data()) == written);
    }

    /* 5C: Multi-threaded lock-free stress (4 workers + sweeper + 2 clients + lock-free sysctl reader). */
    resetHostCalls();
    TestEnv env;
    env.init(7679ull << 20, 1536ull << 20);
    CHECK(gCalls.size() == 5u);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 1930, "WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p2, p2, 105, "WindowServer", true);

    constexpr uint32_t kSurfs = 64u;
    for (uint32_t i = 0; i < kSurfs; ++i) {
        const PhysLayout lay = (i % 3u == 0u) ? PhysLayout::Contiguous2M
                                              : (i % 3u == 1u ? PhysLayout::Runs64K : PhysLayout::Scattered16K);
        env.addSurface(7000u + i, 2ull << 20, lay);
    }

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0};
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

    std::thread reader([&]() {
        GpuPinStatsSnapshot prev{};
        char line[1024] = {};
        while (!stop.load(std::memory_order_acquire)) {
            GpuPinStatsSnapshot cur{};
            env.device.pinStats(&cur);
            CHECK(cur.new_surface_id >= prev.new_surface_id);
            CHECK(cur.repin_same_id >= prev.repin_same_id);
            CHECK(cur.repin_same_ptr >= prev.repin_same_ptr);
            CHECK(cur.lock_wait.count >= prev.lock_wait.count);
            CHECK(cur.prepare.count >= prev.prepare.count);
            CHECK(cur.segments.count >= prev.segments.count);
            CHECK(cur.map.count >= prev.map.count);
            CHECK(cur.pages_4k >= prev.pages_4k);
            CHECK(cur.blocks_64k >= prev.blocks_64k);
            CHECK(cur.blocks_2m >= prev.blocks_2m);
            const MuyuGpuTurnipPinStats bridged = toBridgePinStats(true, cur);
            const size_t len = muyuGpuTurnipFormatPinStats(bridged, line, sizeof line);
            CHECK(len > 0u && len < sizeof line && line[len] == '\0');
            prev = cur;
            reads.fetch_add(1u, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });

    auto clientLoop = [&](GpuConnection *c, void *task, uint32_t offset) {
        for (int round = 0; round < 3; ++round) {
            std::vector<uint64_t> handles;
            handles.reserve(kSurfs);
            for (uint32_t i = 0; i < kSurfs; ++i) {
                GpuBoCreated bo{};
                const uint32_t id = 7000u + ((i + offset) % kSurfs);
                CHECK(env.device.createBo(c, task, {id, 0, GpuBoSurface, 0}, &bo) == kIOReturnSuccess);
                handles.push_back(bo.handle);
            }
            for (uint64_t h : handles)
                CHECK(env.device.closeHandle(c, h) == kIOReturnSuccess);
            env.device.tick();
            env.device.tick();
        }
    };

    std::thread t1(clientLoop, wk, reinterpret_cast<void *>(1), 0u);
    std::thread t2(clientLoop, ws, reinterpret_cast<void *>(2), 17u);
    t1.join();
    t2.join();

    stop.store(true, std::memory_order_release);
    reader.join();
    for (auto &th : bg) th.join();

    env.device.close(wk);
    env.device.forget(wk);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();

    GpuPinStatsSnapshot finalSnap{};
    env.device.pinStats(&finalSnap);
    const uint64_t totalPins = finalSnap.new_surface_id + finalSnap.repin_same_id + finalSnap.repin_same_ptr;
    CHECK(totalPins > 0u);
    CHECK(finalSnap.pin_failures == 0u);
    CHECK(finalSnap.prepare.count == totalPins);
    CHECK(finalSnap.segments.count == totalPins);
    CHECK(finalSnap.map.count == totalPins);
    CHECK(finalSnap.lock_wait.count == totalPins);
    /* Every surface is 2 MiB (512 x 4 KiB pages): exact page conservation across 4k/64k/2m! */
    const uint64_t total4kMapped = finalSnap.pages_4k + finalSnap.blocks_64k * 16ull + finalSnap.blocks_2m * 512ull;
    CHECK(total4kMapped == totalPins * 512ull);
    CHECK(reads.load(std::memory_order_relaxed) > 0u);
    CHECK(env.device.wiredBytes() == 0u);
}

int main()
{
    testSeenSurfaceIdRing();
    testPinIdentityClassification();
    testPhaseTimingBucketsAndDescribe();
    testSmmuGranularityCounters();
    testFormattingAndConcurrentStress();
    resetHostCalls();
    printf("PASS: gpu_pin_counters_host (seen-id ring, new/repin_id/repin_ptr, phase buckets, 4k/64k/2m granularity, pin_stats fmt + MT stress)\n");
    return 0;
}
