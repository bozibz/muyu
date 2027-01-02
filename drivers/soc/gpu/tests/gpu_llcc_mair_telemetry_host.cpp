// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for Wave Z83 GPU KMD:
//   1. ArmSmmu4KContext MAIR0 = 0x00f4ff44 (AttrIndx 2 = 0xf4 Outer-WB-RWA, Inner-NC) encode & readback
//   2. ArmSmmu4KPaged AttrIndx=2 (SH=2) PTE encoding, 64K contiguous, 2M L2 block, BBM split/promotion, unmap expect
//   3. GpuSpace + GpuDevice WC BO & WC IOSurface muyu-gpu-wc-llcc gating (AttrIndx=2 vs AttrIndx=0 fallback)
//   4. machdep.muyu_gpu_llcc_status formatter & A740_UCHE_CLIENT_PF (0x00e19) fault snapshot formatting
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "ArmSmmu4KContext.h"
#include "ArmSmmu4KPaged.h"
#include "GpuDevice.h"
#include "GpuSpace.h"
#include "MuyuGpuLlcc.h"
#include "MuyuGpuTurnipBridge.h"
#include "NativeAdrenoA740HwInit.h"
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

struct HostMemDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t base_pa = 0;
    std::atomic<uint32_t> refs{1};
    static std::atomic<uint64_t> sNextPa;

    explicit HostMemDesc(size_t bytes) : len(bytes)
    {
        assert(posix_memalign(reinterpret_cast<void **>(&buf), 16384u, bytes) == 0 && buf);
        std::memset(buf, 0, bytes);
        base_pa = sNextPa.fetch_add(((bytes + 0x1fffffull) & ~0x1fffffull) + 0x200000ull, std::memory_order_relaxed);
    }
    ~HostMemDesc() override { free(buf); }
    void retain() override { refs.fetch_add(1, std::memory_order_relaxed); }
    void release() override
    {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
    }
    IOReturn prepare(IODirection) override { return kIOReturnSuccess; }
    IOReturn complete(IODirection) override { return kIOReturnSuccess; }
    void *getBytesNoCopy() override { return buf; }
    size_t getLength() const override { return len; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (offset >= len) return 0;
        const size_t chunk = (len - offset) > 65536u ? 65536u : (len - offset);
        if (length) *length = chunk;
        return base_pa + offset;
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

static int gFails = 0;
#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++gFails; \
    } \
} while (0)

namespace {

constexpr uint64_t kBlockSize = ARM_SMMU_4K_BLOCK_SIZE;
constexpr uint64_t kPageSize = 4096ull;

static unsigned pteAttrIndx(uint64_t desc) { return unsigned((desc >> 2) & 7u); }
static unsigned pteSh(uint64_t desc) { return unsigned((desc >> 8) & 3u); }

/* ---- Test 1: ArmSmmu4KContext MAIR0 = 0x00f4ff44 ---- */
static void testSmmuContextMair0()
{
    ArmSmmu4KConfig lower{39u, 40u, 0x10000000ull, 1u};
    ArmSmmu4KResult resOld{0x10000000ull, UINT64_C(0x0000ff44), 1u, 0u, 1u, 0u};
    ArmSmmu4KResult resNew{0x10000000ull, UINT64_C(0x00f4ff44), 1u, 0u, 1u, 0u};
    ArmSmmu4KResult resBad{0x10000000ull, UINT64_C(0x00000044), 1u, 0u, 1u, 0u};

    ArmSmmu4KContextConfig cfg{};
    cfg.lower = &lower;
    cfg.lower_tables = &resNew;
    cfg.id0 = (UINT32_C(1) << 30);
    cfg.id2 = (2u << 4) | (5u << 8) | (1u << 12); /* OAS=40b, IAS=48b, 4K granule */
    cfg.asid = 2u;
    cfg.coherent_walk = 1u;
    cfg.continue_after_fault = 1u;

    ArmSmmu4KContextImage img{};
    CHECK(ArmSmmu4KEncodeContext(&cfg, &img) == ArmSmmu4KSuccess);
    CHECK(img.mair0 == 0x00f4ff44u);
    CHECK(img.mair1 == 0u);
    CHECK(ArmSmmu4KValidateContextReadback(&cfg, &img) == ArmSmmu4KSuccess);

    /* Legacy r->mair = 0xff44 (ArmSmmu4KLive / ArmSmmu4KBuild) is still accepted and encodes 0x00f4ff44. */
    cfg.lower_tables = &resOld;
    ArmSmmu4KContextImage imgOld{};
    CHECK(ArmSmmu4KEncodeContext(&cfg, &imgOld) == ArmSmmu4KSuccess);
    CHECK(imgOld.mair0 == 0x00f4ff44u);

    /* Stale readback 0x0000ff44 MUST fail validation. */
    ArmSmmu4KContextImage stale = img;
    stale.mair0 = 0x0000ff44u;
    CHECK(ArmSmmu4KValidateContextReadback(&cfg, &stale) == ArmSmmu4KStateMismatch);

    /* Invalid r->mair is still rejected. */
    cfg.lower_tables = &resBad;
    CHECK(ArmSmmu4KEncodeContext(&cfg, &img) == ArmSmmu4KArgument);
}

/* ---- Test 2: ArmSmmu4KPaged AttrIndx=2 (0xf4, SH=2), BBM L2->L3 split & L3->L2 promotion, audit, unmap ---- */
struct FakePagedAlloc {
    uint64_t nextPa = 0x20000000ull;
    unsigned bbmSyncCalls = 0;
    std::map<uint64_t, uint64_t *> rawPages;

    static int alloc(void *cookie, uint64_t *phys, volatile uint64_t **cpu)
    {
        auto *a = static_cast<FakePagedAlloc *>(cookie);
        void *raw = nullptr;
        if (posix_memalign(&raw, 4096, 4096) != 0 || !raw) return 1;
        std::memset(raw, 0, 4096);
        const uint64_t pa = a->nextPa;
        a->nextPa += 4096ull;
        a->rawPages[pa] = static_cast<uint64_t *>(raw);
        *phys = pa;
        *cpu = reinterpret_cast<volatile uint64_t *>(raw);
        return 0;
    }
    static void release(void *cookie, uint64_t phys, volatile uint64_t *)
    {
        auto *a = static_cast<FakePagedAlloc *>(cookie);
        auto it = a->rawPages.find(phys);
        if (it != a->rawPages.end()) {
            free(it->second);
            a->rawPages.erase(it);
        }
    }
    static volatile uint64_t *cpu(void *cookie, uint64_t phys)
    {
        auto *a = static_cast<FakePagedAlloc *>(cookie);
        auto it = a->rawPages.find(phys);
        return it != a->rawPages.end() ? reinterpret_cast<volatile uint64_t *>(it->second) : nullptr;
    }
    static int publish(void *, volatile uint64_t *, size_t) { return 0; }
    static int bbmSync(void *cookie, uint64_t)
    {
        ++static_cast<FakePagedAlloc *>(cookie)->bbmSyncCalls;
        return ArmSmmu4KBbmSyncOk;
    }
    ~FakePagedAlloc()
    {
        for (auto &kv : rawPages) free(kv.second);
    }
};

struct ContigRun {
    uint64_t pa;
    uint64_t bytes;
};
static int runContig(void *cookie, uint64_t off, uint64_t *pa, uint64_t *bytes)
{
    const auto *r = static_cast<const ContigRun *>(cookie);
    if (off >= r->bytes) return 1;
    *pa = r->pa + off;
    *bytes = r->bytes - off;
    return 0;
}

static void testPagedAttrIndx2AndBbm()
{
    FakePagedAlloc alloc;
    ArmSmmu4KPagedSpace sp{};
    ArmSmmu4KPagedConfig cfg{39u, 40u, 0ull, UINT64_C(1) << 39};
    ArmSmmu4KPagedPages pages{&alloc, FakePagedAlloc::alloc, FakePagedAlloc::release,
                              FakePagedAlloc::cpu, FakePagedAlloc::publish, nullptr};
    CHECK(ArmSmmu4KPagedInit(&sp, &cfg, &pages) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedSetBbmSync(&sp, FakePagedAlloc::bbmSync, &alloc);

    const ArmSmmu4KPagedAttrs wcLlccAttrs{ArmSmmu4KRead | ArmSmmu4KWrite, ArmSmmu4KAttrOuterWbInnerNc, 2u};
    const ArmSmmu4KPagedAttrs badShareAttrs{ArmSmmu4KRead | ArmSmmu4KWrite, ArmSmmu4KAttrOuterWbInnerNc, 3u};
    const ArmSmmu4KPagedAttrs badAttrIdx{ArmSmmu4KRead | ArmSmmu4KWrite, 3u, 2u};
    const ArmSmmu4KPagedAttrs ncAttrs{ArmSmmu4KRead | ArmSmmu4KWrite, ArmSmmu4KAttrNormalNc, 2u};

    /* Verify direct leaf/block descriptor encoding. */
    const uint64_t leaf = ArmSmmu4KPagedLeaf(&wcLlccAttrs, 0x80000000ull);
    CHECK((leaf & 3u) == 3u);
    CHECK(pteAttrIndx(leaf) == 2u);
    CHECK(pteSh(leaf) == 2u);
    const uint64_t blk = ArmSmmu4KPagedBlock(&wcLlccAttrs, 0x80000000ull);
    CHECK((blk & 3u) == 1u);
    CHECK(pteAttrIndx(blk) == 2u);
    CHECK(pteSh(blk) == 2u);

    /* Reject SH=3 paired with AttrIndx=2 and out-of-range AttrIndx=3. */
    ArmSmmu4KPagedReservation res{};
    CHECK(ArmSmmu4KPagedReserve(&sp, 8u, &res) == ArmSmmu4KSuccess);
    ContigRun r4k{0x80000000ull, kPageSize};
    ArmSmmu4KPagedRuns runs4k{&r4k, runContig};
    ArmSmmu4KPagedPlan plan{};
    CHECK(ArmSmmu4KPagedMap(&sp, &res, 0x100000000ull, kPageSize, &runs4k, &badShareAttrs, &plan) == ArmSmmu4KBadRange);
    CHECK(ArmSmmu4KPagedMap(&sp, &res, 0x100000000ull, kPageSize, &runs4k, &badAttrIdx, &plan) == ArmSmmu4KBadRange);

    /* Map 64 KiB contiguous L3 range with AttrIndx=2, SH=2. */
    ContigRun r64k{0x80010000ull, 65536ull};
    ArmSmmu4KPagedRuns runs64k{&r64k, runContig};
    CHECK(ArmSmmu4KPagedMap(&sp, &res, 0x100010000ull, 65536ull, &runs64k, &wcLlccAttrs, &plan) == ArmSmmu4KSuccess);
    uint64_t desc = 0;
    CHECK(ArmSmmu4KPagedLookup(&sp, 0x100010000ull, &desc) == ArmSmmu4KSuccess);
    CHECK((desc & 3u) == 3u && (desc & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0u);
    CHECK(pteAttrIndx(desc) == 2u && pteSh(desc) == 2u);

    /* Unmap with mismatched expect (NC instead of Outer-WB) MUST fail without modifying PTE. */
    CHECK(ArmSmmu4KPagedUnmap(&sp, 0x100010000ull, 65536ull, &ncAttrs, nullptr, 0, &plan) == ArmSmmu4KStateMismatch);
    CHECK(ArmSmmu4KPagedLookup(&sp, 0x100010000ull, &desc) == ArmSmmu4KSuccess && pteAttrIndx(desc) == 2u);

    /* Unmap with matching expect succeeds cleanly. */
    CHECK(ArmSmmu4KPagedUnmap(&sp, 0x100010000ull, 65536ull, &wcLlccAttrs, nullptr, 0, &plan) == ArmSmmu4KSuccess);

    /* Map 2 MiB aligned L2 block with AttrIndx=2, SH=2. */
    const uint64_t iova2m = 0x100200000ull;
    ContigRun r2m{0x80200000ull, kBlockSize};
    ArmSmmu4KPagedRuns runs2m{&r2m, runContig};
    CHECK(ArmSmmu4KPagedMap(&sp, &res, iova2m, kBlockSize, &runs2m, &wcLlccAttrs, &plan) == ArmSmmu4KSuccess);
    CHECK(sp.counters.blocks == 1u);
    CHECK(ArmSmmu4KPagedLookup(&sp, iova2m, &desc) == ArmSmmu4KSuccess);
    CHECK((desc & 3u) == 1u && pteAttrIndx(desc) == 2u && pteSh(desc) == 2u);

    /* Partial unmap of 4 KiB splits L2 -> L3 via BBM and preserves AttrIndx=2, SH=2 on all surviving L3 leaves! */
    const unsigned bbmBeforeSplit = alloc.bbmSyncCalls;
    CHECK(ArmSmmu4KPagedUnmap(&sp, iova2m, kPageSize, &wcLlccAttrs, nullptr, 0, &plan) == ArmSmmu4KSuccess);
    CHECK(alloc.bbmSyncCalls == bbmBeforeSplit + 1u);
    CHECK(sp.counters.l2_splits == 1u);
    CHECK(ArmSmmu4KPagedLookup(&sp, iova2m, &desc) == ArmSmmu4KSuccess && desc == 0u);
    CHECK(ArmSmmu4KPagedLookup(&sp, iova2m + kPageSize, &desc) == ArmSmmu4KSuccess);
    CHECK((desc & 3u) == 3u && pteAttrIndx(desc) == 2u && pteSh(desc) == 2u);

    /* Audit surviving [iova2m + 4K, iova2m + 2M) with AttrIndx=2 record. */
    ContigRun rRem{0x80201000ull, kBlockSize - kPageSize};
    ArmSmmu4KPagedRuns runsRem{&rRem, runContig};
    ArmSmmu4KPagedRecord rec{iova2m + kPageSize, kBlockSize - kPageSize, wcLlccAttrs, &runsRem};
    ArmSmmu4KPagedAuditResult ar{};
    CHECK(ArmSmmu4KPagedAudit(&sp, &rec, 1u, &ar) == ArmSmmu4KSuccess && ar.why == ArmSmmu4KPagedAuditOk);

    /* Unmap remainder with capacity=0 (leaving kept-empty L3), then remap 2 MiB -> BBM L3->L2 promotion with AttrIndx=2! */
    CHECK(ArmSmmu4KPagedUnmap(&sp, iova2m + kPageSize, kBlockSize - kPageSize, &wcLlccAttrs, nullptr, 0, &plan) == ArmSmmu4KSuccess);
    const unsigned bbmBeforePromo = alloc.bbmSyncCalls;
    CHECK(ArmSmmu4KPagedMap(&sp, &res, iova2m, kBlockSize, &runs2m, &wcLlccAttrs, &plan) == ArmSmmu4KSuccess);
    CHECK(alloc.bbmSyncCalls == bbmBeforePromo + 1u);
    CHECK(sp.counters.l2_promotions == 1u && sp.counters.blocks == 1u);
    CHECK(ArmSmmu4KPagedLookup(&sp, iova2m, &desc) == ArmSmmu4KSuccess);
    CHECK((desc & 3u) == 1u && pteAttrIndx(desc) == 2u && pteSh(desc) == 2u);

    ArmSmmu4KPagedCancel(&sp, &res);
    CHECK(ArmSmmu4KPagedTeardown(&sp) == ArmSmmu4KSuccess);
}

/* ---- Test 3: GpuSpace + GpuDevice WC BO & WC IOSurface gating ---- */
struct FakeSmmuIo {
    static int r32(void *, size_t, uint32_t *out) { *out = 0u; return 0; }
    static int w32(void *, size_t, uint32_t) { return 0; }
    static int r64(void *, size_t, uint64_t *out) { *out = 0; return 0; }
    static int w64(void *, size_t, uint64_t) { return 0; }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *, unsigned) { return kIOReturnSuccess; }
};

struct FakeSurface {
    HostMemDesc *md = nullptr;
    uint64_t bytes = 0;
};

struct FakeDevEnv {
    std::map<uint32_t, FakeSurface> surfaces;
    static IOReturn acquire(void *) { return kIOReturnSuccess; }
    static void release(void *) {}
    static bool awake(void *) { return true; }
    static void placed(void *) {}
    static bool polled(void *) { return true; }
    static void ringFailed(void *) {}
    static void log(const char *) {}
    static bool lookupSurface(void *, uint32_t id, void **surface, IOMemoryDescriptor **mem,
                              uint64_t *offset, uint64_t *bytes)
    {
        auto it = gInstance->surfaces.find(id);
        if (it == gInstance->surfaces.end()) return false;
        *surface = &it->second;
        *mem = it->second.md;
        *offset = 0;
        *bytes = it->second.bytes;
        return true;
    }
    static void *watchSurface(void *surface) { return surface; }
    static void writtenSurface(void *) {}
    static void doneSurface(void *, void *) {}
    static IOMemoryMap *mapTask(IOMemoryDescriptor *, void *, bool, uint64_t *addr)
    {
        if (addr) *addr = 0x10000000ull;
        return reinterpret_cast<IOMemoryMap *>(1);
    }
    static void unmapTask(IOMemoryMap *) {}
    static void pageDone(void *) {}
    static FakeDevEnv *gInstance;
};
FakeDevEnv *FakeDevEnv::gInstance = nullptr;

static void testGpuSpaceAndResidencyWcLlcc()
{
    /* Policy helper gating truth table (strict opt-in default 0). */
    CHECK(muyuGpuTurnipDefaultWcLlcc(true, false, 0u) == false);  /* default 0 even when scid9Ok */
    CHECK(muyuGpuTurnipDefaultWcLlcc(true, false, 1u) == false);  /* ignore unpassed arg */
    CHECK(muyuGpuTurnipDefaultWcLlcc(true, true, 1u) == true);    /* explicit opt-in =1 */
    CHECK(muyuGpuTurnipDefaultWcLlcc(true, true, 0u) == false);   /* explicit =0 */
    CHECK(muyuGpuTurnipDefaultWcLlcc(false, false, 1u) == false); /* never on without scid9Ok */
    CHECK(muyuGpuTurnipDefaultWcLlcc(false, true, 1u) == false);

    /* GpuSpace + GpuDevice live PTE verification. */
    ArmSmmu4KIo io{nullptr, 0x40000u, FakeSmmuIo::r32, FakeSmmuIo::r64, FakeSmmuIo::w32, FakeSmmuIo::w64, FakeSmmuIo::bar};
    GpuSpace space;
    GpuSpaceConfig sc{39u, 40u, UINT64_C(1) << 39, UINT64_C(1) << 32, UINT64_C(1) << 39, true};
    uint64_t root = 0;
    CHECK(space.prepare(sc, &root) == kIOReturnSuccess);
    GpuSmmuBinding bind{{nullptr, &io, FakeSmmuIo::verify, FakeSmmuIo::fault}, 0u, 2u, 0x20000u};
    CHECK(space.attach(bind) == kIOReturnSuccess);

    /* Direct GpuSpace::map checks: kernel NC (llcc=false) stays AttrIndx=0 even when wcLlcc=true. */
    space.setWcLlcc(true);
    CHECK(space.wcLlcc());
    GpuMemory kmem;
    GpuRange krange{};
    CHECK(kmem.allocate(GpuPageSize, 40u, true) == kIOReturnSuccess);
    CHECK(space.reserve(&krange, GpuPageSize) == kIOReturnSuccess);
    CHECK(space.map(&krange, kmem, {ArmSmmu4KRead | ArmSmmu4KWrite, false /*cached*/, false /*llcc*/}) == kIOReturnSuccess);
    uint64_t pte = 0;
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), krange.iova, &pte) == ArmSmmu4KSuccess);
    CHECK(pteAttrIndx(pte) == 0u && pteSh(pte) == 2u);
    space.release(&krange);
    kmem.release();

    /* Wire a minimal GpuDevice with NativeAdrenoRing stub to test createBo() + importSurface() pin(). */
    alignas(4096) static uint8_t ringBuf[32768] = {};
    alignas(4096) static uint8_t memptrsBuf[4096] = {};
    NativeAdrenoRingIo rio{};
    rio.write32 = [](void *, uint32_t, uint32_t) -> int { return 0; };
    rio.read32 = [](void *, uint32_t, uint32_t *v) -> int { *v = 0; return 0; };
    rio.barrier = [](void *) -> int { return 0; };
    NativeAdrenoRingCache rcache{};
    rcache.publish = [](void *, const volatile uint32_t *, size_t) -> int { return 0; };
    rcache.acquire = [](void *, volatile uint32_t *, size_t) -> int { return 0; };
    NativeAdrenoRing ring;
    CHECK(ring.attach(&rio, &rcache, ringBuf, sizeof(ringBuf), 0x200000ull,
                      memptrsBuf, sizeof(memptrsBuf), 0x300000ull) == kIOReturnSuccess);

    FakeDevEnv env;
    FakeDevEnv::gInstance = &env;
    GpuDevice dev;
    GpuDeviceConfig dcfg{};
    dcfg.ring = &ring;
    dcfg.space = &space;
    dcfg.output_bits = 40u;
    dcfg.render_reserve = UINT64_C(64) << 20;
    dcfg.surface_coherent = false; /* WC IOSurface path */
    dcfg.info = muyuGpuBuildA735Info({true, true, false, UINT64_C(8) << 30});
    dcfg.services = {
        &env, FakeDevEnv::acquire, FakeDevEnv::release, FakeDevEnv::awake, FakeDevEnv::placed,
        FakeDevEnv::polled, FakeDevEnv::ringFailed, FakeDevEnv::log,
        FakeDevEnv::lookupSurface, FakeDevEnv::watchSurface, FakeDevEnv::writtenSurface,
        FakeDevEnv::doneSurface, FakeDevEnv::mapTask, FakeDevEnv::unmapTask, FakeDevEnv::pageDone
    };
    CHECK(dev.start(dcfg) == kIOReturnSuccess);

    GpuPage page{};
    GpuConnection *conn = dev.open(&page, nullptr, 42, "test", true);
    CHECK(conn != nullptr);

    /* 1. WC BO with space.wcLlcc() == true -> AttrIndx=2 (0xf4), SH=2! */
    GpuBoCreate wcReq{};
    wcReq.source = GpuBoNew;
    wcReq.bytes = 16384u;
    wcReq.flags = 0u; /* non-cached WC BO */
    GpuBoCreated wcOut{};
    CHECK(dev.createBo(conn, nullptr, wcReq, &wcOut) == kIOReturnSuccess);
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), wcOut.iova, &pte) == ArmSmmu4KSuccess);
    CHECK(pteAttrIndx(pte) == 2u && pteSh(pte) == 2u);

    /* 2. Coherent cached BO stays AttrIndx=1 (0xff), SH=3! */
    GpuBoCreate wbReq{};
    wbReq.source = GpuBoNew;
    wbReq.bytes = 16384u;
    wbReq.flags = GpuBoCached;
    GpuBoCreated wbOut{};
    CHECK(dev.createBo(conn, nullptr, wbReq, &wbOut) == kIOReturnSuccess);
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), wbOut.iova, &pte) == ArmSmmu4KSuccess);
    CHECK(pteAttrIndx(pte) == 1u && pteSh(pte) == 3u);

    /* 3. WC IOSurface with space.wcLlcc() == true -> AttrIndx=2 (0xf4), SH=2! */
    auto *surfMem1 = new HostMemDesc(16384u);
    env.surfaces[101u] = {surfMem1, 16384u};
    GpuBoCreate sReq1{};
    sReq1.source = GpuBoSurface;
    sReq1.object = 101u;
    GpuBoCreated sOut1{};
    CHECK(dev.createBo(conn, nullptr, sReq1, &sOut1) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), sOut1.iova, &pte) == ArmSmmu4KSuccess);
    CHECK(pteAttrIndx(pte) == 2u && pteSh(pte) == 2u);

    /* 4. Default/off: space.setWcLlcc(false) (default / muyu-gpu-wc-llcc=0) -> WC BO & WC IOSurface use AttrIndx=0 (0x44), SH=2! */
    space.setWcLlcc(false);
    GpuBoCreated wcOffOut{};
    CHECK(dev.createBo(conn, nullptr, wcReq, &wcOffOut) == kIOReturnSuccess);
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), wcOffOut.iova, &pte) == ArmSmmu4KSuccess);
    CHECK(pteAttrIndx(pte) == 0u && pteSh(pte) == 2u);

    auto *surfMem2 = new HostMemDesc(16384u);
    env.surfaces[102u] = {surfMem2, 16384u};
    GpuBoCreate sReq2{};
    sReq2.source = GpuBoSurface;
    sReq2.object = 102u;
    GpuBoCreated sOut2{};
    CHECK(dev.createBo(conn, nullptr, sReq2, &sOut2) == kIOReturnSuccess);
    drainHostCalls();
    CHECK(ArmSmmu4KPagedLookup(&space.pagedSpace(), sOut2.iova, &pte) == ArmSmmu4KSuccess);
    CHECK(pteAttrIndx(pte) == 0u && pteSh(pte) == 2u);

    /* Clean close & teardown (also verifies unmap of AttrIndx=2 BOs/surfaces after wcLlcc flipped!). */
    dev.close(conn);
    dev.forget(conn);
    dev.tick();
    drainHostCalls();
    surfMem1->release();
    surfMem2->release();
    resetHostCalls();
    FakeDevEnv::gInstance = nullptr;
}

/* ---- Test 4: machdep.muyu_gpu_llcc_status & A740_UCHE_CLIENT_PF (0x00e19) fault logging ---- */
static void testLlccStatusAndUcheClientPf()
{
    CHECK(A740_UCHE_CLIENT_PF == 0x00e19u);

    /* A. Mode 0 (disabled): active_scids=none, scid9Ok=0, gbifOk=0, wc_llcc=0. */
    uint32_t wordsOff[16] = {};
    MuyuGpuLlccStatusSnapshot snap{};
    muyuGpuLlccSnapshotFromWords(wordsOff, false, &snap);
    char buf[256] = {};
    size_t n = muyuGpuFormatLlccStatus(snap, buf, sizeof buf);
    CHECK(n > 0u && n < sizeof buf && buf[n] == '\0');
    CHECK(std::strcmp(buf, "mode=0 banks=0 scid9Ok=0 gbifOk=0 wc_llcc=0 active_scids=none attr_ok=0 wr_ok=0 cntl0=0x0 cntl1=0x0") == 0);

    /* B. Mode 3 live hardware telemetry (all 5 active SCIDs + GBIF_SCACHE + wc_llcc=1). */
    muyu_gpu_llcc::Telemetry tel{};
    tel.mode = 3u;
    tel.numBanks = 4u;
    tel.attrReadbackOk = true;
    tel.wrReadbackOk = true;
    tel.scid1Ok = true;
    tel.scid9Ok = true;
    tel.scid11Ok = true;
    tel.scid18Ok = true;
    tel.scid31Ok = true;
    tel.gbifOk = true;
    tel.gbifCntl0Rb = muyu_gpu_llcc::kGbifScacheCntl0Gpu;
    tel.gbifCntl1Rb = muyu_gpu_llcc::kGbifScacheCntl1Gpu;
    volatile uint32_t vwords[16] = {};
    muyu_gpu_llcc::exportTelemetryWords(tel, vwords);
    uint32_t words[16] = {};
    for (unsigned i = 0; i < 16u; ++i) words[i] = vwords[i];
    muyuGpuLlccSnapshotFromWords(words, true, &snap);
    n = muyuGpuFormatLlccStatus(snap, buf, sizeof buf);
    CHECK(std::strcmp(buf, "mode=3 banks=4 scid9Ok=1 gbifOk=1 wc_llcc=1 active_scids=1,9,11,18,31 attr_ok=1 wr_ok=1 cntl0=0x2500 cntl1=0x1294a529") == 0);

    /* C. Partial SCIDs (e.g. TZ rejected SCID 18/31, SCID 9 & GBIF live). */
    tel.scid18Ok = false;
    tel.scid31Ok = false;
    muyu_gpu_llcc::exportTelemetryWords(tel, vwords);
    for (unsigned i = 0; i < 16u; ++i) words[i] = vwords[i];
    muyuGpuLlccSnapshotFromWords(words, false, &snap);
    n = muyuGpuFormatLlccStatus(snap, buf, sizeof buf);
    CHECK(std::strcmp(buf, "mode=3 banks=4 scid9Ok=1 gbifOk=1 wc_llcc=0 active_scids=1,9,11 attr_ok=1 wr_ok=1 cntl0=0x2500 cntl1=0x1294a529") == 0);

    /* D. Buffer truncation safety. */
    CHECK(muyuGpuFormatLlccStatus(snap, nullptr, 64u) == 0u);
    char tiny[1] = {'Q'};
    CHECK(muyuGpuFormatLlccStatus(snap, tiny, 0u) == 0u && tiny[0] == 'Q');
    CHECK(muyuGpuFormatLlccStatus(snap, tiny, 1u) == 0u && tiny[0] == '\0');
    for (size_t cap : {2u, 16u, 48u, 96u, 128u}) {
        std::vector<char> b(cap, 'X');
        const size_t len = muyuGpuFormatLlccStatus(snap, b.data(), b.size());
        CHECK(len < cap && b[len] == '\0' && std::strlen(b.data()) == len);
    }

    /* E. Last CP fault snapshot with A740_UCHE_CLIENT_PF (masked to 0x7f). */
    MuyuGpuLastFaultStore store{};
    MuyuGpuLastFaultSnapshot ev{};
    ev.irq_status = 0x200u;
    ev.cpi = 0x2001u;
    ev.rbbm = 0x80000001u;
    ev.uche_pf_valid = 1u;
    ev.uche_client_pf = 0x80u | 0x3bu; /* bit 7 must be masked off to 0x3b */
    store.record(ev);
    MuyuGpuLastFaultSnapshot rd{};
    store.read(&rd);
    n = muyuGpuFormatLastFault(rd, buf, sizeof buf);
    CHECK(n > 0u && std::strstr(buf, " uche_pf=0x3b") != nullptr);
    /* Legacy snapshot with uche_pf_valid=0 omits uche_pf. */
    rd.uche_pf_valid = 0u;
    n = muyuGpuFormatLastFault(rd, buf, sizeof buf);
    CHECK(n > 0u && std::strstr(buf, "uche_pf=") == nullptr);
}

}  // namespace

int main()
{
    testSmmuContextMair0();
    testPagedAttrIndx2AndBbm();
    testGpuSpaceAndResidencyWcLlcc();
    testLlccStatusAndUcheClientPf();
    if (gFails) {
        std::fprintf(stderr, "gpu_llcc_mair_telemetry_host: %d failure(s)\n", gFails);
        return 1;
    }
    std::printf("gpu_llcc_mair_telemetry_host: PASS (all 4 groups)\n");
    return 0;
}
