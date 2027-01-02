/* SPDX-License-Identifier: MIT */
/* Wave Z47 ASan/UBSan host unit tests compiling REAL drivers/soc/gpu/core/{GpuDevice,GpuResidency,
 * GpuScheduler,GpuSpace,GpuMemory}.cpp to verify surface pinning & residency optimizations:
 *  1. Adaptive idle residency (IdleTicksHot=8 under cap, IdleTicksPressure=2 over cap, LRU order)
 *  2. Bounded orphan grace cache (fast-path hit without surface_watch or re-pin, 2-tick TTL,
 *     cold-surface immediate teardown, byte/count caps, final-close immediate teardown)
 *  3. Hard-budget charge() urgent reclaim (evicts orphans then oldest-idle surfaces one-by-one,
 *     respects render_reserve, never leaks wired RAM)
 *  4. Multi-worker parallel pinning (NumWorkers=4 real concurrent threads), urgent/render-server
 *     queue priority promotion, dead-surface skip, Leaving->repin handling, retired() sweeper filter */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <atomic>
#include <condition_variable>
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

/* ---- Host XNU / A830 / pmap / cache stubs ---- */

task_t kernel_task = nullptr;
static std::atomic<uint64_t> gNowNs{1000000000ull};

uint64_t a830Now(void) { return gNowNs.load(std::memory_order_relaxed); }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
int a830AssertWait(void *, uint64_t, bool) { return A830WaitAwakened; }
int a830Block(void) { return A830WaitAwakened; }
void a830ClearWait(void) {}
void a830Wakeup(void *) {}
void a830SleepUs(uint32_t) {}
void a830DelayUs(uint32_t) {}

struct A830Call {
    A830CallFn fn = nullptr;
    void *p0 = nullptr;
    std::atomic<bool> pending{false};
    std::atomic<uint32_t> enters{0};
};

static std::mutex gCallsMu;
static std::vector<A830Call *> gCalls;
static bool gAutoRunWorkers = false;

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
    c->enters.fetch_add(1, std::memory_order_relaxed);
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

/* ---- Instrumented HostMemDesc with prepare/complete/purge counters & hooks ---- */

struct HostMemDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t base_pa = 0;
    std::atomic<uint32_t> refs{1};
    std::atomic<uint32_t> prepares{0};
    std::atomic<uint32_t> completes{0};
    std::atomic<uint32_t> settle_purges{0};
    void (*on_prepare)(HostMemDesc *) = nullptr;
    void (*on_complete)(HostMemDesc *) = nullptr;

    static std::atomic<uint64_t> sNextPa;

    explicit HostMemDesc(size_t bytes) : len(bytes)
    {
        const size_t align = 16384u;
        assert(posix_memalign(reinterpret_cast<void **>(&buf), align, bytes) == 0 && buf);
        memset(buf, 0, bytes);
        base_pa = sNextPa.fetch_add(((bytes + 0x1fffffull) & ~0x1fffffull) + 0x200000ull, std::memory_order_relaxed);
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
        if (on_prepare) on_prepare(this);
        return kIOReturnSuccess;
    }
    IOReturn complete(IODirection) override
    {
        completes.fetch_add(1, std::memory_order_acq_rel);
        if (on_complete) on_complete(this);
        return kIOReturnSuccess;
    }
    void *getBytesNoCopy() override { return buf; }
    size_t getLength() const override { return len; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (offset >= len) return 0;
        const size_t chunk = (len - offset) > 65536u ? 65536u : (len - offset);
        if (length) *length = chunk;
        return base_pa + offset;
    }
    IOReturn setPurgeable(IOOptionBits newState, IOOptionBits *oldState) override
    {
        if (newState == kIOMemoryPurgeableKeepCurrent)
            settle_purges.fetch_add(1, std::memory_order_relaxed);
        if (oldState) *oldState = kIOMemoryPurgeableNonVolatile;
        return kIOReturnSuccess;
    }
};
std::atomic<uint64_t> HostMemDesc::sNextPa{0x120000000ull};

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(task_t, IOOptionBits, size_t cap, uint64_t)
{
    return new HostMemDesc(cap);
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(task_t, IOOptionBits, size_t cap, size_t)
{
    return new HostMemDesc(cap);
}
IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t)
{
    return new HostMemDesc(len);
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
    void advanceFence(uint32_t f) { __atomic_store_n(&memptrs[GPU_MEMPTRS_FENCE_OFF / 4], f, __ATOMIC_RELEASE); }
};

struct FakeSurface {
    HostMemDesc *md = nullptr;
    uint32_t id = 0;
    std::atomic<uint32_t> watch_calls{0};
    std::atomic<uint32_t> done_with_watch{0};
    std::atomic<uint32_t> done_without_watch{0};
};

struct PinTestEnv {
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
    static PinTestEnv *gActive;

    static IOReturn svcAcquire(void *) { return kIOReturnSuccess; }
    static void svcRelease(void *) {}
    static bool svcAwake(void *) { return true; }
    static void svcPlaced(void *) {}
    static bool svcPolled(void *) { return false; }
    static void svcRingFailed(void *) {}
    static void svcLog(const char *) {}
    static bool svcSurface(void *, uint32_t id, void **out, IOMemoryDescriptor **md, uint64_t *off, uint64_t *bytes)
    {
        PinTestEnv *e = gActive;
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
    static void *svcWatch(void *surf)
    {
        auto *s = static_cast<FakeSurface *>(surf);
        s->watch_calls.fetch_add(1, std::memory_order_relaxed);
        return s;
    }
    static void svcWritten(void *) {}
    static void svcDone(void *surf, void *watch)
    {
        auto *s = static_cast<FakeSurface *>(surf);
        if (watch) s->done_with_watch.fetch_add(1, std::memory_order_relaxed);
        else s->done_without_watch.fetch_add(1, std::memory_order_relaxed);
    }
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
        (void)gAutoRunWorkers;
        rio = {};
        rio.cookie = &hw;
        rio.write32 = FakeRingHw::wr32;
        rio.read32 = FakeRingHw::rd32;
        rio.barrier = FakeRingHw::bar;
        rcache = {nullptr, FakeRingHw::cacheClean, FakeRingHw::cacheInv};
        assert(ring.attach(&rio, &rcache, hw.ring_buf, sizeof(hw.ring_buf), 0x100000, hw.memptrs, sizeof(hw.memptrs),
                           0x200000) == kIOReturnSuccess);

        sio = {&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};
        GpuSpaceConfig sc{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
        uint64_t root = 0;
        assert(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding bind{{&smmu, &sio, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
        assert(space.attach(bind) == kIOReturnSuccess);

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
        assert(device.start(dc) == kIOReturnSuccess);
    }

    FakeSurface *addSurface(uint32_t id, size_t bytes)
    {
        auto *s = new FakeSurface{new HostMemDesc(bytes), id};
        std::lock_guard<std::mutex> lk(surfs_mu);
        surfs.push_back(s);
        return s;
    }

    ~PinTestEnv()
    {
        if (gActive == this) gActive = nullptr;
        for (FakeSurface *s : surfs) {
            s->md->release();
            delete s;
        }
    }
};
PinTestEnv *PinTestEnv::gActive = nullptr;

static void checkCond(bool cond, const char *msg, int line)
{
    if (!cond) {
        fprintf(stderr, "FAIL gpu_surface_pin_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkCond((expr), #expr, __LINE__)

/* ---- Group 1: Adaptive idle residency (8 ticks hot vs 2 ticks over soft cap, LRU order) ---- */

static void testAdaptiveIdleResidencyAndLru()
{
    resetHostCalls();
    PinTestEnv env;
    /* budget = 64 MiB -> softSurfaceCap = 16 MiB, orphanCap = 8 MiB, usable = 48 MiB, pressure > 36 MiB. */
    env.init(64ull << 20, 16ull << 20);

    auto *p1 = new GpuPage{};
    GpuConnection *app = env.device.open(p1, p1, 100, "Safari", false);

    FakeSurface *s1 = env.addSurface(1, 4ull << 20);
    GpuBoCreated bo1{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {1, 0, GpuBoSurface, 0}, &bo1) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s1->md->prepares.load() == 1u);
    CHECK(s1->md->completes.load() == 0u);
    CHECK(env.device.wiredBytes() == (4ull << 20));

    /* Under soft cap (4 MiB <= 16 MiB): survives 7 idle ticks without unwiring! */
    for (int t = 0; t < 7; ++t) {
        env.device.tick();
        drainHostCalls();
        CHECK(s1->md->completes.load() == 0u);
        CHECK(env.device.wiredBytes() == (4ull << 20));
    }

    /* 8th tick (IdleTicksHot=8) unwires cleanly and settles purgeable state. */
    env.device.tick();
    drainHostCalls();
    CHECK(s1->md->completes.load() == 1u);
    CHECK(s1->md->settle_purges.load() == 1u);
    CHECK(env.device.wiredBytes() == 0u);

    /* Now exceed softSurfaceCap (16 MiB) with 5 x 4 MiB = 20 MiB staggered by tick:
     * sA imported at tick T, sB..sE imported at tick T+1. */
    FakeSurface *sA = env.addSurface(10, 4ull << 20);
    GpuBoCreated bA{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {10, 0, GpuBoSurface, 0}, &bA) == kIOReturnSuccess);
    drainHostCalls();
    env.device.tick(); /* T+1: sA age=1 */
    drainHostCalls();

    FakeSurface *sRest[4]{};
    GpuBoCreated bRest[4]{};
    for (int i = 0; i < 4; ++i) {
        sRest[i] = env.addSurface(uint32_t(11 + i), 4ull << 20);
        CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {uint32_t(11 + i), 0, GpuBoSurface, 0}, &bRest[i]) ==
              kIOReturnSuccess);
    }
    drainHostCalls();
    CHECK(env.device.wiredBytes() == (20ull << 20)); /* > 16 MiB soft cap */

    /* One more tick (T+2): sA has age=2 >= IdleTicksPressure(2) while sRest have age=1.
     * Oldest-idle sA MUST be evicted, bringing surface_bytes_ down to 16 MiB (<= soft cap),
     * while sRest stay wired! */
    env.device.tick();
    drainHostCalls();
    CHECK(sA->md->completes.load() == 1u);
    for (int i = 0; i < 4; ++i)
        CHECK(sRest[i]->md->completes.load() == 0u);
    CHECK(env.device.wiredBytes() == (16ull << 20));

    env.device.close(app);
    env.device.forget(app);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
}

/* ---- Group 2: Bounded orphan grace cache (fast-path hit, TTL, cold skip, caps, final close) ---- */

static void testOrphanGraceCacheAndFastPath()
{
    resetHostCalls();
    PinTestEnv env;
    /* budget = 64 MiB -> orphanCap = 8 MiB. */
    env.init(64ull << 20, 16ull << 20);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 200, "WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p2, p2, 2, "WindowServer", true);

    /* 2A: Producer (WebKit.GPU) imports & pins S, then closes handle BEFORE Consumer (WindowServer) imports S.
     * S stays wired in orphan grace -> Consumer hits fast path with ZERO re-pin and ZERO extra surface_watch! */
    FakeSurface *s1 = env.addSurface(100, 4ull << 20);
    GpuBoCreated h_wk{}, h_ws{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {100, 0, GpuBoSurface, 0}, &h_wk) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s1->md->prepares.load() == 1u);
    CHECK(s1->watch_calls.load() == 1u);

    CHECK(env.device.closeHandle(wk, h_wk.handle) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s1->md->completes.load() == 0u);      /* kept warm in orphan grace! */
    CHECK(s1->done_with_watch.load() == 0u);
    CHECK(env.device.wiredBytes() == (4ull << 20));

    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {100, 0, GpuBoSurface, 0}, &h_ws) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(h_ws.iova == h_wk.iova);              /* reused same GpuSurface & IOVA! */
    CHECK(s1->md->prepares.load() == 1u);       /* ZERO re-pin! */
    CHECK(s1->watch_calls.load() == 1u);        /* fast path skipped surface_watch()! */
    CHECK(s1->done_without_watch.load() == 1u); /* released extra lookup ref without watch */

    /* 2B: Orphan TTL expiry (OrphanTicks = 2): close handle -> survives 1 tick, destroyed on 2nd tick! */
    CHECK(env.device.closeHandle(ws, h_ws.handle) == kIOReturnSuccess);
    drainHostCalls();
    env.device.tick();
    drainHostCalls();
    CHECK(s1->md->completes.load() == 0u);
    env.device.tick();
    drainHostCalls();
    CHECK(s1->md->completes.load() == 1u);
    CHECK(s1->done_with_watch.load() == 1u);
    CHECK(env.device.wiredBytes() == 0u);

    /* 2C: Cold surface closed after >= 2 idle ticks gets NO orphan grace (destroyed immediately on close). */
    FakeSurface *s_cold = env.addSurface(101, 2ull << 20);
    GpuBoCreated h_cold{};
    CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {101, 0, GpuBoSurface, 0}, &h_cold) == kIOReturnSuccess);
    drainHostCalls();
    env.device.tick();
    env.device.tick();
    drainHostCalls();
    CHECK(s_cold->md->completes.load() == 0u);  /* still hot while referenced (age=2 < 8) */
    CHECK(env.device.closeHandle(wk, h_cold.handle) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s_cold->md->completes.load() == 1u);  /* destroyed immediately since age=2 >= OrphanTicks! */
    CHECK(s_cold->done_with_watch.load() == 1u);
    CHECK(env.device.wiredBytes() == 0u);

    /* 2D: Orphan byte cap (8 MiB): 3 x 4 MiB orphans -> oldest orphan immediately evicted to stay <= 8 MiB! */
    FakeSurface *so[3]{};
    GpuBoCreated ho[3]{};
    for (int i = 0; i < 3; ++i) {
        so[i] = env.addSurface(uint32_t(200 + i), 4ull << 20);
        CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {uint32_t(200 + i), 0, GpuBoSurface, 0}, &ho[i]) ==
              kIOReturnSuccess);
        drainHostCalls();
        CHECK(env.device.closeHandle(wk, ho[i].handle) == kIOReturnSuccess);
        drainHostCalls();
    }
    CHECK(env.device.wiredBytes() == (8ull << 20)); /* strictly <= orphanCap (8 MiB)! */
    CHECK(so[0]->md->completes.load() == 1u);       /* oldest orphan evicted first! */
    CHECK(so[1]->md->completes.load() == 0u);
    CHECK(so[2]->md->completes.load() == 0u);

    /* 2E: Closing ALL connections destroys remaining orphans immediately with 0 ticks! */
    env.device.close(wk);
    env.device.forget(wk);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
    CHECK(so[1]->done_with_watch.load() == 1u);
    CHECK(so[2]->done_with_watch.load() == 1u);
}

/* ---- Group 3: Hard budget charge() urgent reclaim & render_reserve protection ---- */

static void testChargeUrgentReclaimAndReserve()
{
    resetHostCalls();
    PinTestEnv env;
    /* budget = 64 MiB, render_reserve = 16 MiB -> app limit = 48 MiB, WS limit = 64 MiB. */
    env.init(64ull << 20, 16ull << 20);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *app = env.device.open(p1, p1, 300, "App", false);
    GpuConnection *ws = env.device.open(p2, p2, 2, "WindowServer", true);

    /* Pin 3 x 12 MiB idle surfaces (36 MiB wired, tick-staggered so s0 is oldest) + 1 x 4 MiB orphan (40 MiB). */
    FakeSurface *s0 = env.addSurface(300, 12ull << 20);
    FakeSurface *s1 = env.addSurface(301, 12ull << 20);
    FakeSurface *s2 = env.addSurface(302, 12ull << 20);
    FakeSurface *s_orp = env.addSurface(303, 4ull << 20);
    GpuBoCreated b0{}, b1{}, b2{}, b_orp{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {300, 0, GpuBoSurface, 0}, &b0) == kIOReturnSuccess);
    drainHostCalls();
    env.device.tick();
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {301, 0, GpuBoSurface, 0}, &b1) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {302, 0, GpuBoSurface, 0}, &b2) == kIOReturnSuccess);
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {303, 0, GpuBoSurface, 0}, &b_orp) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(env.device.closeHandle(app, b_orp.handle) == kIOReturnSuccess);
    /* s_orp is an orphan; wired is 40 MiB (pressure > 36 MiB so sweep would already drop s_orp). */

    /* App requests a 20 MiB BO: needs 40 + 20 = 60 > 48 MiB app limit!
     * charge() MUST reclaim s_orp (4 MiB) + oldest idle surface s0 (12 MiB) -> 24 + 20 = 44 <= 48 MiB,
     * WITHOUT evicting fresher s1 or s2! */
    GpuBoCreated big{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 20ull << 20, GpuBoNew, GpuBoNoCpu}, &big) ==
          kIOReturnSuccess);
    CHECK(s_orp->done_with_watch.load() == 1u);
    CHECK(s0->md->completes.load() == 1u); /* oldest idle surface reclaimed */
    CHECK(s1->md->completes.load() == 0u); /* newer idle surfaces spared! */
    CHECK(s2->md->completes.load() == 0u);
    CHECK(env.device.wiredBytes() == (44ull << 20));

    /* App tries to allocate 32 MiB BO while 20 MiB non-purgeable BO is held:
     * even after reclaiming s1+s2 (24 MiB), 20 + 32 = 52 > 48 MiB -> MUST fail to protect render_reserve! */
    GpuBoCreated too_big{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 32ull << 20, GpuBoNew, GpuBoNoCpu}, &too_big) ==
          kIOReturnNoResources);
    CHECK(env.device.wiredBytes() == (20ull << 20)); /* s1 & s2 were reclaimed trying, big BO untouched */

    /* WindowServer CAN allocate 32 MiB (20 + 32 = 52 <= 64 MiB)! */
    GpuBoCreated ws_bo{};
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {0, 32ull << 20, GpuBoNew, GpuBoNoCpu}, &ws_bo) ==
          kIOReturnSuccess);
    CHECK(env.device.wiredBytes() == (52ull << 20));

    env.device.close(app);
    env.device.forget(app);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
}

/* ---- Group 4: Multi-worker parallel pinning, priority promotion, dead skip, Leaving repin, sweeper filter ---- */

static std::vector<uint32_t> gPinOrder;
static std::mutex gPinOrderMu;
static void recordPinId(HostMemDesc *md)
{
    std::lock_guard<std::mutex> lk(gPinOrderMu);
    gPinOrder.push_back(uint32_t(md->len >> 16)); /* encode id in length multiples of 64 KiB */
}

static void testWorkersPriorityDeadSkipAndRetiredSweeper()
{
    resetHostCalls();
    PinTestEnv env;
    env.init(256ull << 20, 64ull << 20);

    /* gCalls layout from GpuDevice::start: [0] = sweeper_, [1..4] = workers_[0..3]. */
    CHECK(gCalls.size() == 5u);
    A830Call *sweeper_call = gCalls[0];

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *app = env.device.open(p1, p1, 400, "Safari", false);
    GpuConnection *ws = env.device.open(p2, p2, 2, "WindowServer", true);

    GpuBoCreated ib_app{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 16384, GpuBoNew, GpuBoNoCpu}, &ib_app) ==
          kIOReturnSuccess);
    GpuQueueCreated q_app{};
    CHECK(env.device.createQueue(app, &q_app) == kIOReturnSuccess);

    /* 4A: Queue 3 speculative app surfaces (ids 1,2,3), close id 2 BEFORE worker runs (dead-surface skip!),
     * submit a job using id 3 (urgent promotion!), and import a WindowServer surface (id 4, render_server priority!). */
    gPinOrder.clear();
    FakeSurface *s1 = env.addSurface(1, 1u << 16);
    FakeSurface *s2 = env.addSurface(2, 2u << 16);
    FakeSurface *s3 = env.addSurface(3, 3u << 16);
    FakeSurface *s4 = env.addSurface(4, 4u << 16);
    s1->md->on_prepare = recordPinId;
    s2->md->on_prepare = recordPinId;
    s3->md->on_prepare = recordPinId;
    s4->md->on_prepare = recordPinId;

    GpuBoCreated b1{}, b2{}, b3{}, b4{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {1, 0, GpuBoSurface, 0}, &b1) == kIOReturnSuccess);
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {2, 0, GpuBoSurface, 0}, &b2) == kIOReturnSuccess);
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {3, 0, GpuBoSurface, 0}, &b3) == kIOReturnSuccess);
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {4, 0, GpuBoSurface, 0}, &b4) == kIOReturnSuccess);
    /* Verify all 4 worker slots were woken for the 4-surface burst! */
    for (size_t i = 1; i <= 4; ++i)
        CHECK(gCalls[i]->pending.load(std::memory_order_acquire));

    /* Close s2 BEFORE worker runs -> must skip prepare() completely! */
    CHECK(env.device.closeHandle(app, b2.handle) == kIOReturnSuccess);

    /* Submit a job on s3 -> promotes s3 to front of asked_ (ahead of s4, s1)! */
    struct Submit1Ib1Surf { GpuSubmit h; GpuIb ib; GpuSurfaceUse su; };
    Submit1Ib1Surf job{};
    job.h = {q_app.handle, 1, 1, 0, 0};
    job.ib = {ib_app.iova, 4, 0};
    job.su = {b3.handle, GpuSurfaceRead, 0};
    uint64_t val = 0;
    CHECK(env.device.submit(app, &job, sizeof(job), &val) == kIOReturnSuccess);

    /* Drain sequentially: order MUST be s3 (promoted urgent) -> s4 (render_server) -> s1 (speculative); s2 skipped! */
    drainHostCalls();
    CHECK(s2->md->prepares.load() == 0u);
    CHECK(s2->done_with_watch.load() == 1u);
    CHECK(gPinOrder.size() == 3u);
    CHECK(gPinOrder[0] == 3u);
    CHECK(gPinOrder[1] == 4u);
    CHECK(gPinOrder[2] == 1u);

    /* Complete job 1 and verify retired() does NOT needlessly wake sweeper_ when no buffers/orphans are ready! */
    env.hw.advanceFence(env.ring.lastSubmitted());
    env.device.completed();
    const uint32_t sweeps_before = sweeper_call->enters.load(std::memory_order_relaxed);
    env.device.retired();
    CHECK(sweeper_call->enters.load(std::memory_order_relaxed) == sweeps_before);

    /* Now submit job 2, close a temp BO while job 2 is in flight -> retiring job 2 MUST wake sweeper_! */
    GpuBoCreated tmp_bo{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 16384, GpuBoNew, GpuBoNoCpu}, &tmp_bo) ==
          kIOReturnSuccess);
    CHECK(env.device.submit(app, &job, sizeof(job), &val) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(app, tmp_bo.handle) == kIOReturnSuccess);
    drainHostCalls(); /* tmp_bo still busy until job 2 completes */
    env.hw.advanceFence(env.ring.lastSubmitted());
    env.device.completed();
    const uint32_t sweeps_before2 = sweeper_call->enters.load(std::memory_order_relaxed);
    env.device.retired();
    CHECK(sweeper_call->enters.load(std::memory_order_relaxed) == sweeps_before2 + 1u);
    drainHostCalls();

    /* 4B: Leaving -> importSurface() race: hook s1->md->on_complete to re-import s1 while it is Leaving,
     * and verify giveBack() automatically re-queues s1 when unpin() completes! */
    static PinTestEnv *sRaceEnv = nullptr;
    static GpuConnection *sRaceConn = nullptr;
    static GpuBoCreated sRaceBo{};
    sRaceEnv = &env;
    sRaceConn = ws;
    s1->md->on_prepare = nullptr;
    s1->md->on_complete = [](HostMemDesc *md) {
        md->on_complete = nullptr;
        CHECK(sRaceEnv->device.createBo(sRaceConn, reinterpret_cast<void *>(2), {1, 0, GpuBoSurface, 0}, &sRaceBo) ==
              kIOReturnSuccess);
    };
    for (int t = 0; t < 8; ++t) env.device.tick();
    drainHostCalls(); /* unpins s1 -> hook re-imports during Leaving -> want_pin re-pins s1 automatically! */
    CHECK(s1->md->completes.load() == 1u);
    CHECK(s1->md->prepares.load() == 2u); /* automatically re-pinned! */

    /* 4C: Real multi-threaded 4-worker parallel pinning under ASan/UBSan (16 surfaces concurrently!). */
    constexpr uint32_t kParallel = 16u;
    FakeSurface *ps[kParallel]{};
    GpuBoCreated pbo[kParallel]{};
    for (uint32_t i = 0; i < kParallel; ++i) {
        ps[i] = env.addSurface(500u + i, 256u << 10);
        CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {500u + i, 0, GpuBoSurface, 0}, &pbo[i]) ==
              kIOReturnSuccess);
    }
    std::vector<std::thread> threads;
    for (size_t w = 1; w <= 4; ++w) {
        A830Call *wc = gCalls[w];
        wc->pending.store(false, std::memory_order_release);
        threads.emplace_back([wc]() { wc->fn(wc->p0, nullptr); });
    }
    for (auto &th : threads) th.join();
    for (uint32_t i = 0; i < kParallel; ++i)
        CHECK(ps[i]->md->prepares.load() == 1u);

    env.device.close(app);
    env.device.forget(app);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
}

int main()
{
    testAdaptiveIdleResidencyAndLru();
    testOrphanGraceCacheAndFastPath();
    testChargeUrgentReclaimAndReserve();
    testWorkersPriorityDeadSkipAndRetiredSweeper();
    resetHostCalls();
    printf("gpu_surface_pin_host: PASS (all 4 groups)\n");
    return 0;
}
