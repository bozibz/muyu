/* SPDX-License-Identifier: MIT */
/* Wave Z49 ASan/UBSan host unit tests compiling REAL drivers/soc/gpu/core/{GpuDevice,GpuResidency,
 * GpuScheduler,GpuSpace,GpuMemory}.cpp and userland/metal/driver/SurfaceCache.h to verify:
 *  1. Working-set-scaled SurfaceLruCache (8 GB & 12 GB policies, 94-surface Retina + 64-card CSS3D
 *     working-set hit rate vs legacy 256 MiB thrash, WARN/CRITICAL pressure trim, exact nextTrimDelay)
 *  2. Kernel GpuResidency 12 GB & 8 GB Retina working set (94 x 18 MiB surfaces zero re-pin churn,
 *     40-surface orphan grace handoff, true use_seq LRU eviction within same tick, pressure reclaim,
 *     render_reserve protection, zero wired leaks)
 *  3. SMMU mapping granularity (18 MiB 2 MiB L2 blocks, 2648x1776 64 KiB Contiguous PTEs, scattered
 *     16 KiB fallback) & GpuSpace::reserve() block_hint_/hint_ progression + first-fit reuse
 *  4. Multi-threaded concurrency stress (4 real worker threads + concurrent import/close/tick/reclaim) */
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <atomic>
#include <chrono>
#include <memory>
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
#include "../../../userland/metal/driver/SurfaceCache.h"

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

/* ---- Lightweight HostMemDesc supporting virtual-PA large Retina surfaces + real table backing ---- */

enum class PhysLayout : uint8_t {
    Contiguous2M, /* 2 MiB-aligned contiguous physical run -> hits ArmSmmu4K L2 2 MiB blocks */
    Runs64K,      /* 64 KiB-aligned 64 KiB runs separated by gaps -> hits L3 Contiguous bit 52 */
    Scattered16K, /* 16 KiB host pages separated by gaps -> 4 KiB L3 leaves */
};

struct HostMemDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t base_pa = 0;
    PhysLayout layout = PhysLayout::Contiguous2M;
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
    /* Pageable BOs in GpuDevice::createBo with GpuBoNoCpu do not need host backing allocation. */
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
    void advanceFence(uint32_t f) { __atomic_store_n(&memptrs[GPU_MEMPTRS_FENCE_OFF / 4], f, __ATOMIC_RELEASE); }
};

struct FakeSurface {
    HostMemDesc *md = nullptr;
    uint32_t id = 0;
    std::atomic<uint32_t> watch_calls{0};
    std::atomic<uint32_t> done_with_watch{0};
    std::atomic<uint32_t> done_without_watch{0};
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

static void checkCond(bool cond, const char *msg, int line)
{
    if (!cond) {
        fprintf(stderr, "FAIL gpu_pin_deep_cut_host line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkCond((expr), #expr, __LINE__)

/* ---- Group 1: SurfaceLruCache working-set scaling, 94-surface hit rate, pressure trim ---- */

struct FakeClock {
    using duration = std::chrono::milliseconds;
    using time_point = std::chrono::time_point<FakeClock, duration>;
};

static void testSurfaceLruScalingAndRetinaWorkingSet()
{
    using Cache = SurfaceLruCache<std::shared_ptr<int>, FakeClock>;

    /* 1A: Policy scaling across 0 / constrained / 8 GB / 12 GB working sets. */
    const auto p0 = Cache::policyForWorkingSet(0);
    CHECK(p0.maxEntries == 128u && p0.maxBytes == (256ull << 20) && p0.idleTimeout == std::chrono::milliseconds(4000));

    const auto pSmall = Cache::policyForWorkingSet(512ull << 20);
    CHECK(pSmall.maxEntries == 128u && pSmall.maxBytes == (512ull << 20) / 3 &&
          pSmall.idleTimeout == std::chrono::milliseconds(4000));

    const auto p8gbRamdisk = Cache::policyForWorkingSet(3072ull << 20);
    CHECK(p8gbRamdisk.maxEntries == 256u && p8gbRamdisk.maxBytes == (1024ull << 20) &&
          p8gbRamdisk.idleTimeout == std::chrono::milliseconds(6000));

    const auto p8gbFull = Cache::policyForWorkingSet(4608ull << 20);
    CHECK(p8gbFull.maxEntries == 384u && p8gbFull.maxBytes == (1536ull << 20) &&
          p8gbFull.idleTimeout == std::chrono::milliseconds(6000));

    const auto p12gbApp = Cache::policyForWorkingSet(6143ull << 20);
    CHECK(p12gbApp.maxEntries >= 511u && p12gbApp.maxEntries <= 512u);
    CHECK(p12gbApp.maxBytes == (6143ull << 20) / 3);
    CHECK(p12gbApp.idleTimeout == std::chrono::milliseconds(6000));

    const auto p12gbWs = Cache::policyForWorkingSet(7679ull << 20);
    CHECK(p12gbWs.maxEntries == 512u && p12gbWs.maxBytes == (2048ull << 20) &&
          p12gbWs.idleTimeout == std::chrono::milliseconds(6000));

    /* 1B: 94 Retina 18 MiB WebKit IOSurfaces + 64 CSS3D 1 MiB tiles = 158 surfaces (~1,756 MiB)
     * across 5 frames: compare legacy 128/256 MiB vs Z49 12 GB policy! */
    const auto runWorkload = [](Cache &cache) -> uint32_t {
        uint32_t misses = 0;
        const auto t0 = FakeClock::time_point(std::chrono::milliseconds(0));
        for (uint32_t frame = 0; frame < 5; ++frame) {
            const auto base = t0 + std::chrono::milliseconds(frame * 16);
            for (uint32_t id = 1; id <= 94; ++id) {
                if (!cache.lookup(id, base)) {
                    ++misses;
                    (void)cache.touch(id, std::make_shared<int>(int(id)), 18ull << 20, base);
                }
            }
            for (uint32_t id = 201; id <= 264; ++id) {
                if (!cache.lookup(id, base)) {
                    ++misses;
                    (void)cache.touch(id, std::make_shared<int>(int(id)), 1ull << 20, base);
                }
            }
        }
        return misses;
    };

    Cache legacyCache;
    const uint32_t legacyMisses = runWorkload(legacyCache);
    CHECK(legacyMisses == 5u * 158u); /* 790 misses: thrashed 100% every single frame! */

    Cache z49Cache;
    z49Cache.configure(p12gbApp);
    const uint32_t z49Misses = runWorkload(z49Cache);
    CHECK(z49Misses == 158u);         /* 158 cold misses on frame 0, ZERO misses on frames 1..4 (80% total cut, 100% warm hit)! */
    CHECK(z49Cache.size() == 158u);
    CHECK(z49Cache.totalBytes() == ((94ull * 18ull + 64ull) << 20));

    /* 1C: 6 s idle trim survives a 5 s Safari stage and reclaims cleanly at 6 s; nextTrimDelay is exact. */
    const auto tBase = FakeClock::time_point(std::chrono::milliseconds(64));
    const auto delayAt5s = z49Cache.nextTrimDelay(tBase + std::chrono::milliseconds(5000), std::chrono::milliseconds(250));
    CHECK(delayAt5s == std::chrono::milliseconds(1000));
    bool nonEmpty = false;
    CHECK(z49Cache.trim(tBase + std::chrono::milliseconds(5000), &nonEmpty).empty() && nonEmpty);

    /* 1D: Memory pressure WARN (trimToBytes to 50%) drops oldest half LRU-first; CRITICAL (clear) drops all. */
    const uint64_t halfTarget = z49Cache.totalBytes() / 2;
    auto warnEvicted = z49Cache.trimToBytes(halfTarget);
    CHECK(!warnEvicted.empty() && z49Cache.totalBytes() <= halfTarget);
    /* MRU entry (id 264) MUST survive WARN trim; LRU entry (id 1) MUST be evicted! */
    CHECK(z49Cache.lookup(1, tBase + std::chrono::milliseconds(5010)) == nullptr);
    CHECK(z49Cache.lookup(264, tBase + std::chrono::milliseconds(5010)) != nullptr);

    auto critEvicted = z49Cache.clear();
    CHECK(!critEvicted.empty() && z49Cache.empty() && z49Cache.totalBytes() == 0u);

    /* 1E: configure() shrinking caps evicts excess entries immediately. */
    z49Cache.configure(p12gbWs);
    for (uint32_t id = 1; id <= 20; ++id)
        (void)z49Cache.touch(id, std::make_shared<int>(int(id)), 18ull << 20, tBase);
    CHECK(z49Cache.totalBytes() == (360ull << 20));
    auto shrinkEvicted = z49Cache.configure(Cache::policyForWorkingSet(0)); /* 256 MiB cap */
    CHECK(!shrinkEvicted.empty() && z49Cache.totalBytes() <= (256ull << 20));
}

/* ---- Group 2: Kernel GpuResidency 12 GB & 8 GB Retina working set, orphan handoff, true LRU, pressure ---- */

static void testKernel12GbRetinaWorkingSetAndOrphans()
{
    resetHostCalls();
    TestEnv env;
    /* Live Z48 12 GB tablet budget: 7679 MiB total, 1536 MiB WindowServer reserve -> usable = 6143 MiB,
     * softSurfaceCap = 2303 MiB, orphanCap = 960 MiB. */
    env.init(7679ull << 20, 1536ull << 20);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 1930, "WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p2, p2, 105, "WindowServer", true);

    /* 2A: Import 94 x 18 MiB WebKit IOSurfaces (1,692 MiB) + 3 x 18 MiB WindowServer scanout (54 MiB)
     * = 97 surfaces, 1,746 MiB (< 2,303 MiB soft cap!). */
    constexpr uint32_t kRetinaCount = 94u;
    FakeSurface *wkSurfs[kRetinaCount]{};
    GpuBoCreated wkBos[kRetinaCount]{};
    for (uint32_t i = 0; i < kRetinaCount; ++i) {
        wkSurfs[i] = env.addSurface(1000u + i, 18ull << 20);
        CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {1000u + i, 0, GpuBoSurface, 0}, &wkBos[i]) ==
              kIOReturnSuccess);
    }
    FakeSurface *wsSurfs[3]{};
    GpuBoCreated wsBos[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        wsSurfs[i] = env.addSurface(2000u + i, 18ull << 20);
        CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {2000u + i, 0, GpuBoSurface, 0}, &wsBos[i]) ==
              kIOReturnSuccess);
    }
    drainHostCalls();
    CHECK(env.device.wiredBytes() == (97ull * 18ull) << 20);

    /* Survive a full 7-tick idle window (including 5 s Safari stages) with ZERO unpins/re-pins! */
    for (int t = 0; t < 7; ++t) {
        env.device.tick();
        drainHostCalls();
    }
    for (uint32_t i = 0; i < kRetinaCount; ++i) {
        CHECK(wkSurfs[i]->md->prepares.load() == 1u);
        CHECK(wkSurfs[i]->md->completes.load() == 0u);
    }

    /* 8th idle tick reclaims all 97 idle surfaces cleanly -> zero leaks! */
    env.device.tick();
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
    for (uint32_t i = 0; i < kRetinaCount; ++i)
        CHECK(wkSurfs[i]->md->completes.load() == 1u);

    /* Close initial handles and test 2B: 40-surface (720 MiB <= 960 MiB) orphan grace handoff! */
    for (uint32_t i = 0; i < kRetinaCount; ++i)
        CHECK(env.device.closeHandle(wk, wkBos[i].handle) == kIOReturnSuccess);
    for (uint32_t i = 0; i < 3; ++i)
        CHECK(env.device.closeHandle(ws, wsBos[i].handle) == kIOReturnSuccess);
    drainHostCalls();

    constexpr uint32_t kOrphanBurst = 40u;
    FakeSurface *orpSurfs[kOrphanBurst]{};
    GpuBoCreated orpWk[kOrphanBurst]{};
    for (uint32_t i = 0; i < kOrphanBurst; ++i) {
        orpSurfs[i] = env.addSurface(3000u + i, 18ull << 20);
        CHECK(env.device.createBo(wk, reinterpret_cast<void *>(1), {3000u + i, 0, GpuBoSurface, 0}, &orpWk[i]) ==
              kIOReturnSuccess);
    }
    drainHostCalls();
    for (uint32_t i = 0; i < kOrphanBurst; ++i)
        CHECK(env.device.closeHandle(wk, orpWk[i].handle) == kIOReturnSuccess);
    drainHostCalls();
    /* All 40 (720 MiB <= 960 MiB, 40 <= 128) stay warm in orphan grace! */
    CHECK(env.device.wiredBytes() == (kOrphanBurst * 18ull) << 20);

    /* Consumer re-imports all 40 after 1 tick -> 40/40 warm hits, ZERO re-pins, ZERO extra surface_watch! */
    env.device.tick();
    drainHostCalls();
    GpuBoCreated orpWs[kOrphanBurst]{};
    for (uint32_t i = 0; i < kOrphanBurst; ++i) {
        CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {3000u + i, 0, GpuBoSurface, 0}, &orpWs[i]) ==
              kIOReturnSuccess);
        CHECK(orpWs[i].iova == orpWk[i].iova);
        CHECK(orpSurfs[i]->md->prepares.load() == 1u);
        CHECK(orpSurfs[i]->watch_calls.load() == 1u);
    }

    env.device.close(wk);
    env.device.forget(wk);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
}

static void testTrueLruAnd8GbPressureReclaim()
{
    resetHostCalls();
    TestEnv env;
    /* 8 GB tablet w/ ramdisk: budget = 4608 MiB, render_reserve = 1536 MiB -> usable = 3072 MiB,
     * softSurfaceCap = 1152 MiB, orphanCap = 576 MiB, pressure > 2304 MiB. */
    env.init(4608ull << 20, 1536ull << 20);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *app = env.device.open(p1, p1, 500, "Safari", false);
    GpuConnection *ws = env.device.open(p2, p2, 105, "WindowServer", true);

    /* 2C: True use_seq LRU within the SAME tick (age == 0):
     * Import s0, s1, s2 (200 MiB each = 600 MiB > 576 MiB orphanCap).
     * Re-import+close s0 AFTER s2 so s0 has the newest use_seq -> when all 3 become orphans in the
     * same tick, s1 (true LRU!) MUST be evicted, while hot s0 and s2 stay wired! */
    FakeSurface *s0 = env.addSurface(10, 200ull << 20);
    FakeSurface *s1 = env.addSurface(11, 200ull << 20);
    FakeSurface *s2 = env.addSurface(12, 200ull << 20);
    GpuBoCreated b0{}, b1{}, b2{}, b0_again{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {10, 0, GpuBoSurface, 0}, &b0) == kIOReturnSuccess);
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {11, 0, GpuBoSurface, 0}, &b1) == kIOReturnSuccess);
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {12, 0, GpuBoSurface, 0}, &b2) == kIOReturnSuccess);
    drainHostCalls();
    /* Touch s0 again so its last_use_seq > s2 > s1. */
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {10, 0, GpuBoSurface, 0}, &b0_again) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(ws, b0_again.handle) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(app, b0.handle) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(app, b1.handle) == kIOReturnSuccess);
    CHECK(env.device.closeHandle(app, b2.handle) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(s1->md->completes.load() == 1u); /* true LRU s1 evicted! */
    CHECK(s0->md->completes.load() == 0u); /* recently-touched s0 spared! */
    CHECK(s2->md->completes.load() == 0u); /* s2 spared! */
    CHECK(env.device.wiredBytes() == (400ull << 20));

    /* 2D: Memory pressure (> 2304 MiB) immediately drops orphans until wired_ drops back below the
     * pressure threshold (sparing remaining orphans until OrphanTicks), and drops ALL orphans when
     * pressure remains active; strictly protects WindowServer's 1536 MiB render_reserve. */
    GpuBoCreated bigBo{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 2320ull << 20, GpuBoNew, GpuBoNoCpu}, &bigBo) ==
          kIOReturnSuccess);
    /* Wired is now 2720 MiB (> 2304 MiB even after dropping both 200 MiB orphans): sweep drops BOTH immediately! */
    env.device.tick();
    drainHostCalls();
    CHECK(s0->md->completes.load() == 1u);
    CHECK(s2->md->completes.load() == 1u);
    CHECK(env.device.wiredBytes() == (2320ull << 20));

    /* App cannot cross usable budget (3072 MiB), protecting WindowServer's 1536 MiB reserve! */
    GpuBoCreated tooBig{};
    CHECK(env.device.createBo(app, reinterpret_cast<void *>(1), {0, 800ull << 20, GpuBoNew, GpuBoNoCpu}, &tooBig) ==
          kIOReturnNoResources);
    /* WindowServer CAN allocate into render_reserve! */
    GpuBoCreated wsBo{};
    CHECK(env.device.createBo(ws, reinterpret_cast<void *>(2), {0, 800ull << 20, GpuBoNew, GpuBoNoCpu}, &wsBo) ==
          kIOReturnSuccess);

    env.device.close(app);
    env.device.forget(app);
    env.device.close(ws);
    env.device.forget(ws);
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
}

/* ---- Group 3: SMMU 2 MiB block & 64 KiB Contiguous PTE granularity + GpuSpace hint progression ---- */

static void testSmmuGranularityAndReserveHints()
{
    FakeSmmu smmu;
    ArmSmmu4KIo io{&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};

    GpuSpace space;
    GpuSpaceConfig cfg{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
    uint64_t root = 0;
    CHECK(space.prepare(cfg, &root) == kIOReturnSuccess);
    GpuSmmuBinding bind{{&smmu, &io, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
    CHECK(space.attach(bind) == kIOReturnSuccess);

    /* 3A: 18 MiB (9 x 2 MiB) contiguous 2 MiB-aligned surface -> 9 L2 2 MiB block descriptors! */
    {
        auto *desc = new HostMemDesc(18ull << 20, false, PhysLayout::Contiguous2M);
        GpuMemory mem;
        CHECK(mem.import(desc, 0, 18ull << 20, 40u) == kIOReturnSuccess);
        desc->release();
        CHECK(mem.wire() == kIOReturnSuccess);
        GpuRange rng{};
        rng.owner = 1;
        CHECK(space.reserve(&rng, 18ull << 20) == kIOReturnSuccess);
        CHECK((rng.iova & (ARM_SMMU_4K_BLOCK_SIZE - 1u)) == 0u);
        CHECK(space.map(&rng, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
        CHECK(space.pagedSpace().counters.blocks == 9u);
        uint64_t pte = 0;
        CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), rng.iova, &pte) == ArmSmmu4KSuccess);
        CHECK((pte & 3u) == 1u); /* L2 2 MiB block descriptor! */
        space.release(&rng);
        mem.release();
        CHECK(space.pagedSpace().counters.blocks == 0u);
    }

    /* 3B: Exact Retina 2648x1776x4 (18,812,928 B) backed by 64 KiB-aligned runs -> L3 Contiguous bit 52! */
    {
        constexpr size_t kRetinaBytes = ((2648u * 1776u * 4u) + 4095u) & ~size_t(4095u);
        auto *desc = new HostMemDesc(kRetinaBytes, false, PhysLayout::Runs64K);
        GpuMemory mem;
        CHECK(mem.import(desc, 0, kRetinaBytes, 40u) == kIOReturnSuccess);
        desc->release();
        CHECK(mem.wire() == kIOReturnSuccess);
        GpuRange rng{};
        rng.owner = 2;
        CHECK(space.reserve(&rng, kRetinaBytes) == kIOReturnSuccess);
        CHECK((rng.iova & (ARM_SMMU_4K_BLOCK_SIZE - 1u)) == 0u);
        CHECK(space.map(&rng, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
        uint64_t pte = 0;
        CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), rng.iova, &pte) == ArmSmmu4KSuccess);
        CHECK((pte & 3u) == 3u);
        CHECK((pte & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0u); /* 64 KiB Contiguous hint set! */
        space.release(&rng);
        mem.release();
    }

    /* 3C: Scattered 16 KiB XNU pages -> clean 4 KiB L3 leaves without Contiguous hint. */
    {
        auto *desc = new HostMemDesc(2ull << 20, false, PhysLayout::Scattered16K);
        GpuMemory mem;
        CHECK(mem.import(desc, 0, 2ull << 20, 40u) == kIOReturnSuccess);
        desc->release();
        CHECK(mem.wire() == kIOReturnSuccess);
        GpuRange rng{};
        rng.owner = 3;
        CHECK(space.reserve(&rng, 2ull << 20) == kIOReturnSuccess);
        CHECK(space.map(&rng, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);
        uint64_t pte = 0;
        CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), rng.iova, &pte) == ArmSmmu4KSuccess);
        CHECK((pte & 3u) == 3u && (pte & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0u);
        space.release(&rng);
        mem.release();
    }

    /* 3D: GpuSpace::reserve() block_hint_ / hint_ progression & first-fit reuse after non-2M frees! */
    GpuRange permSmall{}, tmpSmall{}, blks[8]{};
    CHECK(space.reserve(&permSmall, 64u << 10) == kIOReturnSuccess);
    CHECK(space.reserve(&tmpSmall, 64u << 10) == kIOReturnSuccess);
    for (int i = 0; i < 8; ++i) {
        CHECK(space.reserve(&blks[i], 2ull << 20) == kIOReturnSuccess);
        CHECK(blks[i].iova == 0x100200000ull + uint64_t(i) * (2ull << 20));
    }
    /* Free tmpSmall (only 64 KiB — does NOT create a 2 MiB hole): next 2 MiB range lands cleanly
     * after blks[7], while a new 64 KiB range reuses tmpSmall's exact slot! */
    const uint64_t tmpIova = tmpSmall.iova;
    space.release(&tmpSmall);
    GpuRange blkAfter{}, smallReuse{};
    CHECK(space.reserve(&blkAfter, 2ull << 20) == kIOReturnSuccess);
    CHECK(blkAfter.iova == 0x100200000ull + 8ull * (2ull << 20));
    CHECK(space.reserve(&smallReuse, 64u << 10) == kIOReturnSuccess);
    CHECK(smallReuse.iova == tmpIova);

    /* Free blks[2] (creates a real 2 MiB hole), reserve a 4 MiB range (must skip the 2 MiB hole
     * WITHOUT losing first-fit tracking of blks[2]!), then reserve a 2 MiB range -> MUST reuse blks[2]! */
    const uint64_t hole2M = blks[2].iova;
    space.release(&blks[2]);
    GpuRange blk4M{}, blk2MReuse{};
    CHECK(space.reserve(&blk4M, 4ull << 20) == kIOReturnSuccess);
    CHECK(blk4M.iova == 0x100200000ull + 9ull * (2ull << 20));
    CHECK(space.reserve(&blk2MReuse, 2ull << 20) == kIOReturnSuccess);
    CHECK(blk2MReuse.iova == hole2M);

    space.release(&blk2MReuse);
    space.release(&blk4M);
    space.release(&smallReuse);
    space.release(&blkAfter);
    for (int i = 0; i < 8; ++i)
        if (i != 2) space.release(&blks[i]);
    space.release(&permSmall);
    CHECK(space.rangeCount() == 0u && !space.dead());

    /* 3E: Line-crossing (4 GiB boundary) first_gap preservation with stale `at` cursor:
     * r1=[0xFFC10000,0xFFC20000), r2=[0xFFC20000,0xFFC30000), [0xFFE00000,0x100000000) free (2 MiB).
     * reserve(4 MiB) must jump across 4 GiB to 0x100000000 while recording first_gap=0xFFE00000
     * so a subsequent reserve(2 MiB) still reuses 0xFFE00000 first-fit! */
    GpuSpace lineSpace;
    GpuSpaceConfig lineCfg{39, 40, UINT64_C(1) << 39, 0xFFC00000ull, UINT64_C(1) << 39, true};
    uint64_t lineRoot = 0;
    CHECK(lineSpace.prepare(lineCfg, &lineRoot) == kIOReturnSuccess);
    CHECK(lineSpace.attach(bind) == kIOReturnSuccess);
    GpuRange r1{}, r2{}, r4M{}, r2M{};
    CHECK(lineSpace.reserveAt(&r1, 0xFFC10000ull, 0x10000ull) == kIOReturnSuccess);
    CHECK(lineSpace.reserveAt(&r2, 0xFFC20000ull, 0x10000ull) == kIOReturnSuccess);
    CHECK(lineSpace.reserve(&r4M, 4ull << 20) == kIOReturnSuccess);
    CHECK(r4M.iova == 0x100000000ull);
    CHECK(lineSpace.reserve(&r2M, 2ull << 20) == kIOReturnSuccess);
    CHECK(r2M.iova == 0xFFE00000ull);
    lineSpace.release(&r2M);
    lineSpace.release(&r4M);
    lineSpace.release(&r2);
    lineSpace.release(&r1);
    CHECK(lineSpace.rangeCount() == 0u && !lineSpace.dead());
}

/* ---- Group 4: Multi-threaded concurrency stress (ASan/UBSan) ---- */

static void testConcurrentRetinaPinningAndReclaim()
{
    resetHostCalls();
    TestEnv env;
    env.init(7679ull << 20, 1536ull << 20);
    CHECK(gCalls.size() == 5u);

    auto *p1 = new GpuPage{};
    auto *p2 = new GpuPage{};
    GpuConnection *wk = env.device.open(p1, p1, 1930, "WebKit.GPU", false);
    GpuConnection *ws = env.device.open(p2, p2, 105, "WindowServer", true);

    constexpr uint32_t kSurfaces = 48u;
    for (uint32_t i = 0; i < kSurfaces; ++i)
        env.addSurface(5000u + i, 18ull << 20);

    std::atomic<bool> stop{false};

    /* 4 real worker threads + 1 sweeper thread running concurrently with producer/consumer threads! */
    std::vector<std::thread> bg;
    for (size_t w = 1; w <= 4; ++w) {
        A830Call *wc = gCalls[w];
        bg.emplace_back([wc, &stop]() {
            while (!stop.load(std::memory_order_acquire) || wc->pending.load(std::memory_order_acquire)) {
                if (wc->pending.exchange(false, std::memory_order_acq_rel)) wc->fn(wc->p0, nullptr);
                else std::this_thread::yield();
            }
        });
    }
    A830Call *sc = gCalls[0];
    bg.emplace_back([sc, &stop]() {
        while (!stop.load(std::memory_order_acquire) || sc->pending.load(std::memory_order_acquire)) {
            if (sc->pending.exchange(false, std::memory_order_acq_rel)) sc->fn(sc->p0, nullptr);
            else std::this_thread::yield();
        }
    });

    auto clientLoop = [&](GpuConnection *conn, void *task, uint32_t startOffset) {
        for (int round = 0; round < 4; ++round) {
            std::vector<uint64_t> handles;
            handles.reserve(kSurfaces);
            for (uint32_t i = 0; i < kSurfaces; ++i) {
                const uint32_t id = 5000u + ((i + startOffset) % kSurfaces);
                GpuBoCreated bo{};
                CHECK(env.device.createBo(conn, task, {id, 0, GpuBoSurface, 0}, &bo) == kIOReturnSuccess);
                handles.push_back(bo.handle);
            }
            if (round == 2) env.device.tick();
            for (uint64_t h : handles)
                CHECK(env.device.closeHandle(conn, h) == kIOReturnSuccess);
        }
    };

    std::thread tWk(clientLoop, wk, reinterpret_cast<void *>(1), 0u);
    std::thread tWs(clientLoop, ws, reinterpret_cast<void *>(2), 17u);
    tWk.join();
    tWs.join();

    env.device.close(wk);
    env.device.forget(wk);
    env.device.close(ws);
    env.device.forget(ws);

    stop.store(true, std::memory_order_release);
    for (auto &th : bg) th.join();
    drainHostCalls();
    CHECK(env.device.wiredBytes() == 0u);
}

int main()
{
    testSurfaceLruScalingAndRetinaWorkingSet();
    testKernel12GbRetinaWorkingSetAndOrphans();
    testTrueLruAnd8GbPressureReclaim();
    testSmmuGranularityAndReserveHints();
    testConcurrentRetinaPinningAndReclaim();
    resetHostCalls();
    printf("gpu_pin_deep_cut_host: PASS (all 4 groups)\n");
    return 0;
}
