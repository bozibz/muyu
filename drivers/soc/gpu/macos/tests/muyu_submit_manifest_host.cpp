// SPDX-License-Identifier: MIT
// Host unit tests (ASan + UBSan) for KMD Methods 19/20/21 manifest submit, cpu_tag dedup, surface_gen, and preemption routing.
#include "AdrenoPM4.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoPreempt.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoVm.h"
#include "MuyuGpuUbwc.h"
#include <sys/resource_private.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

static int gFails = 0;
#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++gFails; \
    } \
} while (0)

// ---- Host stubs required by NativeAdrenoVm / Submit / UserClient ----

static int gRoleOverride = 0;

extern "C" {
volatile uint32_t native_adreno_trace_stage = 0;
volatile uint32_t native_adreno_import_stage = 0;
int proc_selfpid(void) { return 4242; }
void proc_selfname(char *buf, int len) {
    if (buf && len > 0) std::snprintf(buf, size_t(len), "host-test");
}
int task_get_gpu_role(void *) { return gRoleOverride; }
boolean_t PE_parse_boot_argn(const char *, void *, int) { return 0; }
bool native_adreno_status_page_ready(void) { return false; }
uint64_t native_adreno_now_us(void) { return 0; }
void native_gpu_dcvs_note_submit(uint32_t) {}
void native_gpu_dcvs_note_retire(uint32_t) {}
void native_gpu_dcvs(void) {}
void native_gpu_trace_record(uint32_t, int32_t, uint64_t, uint32_t) {}
NativeAdrenoGpuContext *NativeAdrenoGpuContextObject() { return nullptr; }
extern volatile uint32_t native_adreno_io_coherent;
extern volatile uint32_t native_adreno_owned_coherent;
extern volatile uint32_t native_adreno_import_rw_coherent;
extern volatile uint32_t native_adreno_smmu_observe_diag[12];
extern uint64_t (*native_adreno_vm_now_us)(void);

struct HostUbwcSlot {
    uint64_t anchor_pa = 0;
    uint64_t companion_pa = 0;
    void *companion = nullptr;
    uint32_t pixel_offset = 0;
    uint32_t pixel_pitch = 0;
    uint32_t flag_pitch = 0;
    uint32_t total_bytes = 0;
};
static std::vector<HostUbwcSlot> gHostUbwcSlots;
static std::vector<uint64_t> gHostDpuSeenPas;

void native_adreno_dpu_note_pa(uint64_t anchor_pa) {
    if (!anchor_pa) return;
    for (uint64_t pa : gHostDpuSeenPas) {
        if (pa == anchor_pa) return;
    }
    gHostDpuSeenPas.push_back(anchor_pa);
}

bool native_adreno_dpu_pa_seen(uint64_t anchor_pa) {
    if (!anchor_pa) return false;
    for (uint64_t pa : gHostDpuSeenPas) {
        if (pa == anchor_pa) return true;
    }
    return false;
}

IOReturn native_adreno_ubwc_register_companion(uint64_t anchor_pa, void *companion_md, uint64_t companion_pa,
                                               uint32_t pixel_offset, uint32_t pixel_pitch,
                                               uint32_t flag_pitch, uint32_t total_bytes) {
    if (!anchor_pa || !companion_md || !companion_pa) return kIOReturnBadArgument;
    for (auto &s : gHostUbwcSlots) {
        if (s.anchor_pa == anchor_pa) {
            s = {anchor_pa, companion_pa, companion_md, pixel_offset, pixel_pitch, flag_pitch, total_bytes};
            return kIOReturnSuccess;
        }
    }
    gHostUbwcSlots.push_back({anchor_pa, companion_pa, companion_md, pixel_offset, pixel_pitch, flag_pitch, total_bytes});
    return kIOReturnSuccess;
}
IOReturn native_adreno_ubwc_register_inplace(uint64_t anchor_pa,
                                             uint32_t pixel_offset, uint32_t pixel_pitch,
                                             uint32_t flag_pitch, uint32_t total_bytes) {
    if (!anchor_pa) return kIOReturnBadArgument;
    for (auto &s : gHostUbwcSlots) {
        if (s.anchor_pa == anchor_pa) {
            s = {anchor_pa, 0, nullptr, pixel_offset, pixel_pitch, flag_pitch, total_bytes};
            return kIOReturnSuccess;
        }
    }
    gHostUbwcSlots.push_back({anchor_pa, 0, nullptr, pixel_offset, pixel_pitch, flag_pitch, total_bytes});
    return kIOReturnSuccess;
}
void native_adreno_ubwc_forget_pa(uint64_t pa) {
    if (!pa) return;
    for (size_t i = 0; i < gHostUbwcSlots.size();) {
        if (gHostUbwcSlots[i].anchor_pa == pa ||
            (gHostUbwcSlots[i].companion != nullptr && gHostUbwcSlots[i].companion_pa == pa)) {
            gHostUbwcSlots.erase(gHostUbwcSlots.begin() + i);
        } else {
            ++i;
        }
    }
    for (size_t i = 0; i < gHostDpuSeenPas.size();) {
        if (gHostDpuSeenPas[i] == pa) {
            gHostDpuSeenPas.erase(gHostDpuSeenPas.begin() + i);
        } else {
            ++i;
        }
    }
}
bool native_adreno_ubwc_lookup(uint64_t anchor_pa, struct MuyuGpuUbwcQuery *out) {
    if (!out) return false;
    *out = MuyuGpuUbwcQuery{};
    out->anchorPa = anchor_pa;
    native_adreno_dpu_note_pa(anchor_pa);
    for (const auto &s : gHostUbwcSlots) {
        if (s.anchor_pa == anchor_pa) {
            out->found = true;
            out->companion = s.companion;
            out->pixelOffset = s.pixel_offset;
            out->pixelPitch = s.pixel_pitch;
            out->flagPitch = s.flag_pitch;
            out->totalBytes = s.total_bytes;
            return true;
        }
    }
    return false;
}
}
void NativeAdrenoNotePhase(unsigned, size_t) {}
IOReturn NativeAdrenoMaintainOwnedPages(void *, size_t, NativeAdrenoCacheOperation) { return kIOReturnSuccess; }
static uint32_t gFakeReassertReset = 0;
static unsigned int gFakeQueryCacheAttr = 0x2u;
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *, size_t, uint32_t *reset) {
    if (reset) *reset = gFakeReassertReset;
    return kIOReturnSuccess;
}
bool NativeAdrenoQueryPageCacheAttr(uint64_t, unsigned int *attr_out) {
    if (!attr_out) return false;
    *attr_out = gFakeQueryCacheAttr;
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

// ---- Tracked fake physical memory & NativeAdrenoMemory stubs ----

struct FakeMemState {
    uint64_t addr = 0;
    size_t bytes = 0;
    bool imported = false;
    bool read_only = false;
    bool owner_uncached = false;
    bool write_combined = false;
    bool system_mem = false;
    uint32_t publish_calls = 0;
    size_t last_pub_off = 0;
    size_t last_pub_len = 0;
    NativeAdrenoPhysicalSpan span{};
};

static std::unordered_map<const NativeAdrenoMemory *, std::unique_ptr<FakeMemState>> gMem;
static bool gPressure = false;
static bool gImportUncachedNext = false;
static bool gForceAcquireError = false;
static int gObserveInjectRemaining = 0;
static uint64_t gNextPhys = 0x80000000ull;

static uint64_t gTotalPublishCalls = 0;
static uint64_t gTotalAcquireCalls = 0;

bool NativeAdrenoMemory::memoryPressure() { return gPressure; }
bool NativeAdrenoMemory::ownsAnyPage(const NativeAdrenoPhysicalSpan *, size_t) { return false; }

IOReturn NativeAdrenoMemory::prepareSystem(size_t, bool, NativeAdrenoSystemPages *out) {
    if (out) *out = {};
    return kIOReturnSuccess;
}
void NativeAdrenoMemory::discardSystem(NativeAdrenoSystemPages *p) {
    if (p) *p = {};
}
IOReturn NativeAdrenoMemory::prepareImported(void *, uint64_t, size_t, unsigned, size_t, NativeAdrenoImportedPages *out) {
    if (out) *out = {};
    return kIOReturnSuccess;
}
void NativeAdrenoMemory::discardImported(NativeAdrenoImportedPages *p) {
    if (p) *p = {};
}

IOReturn NativeAdrenoMemory::allocateSystem(size_t bytes, unsigned, size_t, bool write_combined, NativeAdrenoSystemPages *) {
    if (!bytes || (bytes & 4095u)) return kIOReturnBadArgument;
    auto st = std::make_unique<FakeMemState>();
    st->bytes = bytes;
    st->write_combined = write_combined;
    st->system_mem = true;
    st->span = {0, gNextPhys, bytes};
    gNextPhys += ((bytes + 4095ull) & ~4095ull);
    mapping_ = std::calloc(1, bytes);
    if (!mapping_) return kIOReturnNoMemory;
    FakeMemState *raw = st.get();
    gMem[this] = std::move(st);
    descriptor_ = reinterpret_cast<IOBufferMemoryDescriptor *>(0x1);
    bytes_ = bytes;
    span_count_ = 1;
    spans_ = &raw->span;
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
    st->owner_uncached = gImportUncachedNext;
    st->span = {0, gNextPhys, bytes};
    gNextPhys += ((bytes + 4095ull) & ~4095ull);
    FakeMemState *raw = st.get();
    gMem[this] = std::move(st);
    imported_ = reinterpret_cast<IOMemoryDescriptor *>(0x1);
    owner_uncached_ = gImportUncachedNext;
    bytes_ = bytes;
    span_count_ = 1;
    spans_ = &raw->span;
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
    owner_uncached_ = false;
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
IOReturn NativeAdrenoMemory::holdForDevice() {
    ++device_references_;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::retireAfterQuiescence() {
    if (!device_references_) return kIOReturnInternalError;
    --device_references_;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::publishForDevice(size_t offset, size_t bytes, bool, bool, unsigned) {
    auto it = gMem.find(this);
    if (it != gMem.end()) {
        ++it->second->publish_calls;
        it->second->last_pub_off = offset;
        it->second->last_pub_len = bytes;
    }
    ++gTotalPublishCalls;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t, size_t, unsigned) {
    ++gTotalAcquireCalls;
    return gForceAcquireError ? kIOReturnIOError : kIOReturnSuccess;
}

// ---- Minimal ArmSmmu4K stubs for host VM unit testing ----

extern "C" {
ArmSmmu4KStatus ArmSmmu4KObserveStreams(const ArmSmmu4KIo *, const ArmSmmu4KStreamState *,
                                        const ArmSmmu4KContextConfig *, ArmSmmu4KStreamResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    if (gObserveInjectRemaining > 0) {
        --gObserveInjectRemaining;
        return ArmSmmu4KStateMismatch;
    }
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KObserveOwnedStreams(const ArmSmmu4KIo *, const ArmSmmu4KStreamState *,
                                             const ArmSmmu4KContextConfig *, ArmSmmu4KStreamResult *r) {
    if (r) std::memset(r, 0, sizeof(*r));
    if (gObserveInjectRemaining > 0) {
        --gObserveInjectRemaining;
        return ArmSmmu4KStateMismatch;
    }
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

namespace {

struct FakeRingHw {
    uint32_t wptr0 = 0;
    uint32_t rptr0 = 0;
    uint32_t preempt_trig = 0;
    uint32_t preempt_cntl = 0;
    uint32_t bv_rptr = 0;
    uint32_t bv_ib1_rem = 0;
    uint64_t override_now_us = 0;
    std::vector<uint32_t> ring0_fence_history;
    uint8_t *ring0_buf = nullptr;
    uint32_t *fence0 = nullptr;
    uint8_t *ring1_buf = nullptr;
    uint32_t *fence1 = nullptr;
    uint8_t *preempt_rec0 = nullptr;
    uint8_t *preempt_rec1 = nullptr;
    uint8_t *smmu_info0 = nullptr;
    uint8_t *smmu_info1 = nullptr;

    static int rd32(void *ctx, uint32_t reg, uint32_t *out) {
        auto *h = static_cast<FakeRingHw *>(ctx);
        if (reg == 0x0802u || reg == 0x0806u) *out = h ? h->rptr0 : 0;
        else if (reg == 0x0a66u && h) *out = h->bv_rptr;
        else if (reg == 0x0a70u && h) *out = h->bv_ib1_rem;
        else *out = 0;
        return 0;
    }
    static int wr32(void *ctx, uint32_t reg, uint32_t val) {
        auto *h = static_cast<FakeRingHw *>(ctx);
        if (reg == 0x0803u || reg == 0x0807u) {
            h->wptr0 = val;
            // Immediately retire fence by echoing last seqno issued into fence0[1] (completed timestamp).
            (void)val;
        } else if (reg == 0x0882u) {
            h->preempt_trig = val;
        }
        return 0;
    }
    static int preemptWr(void *ctx, uint32_t reg, uint32_t val) {
        auto *h = static_cast<FakeRingHw *>(ctx);
        if (reg == 0x0882u) h->preempt_trig = val;
        else if (reg == 0x0883u) h->preempt_cntl = val;
        return 0;
    }
    static int gmuWr(void *, uint32_t, uint32_t) { return 0; }
    static int bar(void *) { return 0; }
    static int cachePublish(void *, const volatile uint32_t *, size_t) { return 0; }
    static int cacheAcquire(void *, volatile uint32_t *, size_t) { return 0; }
    static uint64_t nowUs(void *ctx) {
        auto *h = static_cast<FakeRingHw *>(ctx);
        if (h && h->override_now_us) return h->override_now_us;
        static uint64_t t = 1000;
        t += 10;
        return t;
    }
    static int idleFn(void *) { return 0; }
};

void testAbiLayoutAndMethods() {
    CHECK(NativeAdrenoMethodSubmitManifest == 19);
    CHECK(NativeAdrenoMethodGetSurfaceGen == 20);
    CHECK(NativeAdrenoMethodSubmitManifestFlex == 21);
    CHECK(NativeAdrenoParamsSubmitManifest == 8);
    CHECK(NativeAdrenoParamsSubmitManifestSeed == 16);
    CHECK(NativeAdrenoParamsSubmitManifestFlex == 64);

    CHECK(NativeAdrenoUserClient::inputSize(NativeAdrenoMethodSubmitManifest) == sizeof(NativeAdrenoAbiSubmitManifest));
    CHECK(NativeAdrenoUserClient::outputSize(NativeAdrenoMethodSubmitManifest) == sizeof(NativeAdrenoAbiSubmitReply));
    CHECK(NativeAdrenoUserClient::inputSize(NativeAdrenoMethodGetSurfaceGen) == sizeof(NativeAdrenoAbiSurfaceGenQuery));
    CHECK(NativeAdrenoUserClient::outputSize(NativeAdrenoMethodGetSurfaceGen) == sizeof(NativeAdrenoAbiSurfaceGenReply));
    CHECK(NativeAdrenoUserClient::inputSize(NativeAdrenoMethodSubmitManifestFlex) == sizeof(NativeAdrenoAbiSubmitManifestFlexHdr));
    CHECK(NativeAdrenoUserClient::outputSize(NativeAdrenoMethodSubmitManifestFlex) == sizeof(NativeAdrenoAbiSubmitReply));
}

struct EnvFixture {
    FakeTableStore tstore;
    NativeAdrenoTablePages table_pages{};
    ArmSmmu4KConfig arena_cfg{};
    ArmSmmu4KContextConfig cfg{};
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KLiveArena lower_arena{};
    ArmSmmu4KLiveState lower_state{};
    ArmSmmu4KLiveVisibility vis{};
    ArmSmmu4KIo smmu_io{};
    NativeAdrenoVm vm;
    FakeRingHw hw;
    NativeAdrenoRing ring0, ring1;
    NativeAdrenoSubmit submit;
    NativeAdrenoRingIo rio{};
    NativeAdrenoRingCache rcache{};
    NativeAdrenoRingClock rclock{};
    bool attached = false;

    bool init(bool enable_preempt = false, unsigned preempt_mode = 1, bool ttbr0_switched = false) {
        gActiveTableStore = &tstore;
        if (table_pages.begin(36) != kIOReturnSuccess)
            return false;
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
        cfg.ttbr0_switched = ttbr0_switched ? 1u : 0u;
        streams = {};
        streams.bank = 0;
        lower_arena = {};
        lower_arena.config = arena_cfg;
        lower_arena.iova = 0x100000ull;
        lower_arena.bytes = 0x100000000ull;
        lower_arena.pages = table_pages.provider();
        vis = {};
        smmu_io = {};
        smmu_io.register_bytes = 0x100000;

        NativeAdrenoVmRegion lower_reg{&table_pages, &lower_arena, &lower_state};
        if (vm.attach(&smmu_io, &cfg, &streams, &lower_reg, nullptr, 64, 100) != kIOReturnSuccess)
            return false;

        hw.ring0_buf = static_cast<uint8_t *>(std::calloc(1, 8192));
        hw.fence0 = static_cast<uint32_t *>(std::calloc(1, 4096));
        hw.ring1_buf = static_cast<uint8_t *>(std::calloc(1, 8192));
        hw.fence1 = static_cast<uint32_t *>(std::calloc(1, 4096));
        hw.preempt_rec0 = static_cast<uint8_t *>(std::calloc(1, 4096));
        hw.preempt_rec1 = static_cast<uint8_t *>(std::calloc(1, 4096));
        hw.smmu_info0 = static_cast<uint8_t *>(std::calloc(1, 4096));
        hw.smmu_info1 = static_cast<uint8_t *>(std::calloc(1, 4096));

        rio.cookie = &hw;
        rio.write32 = FakeRingHw::wr32;
        rio.read32 = FakeRingHw::rd32;
        rio.barrier = FakeRingHw::bar;
        rio.fence_cookie = nullptr;
        rio.fence_status = nullptr;
        rcache.cookie = &hw;
        rcache.publish = FakeRingHw::cachePublish;
        rcache.acquire = FakeRingHw::cacheAcquire;
        rclock.cookie = &hw;
        rclock.now_us = FakeRingHw::nowUs;
        rclock.idle = FakeRingHw::idleFn;

        if (ring0.attach(&rio, &rcache, hw.ring0_buf, 8192, 0x200000ull, hw.fence0, 4096, 0x300000ull) != kIOReturnSuccess)
            return false;
        if (submit.attach(&vm, &ring0) != kIOReturnSuccess)
            return false;

        if (enable_preempt) {
            if (ring1.attachSecondary(&rio, &rcache, hw.ring1_buf, 8192, 0x30000000ull,
                                      hw.fence1, 4096, 0x30008000ull) != kIOReturnSuccess)
                return false;
            if (ring0.setPreempt(0x10000000ull, 0x20000000ull, 0x300008ull) != kIOReturnSuccess)
                return false;
            if (ring1.setPreempt(0x10418000ull, 0x20001000ull, 0x30008008ull) != kIOReturnSuccess)
                return false;
            NativeAdrenoSubmit::PreemptSetup ps{};
            ps.mode = preempt_mode;
            ps.now = FakeRingHw::nowUs;
            ps.clock = &hw;
            ps.pages.record[0] = 0x10000000ull; ps.pages.record[1] = 0x10418000ull;
            ps.pages.smmu_info[0] = 0x20000000ull; ps.pages.smmu_info[1] = 0x20001000ull;
            ps.pages.record_cpu[0] = hw.preempt_rec0;
            ps.pages.record_cpu[1] = hw.preempt_rec1;
            ps.pages.smmu_cpu[0] = hw.smmu_info0;
            ps.pages.smmu_cpu[1] = hw.smmu_info1;
            ps.io = {&hw, FakeRingHw::preemptWr, FakeRingHw::rd32, FakeRingHw::bar, nullptr, FakeRingHw::gmuWr};
            if (submit.setPreemption(&ring0, &ring1, ps, true) != kIOReturnSuccess)
                return false;
        }
        attached = true;
        return true;
    }

    ~EnvFixture() {
        native_adreno_vm_now_us = nullptr;
        if (attached) {
            hw.fence0[1] = ring0.lastSubmitted();
            hw.fence1[1] = ring1.lastSubmitted();
            (void)submit.retireCompleted();
            (void)submit.detach();
            (void)ring0.detach();
            (void)ring1.detach();
            (void)vm.detach();
        }
        std::free(hw.ring0_buf);
        std::free(hw.fence0);
        std::free(hw.ring1_buf);
        std::free(hw.fence1);
        std::free(hw.preempt_rec0);
        std::free(hw.preempt_rec1);
        std::free(hw.smmu_info0);
        std::free(hw.smmu_info1);
    }
};

void testManifestAndSurfaceGen() {
    EnvFixture env;
    CHECK(env.init(false));

    NativeAdrenoUserClient uc;
    CHECK(uc.open(NativeAdrenoAbiVersion, &env.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);

    // 1. Query capability flags: 19/20/21 present, RW coherent (128) absent!
    NativeAdrenoAbiParams qp{};
    CHECK(uc.dispatch(NativeAdrenoMethodQuery, nullptr, 0, &qp, sizeof(qp), &env.rclock) == kIOReturnSuccess);
    CHECK((qp.flags & NativeAdrenoParamsSubmitManifest) != 0);
    CHECK((qp.flags & NativeAdrenoParamsSubmitManifestSeed) != 0);
    CHECK((qp.flags & NativeAdrenoParamsSubmitManifestFlex) != 0);
    CHECK((qp.flags & NativeAdrenoParamsImportUncachedProbe) != 0);
    CHECK((qp.flags & 128u) == 0u);

    // 2. Alloc + map 1 IB BO and 2 imported surface BOs.
    NativeAdrenoAbiBoAlloc ib_alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ib_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoAlloc, &ib_alloc, sizeof(ib_alloc), &ib_rep, sizeof(ib_rep), &env.rclock) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap ib_map{ib_rep.handle, 0x10000000ull, 1u, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply ib_map_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &ib_map, sizeof(ib_map), &ib_map_rep, sizeof(ib_map_rep), &env.rclock) == kIOReturnSuccess);

    NativeAdrenoAbiBoImport imp1_req{0x50000000ull, 8192};
    NativeAdrenoAbiBoAllocReply imp1_rep{};
    CHECK(uc.importBo(&imp1_req, reinterpret_cast<void *>(0x1), &imp1_rep) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap imp1_map{imp1_rep.handle, 0x10010000ull, 3u, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply imp1_map_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &imp1_map, sizeof(imp1_map), &imp1_map_rep, sizeof(imp1_map_rep), &env.rclock) == kIOReturnSuccess);

    NativeAdrenoAbiBoImport imp2_req{0x51000000ull, 8192};
    NativeAdrenoAbiBoAllocReply imp2_rep{};
    CHECK(uc.importBo(&imp2_req, reinterpret_cast<void *>(0x1), &imp2_rep) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap imp2_map{imp2_rep.handle, 0x10020000ull, 3u, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply imp2_map_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &imp2_map, sizeof(imp2_map), &imp2_map_rep, sizeof(imp2_map_rep), &env.rclock) == kIOReturnSuccess);

    // Reset counters after initial BoMap publish calls.
    std::memset((void *)native_adreno_manifest_stats, 0, sizeof(native_adreno_manifest_stats));
    const uint64_t pub_base = gTotalPublishCalls;

    // 3. Method 19 COMPLETE manifest referencing ONLY imp1 (with cpu_tag + WRITE) -> imp2 must NOT be cleaned!
    NativeAdrenoAbiSubmitManifest m19{};
    m19.base.buffer_count = 1;
    m19.base.buffers[0] = {ib_rep.handle, ib_map_rep.iova, 64};
    m19.manifest_flags = NativeAdrenoManifestHasManifest | NativeAdrenoManifestComplete | NativeAdrenoManifestHasCpuTags;
    m19.access_count = 1;
    m19.manifest_seq = 1;
    m19.accesses[0] = {imp1_rep.handle, 0, 2u | NativeAdrenoAccessRead | NativeAdrenoAccessWrite, 0x8000000100000001ull};
    NativeAdrenoAbiSubmitReply sub_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifest, &m19, sizeof(m19), &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnSuccess);
    CHECK(sub_rep.fence > 0);
    CHECK(gTotalPublishCalls - pub_base == 1);
    CHECK(native_adreno_manifest_stats[0] == 1); // manifest submits
    CHECK(native_adreno_manifest_stats[3] == 1); // cleaned accesses
    CHECK(native_adreno_manifest_stats[6] == 1); // surface_gen bumps

    // 4. Method 20 GetSurfaceGen: imp1 == 1, imp2 == 0.
    NativeAdrenoAbiSurfaceGenQuery sg_q{imp1_rep.handle};
    NativeAdrenoAbiSurfaceGenReply sg_r{};
    CHECK(uc.dispatch(NativeAdrenoMethodGetSurfaceGen, &sg_q, sizeof(sg_q), &sg_r, sizeof(sg_r), &env.rclock) == kIOReturnSuccess);
    CHECK(sg_r.surface_gen == 1);
    sg_q.handle = imp2_rep.handle;
    CHECK(uc.dispatch(NativeAdrenoMethodGetSurfaceGen, &sg_q, sizeof(sg_q), &sg_r, sizeof(sg_r), &env.rclock) == kIOReturnSuccess);
    CHECK(sg_r.surface_gen == 0);
    CHECK(native_adreno_manifest_stats[7] == 2);

    // 5. Same cpu_tag -> skipped! Different cpu_tag -> cleaned!
    m19.manifest_seq = 2;
    m19.accesses[0].pages_and_flags = 2u | NativeAdrenoAccessRead;
    CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifest, &m19, sizeof(m19), &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnSuccess);
    CHECK(gTotalPublishCalls - pub_base == 1);
    CHECK(native_adreno_manifest_stats[4] == 1); // cpu_tag skipped

    m19.manifest_seq = 3;
    m19.accesses[0].cpu_tag = 0x8000000200000001ull;
    CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifest, &m19, sizeof(m19), &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnSuccess);
    CHECK(gTotalPublishCalls - pub_base == 2);
    CHECK(native_adreno_manifest_stats[3] == 2);

    // 6. Method 21 Flex: 0-access COMPLETE manifest -> 0 cleans!
    {
        uint8_t wire[sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) + sizeof(NativeAdrenoAbiSubmitBuffer)]{};
        NativeAdrenoAbiSubmitManifestFlexHdr hdr{};
        hdr.buffer_count = 1;
        hdr.access_count = 0;
        hdr.manifest_flags = NativeAdrenoManifestHasManifest | NativeAdrenoManifestComplete | NativeAdrenoManifestHasCpuTags;
        hdr.manifest_seq = 4;
        std::memcpy(wire, &hdr, sizeof(hdr));
        NativeAdrenoAbiSubmitBuffer b{ib_rep.handle, ib_map_rep.iova, 64};
        std::memcpy(wire + sizeof(hdr), &b, sizeof(b));
        CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifestFlex, wire, sizeof(wire), &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnSuccess);
        CHECK(gTotalPublishCalls - pub_base == 2);
        CHECK(native_adreno_manifest_stats[1] == 1); // flex count
    }

    // 7. Method 21 Flex incomplete manifest -> falls back to publishMapped() AND still bumps surface_gen!
    {
        uint8_t wire[sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) + sizeof(NativeAdrenoAbiSubmitBuffer) + sizeof(NativeAdrenoAbiSubmitAccess)]{};
        NativeAdrenoAbiSubmitManifestFlexHdr hdr{};
        hdr.buffer_count = 1;
        hdr.access_count = 1;
        hdr.manifest_flags = NativeAdrenoManifestHasManifest | NativeAdrenoManifestHasCpuTags | (1u << NativeAdrenoManifestReasonShift);
        hdr.manifest_seq = 5;
        std::memcpy(wire, &hdr, sizeof(hdr));
        NativeAdrenoAbiSubmitBuffer b{ib_rep.handle, ib_map_rep.iova, 64};
        NativeAdrenoAbiSubmitAccess a{imp2_rep.handle, 0, 2u | NativeAdrenoAccessRead | NativeAdrenoAccessWrite, 0};
        std::memcpy(wire + sizeof(hdr), &b, sizeof(b));
        std::memcpy(wire + sizeof(hdr) + sizeof(b), &a, sizeof(a));
        const uint64_t before_fb = native_adreno_manifest_stats[2];
        CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifestFlex, wire, sizeof(wire), &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnSuccess);
        CHECK(native_adreno_manifest_stats[2] == before_fb + 1);
        CHECK(gTotalPublishCalls - pub_base == 4); // both imp1 and imp2 published on fallback
        sg_q.handle = imp2_rep.handle;
        CHECK(uc.dispatch(NativeAdrenoMethodGetSurfaceGen, &sg_q, sizeof(sg_q), &sg_r, sizeof(sg_r), &env.rclock) == kIOReturnSuccess);
        CHECK(sg_r.surface_gen == 1);
    }

    // 8. Negative wire validation checks for Methods 19/20/21.
    {
        uint8_t bad[4080]{};
        NativeAdrenoAbiSubmitManifestFlexHdr hdr{};
        // buffer_count = 0 -> reject
        hdr.buffer_count = 0; hdr.access_count = 0;
        std::memcpy(bad, &hdr, sizeof(hdr));
        CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifestFlex, bad, sizeof(hdr), &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnBadArgument);

        // buffer_count + access_count > 168 (20 + 149) -> reject
        hdr.buffer_count = 20; hdr.access_count = 149;
        std::memcpy(bad, &hdr, sizeof(hdr));
        CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifestFlex, bad, sizeof(bad), &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnBadArgument);

        // truncated length -> reject
        hdr.buffer_count = 1; hdr.access_count = 1;
        std::memcpy(bad, &hdr, sizeof(hdr));
        CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifestFlex, bad, sizeof(hdr) + sizeof(NativeAdrenoAbiSubmitBuffer),
                          &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnBadArgument);

        // unknown manifest_flags -> reject
        hdr.buffer_count = 1; hdr.access_count = 0; hdr.manifest_flags = 1u << 7;
        std::memcpy(bad, &hdr, sizeof(hdr));
        CHECK(uc.dispatch(NativeAdrenoMethodSubmitManifestFlex, bad, sizeof(hdr) + sizeof(NativeAdrenoAbiSubmitBuffer),
                          &sub_rep, sizeof(sub_rep), &env.rclock) == kIOReturnBadArgument);

        // unknown handle on Method 20 -> reject
        sg_q.handle = 0xdeadbeefull;
        CHECK(uc.dispatch(NativeAdrenoMethodGetSurfaceGen, &sg_q, sizeof(sg_q), &sg_r, sizeof(sg_r), &env.rclock) == kIOReturnBadArgument);
    }

    // Complete outstanding fences before teardown.
    env.hw.fence0[1] = env.ring0.lastSubmitted();
    CHECK(uc.releaseAll(&env.rclock, 100000) == kIOReturnSuccess);
    CHECK(uc.liveObjects() == 0);
}

void testPreemptionRouting() {
    EnvFixture env;
    CHECK(env.init(true, 1));
    auto dummyWriteTable = [](void *, uint64_t) -> IOReturn { return kIOReturnSuccess; };
    CHECK(env.submit.setTableSwitching(2, dummyWriteTable, nullptr) == kIOReturnSuccess);

    NativeAdrenoUserClient uc;
    CHECK(uc.open(NativeAdrenoAbiVersion, &env.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);

    NativeAdrenoAbiBoAlloc ib_alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ib_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoAlloc, &ib_alloc, sizeof(ib_alloc), &ib_rep, sizeof(ib_rep), &env.rclock) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap ib_map{ib_rep.handle, 0x10000000ull, 1u, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply ib_map_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &ib_map, sizeof(ib_map), &ib_map_rep, sizeof(ib_map_rep), &env.rclock) == kIOReturnSuccess);

    // High-priority queue -> ring 0.
    gRoleOverride = PRIO_DARWIN_GPU_ALLOW;
    CHECK(uc.setPriority(0, 2) == kIOReturnSuccess);
    NativeAdrenoAbiSubmit sub{};
    sub.buffer_count = 1;
    sub.buffers[0] = {ib_rep.handle, ib_map_rep.iova, 64};
    NativeAdrenoAbiSubmitReply rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodSubmit, &sub, sizeof(sub), &rep, sizeof(rep), &env.rclock) == kIOReturnSuccess);
    CHECK(env.ring0.lastSubmitted() >= 1);

    // Retire ring 0 so new queue can route to ring 1 on low priority (mode=1 routes p==2/3 -> ring 1).
    env.hw.fence0[1] = env.ring0.lastSubmitted();
    CHECK(env.submit.retireCompleted() == kIOReturnSuccess);

    NativeAdrenoAbiQueue qreq{};
    NativeAdrenoAbiQueueReply qrep{};
    CHECK(uc.dispatch(NativeAdrenoMethodCreateQueue, &qreq, sizeof(qreq), &qrep, sizeof(qrep), &env.rclock) == kIOReturnSuccess);
    gRoleOverride = PRIO_DARWIN_GPU_BACKGROUND;
    sub.queue = qrep.queue;
    CHECK(uc.dispatch(NativeAdrenoMethodSubmit, &sub, sizeof(sub), &rep, sizeof(rep), &env.rclock) == kIOReturnSuccess);
    CHECK(env.ring1.lastSubmitted() >= 1);

    gRoleOverride = 0;
    env.hw.fence0[1] = env.ring0.lastSubmitted();
    env.hw.fence1[1] = env.ring1.lastSubmitted();
    CHECK(uc.releaseAll(&env.rclock, 100000) == kIOReturnSuccess);
    CHECK(uc.liveObjects() == 0);
}

void testSmmuObserveRetryAndPhysIndex() {
    // PR #38: inject 2 transient StateMismatch errors during vm.attach()->observe() with ttbr0_switched=1.
    for (int i = 0; i < 12; ++i) native_adreno_smmu_observe_diag[i] = 0;
    {
        EnvFixture env_retry;
        gObserveInjectRemaining = 2;
        CHECK(env_retry.init(false, 1, true));
        CHECK(native_adreno_smmu_observe_diag[0] == 1);
        CHECK(native_adreno_smmu_observe_diag[1] == 2);
        CHECK(native_adreno_smmu_observe_diag[2] == 2);
        CHECK((native_adreno_smmu_observe_diag[11] & 0x1000u) != 0u);
    }

    // >64 consecutive StateMismatch -> attach fails cleanly and records failure in diag[11].
    {
        EnvFixture env_fail;
        gObserveInjectRemaining = 65;
        CHECK(!env_fail.init(false, 1, true));
        CHECK((native_adreno_smmu_observe_diag[11] & 0x1000u) == 0u);
        gObserveInjectRemaining = 0;
        (void)env_fail.table_pages.release();
    }

    // PR #36: publishManifest over imported BO hits O(pages) phys_index_ path cleanly without poisoning.
    EnvFixture env;
    CHECK(env.init(false));
    NativeAdrenoMemory bo3;
    CHECK(bo3.importTask(nullptr, 0x30020000ull, 8192, 36, 8192, nullptr) == kIOReturnSuccess);
    uint64_t h3 = 0;
    CHECK(env.vm.map(&bo3, 0, 0x20000000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, &h3) == kIOReturnSuccess);
    NativeAdrenoVmManifestAccess acc{};
    acc.handle = h3;
    acc.offset_pages = 0;
    acc.pages_and_flags = 2u | NativeAdrenoAccessRead | NativeAdrenoAccessWrite;
    acc.cpu_tag = 1u;
    CHECK(env.vm.publishManifest(&acc, 1, true, true) == kIOReturnSuccess);
    CHECK(env.vm.unmap(h3) == kIOReturnSuccess);
    CHECK(bo3.release() == kIOReturnSuccess);
}

void testImportRwCoherentFixA() {
    const uint32_t saved_io = native_adreno_io_coherent;
    const uint32_t saved_owned = native_adreno_owned_coherent;
    const uint32_t saved_rw = native_adreno_import_rw_coherent;

    native_adreno_io_coherent = 1u;
    native_adreno_owned_coherent = 1u;
    native_adreno_import_rw_coherent = ~0u;

    {
        EnvFixture env;
        CHECK(env.init(false));

        NativeAdrenoUserClient app;
        CHECK(app.open(NativeAdrenoAbiVersion, &env.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);
        app.setRenderServer(false);
        NativeAdrenoAbiParams params{};
        CHECK(app.query(&params) == kIOReturnSuccess);
        CHECK((params.flags & NativeAdrenoParamsImportRwCoherent) != 0u);

        NativeAdrenoUserClient ws;
        CHECK(ws.open(NativeAdrenoAbiVersion, &env.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);
        ws.setRenderServer(true);
        NativeAdrenoAbiParams ws_params{};
        CHECK(ws.query(&ws_params) == kIOReturnSuccess);
        CHECK((ws_params.flags & NativeAdrenoParamsImportRwCoherent) == 0u);

        // App client: RW WB-IS (writeback=1, shareability=3) succeeds on cached import.
        NativeAdrenoAbiBoImport imp{};
        imp.address = 0x50000000ull;
        imp.bytes = 4096;
        NativeAdrenoAbiBoAllocReply imp_rep{};
        CHECK(app.importBo(&imp, reinterpret_cast<void *>(0x1), &imp_rep) == kIOReturnSuccess);

        NativeAdrenoAbiBoMap mreq{};
        mreq.handle = imp_rep.handle;
        mreq.iova = 0x30000000ull;
        mreq.permissions = ArmSmmu4KRead | ArmSmmu4KWrite;
        mreq.writeback = 1u;
        mreq.shareability = 3u;
        NativeAdrenoAbiBoMapReply mrep{};
        CHECK(app.dispatch(NativeAdrenoMethodBoMap, &mreq, sizeof(mreq), &mrep, sizeof(mrep), &env.rclock) == kIOReturnSuccess);

        // Non-IS (shareability=2) with writeback=1 -> rejected on a fresh import.
        NativeAdrenoAbiBoImport imp_nonis{};
        imp_nonis.address = 0x50010000ull;
        imp_nonis.bytes = 4096;
        NativeAdrenoAbiBoAllocReply imp_nonis_rep{};
        CHECK(app.importBo(&imp_nonis, reinterpret_cast<void *>(0x1), &imp_nonis_rep) == kIOReturnSuccess);
        mreq.handle = imp_nonis_rep.handle;
        mreq.iova = 0x30010000ull;
        mreq.shareability = 2u;
        CHECK(app.dispatch(NativeAdrenoMethodBoMap, &mreq, sizeof(mreq), &mrep, sizeof(mrep), &env.rclock) == kIOReturnBadArgument);

        // Owner uncached imported BO -> writeback=1 RW rejected.
        gImportUncachedNext = true;
        NativeAdrenoAbiBoImport imp_uc{};
        imp_uc.address = 0x50020000ull;
        imp_uc.bytes = 4096;
        NativeAdrenoAbiBoAllocReply imp_uc_rep{};
        CHECK(app.importBo(&imp_uc, reinterpret_cast<void *>(0x1), &imp_uc_rep) == kIOReturnSuccess);
        gImportUncachedNext = false;
        mreq.handle = imp_uc_rep.handle;
        mreq.iova = 0x30020000ull;
        mreq.shareability = 3u;
        CHECK(app.dispatch(NativeAdrenoMethodBoMap, &mreq, sizeof(mreq), &mrep, sizeof(mrep), &env.rclock) == kIOReturnBadArgument);

        // Render server (WindowServer) -> writeback=1 RW rejected on imported BO.
        NativeAdrenoAbiBoImport ws_imp{};
        ws_imp.address = 0x50030000ull;
        ws_imp.bytes = 4096;
        NativeAdrenoAbiBoAllocReply ws_imp_rep{};
        CHECK(ws.importBo(&ws_imp, reinterpret_cast<void *>(0x1), &ws_imp_rep) == kIOReturnSuccess);
        mreq.handle = ws_imp_rep.handle;
        mreq.iova = 0x30030000ull;
        mreq.writeback = 1u;
        mreq.shareability = 3u;
        CHECK(ws.dispatch(NativeAdrenoMethodBoMap, &mreq, sizeof(mreq), &mrep, sizeof(mrep), &env.rclock) == kIOReturnBadArgument);

        // Kill-switch native_adreno_import_rw_coherent=0 hides param and rejects writeback=1 RW.
        native_adreno_import_rw_coherent = 0u;
        CHECK(app.query(&params) == kIOReturnSuccess);
        CHECK((params.flags & NativeAdrenoParamsImportRwCoherent) == 0u);
        CHECK(app.releaseAll(&env.rclock, 100000) == kIOReturnSuccess);
        CHECK(ws.releaseAll(&env.rclock, 100000) == kIOReturnSuccess);
    }

    native_adreno_io_coherent = saved_io;
    native_adreno_owned_coherent = saved_owned;
    native_adreno_import_rw_coherent = saved_rw;
}

void testUnlockedTwoPhaseRetireFixB() {
    const uint32_t saved_io = native_adreno_io_coherent;
    native_adreno_io_coherent = 0u; // force needsAcquireWork() == true on non-coherent imported RW BO

    {
        EnvFixture env;
        CHECK(env.init(false));

        NativeAdrenoMemory ib, imp;
        CHECK(ib.allocate(4096, 36, false, 4096) == kIOReturnSuccess);
        CHECK(imp.importTask(nullptr, 0x60000000ull, 8192, 36, 8192, nullptr) == kIOReturnSuccess);
        uint64_t ib_h = 0, imp_h = 0;
        CHECK(env.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &ib_h) == kIOReturnSuccess);
        CHECK(env.vm.map(&imp, 0, 0x10010000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, &imp_h) == kIOReturnSuccess);

        NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 64};
        uint32_t f1 = 0, f2 = 0;
        CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f1, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
        CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f2, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
        CHECK(env.submit.outstanding() == 2);

        // Mark both f1 and f2 completed on ring 0.
        env.hw.fence0[1] = f2;
        NativeAdrenoSubmit::RetireBatch batch{};
        CHECK(env.submit.beginRetireCompleted(&batch) == kIOReturnSuccess);
        // f1 and f2 both collect; f1/f2 marked retiring=true, imp pinned against unmap.
        CHECK(batch.job_count >= 1 && batch.acquire_count >= 1);
        CHECK(env.submit.hasAnyRetiring());
        CHECK(env.submit.hasRetiringFenceAtOrBefore(f1));
        CHECK(env.vm.unmap(imp_h) == kIOReturnBusy);

        // Full submit exclusion + wait/observeFence guard while retiring.
        uint32_t f_busy = 0;
        CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f_busy, &env.rclock, nullptr, 0, false, false, false) == kIOReturnBusy);
        CHECK(env.submit.wait(f1, &env.rclock, 0) == kIOReturnBusy);
        CHECK(env.submit.observeFence(f1, &env.rclock, 0) == kIOReturnBusy);

        // Run unlocked dc civac phase then finish.
        const uint64_t acq_before = gTotalAcquireCalls;
        for (size_t i = 0; i < batch.acquire_count; ++i) {
            auto &it = batch.acquires[i];
            it.status = it.memory->acquireDeviceWrites(it.offset, it.bytes, NativeAdrenoPhaseComplete);
        }
        CHECK(gTotalAcquireCalls == acq_before + batch.acquire_count);
        CHECK(env.submit.finishRetireCompleted(batch) == kIOReturnSuccess);
        CHECK(!env.submit.hasAnyRetiring());
        if (env.submit.outstanding() > 0) {
            NativeAdrenoSubmit::RetireBatch batch2{};
            CHECK(env.submit.beginRetireCompleted(&batch2) == kIOReturnSuccess);
            for (size_t i = 0; i < batch2.acquire_count; ++i) {
                auto &it = batch2.acquires[i];
                it.status = it.memory->acquireDeviceWrites(it.offset, it.bytes, NativeAdrenoPhaseComplete);
            }
            CHECK(env.submit.finishRetireCompleted(batch2) == kIOReturnSuccess);
        }
        CHECK(env.submit.outstanding() == 0);
        CHECK(env.vm.unmap(imp_h) == kIOReturnSuccess);

        // Abort path unpins maint_pins and clears job.retiring cleanly.
        CHECK(env.vm.map(&imp, 0, 0x10010000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, &imp_h) == kIOReturnSuccess);
        uint32_t f3 = 0;
        CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f3, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
        env.hw.fence0[1] = f3;
        NativeAdrenoSubmit::RetireBatch batch_abort{};
        CHECK(env.submit.beginRetireCompleted(&batch_abort) == kIOReturnSuccess);
        CHECK(env.submit.hasAnyRetiring());
        env.submit.abortRetireBatch(batch_abort);
        CHECK(!env.submit.hasAnyRetiring());
        CHECK(env.submit.retireCompleted(false) == kIOReturnSuccess);
        CHECK(env.submit.outstanding() == 0);

        CHECK(env.vm.unmap(imp_h) == kIOReturnSuccess);
        CHECK(env.vm.unmap(ib_h) == kIOReturnSuccess);
        CHECK(imp.release() == kIOReturnSuccess);
        CHECK(ib.release() == kIOReturnSuccess);
        CHECK(env.submit.detach() == kIOReturnSuccess);
    }

    native_adreno_io_coherent = saved_io;
}

static void writeLe32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v & 0xffu);
    p[1] = uint8_t((v >> 8) & 0xffu);
    p[2] = uint8_t((v >> 16) & 0xffu);
    p[3] = uint8_t((v >> 24) & 0xffu);
}
static void writeLe64(uint8_t *p, uint64_t v) {
    writeLe32(p, uint32_t(v & 0xffffffffu));
    writeLe32(p + 4, uint32_t(v >> 32));
}

void testUbwcScanoutMetadata() {
    gHostUbwcSlots.clear();
    gHostDpuSeenPas.clear();
    EnvFixture env;
    CHECK(env.init(false));

    NativeAdrenoUserClient uc;
    CHECK(uc.open(NativeAdrenoAbiVersion, &env.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);

    // Import anchor (3200x2136 tight) & companion (UBWC4 padded 27,582,464 B aligned to 4K = 27,582,464) + oversized inplace
    const uint32_t ubwcOffset = 139264u;
    const uint32_t ubwcPitch = 12800u;
    const uint32_t ubwcFlagPitch = 256u;
    const uint32_t ubwcTotal = 27582464u;

    NativeAdrenoAbiBoImport anchor_req{0x60000000ull, 27340800u};
    NativeAdrenoAbiBoAllocReply anchor_rep{};
    CHECK(uc.importBo(&anchor_req, reinterpret_cast<void *>(0x1), &anchor_rep) == kIOReturnSuccess);
    NativeAdrenoAbiBoImport comp_req{0x62000000ull, ubwcTotal};
    NativeAdrenoAbiBoAllocReply comp_rep{};
    CHECK(uc.importBo(&comp_req, reinterpret_cast<void *>(0x1), &comp_rep) == kIOReturnSuccess);

    // 1. DPUQ rejects unseen PAs (kIOReturnNotFound), succeeds once display scanout notes the PA,
    //    and forgets it again on native_adreno_ubwc_forget_pa(); wrong length or owned BO returns kIOReturnBadArgument.
    NativeAdrenoAbiMetadata meta{};
    meta.handle = anchor_rep.handle;
    meta.bytes = 4;
    std::memcpy(meta.text, "DPUQ", 4);
    const uint64_t anchorPa = uc.memoryOf(anchor_rep.handle)->spans()[0].physical;
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnNotFound);
    native_adreno_dpu_note_pa(anchorPa);
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    native_adreno_ubwc_forget_pa(anchorPa);
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnNotFound);
    native_adreno_dpu_note_pa(anchorPa);
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnSuccess);

    meta.bytes = 5;
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnBadArgument);

    NativeAdrenoAbiBoAlloc owned_req{8192, 12, 0};
    NativeAdrenoAbiBoAllocReply owned_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoAlloc, &owned_req, sizeof(owned_req), &owned_rep, sizeof(owned_rep), &env.rclock) == kIOReturnSuccess);
    meta.handle = owned_rep.handle;
    meta.bytes = 4;
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnBadArgument);

    // 2. UBWC (28 B) registers companion by anchor PA.
    meta = {};
    meta.handle = anchor_rep.handle;
    meta.bytes = 28;
    std::memcpy(meta.text, "UBWC", 4);
    writeLe64(reinterpret_cast<uint8_t *>(meta.text) + 4, comp_rep.handle);
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 12, ubwcOffset);
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 16, ubwcPitch);
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 20, ubwcFlagPitch);
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 24, ubwcTotal);
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnSuccess);

    MuyuGpuUbwcQuery q{};
    CHECK(native_adreno_ubwc_lookup(anchorPa, &q));
    CHECK(q.found && q.companion != nullptr && q.pixelOffset == ubwcOffset && q.pixelPitch == ubwcPitch &&
          q.flagPitch == ubwcFlagPitch && q.totalBytes == ubwcTotal);

    // 3. Reject bad alignment (non-256-aligned pixel pitch) and oversized totalBytes.
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 16, 12864u);
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnBadArgument);

    // 4. Freeing companion BO forgets the PA pairing!
    NativeAdrenoAbiBoFree free_comp{comp_rep.handle};
    CHECK(uc.dispatch(NativeAdrenoMethodBoFree, &free_comp, sizeof(free_comp), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    CHECK(!native_adreno_ubwc_lookup(anchorPa, &q));

    // 5. UBWI (20 B) via ephemeral 4096-byte anchor BO (matches link_scanout_address()):
    //    - freeing the 4096 B anchor handle (whether registered or duplicate) MUST keep the slot
    //      alive so NativeGopDisplay does not scan out raw UBWC4 bytes as linear '&BGA',
    //    - freeing the full-size (> 4 KiB) imported BO for that PA MUST release the slot (no ABA),
    //    - undersized non-4KiB anchor (8192 B < totalBytes) is rejected.
    NativeAdrenoAbiBoImport probe_req{0x64000000ull, 4096u};
    NativeAdrenoAbiBoAllocReply probe_rep{};
    CHECK(uc.importBo(&probe_req, reinterpret_cast<void *>(0x1), &probe_rep) == kIOReturnSuccess);
    meta = {};
    meta.handle = probe_rep.handle;
    meta.bytes = 20;
    std::memcpy(meta.text, "UBWI", 4);
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 4, ubwcOffset);
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 8, ubwcPitch);
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 12, ubwcFlagPitch);
    writeLe32(reinterpret_cast<uint8_t *>(meta.text) + 16, ubwcTotal);
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    const uint64_t probePa = uc.memoryOf(probe_rep.handle)->spans()[0].physical;

    NativeAdrenoAbiBoImport alias_req{0x64000000ull, 4096u};
    NativeAdrenoAbiBoAllocReply alias_rep{};
    CHECK(uc.importBo(&alias_req, reinterpret_cast<void *>(0x1), &alias_rep) == kIOReturnSuccess);
    gMem[uc.memoryOf(alias_rep.handle)]->span.physical = probePa;
    NativeAdrenoAbiBoFree free_alias{alias_rep.handle};
    CHECK(uc.dispatch(NativeAdrenoMethodBoFree, &free_alias, sizeof(free_alias), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    CHECK(native_adreno_ubwc_lookup(probePa, &q));
    CHECK(q.found && q.companion == nullptr && q.pixelOffset == ubwcOffset && q.totalBytes == ubwcTotal);

    NativeAdrenoAbiBoFree free_probe{probe_rep.handle};
    CHECK(uc.dispatch(NativeAdrenoMethodBoFree, &free_probe, sizeof(free_probe), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    CHECK(native_adreno_ubwc_lookup(probePa, &q));
    CHECK(q.found && q.companion == nullptr && q.pixelOffset == ubwcOffset && q.totalBytes == ubwcTotal);

    // Freeing the real full-size (> 4 KiB) imported IOSurface BO forgets the PA even though
    // UBWI was registered through a separate ephemeral 4 KiB anchor handle.
    NativeAdrenoAbiBoImport full_probe_req{0x64000000ull, ubwcTotal};
    NativeAdrenoAbiBoAllocReply full_probe_rep{};
    CHECK(uc.importBo(&full_probe_req, reinterpret_cast<void *>(0x1), &full_probe_rep) == kIOReturnSuccess);
    gMem[uc.memoryOf(full_probe_rep.handle)]->span.physical = probePa;
    NativeAdrenoAbiBoFree free_full_probe{full_probe_rep.handle};
    CHECK(uc.dispatch(NativeAdrenoMethodBoFree, &free_full_probe, sizeof(free_full_probe), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    CHECK(!native_adreno_ubwc_lookup(probePa, &q));

    // Undersized non-4KiB anchor (8192 B < totalBytes) rejected.
    NativeAdrenoAbiBoImport bad_sz_req{0x64800000ull, 8192u};
    NativeAdrenoAbiBoAllocReply bad_sz_rep{};
    CHECK(uc.importBo(&bad_sz_req, reinterpret_cast<void *>(0x1), &bad_sz_rep) == kIOReturnSuccess);
    meta.handle = bad_sz_rep.handle;
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnBadArgument);
    NativeAdrenoAbiBoFree free_bad_sz{bad_sz_rep.handle};
    CHECK(uc.dispatch(NativeAdrenoMethodBoFree, &free_bad_sz, sizeof(free_bad_sz), nullptr, 0, &env.rclock) == kIOReturnSuccess);

    NativeAdrenoAbiBoImport inplace_req{0x65000000ull, ubwcTotal};
    NativeAdrenoAbiBoAllocReply inplace_rep{};
    CHECK(uc.importBo(&inplace_req, reinterpret_cast<void *>(0x1), &inplace_rep) == kIOReturnSuccess);
    meta.handle = inplace_rep.handle;
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &meta, sizeof(meta), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    const uint64_t inplacePa = uc.memoryOf(inplace_rep.handle)->spans()[0].physical;
    CHECK(native_adreno_ubwc_lookup(inplacePa, &q));
    CHECK(q.found && q.companion == nullptr && q.pixelOffset == ubwcOffset && q.totalBytes == ubwcTotal);

    // Overwriting metadata text does NOT drop has_ubwc_reg: freeing still releases the slot.
    NativeAdrenoAbiMetadata overwrite{};
    overwrite.handle = inplace_rep.handle;
    overwrite.bytes = 4;
    std::memcpy(overwrite.text, "MISC", 4);
    CHECK(uc.dispatch(NativeAdrenoMethodSetMetadata, &overwrite, sizeof(overwrite), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    NativeAdrenoAbiBoFree free_inplace{inplace_rep.handle};
    CHECK(uc.dispatch(NativeAdrenoMethodBoFree, &free_inplace, sizeof(free_inplace), nullptr, 0, &env.rclock) == kIOReturnSuccess);
    CHECK(!native_adreno_ubwc_lookup(inplacePa, &q));

    CHECK(uc.releaseAll(&env.rclock, 1000) == kIOReturnSuccess);
    gHostUbwcSlots.clear();
}

static void testGpuRetireTraceEncoding() {
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(true, NativeAdrenoSubmit::RetireSourceOther, 0) == 0x000u);
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(true, NativeAdrenoSubmit::RetireSourceOther, 1) == 0x100u);
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(false, NativeAdrenoSubmit::RetireSourceOther, 0) == 0x001u);
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(false, NativeAdrenoSubmit::RetireSourceWait, 0) == 0x003u);
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(false, NativeAdrenoSubmit::RetireSourceWait, 1) == 0x103u);
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(false, NativeAdrenoSubmit::RetireSourceSubmit, 0) == 0x005u);
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(false, NativeAdrenoSubmit::RetireSourceSubmit, 1) == 0x105u);
    // Even if retire_from_irq_ remained set while g.retire_in_flight released g.lock, wait()/submit() keep polled source bits.
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(true, NativeAdrenoSubmit::RetireSourceWait, 0) == 0x003u);
    CHECK(NativeAdrenoSubmit::encodeRetireTrace(true, NativeAdrenoSubmit::RetireSourceSubmit, 1) == 0x105u);
}

static uint64_t gFakeSegTick = 0;
static uint64_t fakeSegClock() {
    gFakeSegTick += 100;
    return gFakeSegTick;
}

static void testSubmitSegTiming() {
    EnvFixture env;
    CHECK(env.init(false));
    NativeAdrenoMemory ib;
    CHECK(ib.allocate(4096, 36, false, 4096) == kIOReturnSuccess);
    uint64_t ib_h = 0;
    CHECK(env.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &ib_h) == kIOReturnSuccess);
    NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 64};

    // Disabled: no clock reads and zero segments.
    gFakeSegTick = 0;
    env.submit.setTimingEnabled(false, fakeSegClock);
    uint32_t f0 = 0;
    CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f0, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
    CHECK(gFakeSegTick == 0);
    CHECK(env.submit.lastSubmitSegs().retire_sync == 0);
    CHECK(env.submit.lastSubmitSegs().publish_manifest == 0);
    CHECK(env.submit.lastSubmitSegs().submit_framed == 0);

    // Enabled: all 3 inner segments measured cleanly.
    env.submit.setTimingEnabled(true, fakeSegClock);
    uint32_t f1 = 0;
    CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f1, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
    const NativeAdrenoSubmitSegs &segs = env.submit.lastSubmitSegs();
    CHECK(segs.retire_sync == 100);
    CHECK(segs.publish_manifest == 100);
    CHECK(segs.submit_framed == 100);
    CHECK(segs.retire_acq_sync == 0);
    env.submit.setTimingEnabled(false, nullptr);
    env.hw.fence0[1] = f1;
    CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);
}

static void testRingBudgetAndSubmitPackShadow() {
    EnvFixture env;
    CHECK(env.init(true, 1));
    auto dummyWriteTable = [](void *, uint64_t) -> IOReturn { return kIOReturnSuccess; };
    CHECK(env.submit.setTableSwitching(2, dummyWriteTable, nullptr) == kIOReturnSuccess);

    // Default OFF state & clamping check.
    CHECK(!env.submit.ringBudgetEnabled());
    CHECK(env.submit.ringMinSliceUs() == NativeAdrenoSubmit::PreemptMinSliceDefaultUs);
    CHECK(env.submit.ringMinSliceUs() == 1200u);
    CHECK(!env.submit.submitPackEnabled());
    CHECK(NativeAdrenoSubmit::PreemptSwitchTimeoutUs == 1000000u); // watchdog never lengthened

    // Clamp > 4000 us down to 4000 us.
    env.submit.setRingBudget(true, 9999u);
    CHECK(env.submit.ringBudgetEnabled());
    CHECK(env.submit.ringMinSliceUs() == 4000u);

    // Configure 1.2 ms Ring 1 min slice.
    env.submit.setRingBudget(true, 1200u);
    CHECK(env.submit.ringMinSliceUs() == 1200u);

    NativeAdrenoUserClient uc;
    CHECK(uc.open(NativeAdrenoAbiVersion, &env.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);
    gRoleOverride = PRIO_DARWIN_GPU_ALLOW;
    CHECK(uc.setPriority(0, 2) == kIOReturnSuccess);
    NativeAdrenoAbiBoAlloc ib_alloc{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply ib_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoAlloc, &ib_alloc, sizeof(ib_alloc), &ib_rep, sizeof(ib_rep), &env.rclock) == kIOReturnSuccess);
    NativeAdrenoAbiBoMap ib_map{ib_rep.handle, 0x10000000ull, 1u, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply ib_map_rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &ib_map, sizeof(ib_map), &ib_map_rep, sizeof(ib_map_rep), &env.rclock) == kIOReturnSuccess);

    // Submit-pack shadow hook (default OFF -> zero counts; ON -> tracks same-queue packable submits without altering fences).
    NativeAdrenoAbiSubmit sub{};
    sub.buffer_count = 1;
    sub.buffers[0] = {ib_rep.handle, ib_map_rep.iova, 64};
    NativeAdrenoAbiSubmitReply rep{};
    CHECK(uc.dispatch(NativeAdrenoMethodSubmit, &sub, sizeof(sub), &rep, sizeof(rep), &env.rclock) == kIOReturnSuccess);
    CHECK(env.submit.submitPackStats().logicalSubmits == 0u);

    env.submit.setSubmitPackEnabled(true);
    CHECK(uc.dispatch(NativeAdrenoMethodSubmit, &sub, sizeof(sub), &rep, sizeof(rep), &env.rclock) == kIOReturnSuccess);
    const uint32_t fA = rep.fence;
    CHECK(uc.dispatch(NativeAdrenoMethodSubmit, &sub, sizeof(sub), &rep, sizeof(rep), &env.rclock) == kIOReturnSuccess);
    CHECK(rep.fence != fA); // logical CB fence semantics preserved!
    CHECK(env.submit.submitPackStats().logicalSubmits == 2u);
    CHECK(env.submit.submitPackStats().packableCount == 1u);
    CHECK(env.submit.submitPackStats().physicalSubmits == 1u);
    CHECK(env.submit.submitPackStats().reductionPermille() == 500u);

    env.submit.setSubmitPackEnabled(false);
    CHECK(env.submit.submitPackStats().logicalSubmits == 0u);

    env.hw.fence0[1] = env.ring0.lastSubmitted();
    CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);

    // Ring 1 min-slice deferral test: trigger switch to Ring 1 while Ring 0 is idle,
    // complete switch at t=50000 us, submit to Ring 0 at t=50500 us (< 1200 us) -> deferred!
    CHECK(uc.setPriority(0, 2) == kIOReturnSuccess);
    env.hw.override_now_us = 50000ull;
    NativeAdrenoAbiQueue qreq{};
    NativeAdrenoAbiQueueReply qrep{};
    CHECK(uc.dispatch(NativeAdrenoMethodCreateQueue, &qreq, sizeof(qreq), &qrep, sizeof(qrep), &env.rclock) == kIOReturnSuccess);
    gRoleOverride = PRIO_DARWIN_GPU_BACKGROUND;
    sub.queue = qrep.queue;
    CHECK(uc.dispatch(NativeAdrenoMethodSubmit, &sub, sizeof(sub), &rep, sizeof(rep), &env.rclock) == kIOReturnSuccess);
    // Complete CP switch to ring 1 (clear STOP bit = 0) and run preemptIrq().
    env.hw.preempt_cntl = 0u;
    CHECK(env.submit.preemptIrq());
    auto rb = env.submit.ringBudgetStats();
    CHECK(rb.idle_drains >= 1u);

    // High-priority submit arriving 500 us later (within 1.2 ms slice) while ring 1 is pending is deferred.
    env.hw.override_now_us = 50500ull;
    gRoleOverride = PRIO_DARWIN_GPU_ALLOW;
    sub.queue = 0;
    CHECK(uc.dispatch(NativeAdrenoMethodSubmit, &sub, sizeof(sub), &rep, sizeof(rep), &env.rclock) == kIOReturnSuccess);
    rb = env.submit.ringBudgetStats();
    CHECK(rb.slice_deferrals >= 1u);

    // After 1.2 ms slice expires (t=51300 us), preemption back to Ring 0 proceeds.
    env.hw.override_now_us = 51300ull;
    CHECK(env.submit.retireCompleted() == kIOReturnSuccess);
    rb = env.submit.ringBudgetStats();
    CHECK(rb.high_preempts >= 1u);

    env.hw.preempt_cntl = 0u;
    (void)env.submit.preemptIrq();
    gRoleOverride = 0;
    env.hw.fence0[1] = env.ring0.lastSubmitted();
    env.hw.fence1[1] = env.ring1.lastSubmitted();
    CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);
    env.submit.setRingBudget(false, NativeAdrenoSubmit::PreemptMinSliceDefaultUs);
}

void testZ31CoherencyAndUpstreamRegressions() {
    const uint32_t saved_io = native_adreno_io_coherent;
    const uint32_t saved_owned = native_adreno_owned_coherent;
    const uint32_t saved_rw = native_adreno_import_rw_coherent;
    const int saved_role = gRoleOverride;

    // 1. writeback=0 RW import MUST NOT skip publishMapped()/publishManifest()/acquireImported() when io_coherent=1.
    native_adreno_io_coherent = 1u;
    native_adreno_owned_coherent = 0u;
    native_adreno_import_rw_coherent = 1u;
    {
        EnvFixture env;
        CHECK(env.init(false));

        NativeAdrenoMemory imp_rw;
        CHECK(imp_rw.importTask(nullptr, 0x70000000ull, 4096, 36, 4096, nullptr) == kIOReturnSuccess);
        uint64_t rw_h = 0;
        CHECK(env.vm.map(&imp_rw, 0, 0x20000000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, &rw_h) == kIOReturnSuccess);

        const uint64_t pub0 = gMem[&imp_rw]->publish_calls;
        CHECK(env.vm.publishMapped() == kIOReturnSuccess);
        CHECK(gMem[&imp_rw]->publish_calls == pub0 + 1);

        NativeAdrenoVmManifestAccess acc{rw_h, 0u, 1u | NativeAdrenoAccessWrite, 0x1111ull};
        CHECK(env.vm.publishManifest(&acc, 1, true, true) == kIOReturnSuccess);
        CHECK(gMem[&imp_rw]->publish_calls == pub0 + 2);

        CHECK(env.vm.needsAcquireWork());
        const uint64_t acq0 = gTotalAcquireCalls;
        CHECK(env.vm.acquireImported() == kIOReturnSuccess);
        CHECK(gTotalAcquireCalls == acq0 + 1);

        // 2. RO ownerUncached import MUST NEVER be promoted to WB-IS (writeback=1, shareability=3),
        //    and explicit writeback=1 on RO ownerUncached MUST be rejected.
        NativeAdrenoUserClient uc;
        CHECK(uc.open(NativeAdrenoAbiVersion, &env.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);
        gImportUncachedNext = true;
        NativeAdrenoAbiBoImport ireq{};
        ireq.address = 0x70010000ull;
        ireq.bytes = 4096;
        NativeAdrenoAbiBoAllocReply irep{};
        CHECK(uc.importBo(&ireq, reinterpret_cast<void *>(0x1), &irep) == kIOReturnSuccess);
        gImportUncachedNext = false;

        NativeAdrenoAbiBoMap mreq{};
        mreq.handle = irep.handle;
        mreq.iova = 0x20010000ull;
        mreq.permissions = ArmSmmu4KRead;
        mreq.writeback = 1u;
        mreq.shareability = 3u;
        NativeAdrenoAbiBoMapReply mrep{};
        CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &mreq, sizeof(mreq), &mrep, sizeof(mrep), &env.rclock) == kIOReturnBadArgument);

        mreq.writeback = 0u;
        mreq.shareability = 3u;
        CHECK(uc.dispatch(NativeAdrenoMethodBoMap, &mreq, sizeof(mreq), &mrep, sizeof(mrep), &env.rclock) == kIOReturnSuccess);
        // kindAt bit 4 (16u) is coherentMapping(writeback): must be 0!
        CHECK((env.vm.kindAt(0x20010000ull) & 16u) == 0u);

        // 3. PRIO_DARWIN_GPU_DENY maps to background priority in submitPriority().
        CHECK(uc.setPriority(0u, 2u) == kIOReturnSuccess);
        gRoleOverride = PRIO_DARWIN_GPU_DENY;
        CHECK(uc.submitPriority() == 2);
        gRoleOverride = PRIO_DARWIN_GPU_ALLOW;
        CHECK(uc.submitPriority() == 0);

        CHECK(uc.releaseAll(&env.rclock, 1000) == kIOReturnSuccess);
        CHECK(env.vm.unmap(rw_h) == kIOReturnSuccess);
        CHECK(imp_rw.release() == kIOReturnSuccess);
    }

    // 4. bvProgressState() stops false hang detection, ringIndexForFence() returns actual ring,
    //    and recover() clears recovering_ on failure.
    native_adreno_vm_now_us = nullptr;
    {
        EnvFixture env;
        CHECK(env.init(true, 2, true));
        auto dummyWriteTable = [](void *, uint64_t) -> IOReturn { return kIOReturnSuccess; };
        CHECK(env.submit.setTableSwitching(2, dummyWriteTable, nullptr) == kIOReturnSuccess);
        NativeAdrenoMemory ib;
        CHECK(ib.allocate(4096, 36, false, 4096) == kIOReturnSuccess);
        uint64_t ib_h = 0;
        CHECK(env.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &ib_h) == kIOReturnSuccess);

        NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 64};
        env.submit.nextPriority(0);
        uint32_t f0 = 0, f1 = 0;
        CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f0, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
        env.submit.nextPriority(2);
        CHECK(env.submit.submit(&env.vm, &sb, 1, 2, &f1, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
        CHECK(env.submit.ringIndexForFence(f0) == 0u);
        CHECK(env.submit.ringIndexForFence(f1) == 1u);

        // First hangCheck records fence=0 and progress_retries=0.
        bool hung = false;
        env.hw.bv_rptr = 10u;
        env.hw.bv_ib1_rem = 100u;
        CHECK(env.submit.hangCheck(&hung) == kIOReturnSuccess && !hung);
        // BR registers stay flat, only BV advances -> must NOT be reported hung.
        env.hw.bv_rptr = 11u;
        env.hw.bv_ib1_rem = 96u;
        CHECK(env.submit.hangCheck(&hung) == kIOReturnSuccess && !hung);

        // recover() error path must always clear recovering_ flag.
        auto failRestart = [](void *, NativeAdrenoRing *, uint32_t) -> IOReturn { return kIOReturnIOError; };
        NativeAdrenoRecovery rec{};
        CHECK(env.submit.recover(failRestart, nullptr, &env.rclock, &rec) != kIOReturnSuccess);
        CHECK(!env.submit.recovering());
        // Restore unpoisoned state before EnvFixture teardown.
        CHECK(env.submit.resetAfterColdRestart(env.submit.lastIssuedFence()) == kIOReturnSuccess);

        env.hw.fence0[1] = env.ring0.lastSubmitted();
        env.hw.fence1[1] = env.ring1.lastSubmitted();
        CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);
        CHECK(env.vm.unmap(ib_h) == kIOReturnSuccess);
        CHECK(ib.release() == kIOReturnSuccess);
    }

    native_adreno_io_coherent = saved_io;
    native_adreno_owned_coherent = saved_owned;
    native_adreno_import_rw_coherent = saved_rw;
    gRoleOverride = saved_role;
}

void testZ33WcRecoveryAndRingRouting() {
    native_adreno_vm_now_us = nullptr;
    {
        EnvFixture env;
        CHECK(env.init(true, 1, true));
        auto dummyWriteTable = [](void *, uint64_t) -> IOReturn { return kIOReturnSuccess; };
        CHECK(env.submit.setTableSwitching(2, dummyWriteTable, nullptr) == kIOReturnSuccess);

        NativeAdrenoMemory ib;
        CHECK(ib.allocateSystem(4096, 36, 4096, true, nullptr) == kIOReturnSuccess);
        uint64_t ib_h = 0;
        CHECK(env.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &ib_h) == kIOReturnSuccess);

        // 1. Unset priority (-1) routes to Ring 1 even in preemption mode 1 (protects WindowServer Ring 0).
        NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 64};
        env.submit.nextPriority(0);
        uint32_t f_ws = 0, f_bg = 0;
        CHECK(env.submit.submit(&env.vm, &sb, 1, 10, &f_ws, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
        env.submit.nextPriority(-1);
        CHECK(env.submit.submit(&env.vm, &sb, 1, 11, &f_bg, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
        CHECK(env.submit.ringIndexForFence(f_ws) == 0u);
        CHECK(env.submit.ringIndexForFence(f_bg) == 1u);

        // 2. displayFencesLockFree tracks Ring 0 / ws_fence while preemption is enabled and Ring 1 is still pending.
        uint32_t dsub = 0, dret = 0;
        CHECK(env.submit.displayFencesLockFree(f_ws, &dsub, &dret));
        CHECK(dsub == f_ws && dret == 0u);
        // Complete Ring 0 only while Ring 1 stays pending: display sees f_ws completed without stalling on Ring 1!
        env.hw.fence0[1] = f_ws;
        CHECK(env.submit.displayFencesLockFree(f_ws, &dsub, &dret));
        CHECK(dsub == f_ws && dret == f_ws);

        // 3. Targeted WC reassertion on a mapped BO reports is_system + pmap_cache_attributes + reset count.
        gFakeReassertReset = 1;
        gFakeQueryCacheAttr = 0x2u;  // VM_WIMG_DEFAULT (drifted from WC)
        uint32_t boReset = 0;
        bool isSystem = false;
        unsigned int pmapAttr = 0;
        CHECK(env.vm.reassertWriteCombinedAt(0x10000000ull, &boReset, &isSystem, &pmapAttr) == kIOReturnSuccess);
        CHECK(boReset == 1u && isSystem && pmapAttr == 0x2u);
        CHECK(ib.wcReasserted());
        gFakeReassertReset = 0;

        // Dirty WC recovery counter starts at 0 and increments per hit.
        CHECK(env.vm.wcDirtyRecoveries() == 0u);
        CHECK(env.vm.noteWcDirtyRecovery() == 1u);
        CHECK(env.vm.noteWcDirtyRecovery() == 2u);
        CHECK(env.vm.writeCombinedTrusted());

        env.hw.fence1[1] = env.ring1.lastSubmitted();
        CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);
        CHECK(env.vm.unmap(ib_h) == kIOReturnSuccess);
        CHECK(ib.release() == kIOReturnSuccess);
    }
}

void testZ35PoisonRecoveryAndDiagnostics() {
    EnvFixture env;
    CHECK(env.init(false, 0, false));
    NativeAdrenoMemory ib;
    CHECK(ib.allocateSystem(4096, 36, 4096, true, nullptr) == kIOReturnSuccess);
    uint64_t ib_h = 0;
    CHECK(env.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &ib_h) == kIOReturnSuccess);
    NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 64};
    uint32_t f0 = 0;
    CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f0, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);

    // Poison via failed recover() restart and verify reason tracking + bounded hangCheck recovery.
    auto failRestart = [](void *, NativeAdrenoRing *, uint32_t) -> IOReturn { return kIOReturnIOError; };
    NativeAdrenoRecovery rec{};
    CHECK(env.submit.recover(failRestart, nullptr, &env.rclock, &rec) != kIOReturnSuccess);
    CHECK(env.submit.poisoned());
    CHECK(env.submit.poisonReason() == NativeAdrenoSubmit::PoisonRecover);

    // hangCheck allows bounded recovery (up to kMaxPoisonRecoverAttempts=3), then refuses.
    bool hung = false;
    for (uint32_t i = 0; i < NativeAdrenoSubmit::kMaxPoisonRecoverAttempts; ++i) {
        hung = false;
        CHECK(env.submit.hangCheck(&hung) == kIOReturnSuccess && hung);
    }
    hung = false;
    CHECK(env.submit.hangCheck(&hung) == kIOReturnNotReady && !hung);
    CHECK(env.submit.poisonRecoverAttempts() == NativeAdrenoSubmit::kMaxPoisonRecoverAttempts);

    // resetAfterColdRestart clears poisoned_, poisonReason_, and poisonRecoverAttempts_.
    CHECK(env.submit.resetAfterColdRestart(env.submit.lastIssuedFence()) == kIOReturnSuccess);
    CHECK(!env.submit.poisoned());
    CHECK(env.submit.poisonReason() == NativeAdrenoSubmit::PoisonNone);
    CHECK(env.submit.poisonRecoverAttempts() == 0u);

    // Re-poison and confirm recover() succeeds on a poisoned submit object.
    CHECK(env.submit.recover(failRestart, nullptr, &env.rclock, &rec) != kIOReturnSuccess);
    CHECK(env.submit.poisoned());
    auto okRestart = [](void *, NativeAdrenoRing *r, uint32_t completed) -> IOReturn {
        return r->restart(completed);
    };
    rec = {};
    CHECK(env.submit.recover(okRestart, nullptr, &env.rclock, &rec) == kIOReturnSuccess);
    CHECK(!env.submit.poisoned());
    CHECK(env.submit.poisonReason() == NativeAdrenoSubmit::PoisonNone);
    CHECK(env.submit.poisonRecoverAttempts() == 0u);

    env.hw.fence0[1] = env.ring0.lastSubmitted();
    CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);
    CHECK(env.vm.unmap(ib_h) == kIOReturnSuccess);
    CHECK(ib.release() == kIOReturnSuccess);
}

static uint32_t gFakeDramWord = 0u;
static uint32_t gFakeCachedWord = 0u;
static bool gFakeCachedFlushesDram = false;

static int fakeDramRead32(uint64_t, uint32_t *val) {
    if (!val) return 1;
    *val = gFakeDramWord;
    return 0;
}

static int fakeCachedRead32(uint64_t, uint32_t *val) {
    if (!val) return 1;
    *val = gFakeCachedWord;
    if (gFakeCachedFlushesDram) gFakeDramWord = gFakeCachedWord;
    return 0;
}

void testZ37CoherenceSampleDiagnostics() {
    const uint32_t saved_io = native_adreno_io_coherent;
    const uint32_t saved_owned = native_adreno_owned_coherent;
    auto saved_dram = native_adreno_dram_read32;
    auto saved_cached = native_adreno_cached_read32;
    const uint32_t saved_reset = gFakeReassertReset;
    const unsigned int saved_attr = gFakeQueryCacheAttr;
    native_adreno_dram_read32 = fakeDramRead32;
    native_adreno_cached_read32 = fakeCachedRead32;

    auto submitUntilSampled = [](EnvFixture &env, const NativeAdrenoSubmitBuffer &sb, uint32_t next_f) {
        const uint32_t before = native_adreno_coherence[0];
        for (uint32_t i = 0; i < 64u && native_adreno_coherence[0] == before; ++i) {
            uint32_t f = next_f;
            CHECK(env.submit.submit(&env.vm, &sb, 1, 1, &f, &env.rclock, nullptr, 0, false, false, false) == kIOReturnSuccess);
            env.hw.rptr0 = env.hw.wptr0;
            env.hw.fence0[0] = env.hw.wptr0;
            env.hw.fence0[1] = env.ring0.lastSubmitted();
            CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);
            next_f = f;
        }
        CHECK(native_adreno_coherence[0] == before + 1u);
    };

    // 1. IO-coherent WB-IS non-WC IB with freshly dirty CPU cache line (c=0x70e30001 u=0 v=0x70e30001):
    //    must stay m0 and must NOT trigger WC reassert or WC distrust.
    {
        EnvFixture env;
        CHECK(env.init(false, 0, false));
        native_adreno_io_coherent = 1u;
        native_adreno_owned_coherent = 1u;
        NativeAdrenoMemory ib;
        CHECK(ib.allocateSystem(4096, 36, 4096, false, nullptr) == kIOReturnSuccess);
        uint64_t ib_h = 0;
        CHECK(env.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 1u, 3u, &ib_h) == kIOReturnSuccess);
        bool isSystem = false;
        unsigned int pmapAttr = 0u;
        gFakeQueryCacheAttr = 0x2u;
        CHECK(env.vm.inspectAt(0x10000000ull, &isSystem, &pmapAttr));
        CHECK(isSystem && pmapAttr == 0x2u);
        CHECK(!env.vm.inspectAt(0x20000000ull, &isSystem, &pmapAttr));
        CHECK(!isSystem && pmapAttr == ~0u);
        CHECK(env.vm.kindAt(0x10000000ull) == 0x19u); // system | mapping (host stub) | coherentMapping

        const uint32_t m_before = native_adreno_coherence[4];
        const uint32_t wc_before = native_adreno_wc_reassert_hits[0];
        const uint32_t dist_before = native_adreno_wc_distrusted;
        gFakeDramWord = 0u;
        gFakeCachedWord = 0x70e30001u;
        gFakeCachedFlushesDram = true;
        NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 64};
        submitUntilSampled(env, sb, 1);
        CHECK(native_adreno_coherence[1] == 0x70e30001u);
        CHECK(native_adreno_coherence[2] == 0u);
        CHECK(native_adreno_coherence[3] == 0x70e30001u);
        CHECK(native_adreno_coherence[4] == m_before);
        CHECK(native_adreno_wc_reassert_hits[0] == wc_before);
        CHECK(native_adreno_wc_distrusted == dist_before);
        CHECK(env.vm.unmap(ib_h) == kIOReturnSuccess);
        CHECK(ib.release() == kIOReturnSuccess);
    }

    // 2. IO-coherent WB-IS non-WC IB where cached != before AND after != cached (stale clean / bad read):
    //    must fail-closed and increment m.
    {
        EnvFixture env;
        CHECK(env.init(false, 0, false));
        native_adreno_io_coherent = 1u;
        native_adreno_owned_coherent = 1u;
        NativeAdrenoMemory ib;
        CHECK(ib.allocateSystem(4096, 36, 4096, false, nullptr) == kIOReturnSuccess);
        uint64_t ib_h = 0;
        CHECK(env.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 1u, 3u, &ib_h) == kIOReturnSuccess);
        const uint32_t m_before = native_adreno_coherence[4];
        gFakeDramWord = 0u;
        gFakeCachedWord = 0x70e30001u;
        gFakeCachedFlushesDram = false; // DRAM stays 0 after dc civac
        NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 64};
        submitUntilSampled(env, sb, 1);
        CHECK(native_adreno_coherence[4] == m_before + 1u);
        CHECK(env.vm.unmap(ib_h) == kIOReturnSuccess);
        CHECK(ib.release() == kIOReturnSuccess);
    }

    // 3. WC IB (kind & 2u) with dirty CPU cache line (c=0x70e30001 u=0 v=0x70e30001):
    //    must STILL trigger late dirty WC recovery and increment m.
    {
        EnvFixture env;
        CHECK(env.init(false, 0, false));
        native_adreno_io_coherent = 0u;
        native_adreno_owned_coherent = 0u;
        NativeAdrenoMemory ib;
        CHECK(ib.allocateSystem(4096, 36, 4096, true, nullptr) == kIOReturnSuccess);
        uint64_t ib_h = 0;
        CHECK(env.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &ib_h) == kIOReturnSuccess);
        const uint32_t m_before = native_adreno_coherence[4];
        const uint32_t wc_before = native_adreno_wc_reassert_hits[0];
        gFakeReassertReset = 1u;
        gFakeDramWord = 0u;
        gFakeCachedWord = 0x70e30001u;
        gFakeCachedFlushesDram = true;
        NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 64};
        submitUntilSampled(env, sb, 1);
        CHECK(native_adreno_wc_reassert_hits[0] == wc_before + 1u);
        CHECK(native_adreno_coherence[4] == m_before + 1u);
        CHECK(env.vm.writeCombinedTrusted());
        CHECK(env.vm.unmap(ib_h) == kIOReturnSuccess);
        CHECK(ib.release() == kIOReturnSuccess);
    }

    native_adreno_io_coherent = saved_io;
    native_adreno_owned_coherent = saved_owned;
    native_adreno_dram_read32 = saved_dram;
    native_adreno_cached_read32 = saved_cached;
    gFakeReassertReset = saved_reset;
    gFakeQueryCacheAttr = saved_attr;
}

static uint32_t gTestIrqSeq = 0;
static uint32_t gTestSeenIrqSeq = 0;
static uint64_t gTestRingNow = 0;
static volatile uint32_t *gTestFenceBuf = nullptr;
static int testRaceAcquire(void *, volatile uint32_t *, size_t) {
    // Simulate GPU finishing + IRQ incrementing gTestIrqSeq right AFTER irq_seq was sampled
    // and BEFORE fence_[1] is read on the first poll.
    if (gTestIrqSeq == 10u) {
        gTestIrqSeq = 11u;
    }
    return 0;
}
static int testWaitIrq(uint32_t seenSeq) {
    gTestSeenIrqSeq = seenSeq;
    // Complete fence so wait() returns cleanly after checking seenSeq.
    if (gTestFenceBuf) gTestFenceBuf[1] = 1u;
    return 0;
}
static uint64_t testRingNow(void *) {
    gTestRingNow += 10u;
    return gTestRingNow;
}
static int testRingWr(void *, uint32_t, uint32_t) { return 0; }
static int testRingRd(void *, uint32_t, uint32_t *v) { *v = 0; return 0; }
static int testRingBar(void *) { return 0; }
static int testRingPub(void *, const volatile uint32_t *, size_t) { return 0; }

static void testZ39GpuCoreFixes() {
    // 1. NativeAdrenoRing::wait() & observeFence() sample irq_seq BEFORE cache_.acquire / fence_[1].
    {
        alignas(4096) uint32_t ringBuf[2048] = {};
        alignas(4096) uint32_t fenceBuf[1024] = {};
        NativeAdrenoRingIo io{nullptr, testRingWr, testRingRd, testRingBar, nullptr, nullptr};
        NativeAdrenoRingCache cache{nullptr, testRingPub, testRaceAcquire};
        NativeAdrenoRing ring;
        CHECK(ring.attach(&io, &cache, ringBuf, sizeof(ringBuf), 0x200000ull, fenceBuf, sizeof(fenceBuf), 0x300000ull) == kIOReturnSuccess);
        uint32_t nop = 0x70100000u;
        uint32_t fence = 0;
        CHECK(ring.submit(&nop, 1, &fence) == kIOReturnSuccess);
        gTestFenceBuf = fenceBuf;
        gTestIrqSeq = 10u;
        gTestSeenIrqSeq = 0u;
        gTestRingNow = 0u;
        fenceBuf[1] = 0u;
        NativeAdrenoRingClock clk{nullptr, testRingNow, nullptr, &gTestIrqSeq, testWaitIrq};
        CHECK(ring.wait(fence, &clk, 10000u, nullptr) == NativeAdrenoRingFenceComplete);
        CHECK(gTestSeenIrqSeq == 10u);  // pre-race seq, NOT 11!

        gTestIrqSeq = 10u;
        gTestSeenIrqSeq = 0u;
        fenceBuf[1] = 0u;
        CHECK(ring.observeFence(fence, &clk, 10000u, nullptr) == NativeAdrenoRingFenceComplete);
        CHECK(gTestSeenIrqSeq == 10u);
        gTestFenceBuf = nullptr;
        CHECK(ring.detach() == kIOReturnSuccess);
    }

    // 2. Repeated-hang sliding-window quarantine: non-render_server_ client VMs quarantined after 3 hangs
    //    within 60 s; hangs spaced >= 60 s apart reset window; render_server_ and kernel VMs exempt.
    {
        NativeAdrenoVm appVm;
        appVm.noteHang(true, 1000000ull);
        CHECK(!appVm.unusable() && appVm.hangs() == 1u && appVm.faults() == 0u);
        appVm.noteHang(true, 2000000ull);
        CHECK(!appVm.unusable() && appVm.hangs() == 2u && appVm.faults() == 0u);
        // Jump > 60 s: resets sliding window.
        appVm.noteHang(true, 62000000ull);
        CHECK(!appVm.unusable() && appVm.hangs() == 3u && appVm.faults() == 0u);
        appVm.noteHang(true, 63000000ull);
        CHECK(!appVm.unusable() && appVm.hangs() == 4u && appVm.faults() == 0u);
        appVm.noteHang(true, 64000000ull);
        CHECK(appVm.unusable() && appVm.hangs() == 5u && appVm.faults() == 1u);
        // Further hangs keep faults() latched at 1 (no double-count).
        appVm.noteHang(true, 65000000ull);
        CHECK(appVm.unusable() && appVm.hangs() == 6u && appVm.faults() == 1u);

        NativeAdrenoVm wsVm;
        wsVm.setRenderServer(true);
        CHECK(wsVm.isRenderServer());
        for (unsigned i = 0; i < 5u; ++i)
            wsVm.noteHang(true, 1000000ull + i * 1000ull);
        CHECK(!wsVm.unusable() && wsVm.hangs() == 5u && wsVm.faults() == 0u);

        NativeAdrenoVm kernelVm;
        for (unsigned i = 0; i < 5u; ++i)
            kernelVm.noteHang(false, 1000000ull + i * 1000ull);
        CHECK(!kernelVm.unusable() && kernelVm.hangs() == 5u && kernelVm.faults() == 0u);
    }

    // 3. Tunnel magic bounds & handoffOnly_ gate.
    {
        constexpr size_t kTableCount = NativeAdrenoTunnelTableCount;
        CHECK(nativeAdrenoTunnelAllowed(false, false, NativeAdrenoTunnelProbeMethod, kTableCount));
        CHECK(nativeAdrenoTunnelAllowed(true, false, NativeAdrenoTunnelProbeMethod, kTableCount));
        CHECK(!nativeAdrenoTunnelAllowed(false, false, 0u, kTableCount));
        CHECK(!nativeAdrenoTunnelAllowed(false, false, kTableCount + 1u, kTableCount));
        CHECK(!nativeAdrenoTunnelAllowed(false, false, 0xfffffffeu, kTableCount));
        for (uint32_t m = 1u; m <= kTableCount; ++m)
            CHECK(nativeAdrenoTunnelAllowed(false, false, m, kTableCount));
        CHECK(nativeAdrenoTunnelAllowed(true, false, 17u, kTableCount));
        CHECK(!nativeAdrenoTunnelAllowed(true, false, 1u, kTableCount));
        CHECK(!nativeAdrenoTunnelAllowed(true, false, 5u, kTableCount));
        CHECK(!nativeAdrenoTunnelAllowed(true, false, 9u, kTableCount));
        CHECK(nativeAdrenoTunnelAllowed(true, true, 9u, kTableCount));
        CHECK(nativeAdrenoTunnelAllowed(true, false, NativeAdrenoTunnelHandoffBase, kTableCount));
        CHECK(nativeAdrenoTunnelAllowed(true, false, NativeAdrenoTunnelHandoffLast, kTableCount));
        CHECK(!nativeAdrenoTunnelAllowed(true, false, NativeAdrenoTunnelHandoffLast + 1u, kTableCount));
        CHECK(nativeAdrenoTunnelAllowed(true, false, NativeAdrenoTunnelExportMethod, kTableCount));
        CHECK(nativeAdrenoTunnelAllowed(true, false, NativeAdrenoTunnelTraceMethod, kTableCount));
    }

    // 4. Opt-in muyu-gpu-priv-kbuf permissions helper (default 0 -> unprivileged).
    {
        CHECK(nativeAdrenoKbufPermissions(0u, false) == 5u);
        CHECK(nativeAdrenoKbufPermissions(1u, false) == 3u);
        CHECK(nativeAdrenoKbufPermissions(10u, false) == 3u);
        CHECK(nativeAdrenoKbufPermissions(0u, true) == (5u | uint32_t(ArmSmmu4KPrivileged)));
        CHECK(nativeAdrenoKbufPermissions(1u, true) == (3u | uint32_t(ArmSmmu4KPrivileged)));
        CHECK(uint32_t(ArmSmmu4KPrivileged) == 8u);
    }
}

} // namespace

int main() {
    testAbiLayoutAndMethods();
    testManifestAndSurfaceGen();
    testPreemptionRouting();
    testSmmuObserveRetryAndPhysIndex();
    testImportRwCoherentFixA();
    testUnlockedTwoPhaseRetireFixB();
    testUbwcScanoutMetadata();
    testGpuRetireTraceEncoding();
    testSubmitSegTiming();
    testRingBudgetAndSubmitPackShadow();
    testZ31CoherencyAndUpstreamRegressions();
    testZ33WcRecoveryAndRingRouting();
    testZ35PoisonRecoveryAndDiagnostics();
    testZ37CoherenceSampleDiagnostics();
    testZ39GpuCoreFixes();
    if (gFails) {
        std::fprintf(stderr, "muyu_submit_manifest_host: %d FAILURES\n", gFails);
        return 1;
    }
    std::printf("muyu_submit_manifest_host: ALL PASSED\n");
    return 0;
}
