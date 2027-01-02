// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for Track D:
//   1. OpenGL-over-Metal KMD Broker (NativeAdrenoGlBroker.h, UniXNU/Adreno740 PR #36 cecd849, MIT)
//   2. Per-Surface Scanout Fence Sync (NativeAdrenoScanoutSync.h, NativeAdrenoGlobalImportIndex.h,
//      NativeScanoutClaims.h, and end-to-end NativeAdrenoSubmit::surfaceFenceProgress + NativeAdrenoVm)
#include "AdrenoPM4.h"
#include "MuyuGpuScanoutSync.h"
#include "MuyuGpuUbwc.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoGlBroker.h"
#include "NativeAdrenoGlobalImportIndex.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoPreempt.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoScanoutSync.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoVm.h"
#include "NativeScanoutClaims.h"
#include <sys/resource_private.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

static int gFails = 0;
static int gChecks = 0;
#define CHECK(expr) do { \
    ++gChecks; \
    if (!(expr)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++gFails; \
    } \
} while (0)

// ---- Host stubs matching NativeAdrenoVm / Submit / UserClient ----

extern "C" {
volatile uint32_t native_adreno_trace_stage = 0;
volatile uint32_t native_adreno_import_stage = 0;
int proc_selfpid(void) { return 4242; }
void proc_selfname(char *buf, int len) {
    if (buf && len > 0) std::snprintf(buf, size_t(len), "host-test");
}
int task_get_gpu_role(void *) { return 0; }
boolean_t PE_parse_boot_argn(const char *, void *, int) { return 0; }
bool native_adreno_status_page_ready(void) { return false; }
uint64_t native_adreno_now_us(void) { return 1000; }
void native_gpu_dcvs_note_submit(uint32_t) {}
void native_gpu_dcvs_note_retire(uint32_t) {}
void native_gpu_dcvs(void) {}
void native_gpu_trace_record(uint32_t, int32_t, uint64_t, uint32_t) {}
NativeAdrenoGpuContext *NativeAdrenoGpuContextObject() { return nullptr; }
void native_adreno_dpu_note_pa(uint64_t) {}
bool native_adreno_dpu_pa_seen(uint64_t) { return false; }
IOReturn native_adreno_ubwc_register_companion(uint64_t, void *, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) {
    return kIOReturnSuccess;
}
IOReturn native_adreno_ubwc_register_inplace(uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) {
    return kIOReturnSuccess;
}
void native_adreno_ubwc_forget_pa(uint64_t) {}
bool native_adreno_ubwc_lookup(uint64_t, struct MuyuGpuUbwcQuery *) { return false; }
}

void NativeAdrenoNotePhase(unsigned, size_t) {}
IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t, NativeAdrenoCacheOperation) { return kIOReturnSuccess; }
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *, size_t, uint32_t *reset) {
    if (reset) *reset = 0;
    return kIOReturnSuccess;
}
bool NativeAdrenoQueryPageCacheAttr(uint64_t, unsigned int *attr_out) {
    if (attr_out) *attr_out = 0x2u;
    return true;
}
IOReturn NativeAdrenoBindSmmuVisibility(NativeAdrenoTablePages *, ArmSmmu4KLiveVisibility *) {
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoGpuContext::endFault(uint32_t *) { return kIOReturnSuccess; }
IOReturn NativeAdrenoTimer::read(uint64_t *out) const { if (out) *out = 0; return kIOReturnSuccess; }
IOReturn NativeAdrenoMemory::makeWriteCombined() { write_combined_ = true; return kIOReturnSuccess; }
IOReturn NativeAdrenoMemory::allocate(size_t bytes, unsigned, bool, size_t) {
    return allocateSystem(bytes, 36, bytes, false, nullptr);
}
bool NativeAdrenoTablePages::overlaps(uint64_t, uint64_t) const { return false; }

struct FakeMemState {
    uint64_t addr = 0;
    size_t bytes = 0;
    bool imported = false;
    std::vector<NativeAdrenoPhysicalSpan> spans;
};

static std::unordered_map<const NativeAdrenoMemory *, std::unique_ptr<FakeMemState>> gMem;
static uint64_t gNextPhys = 0x80000000ull;
static std::vector<NativeAdrenoPhysicalSpan> gNextImportSpans;

bool NativeAdrenoMemory::memoryPressure() { return false; }
bool NativeAdrenoMemory::ownsAnyPage(const NativeAdrenoPhysicalSpan *, size_t) { return false; }
IOReturn NativeAdrenoMemory::prepareSystem(size_t, bool, NativeAdrenoSystemPages *out) {
    if (out) *out = {};
    return kIOReturnSuccess;
}
void NativeAdrenoMemory::discardSystem(NativeAdrenoSystemPages *p) { if (p) *p = {}; }
IOReturn NativeAdrenoMemory::prepareImported(void *, uint64_t, size_t, unsigned, size_t, NativeAdrenoImportedPages *out) {
    if (out) *out = {};
    return kIOReturnSuccess;
}
void NativeAdrenoMemory::discardImported(NativeAdrenoImportedPages *p) { if (p) *p = {}; }

IOReturn NativeAdrenoMemory::allocateSystem(size_t bytes, unsigned, size_t, bool write_combined, NativeAdrenoSystemPages *) {
    if (!bytes || (bytes & 4095u)) return kIOReturnBadArgument;
    auto st = std::make_unique<FakeMemState>();
    st->bytes = bytes;
    st->spans.push_back({0, gNextPhys, bytes});
    gNextPhys += ((bytes + 4095ull) & ~4095ull);
    mapping_ = std::calloc(1, bytes);
    if (!mapping_) return kIOReturnNoMemory;
    FakeMemState *raw = st.get();
    gMem[this] = std::move(st);
    descriptor_ = reinterpret_cast<IOBufferMemoryDescriptor *>(0x1);
    bytes_ = bytes;
    span_count_ = raw->spans.size();
    spans_ = raw->spans.data();
    write_combined_ = write_combined;
    system_ = true;
    prepared_ = true;
    owned_ = true;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::importTask(void *, uint64_t address, size_t bytes, unsigned, size_t, NativeAdrenoImportedPages *) {
    if (!bytes || (bytes & 4095u)) return kIOReturnBadArgument;
    auto st = std::make_unique<FakeMemState>();
    st->addr = address;
    st->bytes = bytes;
    st->imported = true;
    if (!gNextImportSpans.empty()) {
        st->spans = gNextImportSpans;
        gNextImportSpans.clear();
    } else {
        st->spans.push_back({0, gNextPhys, bytes});
        gNextPhys += ((bytes + 4095ull) & ~4095ull);
    }
    FakeMemState *raw = st.get();
    gMem[this] = std::move(st);
    imported_ = reinterpret_cast<IOMemoryDescriptor *>(0x1);
    bytes_ = bytes;
    span_count_ = raw->spans.size();
    spans_ = raw->spans.data();
    prepared_ = true;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::release() {
    if (device_references_) return kIOReturnBusy;
    if (mapping_) {
        std::free(mapping_);
        mapping_ = nullptr;
    }
    gMem.erase(this);
    descriptor_ = nullptr;
    imported_ = nullptr;
    spans_ = nullptr;
    bytes_ = 0;
    span_count_ = 0;
    prepared_ = false;
    system_ = false;
    owned_ = false;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMemory::releaseSystemInto(NativeAdrenoSystemPages *) { return release(); }
IOReturn NativeAdrenoMemory::releaseImportedInto(NativeAdrenoImportedPages *) { return release(); }
IOReturn NativeAdrenoMemory::holdForDevice() { ++device_references_; return kIOReturnSuccess; }
IOReturn NativeAdrenoMemory::retireAfterQuiescence() {
    if (!device_references_) return kIOReturnInternalError;
    --device_references_;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::publishForDevice(size_t, size_t, bool, bool, unsigned) { return kIOReturnSuccess; }
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t, size_t, unsigned) { return kIOReturnSuccess; }

extern "C" {
ArmSmmu4KStatus ArmSmmu4KObserveStreams(const ArmSmmu4KIo *, const ArmSmmu4KStreamState *,
                                        const ArmSmmu4KContextConfig *, ArmSmmu4KStreamResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KObserveOwnedStreams(const ArmSmmu4KIo *, const ArmSmmu4KStreamState *,
                                             const ArmSmmu4KContextConfig *, ArmSmmu4KStreamResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KFaultStreams(const ArmSmmu4KIo *, ArmSmmu4KStreamState *, ArmSmmu4KStreamResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KLiveAuditContext(const ArmSmmu4KContextConfig *, const ArmSmmu4KLiveRegion *,
                                          const ArmSmmu4KLiveRegion *, ArmSmmu4KLiveResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KLiveMapContextBatchExclusive(const ArmSmmu4KIo *, unsigned, const ArmSmmu4KContextConfig *,
                                                     const ArmSmmu4KLiveRegion *, const ArmSmmu4KLiveRegion *,
                                                     unsigned, const ArmSmmu4KLiveVisibility *,
                                                     const ArmSmmu4KRange *, size_t, unsigned, ArmSmmu4KLiveResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KLiveUpdateContextBatch(const ArmSmmu4KIo *, unsigned, const ArmSmmu4KContextConfig *,
                                                const ArmSmmu4KLiveRegion *, const ArmSmmu4KLiveRegion *,
                                                unsigned, const ArmSmmu4KLiveVisibility *,
                                                const ArmSmmu4KRange *, size_t, unsigned, unsigned,
                                                ArmSmmu4KLiveResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KSyncContextTlb(const ArmSmmu4KIo *, uint64_t, unsigned, unsigned,
                                        unsigned, ArmSmmu4KProgramResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KSyncContextTlbPages(const ArmSmmu4KIo *, uint64_t, unsigned,
                                             const ArmSmmu4KRange *, size_t, unsigned, ArmSmmu4KProgramResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KInvalidateAllOwnedContext(const ArmSmmu4KIo *, unsigned, const ArmSmmu4KContextConfig *,
                                                   unsigned, ArmSmmu4KProgramResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    return ArmSmmu4KSuccess;
}
}

struct FakeTableStore {
    std::unordered_map<uint64_t, uint64_t *> pages;
    static int allocFn(void *ctx, uint64_t *phys, volatile uint64_t **map) {
        auto *s = static_cast<FakeTableStore *>(ctx);
        *phys = 0x40000000ull + s->pages.size() * 4096ull;
        auto *p = static_cast<uint64_t *>(std::calloc(512, sizeof(uint64_t)));
        s->pages[*phys] = p;
        *map = p;
        return 0;
    }
    static volatile uint64_t *findFn(void *ctx, uint64_t phys) {
        auto *s = static_cast<FakeTableStore *>(ctx);
        auto it = s->pages.find(phys);
        return it == s->pages.end() ? nullptr : it->second;
    }
    static int overlapsFn(void *, uint64_t, uint64_t) { return 0; }
    ~FakeTableStore() {
        for (auto &kv : pages) std::free(kv.second);
    }
};

static FakeTableStore *gActiveTableStore = nullptr;
int NativeAdrenoTablePages::allocatePage(void *ctx, uint64_t *phys, volatile uint64_t **map) {
    return FakeTableStore::allocFn(ctx, phys, map);
}
volatile uint64_t *NativeAdrenoTablePages::findPage(void *ctx, uint64_t phys) {
    return FakeTableStore::findFn(ctx, phys);
}
int NativeAdrenoTablePages::overlapsPages(void *ctx, uint64_t p, uint64_t b) {
    return FakeTableStore::overlapsFn(ctx, p, b);
}
IOReturn NativeAdrenoTablePages::begin(unsigned output_bits, size_t backing_byte_budget) {
    backing_page_bytes_ = 4096;
    backing_budget_ = backing_byte_budget;
    limit_ = 1ull << output_bits;
    provider_ = {gActiveTableStore, allocatePage, findPage, overlapsPages};
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoTablePages::release() {
    limit_ = 0;
    return kIOReturnSuccess;
}

struct FakeRingHw {
    uint32_t wptr0 = 0;
    uint32_t rptr0 = 0;
    uint8_t *ring0_buf = nullptr;
    uint32_t *fence0 = nullptr;

    static int rd32(void *ctx, uint32_t reg, uint32_t *out) {
        auto *h = static_cast<FakeRingHw *>(ctx);
        *out = (reg == 0x0802u || reg == 0x0806u) ? (h ? h->rptr0 : 0) : 0;
        return 0;
    }
    static int wr32(void *ctx, uint32_t reg, uint32_t val) {
        auto *h = static_cast<FakeRingHw *>(ctx);
        if (reg == 0x0803u || reg == 0x0807u) h->wptr0 = val;
        return 0;
    }
    static int bar(void *) { return 0; }
    static int cachePublish(void *, const volatile uint32_t *, size_t) { return 0; }
    static int cacheAcquire(void *, volatile uint32_t *, size_t) { return 0; }
    static uint64_t nowUs(void *) {
        static uint64_t t = 1000;
        t += 10;
        return t;
    }
    static int idleFn(void *) { return 0; }
};

struct EnvFixture {
    FakeTableStore tstore;
    NativeAdrenoTablePages table_pages{};
    ArmSmmu4KConfig arena_cfg{};
    ArmSmmu4KContextConfig cfg{};
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KLiveArena lower_arena{};
    ArmSmmu4KLiveState lower_state{};
    ArmSmmu4KIo smmu_io{};
    NativeAdrenoVm vm;
    FakeRingHw hw;
    NativeAdrenoRing ring0;
    NativeAdrenoSubmit submit;
    NativeAdrenoRingIo rio{};
    NativeAdrenoRingCache rcache{};
    NativeAdrenoRingClock rclock{};
    bool attached = false;

    bool init() {
        gActiveTableStore = &tstore;
        if (table_pages.begin(36) != kIOReturnSuccess) return false;
        uint64_t root_phys = 0;
        volatile uint64_t *root_map = nullptr;
        FakeTableStore::allocFn(&tstore, &root_phys, &root_map);
        arena_cfg = {};
        arena_cfg.input_bits = 36;
        arena_cfg.output_bits = 36;
        arena_cfg.table_physical = root_phys;
        lower_state = {};
        lower_state.prepared = 1;
        cfg = {};
        cfg.lower = &arena_cfg;
        cfg.lower_tables = &lower_state.tables;
        cfg.asid = 1;
        streams = {};
        streams.bank = 0;
        lower_arena = {};
        lower_arena.config = arena_cfg;
        lower_arena.iova = 0x100000ull;
        lower_arena.bytes = 0x100000000ull;
        lower_arena.pages = table_pages.provider();
        smmu_io = {};
        smmu_io.register_bytes = 0x100000;

        vm.setGlobalImportIndex(submit.globalImportIndex());
        NativeAdrenoVmRegion lower_reg{&table_pages, &lower_arena, &lower_state};
        if (vm.attach(&smmu_io, &cfg, &streams, &lower_reg, nullptr, 64, 100) != kIOReturnSuccess)
            return false;

        hw.ring0_buf = static_cast<uint8_t *>(std::calloc(1, 8192));
        hw.fence0 = static_cast<uint32_t *>(std::calloc(1, 4096));
        rio = {&hw, FakeRingHw::wr32, FakeRingHw::rd32, FakeRingHw::bar, nullptr, nullptr};
        rcache = {&hw, FakeRingHw::cachePublish, FakeRingHw::cacheAcquire};
        rclock = {&hw, FakeRingHw::nowUs, FakeRingHw::idleFn};

        if (ring0.attach(&rio, &rcache, hw.ring0_buf, 8192, 0x200000ull, hw.fence0, 4096, 0x300000ull) != kIOReturnSuccess)
            return false;
        if (submit.attach(&vm, &ring0) != kIOReturnSuccess)
            return false;
        attached = true;
        return true;
    }

    ~EnvFixture() {
        if (attached) {
            hw.fence0[1] = ring0.lastSubmitted();
            (void)submit.retireCompleted();
            (void)submit.detach();
            (void)ring0.detach();
            (void)vm.detach();
        }
        std::free(hw.ring0_buf);
        std::free(hw.fence0);
    }
};

// =========================================================================
// 1. OpenGL-over-Metal KMD Broker Tests (NativeAdrenoGlBroker.h)
// =========================================================================

struct FakeSurfaceObj {
    uint32_t id = 0;
    int refs = 0;
    void retain() { ++refs; }
    void release() {
        CHECK(refs > 0);
        --refs;
    }
};

static void testGlBrokerLifecycleAndCaps() {
    using Table = native_adreno_gl::SurfaceTable<uint64_t, FakeSurfaceObj>;
    Table tbl;
    tbl.reset();

    const uint64_t taskA = 0x1001;
    const uint64_t taskB = 0x2002;
    const void *brokerA1 = reinterpret_cast<const void *>(0xA001);
    const void *brokerA2 = reinterpret_cast<const void *>(0xA002);
    const void *brokerB1 = reinterpret_cast<const void *>(0xB001);

    // Verify exact ABI match with NMV2GLDrawable (NativeAdrenoMetalV2.mm) & IOAccelSurface.
    CHECK(NativeAdrenoGlSurfaceOpenType0 == 0u);
    CHECK(NativeAdrenoGlSurfaceOpenType2 == 0x20u);
    CHECK(NativeAdrenoGlSelGetState == 2u);
    CHECK(NativeAdrenoGlSelSetShapeBacking == 6u);
    CHECK(NativeAdrenoGlSelSetIdMode == 7u);
    CHECK(NativeAdrenoGlSelSetScale == 8u);
    CHECK(NativeAdrenoGlSelSetShape == 9u);
    CHECK(NativeAdrenoGlSelFlush == 10u);
    CHECK(NativeAdrenoGlSelControl == 16u);
    CHECK(NativeAdrenoGlSelSetShapeBackingLen == 17u);
    CHECK(NativeAdrenoGlSelBrokerQuery == 20u);
    CHECK(NativeAdrenoGlSelBrokerRegPorts == 21u);
    CHECK(NativeAdrenoGlSelBrokerUnreg == 22u);
    CHECK(NativeAdrenoGlControlGetIOSurfacePort == 0x14u);

    FakeSurfaceObj objA0{10, 0}, objA1{11, 0}, objA2{12, 0}, objA3{13, 0};
    FakeSurfaceObj objB0{20, 0}, objB1{21, 0};

    // (a) SetIdMode rejects sid=0, binds sid=77, updates flags in place, SetShape sets bounds.
    uint32_t accelSid = 0;
    CHECK(tbl.setIdMode(taskA, 0, 0x10, accelSid) == 1);
    CHECK(tbl.setIdMode(taskA, 77, 0x1234, accelSid) == 0);
    CHECK(accelSid == 77);
    CHECK(tbl.setBounds(taskA, accelSid, 1280, 720));
    CHECK(tbl.setBounds(taskA, accelSid, 0, -5)); // non-positive ignored
    uint32_t qw = 0, qh = 0;
    uint64_t qm = 0;
    CHECK(tbl.query(taskA, 77, qw, qh, qm));
    CHECK(qw == 1280 && qh == 720 && qm == 0x1234);

    // Before broker registers ports, Control(0x14, 0/1) returns nullptr.
    CHECK(tbl.lookupBufObj(taskA, accelSid, 0) == nullptr);
    CHECK(tbl.lookupBufObj(taskA, accelSid, 1) == nullptr);
    CHECK(tbl.lookupBufObj(taskA, accelSid, 2) == nullptr);

    // (b) NMV2GLDrawable BrokerRegPorts (selector 21) registers objA0/objA1 atomically.
    uint64_t gen1 = 0;
    FakeSurfaceObj *oldObjs[2]{};
    bool brokerUsedA1 = false;
    objA0.retain();
    objA1.retain();
    CHECK(tbl.registerPorts(taskA, brokerA1, 77, &objA0, &objA1, 0x55AAULL, gen1, oldObjs, brokerUsedA1));
    CHECK(gen1 == 1 && brokerUsedA1 && !oldObjs[0] && !oldObjs[1]);
    CHECK(tbl.query(taskA, 77, qw, qh, qm));
    CHECK(qw == 1280 && qh == 720 && qm == 0x55AAULL);
    CHECK(tbl.lookupBufObj(taskA, accelSid, 0) == &objA0);
    CHECK(tbl.lookupBufObj(taskA, accelSid, 1) == &objA1);
    CHECK(tbl.lookupBufObj(taskA, accelSid, 2) == nullptr);

    // (c) Task isolation: taskB with the exact same sid=77 gets its own isolated entry.
    uint64_t genB1 = 0;
    bool brokerUsedB1 = false;
    objB0.retain();
    objB1.retain();
    CHECK(tbl.registerPorts(taskB, brokerB1, 77, &objB0, &objB1, 0x7777ULL, genB1, oldObjs, brokerUsedB1));
    CHECK(genB1 == 2 && !oldObjs[0] && !oldObjs[1]);
    CHECK(tbl.lookupBufObj(taskA, 77, 0) == &objA0);
    CHECK(tbl.lookupBufObj(taskB, 77, 0) == &objB0);

    // (d) Atomic replacement (resize): returns old objects to release unlocked, bumps gen.
    uint64_t gen2 = 0;
    objA2.retain();
    objA3.retain();
    CHECK(tbl.registerPorts(taskA, brokerA2, 77, &objA2, &objA3, 0x66BBULL, gen2, oldObjs, brokerUsedA1));
    CHECK(gen2 == 3 && oldObjs[0] == &objA0 && oldObjs[1] == &objA1);
    oldObjs[0]->release();
    oldObjs[1]->release();
    CHECK(objA0.refs == 0 && objA1.refs == 0);
    CHECK(tbl.lookupBufObj(taskA, 77, 0) == &objA2);
    CHECK(tbl.lookupBufObj(taskA, 77, 1) == &objA3);

    // (e) Stale generation unregister (selector 22) is a safe no-op.
    FakeSurfaceObj *drop[2]{};
    tbl.unregisterPorts(taskA, 77, gen1, drop);
    CHECK(!drop[0] && !drop[1]);
    CHECK(tbl.lookupBufObj(taskA, 77, 0) == &objA2);

    // Matching generation unregister drops refs, keeps entry alive while accelRefs > 0.
    tbl.unregisterPorts(taskA, 77, gen2, drop);
    CHECK(drop[0] == &objA2 && drop[1] == &objA3);
    drop[0]->release();
    drop[1]->release();
    CHECK(objA2.refs == 0 && objA3.refs == 0);
    CHECK(tbl.lookupBufObj(taskA, 77, 0) == nullptr);
    CHECK(tbl.query(taskA, 77, qw, qh, qm));
    CHECK(qw == 1280 && qh == 720 && qm == 0x1234);

    // Detaching IOAccelSurface client releases accelRefs and frees the empty entry.
    FakeSurfaceObj *batch[4]{};
    unsigned dropCount = 0;
    bool unusedFlag = false;
    CHECK(tbl.detachClient(taskA, nullptr, accelSid, unusedFlag, batch, 4, dropCount));
    CHECK(accelSid == 0 && dropCount == 0);
    CHECK(!tbl.query(taskA, 77, qw, qh, qm));

    // (f) nextGen wraparound: UINT64_MAX -> 1 (never 0).
    tbl.nextGen = UINT64_MAX;
    uint64_t genMax = 0, genWrap = 0;
    objA0.retain(); objA1.retain();
    CHECK(tbl.registerPorts(taskA, brokerA1, 90, &objA0, &objA1, 1, genMax, oldObjs, brokerUsedA1));
    CHECK(genMax == UINT64_MAX);
    objA2.retain(); objA3.retain();
    CHECK(tbl.registerPorts(taskA, brokerA1, 90, &objA2, &objA3, 2, genWrap, oldObjs, brokerUsedA1));
    CHECK(genWrap == 1);
    oldObjs[0]->release(); oldObjs[1]->release();

    tbl.unregisterPorts(taskA, 90, genWrap, drop);
    drop[0]->release(); drop[1]->release();
    tbl.unregisterPorts(taskB, 77, genB1, drop);
    drop[0]->release(); drop[1]->release();
    CHECK(objA0.refs == 0 && objA1.refs == 0 && objA2.refs == 0 && objA3.refs == 0);
    CHECK(objB0.refs == 0 && objB1.refs == 0);

    // (g) Per-task cap (16) + full-table SetIdMode preserves prior binding + multi-batch detachClient.
    FakeSurfaceObj pool[16][2]{};
    bool capBrokerUsed = false;
    uint32_t capSid = 0;
    CHECK(tbl.setIdMode(taskA, 100, 1, capSid) == 0);
    for (unsigned i = 0; i < native_adreno_gl::kMaxSurfacesPerTask; ++i) {
        pool[i][0].retain();
        pool[i][1].retain();
        uint64_t g = 0;
        CHECK(tbl.registerPorts(taskA, brokerA1, 100 + i, &pool[i][0], &pool[i][1], i + 1, g, oldObjs, capBrokerUsed));
    }
    CHECK(tbl.setIdMode(taskA, 200, 1, capSid) == 3);
    CHECK(capSid == 100);
    for (uint64_t t = 2; t <= 4; ++t) {
        for (unsigned i = 0; i < native_adreno_gl::kMaxSurfacesPerTask; ++i) {
            uint32_t s = 0;
            CHECK(tbl.setIdMode(t * 0x1000, 1 + i, 1, s) == 0);
        }
    }
    uint32_t overflowSid = 0;
    CHECK(tbl.setIdMode(0x9000, 1, 1, overflowSid) == 3);
    CHECK(overflowSid == 0);

    unsigned totalDropped = 0;
    unsigned iterations = 0;
    for (;;) {
        FakeSurfaceObj *smallBatch[4]{};
        unsigned n = 0;
        const bool done = tbl.detachClient(taskA, brokerA1, capSid, capBrokerUsed, smallBatch, 4, n);
        for (unsigned i = 0; i < n; ++i) smallBatch[i]->release();
        totalDropped += n;
        ++iterations;
        if (done) break;
        CHECK(iterations < 32);
    }
    CHECK(totalDropped == 32 && iterations >= 8 && capSid == 0 && !capBrokerUsed);
    for (unsigned i = 0; i < 16; ++i) {
        CHECK(pool[i][0].refs == 0 && pool[i][1].refs == 0);
    }
}

// =========================================================================
// 2. NativeScanoutClaims + NativeAdrenoScanoutSync + GlobalImportIndex Tests
// =========================================================================

static void testScanoutClaims() {
    NativeScanoutClaims claims;
    claims.reset();

    const NativeGpuScanoutFence f1{10, 2, 42, 0, 0xCAFE};
    const NativeGpuScanoutFence f2{11, 3, 99, 1, 0xBEEF};

    // Exact match within 2000 us succeeds once and consumes the claim.
    claims.put(0x100, 0x200, 50000, 1, 77, 0x42475241, 3200, 2136, f1);
    NativeGpuScanoutFence out{};
    CHECK(claims.take(0x100, 0x200, 52000, 77, 0x42475241, 3200, 2136, out));
    CHECK(out.fence == 42 && out.ring == 0 && out.faults == 10 && out.suspends == 2 && out.connection == 0xCAFE);
    CHECK(!claims.take(0x100, 0x200, 52000, 77, 0x42475241, 3200, 2136, out));

    // Surface mismatch clears the armed claim (cannot match a subsequent call).
    claims.put(0x100, 0x201, 60000, 2, 77, 0x42475241, 3200, 2136, f2);
    CHECK(!claims.take(0x100, 0x201, 60100, 88, 0x42475241, 3200, 2136, out));
    CHECK(!claims.take(0x100, 0x201, 60100, 77, 0x42475241, 3200, 2136, out));

    // Age > 2000 us or now < at rejected and cleared.
    claims.put(0x100, 0x202, 70000, 3, 77, 0x42475241, 3200, 2136, f1);
    CHECK(!claims.take(0x100, 0x202, 72001, 77, 0x42475241, 3200, 2136, out));
    claims.put(0x100, 0x202, 70000, 3, 77, 0x42475241, 3200, 2136, f1);
    CHECK(!claims.take(0x100, 0x202, 69999, 77, 0x42475241, 3200, 2136, out));

    // clear() only clears matching (task, thread).
    claims.put(0x100, 0x203, 80000, 4, 77, 0x42475241, 3200, 2136, f2);
    claims.clear(0x999, 0x203);
    CHECK(claims.take(0x100, 0x203, 80500, 77, 0x42475241, 3200, 2136, out));
    CHECK(out.fence == 99 && out.ring == 1);
}

static void testScanoutSyncHelpersAndGlobalImportIndex() {
    using namespace native_adreno_scanout;

    // (a) RecoveryDrain including 32-bit fence wraparound.
    RecoveryDrain drain{};
    CHECK(drain.ready(0, 100, 100));
    CHECK(!drain.ready(1, 0xFFFFFFFEu, 0xFFFFFFFDu));
    CHECK(!drain.ready(1, 0xFFFFFFFFu, 0xFFFFFFFDu));
    CHECK(drain.ready(1, 0xFFFFFFFFu, 0xFFFFFFFEu));
    CHECK(!drain.ready(2, 5u, 0xFFFFFFFEu));
    CHECK(drain.ready(2, 6u, 5u));

    // (b) ProofCache 8-entry ring + invalidate.
    ProofCache pc{};
    CHECK(!pc.contains(0));
    for (uint64_t i = 1; i <= 8; ++i) pc.remember(i);
    for (uint64_t i = 1; i <= 8; ++i) CHECK(pc.contains(i));
    pc.remember(9);
    CHECK(!pc.contains(1) && pc.contains(9));
    pc.invalidate();
    CHECK(!pc.contains(9));

    // (c) PageIndex overlap detection & checkSurfacePages.
    constexpr unsigned kPages = 4;
    uint64_t ptes[kPages + 1]{};
    const uint64_t paBase = 0x180000000ULL;
    for (unsigned i = 0; i < kPages; ++i) ptes[i] = (paBase + i * 4096ULL) | 3ULL;
    ptes[kPages] = 0;

    NativeAdrenoScanoutSurface surf{};
    surf.first = paBase;
    surf.middle = paBase + (kPages / 2u) * 4096ULL;
    surf.last = paBase + (kPages - 1u) * 4096ULL;
    surf.pages = kPages;
    surf.mapping = 42;

    PageIndex pidx{};
    CHECK(pidx.build(surf, ptes));
    const NativeAdrenoPhysicalSpan hitSpan{0, paBase + 2 * 4096ULL, 4096};
    const NativeAdrenoPhysicalSpan missSpan{0, paBase + 10 * 4096ULL, 4096};
    CHECK(pidx.overlaps(&hitSpan, 1, 0, 4096));
    CHECK(!pidx.overlaps(&missSpan, 1, 0, 4096));

    CHECK(checkSurfacePages(surf, ptes, [](uint64_t) { return NativeAdrenoScanoutDisjoint; }) == NativeAdrenoScanoutDisjoint);
    CHECK(checkSurfacePages(surf, ptes, [](uint64_t pfn) {
        return pfn == ((paBase + 4096ULL) >> 12) ? NativeAdrenoScanoutDifferentExtent : NativeAdrenoScanoutDisjoint;
    }) == NativeAdrenoScanoutDifferentExtent);
    CHECK(checkSurfacePages(surf, ptes, [](uint64_t) { return NativeAdrenoScanoutMixed; }) == NativeAdrenoScanoutMixed);
    NativeAdrenoScanoutSurface badSurf = surf;
    badSurf.middle += 4096ULL;
    CHECK(checkSurfacePages(badSurf, ptes, [](uint64_t) { return NativeAdrenoScanoutDisjoint; }) == NativeAdrenoScanoutNoProof);

    // (d) NativeAdrenoGlobalImportIndex: full-extent sharing vs partial-extent alias + ProofCache invalidation.
    NativeAdrenoGlobalImportIndex gidx;
    NativeAdrenoMemory mFull1{}, mFull2{}, mSub{};
    gNextImportSpans = {{0, paBase, kPages * 4096ULL}};
    CHECK(mFull1.importTask(nullptr, 0x10000, kPages * 4096ULL, 36, 4096, nullptr) == kIOReturnSuccess);
    gNextImportSpans = {{0, paBase, kPages * 4096ULL}};
    CHECK(mFull2.importTask(nullptr, 0x20000, kPages * 4096ULL, 36, 4096, nullptr) == kIOReturnSuccess);
    gNextImportSpans = {{0, paBase + 4096ULL, 2 * 4096ULL}};
    CHECK(mSub.importTask(nullptr, 0x30000, 2 * 4096ULL, 36, 4096, nullptr) == kIOReturnSuccess);

    gidx.trackMap(&mFull1);
    gidx.trackMap(&mFull2);
    CHECK(gidx.liveImports() == 2 && !gidx.hasPartialAlias() && !gidx.degraded());
    CHECK(gidx.auditScanoutPages(surf, ptes) == NativeAdrenoScanoutDisjoint);
    CHECK(gidx.scanoutProofCached(surf.mapping));
    CHECK(gidx.auditScanoutPages(surf, ptes) == NativeAdrenoScanoutCached);

    gidx.trackMap(&mSub);
    CHECK(!gidx.scanoutProofCached(surf.mapping));
    CHECK(gidx.hasPartialAlias() && gidx.partialAliasPages() == 2);
    CHECK(gidx.auditScanoutPages(surf, ptes) == NativeAdrenoScanoutMixed);

    gidx.trackUnmap(&mSub);
    gidx.trackUnmap(&mFull1);
    gidx.trackUnmap(&mFull2);
    CHECK(gidx.liveImports() == 0 && !gidx.hasPartialAlias() && !gidx.degraded());

    CHECK(mFull1.release() == kIOReturnSuccess);
    CHECK(mFull2.release() == kIOReturnSuccess);
    CHECK(mSub.release() == kIOReturnSuccess);
}

// =========================================================================
// 3. End-to-End NativeAdrenoSubmit::surfaceFenceProgress + NativeAdrenoVm
// =========================================================================

static void testEndToEndSurfaceFenceProgress() {
    EnvFixture env;
    CHECK(env.init());

    NativeAdrenoUserClient uc;
    CHECK(uc.open(NativeAdrenoAbiVersion, &env.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);

    // Allocate + map 1 IB BO and import + map two distinct IOSurface BOs (SurfA and SurfB).
    NativeAdrenoAbiBoAlloc ibReq{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ibReply{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoAlloc, &ibReq, sizeof(ibReq), &ibReply, sizeof(ibReply), &env.rclock) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap ibMapReq{ibReply.handle, 0x10000000ull, 1u, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply ibMapReply{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &ibMapReq, sizeof(ibMapReq), &ibMapReply, sizeof(ibMapReply), &env.rclock) == kIOReturnSuccess);

    const uint64_t paA = 0x300000000ULL;
    const uint64_t paB = 0x300100000ULL;
    gNextImportSpans = {{0, paA, 4 * 4096ULL}};
    NativeAdrenoAbiBoImport impA{0x50000000ull, 4 * 4096ULL};
    NativeAdrenoAbiBoAllocReply repA{};
    CHECK(uc.importBo(&impA, reinterpret_cast<void *>(0x1), &repA) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap mapA{repA.handle, 0x10010000ull, 3u, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply mapRepA{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &mapA, sizeof(mapA), &mapRepA, sizeof(mapRepA), &env.rclock) == kIOReturnSuccess);

    gNextImportSpans = {{0, paB, 4 * 4096ULL}};
    NativeAdrenoAbiBoImport impB{0x51000000ull, 4 * 4096ULL};
    NativeAdrenoAbiBoAllocReply repB{};
    CHECK(uc.importBo(&impB, reinterpret_cast<void *>(0x1), &repB) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap mapB{repB.handle, 0x10020000ull, 3u, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply mapRepB{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &mapB, sizeof(mapB), &mapRepB, sizeof(mapRepB), &env.rclock) == kIOReturnSuccess);

    CHECK(env.submit.globalImportIndex()->liveImports() == 2 && !env.submit.hasPartialImportedAlias());

    const NativeAdrenoScanoutSurface keyA{paA, paA + 2 * 4096ULL, paA + 3 * 4096ULL, 0, 4, 1};
    const NativeAdrenoScanoutSurface keyB{paB, paB + 2 * 4096ULL, paB + 3 * 4096ULL, 0, 4, 2};
    const NativeAdrenoScanoutSurface keyOther{0x300900000ULL, 0x300902000ULL, 0x300903000ULL, 0, 4, 3};

    // Submit Job #1 via Method 19 (SubmitManifest) writing ONLY SurfA.
    NativeAdrenoAbiSubmitManifest m1{};
    m1.base.buffer_count = 1;
    m1.base.buffers[0] = {ibReply.handle, ibMapReply.iova, 64};
    m1.manifest_flags = NativeAdrenoManifestHasManifest | NativeAdrenoManifestComplete | NativeAdrenoManifestHasCpuTags;
    m1.access_count = 1;
    m1.manifest_seq = 1;
    m1.accesses[0] = {repA.handle, 0, 4u | NativeAdrenoAccessRead | NativeAdrenoAccessWrite, 0x8000000100000001ull};
    NativeAdrenoAbiSubmitReply sr1{};
    CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifest, &m1, sizeof(m1), &sr1, sizeof(sr1), &env.rclock) == kIOReturnSuccess);
    CHECK(sr1.fence == 1);

    // Submit Job #2 via Method 19 (SubmitManifest) writing ONLY SurfB.
    NativeAdrenoAbiSubmitManifest m2{};
    m2.base.buffer_count = 1;
    m2.base.buffers[0] = {ibReply.handle, ibMapReply.iova, 64};
    m2.manifest_flags = NativeAdrenoManifestHasManifest | NativeAdrenoManifestComplete | NativeAdrenoManifestHasCpuTags;
    m2.access_count = 1;
    m2.manifest_seq = 2;
    m2.accesses[0] = {repB.handle, 0, 4u | NativeAdrenoAccessRead | NativeAdrenoAccessWrite, 0x8000000200000001ull};
    NativeAdrenoAbiSubmitReply sr2{};
    CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifest, &m2, sizeof(m2), &sr2, sizeof(sr2), &env.rclock) == kIOReturnSuccess);
    CHECK(sr2.fence == 2);

    // While BOTH Job #1 and Job #2 are in-flight (HW fence0[1] == 0):
    // - SurfA needs ONLY fence 1 (NOT global fence 2!)
    // - SurfB needs fence 2
    // - Unwritten SurfOther needs ZERO wait (surf_target[0] == 0, flags == 0)!
    NativeAdrenoSurfaceFenceInfo info{};
    CHECK(env.submit.surfaceFenceProgress(keyA.first, keyA.middle, keyA.last, &info));
    CHECK(info.flags == 2u && info.surf_target[0] == 1 && info.ring_done[0] == 0 && info.global_submitted == 2);
    CHECK(env.submit.surfaceFenceProgress(keyB.first, keyB.middle, keyB.last, &info));
    CHECK(info.flags == 2u && info.surf_target[0] == 2 && info.ring_done[0] == 0 && info.global_submitted == 2);
    CHECK(env.submit.surfaceFenceProgress(keyOther.first, keyOther.middle, keyOther.last, &info));
    CHECK(info.flags == 0u && info.surf_target[0] == 0 && info.ring_done[0] == 0);

    // Advance HW retired fence to 1 (Job #1 on SurfA done, Job #2 on SurfB STILL IN-FLIGHT!):
    // SurfA MUST report surf_target[0] <= ring_done[0] (or 0) -> ZERO wait (spurious 2.4 ms fence_wait eliminated!).
    env.hw.fence0[1] = 1u;
    CHECK(env.submit.surfaceFenceProgress(keyA.first, keyA.middle, keyA.last, &info));
    CHECK((info.flags & 1u) == 0u &&
          (info.surf_target[0] == 0u || int32_t(info.ring_done[0] - info.surf_target[0]) >= 0));
    // Meanwhile SurfB is still busy (surf_target[0]=2, ring_done[0]=1).
    CHECK(env.submit.surfaceFenceProgress(keyB.first, keyB.middle, keyB.last, &info));
    CHECK(info.flags == 2u && info.surf_target[0] == 2 && info.ring_done[0] == 1 &&
          int32_t(info.ring_done[0] - info.surf_target[0]) < 0);

    // Submit Job #3 via legacy Method 5 (Submit without manifest -> writes_complete == false!):
    // MUST set flags & 1u (fallback_job) even for SurfA!
    NativeAdrenoAbiSubmit leg{};
    leg.buffer_count = 1;
    leg.buffers[0] = {ibReply.handle, ibMapReply.iova, 64};
    NativeAdrenoAbiSubmitReply sr3{};
    CHECK(uc.dispatch(NativeAdrenoMethodSubmit, &leg, sizeof(leg), &sr3, sizeof(sr3), &env.rclock) == kIOReturnSuccess);
    CHECK(sr3.fence == 3);
    CHECK(env.submit.surfaceFenceProgress(keyA.first, keyA.middle, keyA.last, &info));
    CHECK((info.flags & 1u) != 0 && info.global_submitted == 3 && info.ring_done[0] == 1);

    // Once Job #3 retires, SurfA returns to exact zero-wait mode!
    env.hw.fence0[1] = 3u;
    CHECK(env.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(env.submit.surfaceFenceProgress(keyA.first, keyA.middle, keyA.last, &info));
    CHECK(info.flags == 0u && info.surf_target[0] == 0u && info.ring_done[0] == 3u);

    // ScanoutFenceRing & scanoutFenceProgress test.
    m1.manifest_seq = 3;
    NativeAdrenoAbiSubmitReply sr4{};
    CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifest, &m1, sizeof(m1), &sr4, sizeof(sr4), &env.rclock) == kIOReturnSuccess);
    uint32_t fRing = 99;
    CHECK(env.submit.scanoutFenceRing(uint32_t(sr4.fence), fRing) && fRing == 0);
    bool retiredFlag = false;
    CHECK(env.submit.scanoutFenceProgress(uint32_t(sr4.fence), 0, retiredFlag) && !retiredFlag);
    env.hw.fence0[1] = uint32_t(sr4.fence);
    CHECK(env.submit.scanoutFenceProgress(uint32_t(sr4.fence), 0, retiredFlag) && retiredFlag);
    CHECK(env.submit.retireCompleted() == kIOReturnSuccess);

    // Verify multi-span split backing extracts exact (first, middle, last) PAs.
    NativeAdrenoMemory mSplit{};
    gNextImportSpans = {{0, 0x400000000ULL, 2 * 4096ULL}, {2 * 4096ULL, 0x400100000ULL, 2 * 4096ULL}};
    CHECK(mSplit.importTask(nullptr, 0x30000000, 4 * 4096ULL, 36, 4096, nullptr) == kIOReturnSuccess);
    NativeAdrenoWriteTarget wt{};
    CHECK(NativeAdrenoVm::extractSurfaceTarget(&mSplit, &wt));
    CHECK(wt.first_pa == 0x400000000ULL && wt.mid_pa == 0x400100000ULL &&
          wt.last_pa == 0x400101000ULL && wt.byte_len == 4 * 4096ULL);
    CHECK(mSplit.release() == kIOReturnSuccess);

    // Verify MuyuGpuScanoutSync.h shared ABI struct sizes/constants.
    CHECK(kMuyuGpuSurfaceMaxKeys == 4u);
    CHECK(kMuyuGpuSurfaceSyncOkSame == 1u);
    CHECK(kMuyuGpuSurfaceSyncOkEarlier == 2u);
    CHECK(kMuyuGpuSurfaceSyncFallbackJob == 7u);
    CHECK(kMuyuGpuSurfaceSyncRecoveryDrain == 8u);
    CHECK(kMuyuGpuScanoutClaimOpTake == 0u && kMuyuGpuScanoutClaimOpPoll == 1u);

    CHECK(uc.releaseAll(&env.rclock, 1000) == kIOReturnSuccess);
    CHECK(env.submit.globalImportIndex()->liveImports() == 0 && !env.submit.hasPartialImportedAlias());
}

int main() {
    testGlBrokerLifecycleAndCaps();
    testScanoutClaims();
    testScanoutSyncHelpersAndGlobalImportIndex();
    testEndToEndSurfaceFenceProgress();
    if (gFails) {
        std::fprintf(stderr, "muyu_gl_broker_scanout_sync_host: FAILED (%d failures / %d checks)\n", gFails, gChecks);
        return 1;
    }
    std::printf("muyu_gl_broker_scanout_sync_host: ALL PASSED (%d checks, 0 failures)\n", gChecks);
    return 0;
}
