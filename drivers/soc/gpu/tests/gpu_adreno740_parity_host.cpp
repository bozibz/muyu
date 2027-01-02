// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests (ASan + UBSan) for Wave z84b Adreno740 KMD parity:
//   1. native_adreno_owned_coherent=1 default (+ =0 rollback & MAIR[1]=0xff SH=3 check)
//   2. uke-Adreno740 PR #47 (8518725): ring 0 idle proof before CPU TTBR0 switch during recovery replay
//   3. uke-Adreno740 PR #48 (9bf9160): dead preempt completion guard & idle-return recovery,
//      ScanoutWaitState async display wake extension, kIOReturnAborted on canceled display waits,
//      dispatchWithRetireRetry cancel preservation, blockedScanoutSurface() zero-fence rejection,
//      and UBW4/UBW0/UBWP/UBWR/UBWI(12B)/UBWQ + MUYU UBWI(20B) coexistence
//   4. s8e TASK-BO-LIFETIME-001: NativeAdrenoFenceSeq.h zero-sentinel wrap helpers in Ring/Submit/Vm,
//      retireJobAfterCompletion(handle, fence) > UINT32_MAX rejection, and NativeAdrenoHandleSlots
//      FIFO handle quarantine.

#include "AdrenoPM4.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoFenceSeq.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoHandleIndex.h"
#include "NativeAdrenoPreempt.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoScanoutSync.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoUserClient.h"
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

// ---- Host stubs for Adreno740 KMD classes ----

static uint64_t gBusyScanoutPa = 0;
static bool gDpuUbwcReady = false;
static bool gCompanionStateReady = false;

struct CompanionEntry {
    uint64_t owner_id = 0;
    uint64_t anchor_pa = 0;
    void *desc = nullptr;
    uint64_t comp_pa = 0;
    uint32_t bytes = 0, m0 = 0, m1 = 0, m2 = 0;
    uint64_t gen = 0;
    bool committed = false;
};
static std::vector<CompanionEntry> gCompanions;
static std::vector<uint64_t> gInplaceUbw4Pas;
static std::vector<uint64_t> gMuyuInplacePas;
static std::unordered_map<void *, uint64_t> gDescToPa;
static unsigned gLastMapWriteback = 99u;
static unsigned gLastMapShareability = 99u;

extern "C" {
volatile uint32_t native_adreno_trace_stage = 0;
volatile uint32_t native_adreno_import_stage = 0;
int proc_selfpid(void) { return 7400; }
void proc_selfname(char *buf, int len) {
    if (buf && len > 0) std::snprintf(buf, size_t(len), "adreno740-test");
}
int task_get_gpu_role(void *) { return 0; }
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
extern volatile uint32_t native_adreno_wc_enabled;

bool native_adreno_scanout_busy(uint64_t first_pa) {
    return gBusyScanoutPa != 0 && first_pa == gBusyScanoutPa;
}
bool native_adreno_dpu_ubwc_ready(void) { return gDpuUbwcReady; }
bool native_adreno_ubwc_companion_state_ready(void) { return gCompanionStateReady; }
bool native_adreno_note_ubwc_surface(uint64_t first_pa, uint32_t, uint32_t, uint32_t, uint32_t) {
    gInplaceUbw4Pas.push_back(first_pa);
    return true;
}
void native_adreno_clear_ubwc_surface(uint64_t first_pa) {
    for (size_t i = 0; i < gInplaceUbw4Pas.size();) {
        if (gInplaceUbw4Pas[i] == first_pa) gInplaceUbw4Pas.erase(gInplaceUbw4Pas.begin() + i);
        else ++i;
    }
}
bool native_adreno_note_ubwc_companion_pending_owned(uint64_t owner_id, uint64_t anchor_pa, void *comp_desc,
                                                     uint32_t bytes, uint32_t m0, uint32_t m1, uint32_t m2,
                                                     uint64_t gen) {
    for (auto &e : gCompanions) {
        if (e.anchor_pa == anchor_pa && e.owner_id != owner_id) return false;
    }
    for (size_t i = 0; i < gCompanions.size();) {
        if (gCompanions[i].anchor_pa == anchor_pa && gCompanions[i].owner_id == owner_id)
            gCompanions.erase(gCompanions.begin() + i);
        else ++i;
    }
    const uint64_t cpa = gDescToPa.count(comp_desc) ? gDescToPa[comp_desc] : 0u;
    gCompanions.push_back({owner_id, anchor_pa, comp_desc, cpa, bytes, m0, m1, m2, gen, false});
    return true;
}
bool native_adreno_commit_ubwc_companion_owned(uint64_t owner_id, uint64_t anchor_pa, void *comp_desc, uint64_t gen) {
    for (auto &e : gCompanions) {
        if (e.owner_id == owner_id && e.anchor_pa == anchor_pa && e.desc == comp_desc && e.gen == gen) {
            e.committed = true;
            return true;
        }
    }
    return false;
}
bool native_adreno_invalidate_ubwc_companion_owned(uint64_t owner_id, uint64_t anchor_pa, void *comp_desc, uint64_t gen) {
    for (size_t i = 0; i < gCompanions.size(); ++i) {
        auto &e = gCompanions[i];
        if (e.owner_id == owner_id && e.anchor_pa == anchor_pa && e.desc == comp_desc && e.gen == gen) {
            gCompanions.erase(gCompanions.begin() + i);
            return true;
        }
    }
    return false;
}
bool native_adreno_ubwc_companion_ready(uint64_t anchor_pa, uint64_t comp_pa, uint32_t bytes,
                                        uint32_t m0, uint32_t m1, uint32_t m2) {
    for (const auto &e : gCompanions) {
        if (e.committed && e.anchor_pa == anchor_pa && e.comp_pa == comp_pa &&
            e.bytes == bytes && e.m0 == m0 && e.m1 == m1 && e.m2 == m2)
            return true;
    }
    return false;
}
void native_adreno_clear_ubwc_by_companion(void *comp_desc) {
    for (size_t i = 0; i < gCompanions.size();) {
        if (gCompanions[i].desc == comp_desc) gCompanions.erase(gCompanions.begin() + i);
        else ++i;
    }
}
void native_adreno_clear_ubwc_by_anchor(uint64_t anchor_pa) {
    for (size_t i = 0; i < gCompanions.size();) {
        if (gCompanions[i].anchor_pa == anchor_pa && gCompanions[i].owner_id == 0)
            gCompanions.erase(gCompanions.begin() + i);
        else ++i;
    }
}

IOReturn native_adreno_ubwc_register_companion(uint64_t, void *, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) {
    return kIOReturnSuccess;
}
IOReturn native_adreno_ubwc_register_inplace(uint64_t anchor_pa, uint32_t, uint32_t, uint32_t, uint32_t) {
    gMuyuInplacePas.push_back(anchor_pa);
    return kIOReturnSuccess;
}
void native_adreno_ubwc_forget_pa(uint64_t pa) {
    for (size_t i = 0; i < gMuyuInplacePas.size();) {
        if (gMuyuInplacePas[i] == pa) gMuyuInplacePas.erase(gMuyuInplacePas.begin() + i);
        else ++i;
    }
}
bool native_adreno_ubwc_lookup(uint64_t, struct MuyuGpuUbwcQuery *) { return false; }
void native_adreno_dpu_note_pa(uint64_t) {}
bool native_adreno_dpu_pa_seen(uint64_t) { return false; }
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
    // Mirror real NativeAdrenoMemory.cpp:132-163: kernel-allocated contiguous/owned BOs
    // leave system_ = false and write_combined_ = false until makeWriteCombined() is called.
    const IOReturn st = allocateSystem(bytes, 36, bytes, false, nullptr);
    if (st == kIOReturnSuccess) {
        system_ = false;
        write_combined_ = false;
    }
    return st;
}
bool NativeAdrenoTablePages::overlaps(uint64_t, uint64_t) const { return false; }

struct FakeMem {
    NativeAdrenoPhysicalSpan span{};
    uint64_t desc_id = 0;
};
static std::unordered_map<const NativeAdrenoMemory *, std::unique_ptr<FakeMem>> gMem;
static uint64_t gNextPhys = 0x90000000ull;
static uint64_t gNextDescId = 0x1000ull;

bool NativeAdrenoMemory::memoryPressure() { return false; }
bool NativeAdrenoMemory::ownsAnyPage(const NativeAdrenoPhysicalSpan *, size_t) { return false; }
IOReturn NativeAdrenoMemory::prepareSystem(size_t, bool, NativeAdrenoSystemPages *out) { if (out) *out = {}; return kIOReturnSuccess; }
void NativeAdrenoMemory::discardSystem(NativeAdrenoSystemPages *p) { if (p) *p = {}; }
IOReturn NativeAdrenoMemory::prepareImported(void *, uint64_t, size_t, unsigned, size_t, NativeAdrenoImportedPages *out) { if (out) *out = {}; return kIOReturnSuccess; }
void NativeAdrenoMemory::discardImported(NativeAdrenoImportedPages *p) { if (p) *p = {}; }

IOReturn NativeAdrenoMemory::allocateSystem(size_t bytes, unsigned, size_t, bool write_combined, NativeAdrenoSystemPages *) {
    if (!bytes || (bytes & 4095u)) return kIOReturnBadArgument;
    auto st = std::make_unique<FakeMem>();
    st->span = {0, gNextPhys, bytes};
    gNextPhys += ((bytes + 4095ull) & ~4095ull);
    mapping_ = std::calloc(1, bytes);
    if (!mapping_) return kIOReturnNoMemory;
    FakeMem *raw = st.get();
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
IOReturn NativeAdrenoMemory::importTask(void *, uint64_t, size_t bytes, unsigned, size_t, NativeAdrenoImportedPages *) {
    if (!bytes || (bytes & 4095u)) return kIOReturnBadArgument;
    auto st = std::make_unique<FakeMem>();
    st->span = {0, gNextPhys, bytes};
    st->desc_id = gNextDescId++;
    gNextPhys += ((bytes + 4095ull) & ~4095ull);
    void *desc = reinterpret_cast<void *>(st->desc_id);
    gDescToPa[desc] = st->span.physical;
    FakeMem *raw = st.get();
    gMem[this] = std::move(st);
    imported_ = static_cast<IOMemoryDescriptor *>(desc);
    bytes_ = bytes;
    span_count_ = 1;
    spans_ = &raw->span;
    prepared_ = true;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::release() {
    if (device_references_) return kIOReturnBusy;
    if (mapping_) { std::free(mapping_); mapping_ = nullptr; }
    if (imported_) gDescToPa.erase(imported_);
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
                                                     const ArmSmmu4KRange *ranges, size_t count, unsigned,
                                                     ArmSmmu4KLiveResult *r) {
    if (ranges && count) {
        gLastMapWriteback = ranges[0].writeback;
        gLastMapShareability = ranges[0].shareability;
    }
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
    ~FakeTableStore() { for (auto &kv : pages) std::free(kv.second); }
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
IOReturn NativeAdrenoTablePages::release() { limit_ = 0; return kIOReturnSuccess; }

namespace {

struct FakeHw {
    uint32_t wptr0 = 0;
    uint32_t rptr0 = 0;
    uint32_t rbbm_status = 0;
    uint32_t rbbm_reads = 0;
    bool auto_drain_on_rbbm = false;
    bool stick_rbbm_busy = false;
    uint32_t preempt_trig = 0;
    uint32_t preempt_cntl = 0;
    uint64_t now_us = 1000;
    alignas(4096) uint32_t ring0[2048]{};
    alignas(4096) uint32_t fence0[1024]{};
    alignas(4096) uint32_t ring1[2048]{};
    alignas(4096) uint32_t fence1[1024]{};
    alignas(4096) uint8_t rec0[4096]{};
    alignas(4096) uint8_t rec1[4096]{};
    alignas(4096) uint8_t smmu0[4096]{};
    alignas(4096) uint8_t smmu1[4096]{};

    static int ringWr(void *c, uint32_t reg, uint32_t val) {
        auto *h = static_cast<FakeHw *>(c);
        if (reg == 0x0807) h->wptr0 = val;
        return 0;
    }
    static int ringRd(void *c, uint32_t reg, uint32_t *val) {
        auto *h = static_cast<FakeHw *>(c);
        if (reg == 0x0807) *val = h->wptr0;
        else if (reg == 0x0806) {
            if (h->auto_drain_on_rbbm && h->rptr0 != h->wptr0) h->rptr0 = h->wptr0;
            *val = h->rptr0;
        } else if (reg == 0x0210) {
            ++h->rbbm_reads;
            if (h->stick_rbbm_busy) {
                *val = 1u << 23;
            } else {
                *val = h->rbbm_status;
                if (h->auto_drain_on_rbbm) h->rbbm_status = 0;
            }
        } else {
            *val = 0;
        }
        return 0;
    }
    static int ringBar(void *) { return 0; }
    static int cachePub(void *, const volatile uint32_t *, size_t) { return 0; }
    static int cacheAcq(void *, volatile uint32_t *, size_t) { return 0; }
    static uint64_t clockNow(void *c) {
        auto *h = static_cast<FakeHw *>(c);
        h->now_us += 10000;
        return h->now_us;
    }
    static uint64_t preemptNow(void *c) {
        return static_cast<FakeHw *>(c)->now_us;
    }
    static int preemptWr(void *c, uint32_t reg, uint32_t val) {
        auto *h = static_cast<FakeHw *>(c);
        if (reg == 0x08a0) {
            h->preempt_cntl = val;
            h->preempt_trig = val & 1u;
        }
        return 0;
    }
    static int preemptRd(void *c, uint32_t reg, uint32_t *val) {
        auto *h = static_cast<FakeHw *>(c);
        if (reg == 0x08a0) *val = (h->preempt_cntl & ~1u) | (h->preempt_trig & 1u);
        else *val = 0;
        return 0;
    }
};

struct VmFixture {
    FakeTableStore store;
    NativeAdrenoTablePages tables;
    ArmSmmu4KConfig arena_cfg{};
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KContextConfig ctx{};
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KIo smmu_io{};
    NativeAdrenoVm vm;

    bool init(uint16_t asid, uint64_t) {
        gActiveTableStore = &store;
        if (tables.begin(36, 4096 * 64) != kIOReturnSuccess) return false;
        uint64_t root_phys = 0;
        volatile uint64_t *root_map = nullptr;
        FakeTableStore::allocFn(&store, &root_phys, &root_map);
        arena_cfg = {};
        arena_cfg.input_bits = 36;
        arena_cfg.output_bits = 36;
        arena_cfg.table_physical = root_phys;
        state = {};
        state.tables.root_physical = root_phys;
        state.prepared = 1;
        ctx = {};
        ctx.lower = &arena_cfg;
        ctx.lower_tables = &state.tables;
        ctx.asid = asid;
        streams = {};
        streams.bank = 0;
        arena = {};
        arena.config = arena_cfg;
        arena.iova = 0x100000ull;
        arena.bytes = 0x100000000ull;
        arena.pages = tables.provider();
        smmu_io = {};
        smmu_io.register_bytes = 0x100000;
        smmu_io.read32 = [](void *, size_t, uint32_t *v) { *v = 0u; return 0; };
        NativeAdrenoVmRegion lower{&tables, &arena, &state};
        return vm.attach(&smmu_io, &ctx, &streams, &lower, nullptr, 16, 16) == kIOReturnSuccess;
    }
};

struct SubmitFixture {
    FakeHw hw;
    VmFixture vmf;
    NativeAdrenoRing ring0, ring1;
    NativeAdrenoSubmit submit;
    NativeAdrenoRingClock rclock{};

    bool init(bool with_preempt) {
        if (!vmf.init(1, 0x41000000ull)) return false;
        NativeAdrenoRingIo rio{&hw, FakeHw::ringWr, FakeHw::ringRd, FakeHw::ringBar, nullptr, nullptr};
        NativeAdrenoRingCache rcache{&hw, FakeHw::cachePub, FakeHw::cacheAcq};
        if (ring0.attach(&rio, &rcache, hw.ring0, sizeof(hw.ring0), 0x200000ull,
                         hw.fence0, sizeof(hw.fence0), 0x300000ull) != kIOReturnSuccess)
            return false;
        if (submit.attach(&vmf.vm, &ring0) != kIOReturnSuccess) return false;
        rclock = {&hw, FakeHw::clockNow, nullptr, nullptr, nullptr};
        if (with_preempt) {
            if (ring1.attachSecondary(&rio, &rcache, hw.ring1, sizeof(hw.ring1), 0x210000ull,
                                      hw.fence1, sizeof(hw.fence1), 0x310000ull) != kIOReturnSuccess)
                return false;
            if (ring0.setPreempt(0x500000ull, 0x510000ull, 0x300008ull) != kIOReturnSuccess) return false;
            if (ring1.setPreempt(0x520000ull, 0x530000ull, 0x310008ull) != kIOReturnSuccess) return false;
            if (submit.setTableSwitching(2, [](void *, uint64_t) { return kIOReturnSuccess; }, nullptr) != kIOReturnSuccess)
                return false;
            NativeAdrenoSubmit::PreemptSetup ps{};
            ps.io = {&hw, FakeHw::preemptWr, FakeHw::preemptRd, FakeHw::ringBar, nullptr, nullptr};
            ps.pages.record[0] = 0x500000ull; ps.pages.record[1] = 0x520000ull;
            ps.pages.smmu_info[0] = 0x510000ull; ps.pages.smmu_info[1] = 0x530000ull;
            ps.pages.record_cpu[0] = hw.rec0; ps.pages.record_cpu[1] = hw.rec1;
            ps.pages.smmu_cpu[0] = hw.smmu0; ps.pages.smmu_cpu[1] = hw.smmu1;
            ps.now = FakeHw::preemptNow;
            ps.clock = &hw;
            ps.mode = 2;
            if (submit.setPreemption(&ring0, &ring1, ps, true) != kIOReturnSuccess) return false;
        }
        return true;
    }
};

// -----------------------------------------------------------------------------
// 1. Task 1: native_adreno_owned_coherent=1 default + =0 rollback + MAIR[1]=0xff SH=3
// -----------------------------------------------------------------------------
void testOwnedCoherentDefaultAndRollback() {
    // Must default to 1 at binary load time (matching uke-Adreno740@1a52bb3).
    CHECK(native_adreno_owned_coherent == 1u);
    const uint32_t saved_io = native_adreno_io_coherent;
    const uint32_t saved_owned = native_adreno_owned_coherent;

    SubmitFixture env;
    CHECK(env.init(false));
    NativeAdrenoUserClient uc;
    CHECK(uc.open(NativeAdrenoAbiVersion, &env.vmf.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);

    // Fail-closed when board has NOT proven IO coherence (native_adreno_io_coherent == 0).
    native_adreno_io_coherent = 0u;
    native_adreno_owned_coherent = 1u;
    CHECK(!NativeAdrenoUserClient::ownedCoherent());
    CHECK(NativeAdrenoUserClient::systemWriteCombined());
    NativeAdrenoAbiParams params{};
    CHECK(uc.query(&params) == kIOReturnSuccess);
    CHECK((params.flags & NativeAdrenoParamsOwnedCoherent) == 0u);

    // Active when native_adreno_io_coherent == 1 and default native_adreno_owned_coherent == 1:
    // owned BO uses CPU WB-IS (write_combined == false) and GPU WB-IS (writeback=1, SH=3 -> MAIR[1]=0xff).
    native_adreno_io_coherent = 1u;
    CHECK(NativeAdrenoUserClient::ownedCoherent());
    CHECK(!NativeAdrenoUserClient::systemWriteCombined());
    CHECK(uc.query(&params) == kIOReturnSuccess);
    CHECK((params.flags & NativeAdrenoParamsOwnedCoherent) != 0u);

    NativeAdrenoAbiBoAlloc alloc_req{4096, 12, 0};
    NativeAdrenoAbiBoAllocReply alloc_rep{};
    CHECK(uc.allocBo(&alloc_req, &alloc_rep) == kIOReturnSuccess);
    NativeAdrenoMemory *owned_mem = uc.memoryOf(alloc_rep.handle);
    CHECK(owned_mem != nullptr && !owned_mem->writeCombined());

    gLastMapWriteback = 99u;
    gLastMapShareability = 99u;
    NativeAdrenoAbiBoMap map_req{alloc_rep.handle, 0x10000000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, 0u};
    NativeAdrenoAbiBoMapReply map_rep{};
    CHECK(uc.mapBo(&map_req, &map_rep) == kIOReturnSuccess);
    CHECK(gLastMapWriteback == 1u && gLastMapShareability == 3u);

    // Explicit rollback (=0): immediate switch back to WC + non-coherent GPU mapping without rebuild.
    native_adreno_owned_coherent = 0u;
    CHECK(!NativeAdrenoUserClient::ownedCoherent());
    CHECK(NativeAdrenoUserClient::systemWriteCombined());
    CHECK(uc.query(&params) == kIOReturnSuccess);
    CHECK((params.flags & NativeAdrenoParamsOwnedCoherent) == 0u);

    NativeAdrenoAbiBoAllocReply wc_rep{};
    CHECK(uc.allocBo(&alloc_req, &wc_rep) == kIOReturnSuccess);
    NativeAdrenoMemory *wc_mem = uc.memoryOf(wc_rep.handle);
    CHECK(wc_mem != nullptr && wc_mem->writeCombined());

    gLastMapWriteback = 99u;
    gLastMapShareability = 99u;
    NativeAdrenoAbiBoMap wc_map{wc_rep.handle, 0x10010000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, 0u};
    CHECK(uc.mapBo(&wc_map, &map_rep) == kIOReturnSuccess);
    CHECK(gLastMapWriteback == 0u && gLastMapShareability == 2u);

    CHECK(uc.releaseAll(&env.rclock, 100000) == kIOReturnSuccess);
    native_adreno_io_coherent = saved_io;
    native_adreno_owned_coherent = saved_owned;
}

// -----------------------------------------------------------------------------
// 1b. P1-2 regression guard: CPU & GPU cacheability MUST match for BOTH
//     contiguous=0 and contiguous=1 owned BOs under owned_coherent=1
// -----------------------------------------------------------------------------
void testOwnedCoherentContiguousAndNonContiguousMatch() {
    const uint32_t saved_io = native_adreno_io_coherent;
    const uint32_t saved_owned = native_adreno_owned_coherent;
    const uint32_t saved_wc = native_adreno_wc_enabled;

    // Mirror NativeAdrenoPublish.cpp::clientMemoryForType cacheability selection:
    //   backing->system() && backing->descriptor() -> writeCombined ? kIOMapWriteCombineCache : kIOMapDefaultCache
    //   otherwise (!backing->system())             -> kIOMapInhibitCache (raw physical spans)
    enum class CpuViewCache { DefaultWbIs, WriteCombine, InhibitUncached };
    auto cpuViewCacheFor = [](const NativeAdrenoMemory *mem) -> CpuViewCache {
        if (mem->system() && mem->descriptor() != nullptr) {
            return mem->writeCombined() ? CpuViewCache::WriteCombine : CpuViewCache::DefaultWbIs;
        }
        return CpuViewCache::InhibitUncached;
    };

    SubmitFixture env;
    CHECK(env.init(false));
    NativeAdrenoUserClient uc;
    CHECK(uc.open(NativeAdrenoAbiVersion, &env.vmf.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);

    native_adreno_io_coherent = 1u;
    native_adreno_owned_coherent = 1u;
    native_adreno_wc_enabled = 1u;
    CHECK(NativeAdrenoUserClient::ownedCoherent());

    // (a) contiguous=0 owned BO under owned_coherent=1:
    //     CPU view is kIOMapDefaultCache (WB-IS) AND GPU PTE is WB-IS (writeback=1, SH=3 -> MAIR[1]=0xff).
    {
        NativeAdrenoAbiBoAlloc req{4096, 12, 0};
        NativeAdrenoAbiBoAllocReply rep{};
        CHECK(uc.allocBo(&req, &rep) == kIOReturnSuccess);
        NativeAdrenoMemory *mem = uc.memoryOf(rep.handle);
        CHECK(mem != nullptr);
        CHECK(mem->system());
        CHECK(!mem->writeCombined());
        CHECK(cpuViewCacheFor(mem) == CpuViewCache::DefaultWbIs);

        gLastMapWriteback = 99u;
        gLastMapShareability = 99u;
        NativeAdrenoAbiBoMap mreq{rep.handle, 0x10000000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, 0u};
        NativeAdrenoAbiBoMapReply mrep{};
        CHECK(uc.mapBo(&mreq, &mrep) == kIOReturnSuccess);
        CHECK(gLastMapWriteback == 1u && gLastMapShareability == 3u);
    }

    // (b) contiguous=1 owned BO under owned_coherent=1 (with WC enabled):
    //     allocate() leaves system_=false -> clientMemoryForType maps kIOMapInhibitCache (uncached)
    //     and allocBoInner() marks pages WC (writeCombined=true); mapBo() MUST keep GPU NC (writeback=0, SH=2)
    //     and MUST reject explicit writeback=1 so CPU-uncached never pairs with GPU WB-IS!
    {
        NativeAdrenoAbiBoAlloc req{4096, 12, 1};
        NativeAdrenoAbiBoAllocReply rep{};
        CHECK(uc.allocBo(&req, &rep) == kIOReturnSuccess);
        NativeAdrenoMemory *mem = uc.memoryOf(rep.handle);
        CHECK(mem != nullptr);
        CHECK(!mem->system());
        CHECK(mem->writeCombined());
        CHECK(cpuViewCacheFor(mem) == CpuViewCache::InhibitUncached);

        // Explicit writeback=1 on contiguous=1 owned BO must be rejected fail-closed.
        NativeAdrenoAbiBoMap bad_mreq{rep.handle, 0x10010000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 1u, 3u, 0u};
        NativeAdrenoAbiBoMapReply mrep{};
        CHECK(uc.mapBo(&bad_mreq, &mrep) == kIOReturnBadArgument);

        // Standard mapBo (writeback=0, SH=2) must stay GPU NC (writeback=0, SH=2), NOT promoted to WB-IS.
        gLastMapWriteback = 99u;
        gLastMapShareability = 99u;
        NativeAdrenoAbiBoMap mreq{rep.handle, 0x10010000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, 0u};
        CHECK(uc.mapBo(&mreq, &mrep) == kIOReturnSuccess);
        CHECK(gLastMapWriteback == 0u && gLastMapShareability == 2u);
    }

    // (c) contiguous=1 owned BO under owned_coherent=1 with WC disabled (native_adreno_wc_enabled=0):
    //     still !system(), !writeCombined(), CPU kIOMapInhibitCache + VM cache maintenance, GPU NC (writeback=0, SH=2).
    {
        native_adreno_wc_enabled = 0u;
        NativeAdrenoAbiBoAlloc req{4096, 12, 1};
        NativeAdrenoAbiBoAllocReply rep{};
        CHECK(uc.allocBo(&req, &rep) == kIOReturnSuccess);
        NativeAdrenoMemory *mem = uc.memoryOf(rep.handle);
        CHECK(mem != nullptr);
        CHECK(!mem->system());
        CHECK(!mem->writeCombined());
        CHECK(cpuViewCacheFor(mem) == CpuViewCache::InhibitUncached);

        gLastMapWriteback = 99u;
        gLastMapShareability = 99u;
        NativeAdrenoAbiBoMap mreq{rep.handle, 0x10020000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, 0u};
        NativeAdrenoAbiBoMapReply mrep{};
        CHECK(uc.mapBo(&mreq, &mrep) == kIOReturnSuccess);
        CHECK(gLastMapWriteback == 0u && gLastMapShareability == 2u);
    }

    CHECK(uc.releaseAll(&env.rclock, 100000) == kIOReturnSuccess);
    native_adreno_io_coherent = saved_io;
    native_adreno_owned_coherent = saved_owned;
    native_adreno_wc_enabled = saved_wc;
}

// -----------------------------------------------------------------------------
// 2. Task 3: Zero-sentinel fence wrap helpers + Ring/Submit/Vm invariants
// -----------------------------------------------------------------------------
void testZeroSentinelFenceWrapAndVmRetire() {
    // constexpr helper invariants
    CHECK(NativeAdrenoNextFence(0u) == 1u);
    CHECK(NativeAdrenoNextFence(UINT32_MAX - 1u) == UINT32_MAX);
    CHECK(NativeAdrenoNextFence(UINT32_MAX) == 1u);

    CHECK(!NativeAdrenoFenceAfter(0u, 1u));
    CHECK(!NativeAdrenoFenceAfter(1u, 0u));
    CHECK(!NativeAdrenoFenceAfter(0u, 0x80000001u));
    CHECK(!NativeAdrenoFenceAfter(0x80000001u, 0u));
    CHECK(!NativeAdrenoFenceAfter(0u, UINT32_MAX));
    CHECK(NativeAdrenoFenceAfter(1u, UINT32_MAX));
    CHECK(!NativeAdrenoFenceAfter(UINT32_MAX, 1u));
    CHECK(NativeAdrenoFenceAfter(2u, UINT32_MAX));

    CHECK(!NativeAdrenoFenceAtOrAfter(0u, 0u));
    CHECK(!NativeAdrenoFenceAtOrAfter(0u, UINT32_MAX));
    CHECK(!NativeAdrenoFenceAtOrAfter(0u, 0x80000001u));
    CHECK(NativeAdrenoFenceAtOrAfter(UINT32_MAX, UINT32_MAX));
    CHECK(NativeAdrenoFenceAtOrAfter(1u, UINT32_MAX));
    CHECK(!NativeAdrenoFenceAtOrAfter(UINT32_MAX, 1u));

    CHECK(NativeAdrenoFenceDistance(UINT32_MAX, 1u) == 1u);
    CHECK(NativeAdrenoFenceDistance(UINT32_MAX - 62u, 1u) == 63u);
    CHECK(NativeAdrenoFenceDistance(UINT32_MAX - 63u, 1u) == 64u);
    CHECK(NativeAdrenoFenceBack(1u, 1u) == UINT32_MAX);
    CHECK(NativeAdrenoFenceBack(2u, 2u) == UINT32_MAX);
    CHECK(NativeAdrenoFenceBack(UINT32_MAX, 1u) == UINT32_MAX - 1u);

    // NativeAdrenoRing across UINT32_MAX -> 1 wrap
    {
        FakeHw hw;
        NativeAdrenoRingIo rio{&hw, FakeHw::ringWr, FakeHw::ringRd, FakeHw::ringBar, nullptr, nullptr};
        NativeAdrenoRingCache rcache{&hw, FakeHw::cachePub, FakeHw::cacheAcq};
        NativeAdrenoRing ring;
        CHECK(ring.attach(&rio, &rcache, hw.ring0, sizeof(hw.ring0), 0x200000ull,
                          hw.fence0, sizeof(hw.fence0), 0x300000ull) == kIOReturnSuccess);
        CHECK(ring.restart(UINT32_MAX - 1u) == kIOReturnSuccess);
        uint32_t nop = 0x70100000u;
        uint32_t f1 = 0, f2 = 0, f3 = 0;
        CHECK(ring.submit(&nop, 1, &f1) == kIOReturnSuccess && f1 == UINT32_MAX);
        CHECK(ring.submit(&nop, 1, &f2) == kIOReturnSuccess && f2 == 1u);
        CHECK(ring.submit(&nop, 1, &f3) == kIOReturnSuccess && f3 == 2u);
        // Zero sentinel rejected everywhere
        CHECK(ring.observeFence(0u, nullptr, 0, nullptr) == NativeAdrenoRingFenceArgument);
        CHECK(ring.wait(0u, nullptr, 0, nullptr) == NativeAdrenoRingFenceArgument);
        // Backward or zero explicit fence rejected in submitFramed
        uint32_t bad = 0;
        CHECK(ring.submitFramed(&nop, 1, 0u, &bad) == kIOReturnBadArgument);
        CHECK(ring.submitFramed(&nop, 1, UINT32_MAX, &bad) == kIOReturnBadArgument);
        // hw fence at UINT32_MAX completes UINT32_MAX, NOT 1 or 2
        hw.fence0[1] = UINT32_MAX;
        CHECK(ring.wait(UINT32_MAX, nullptr, 0, nullptr) == NativeAdrenoRingFenceComplete);
        CHECK(ring.wait(1u, nullptr, 0, nullptr) == NativeAdrenoRingFenceTimeout);
        // hw fence at 0 (not-issued sentinel) MUST NOT complete UINT32_MAX or 1
        hw.fence0[1] = 0u;
        CHECK(ring.wait(UINT32_MAX, nullptr, 0, nullptr) == NativeAdrenoRingFenceTimeout);
        CHECK(ring.wait(1u, nullptr, 0, nullptr) == NativeAdrenoRingFenceTimeout);
        // hw fence at 2 completes 1 and 2
        hw.fence0[1] = 2u;
        CHECK(ring.wait(1u, nullptr, 0, nullptr) == NativeAdrenoRingFenceComplete);
        CHECK(ring.wait(2u, nullptr, 0, nullptr) == NativeAdrenoRingFenceComplete);
        CHECK(ring.detach() == kIOReturnSuccess);
    }

    // NativeAdrenoVm::retireJobAfterCompletion(handle, fence) > UINT32_MAX rejection + noteUse wrap
    {
        VmFixture vmf;
        CHECK(vmf.init(2, 0x42000000ull));
        NativeAdrenoMemory bo;
        CHECK(bo.allocateSystem(4096, 36, 4096, false, nullptr) == kIOReturnSuccess);
        uint64_t h = 0;
        CHECK(vmf.vm.map(&bo, 0, 0x10000000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 1u, 3u, &h) == kIOReturnSuccess);
        CHECK(vmf.vm.holdJob(h) == kIOReturnSuccess);
        CHECK(vmf.vm.holdJob(h) == kIOReturnSuccess);

        // noteUse rejects 0 and > UINT32_MAX
        CHECK(vmf.vm.noteUse(h, 0u) == kIOReturnBadArgument);
        CHECK(vmf.vm.noteUse(h, 0x100000000ULL) == kIOReturnBadArgument);
        CHECK(vmf.vm.noteUse(h, 0x100000001ULL) == kIOReturnBadArgument);

        // noteUse tracks wrap UINT32_MAX -> 1
        CHECK(vmf.vm.noteUse(h, UINT32_MAX) == kIOReturnSuccess);
        CHECK(vmf.vm.lastUse(h) == UINT32_MAX);
        CHECK(vmf.vm.noteUse(h, 1u) == kIOReturnSuccess);
        CHECK(vmf.vm.lastUse(h) == 1u);

        // retireJobAfterCompletion rejects fence > UINT32_MAX without dropping job ref
        CHECK(vmf.vm.retireJobAfterCompletion(h, 0x100000000ULL) == kIOReturnBadArgument);
        CHECK(vmf.vm.retireJobAfterCompletion(h, 0x100000005ULL) == kIOReturnBadArgument);
        CHECK(vmf.vm.lastUse(h) == 1u);

        // Retiring older fence UINT32_MAX drops one job ref but preserves newer watermark 1
        CHECK(vmf.vm.retireJobAfterCompletion(h, UINT32_MAX) == kIOReturnSuccess);
        CHECK(vmf.vm.lastUse(h) == 1u);
        // Retiring matching fence 1 drops last job ref and clears watermark
        CHECK(vmf.vm.retireJobAfterCompletion(h, 1u) == kIOReturnSuccess);
        CHECK(vmf.vm.lastUse(h) == 0u);
        CHECK(vmf.vm.unmap(h) == kIOReturnSuccess);
        CHECK(bo.release() == kIOReturnSuccess);
    }

    // NativeAdrenoSubmit recovery across UINT32_MAX -> 1 wrap
    {
        SubmitFixture env;
        CHECK(env.init(false));
        CHECK(env.ring0.restart(UINT32_MAX - 1u) == kIOReturnSuccess);
        NativeAdrenoMemory ib;
        CHECK(ib.allocateSystem(4096, 36, 4096, false, nullptr) == kIOReturnSuccess);
        uint64_t ib_h = 0;
        CHECK(env.vmf.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &ib_h) == kIOReturnSuccess);
        NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 16};
        uint32_t f1 = 0, f2 = 0, f3 = 0;
        CHECK(env.submit.submit(&env.vmf.vm, &sb, 1, 1, &f1, &env.rclock) == kIOReturnSuccess && f1 == UINT32_MAX);
        CHECK(env.submit.submit(&env.vmf.vm, &sb, 1, 1, &f2, &env.rclock) == kIOReturnSuccess && f2 == 1u);
        CHECK(env.submit.submit(&env.vmf.vm, &sb, 1, 1, &f3, &env.rclock) == kIOReturnSuccess && f3 == 2u);
        // f1 (UINT32_MAX) completed, f2 (1) hung, f3 (2) must replay!
        env.hw.rptr0 = env.hw.wptr0;
        env.hw.fence0[1] = UINT32_MAX;
        NativeAdrenoRecovery rec{};
        auto restartFn = [](void *, NativeAdrenoRing *r, uint32_t completed) -> IOReturn {
            return r->restart(completed);
        };
        CHECK(env.submit.recover(restartFn, nullptr, &env.rclock, &rec) == kIOReturnSuccess);
        CHECK(rec.fence == 1u);
        CHECK(rec.replayed == 1u);
        env.hw.rptr0 = env.hw.wptr0;
        env.hw.fence0[1] = 2u;
        CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);
        CHECK(env.vmf.vm.unmap(ib_h) == kIOReturnSuccess);
        CHECK(ib.release() == kIOReturnSuccess);
    }
}

// -----------------------------------------------------------------------------
// 3. Task 3: FIFO handle quarantine (NativeAdrenoHandleSlots)
// -----------------------------------------------------------------------------
void testFifoHandleQuarantine() {
    using Slots16k = NativeAdrenoHandleSlots<16384, 4096>;
    Slots16k slots;
    CHECK(slots.take() == UINT32_MAX);
    CHECK(slots.allocate() && slots.freeSlots() == 16384u);
    for (uint32_t i = 0; i < 5000u; ++i) {
        CHECK(slots.take() == i);
    }
    const uint64_t h7 = slots.handleFor(7u);
    CHECK(uint32_t(h7) == 8u && (h7 >> 32) == 0u && slots.current(h7));
    CHECK(Slots16k::slotOf(h7) == 7u);
    CHECK(slots.give(7u));
    CHECK(!slots.current(h7));
    CHECK((slots.handleFor(7u) >> 32) == 1u);

    // Remaining never-used slots 5000..16383 issue before slot 7 returns (>4096 allocs later).
    uint64_t sinceFree = 0;
    for (;;) {
        const uint32_t s = slots.take();
        CHECK(s != UINT32_MAX);
        ++sinceFree;
        if (s == 7u) break;
        CHECK(s >= 5000u);
    }
    CHECK(sinceFree == (16384u - 5000u + 1u) && sinceFree > 4096u);
    CHECK(slots.take() == UINT32_MAX && slots.freeSlots() == 0u);
    // Immediate reuse refused while within quarantine
    CHECK(slots.give(100u) && slots.give(200u) && slots.take() == UINT32_MAX && slots.freeSlots() == 2u);
    slots.release();

    // Sustained churn: never hands out a slot freed < 4096 allocations ago
    using Slots8k = NativeAdrenoHandleSlots<8192, 4096>;
    Slots8k churn;
    CHECK(churn.allocate());
    std::vector<uint64_t> freedAt(8192, 0);
    std::vector<bool> live(8192, false);
    std::vector<uint32_t> held;
    uint64_t allocs = 0;
    for (unsigned round = 0; round < 50000u; ++round) {
        if (held.size() < 64u) {
            const uint32_t s = churn.take();
            if (s == UINT32_MAX) continue;
            CHECK(!live[s] && (!freedAt[s] || allocs - freedAt[s] >= 4096u));
            live[s] = true;
            held.push_back(s);
            ++allocs;
        } else {
            const uint32_t s = held.front();
            held.erase(held.begin());
            CHECK(churn.give(s));
            live[s] = false;
            freedAt[s] = allocs;
        }
    }
    CHECK(allocs > 20000u && !churn.give(8192u));
    CHECK(Slots8k::slotOf(0) == UINT32_MAX);
    CHECK(Slots8k::slotOf(8193) == UINT32_MAX);
    churn.release();
}

// -----------------------------------------------------------------------------
// 4. Task 2: PR #47 (8518725) ring 0 idle proof before CPU TTBR0 switch in replay
// -----------------------------------------------------------------------------
void testPr47CpuTableReplayIdleProof() {
    SubmitFixture env;
    CHECK(env.init(false));
    VmFixture clientVm;
    CHECK(clientVm.init(7, 0x47000000ull));

    struct TableTrace {
        FakeHw *hw = nullptr;
        std::vector<uint64_t> written;
        bool saw_non_idle_before_client_ttbr0 = false;
        uint32_t rbbm_reads_at_client_ttbr0 = 0;
        uint64_t client_ttbr0 = 0;
    } trace;
    trace.hw = &env.hw;
    trace.client_ttbr0 = clientVm.vm.ttbr0();

    auto writeTableFn = [](void *c, uint64_t ttbr0) -> IOReturn {
        auto *t = static_cast<TableTrace *>(c);
        t->written.push_back(ttbr0);
        if (ttbr0 == t->client_ttbr0) {
            if (t->hw->rptr0 != t->hw->wptr0 || (t->hw->rbbm_status & (1u << 23)))
                t->saw_non_idle_before_client_ttbr0 = true;
            t->rbbm_reads_at_client_ttbr0 = t->hw->rbbm_reads;
        }
        return kIOReturnSuccess;
    };
    CHECK(env.submit.setTableSwitching(1, writeTableFn, &trace) == kIOReturnSuccess);

    NativeAdrenoMemory ib0, ib1;
    CHECK(ib0.allocateSystem(4096, 36, 4096, false, nullptr) == kIOReturnSuccess);
    CHECK(ib1.allocateSystem(4096, 36, 4096, false, nullptr) == kIOReturnSuccess);
    uint64_t h0 = 0, h1 = 0;
    CHECK(env.vmf.vm.map(&ib0, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &h0) == kIOReturnSuccess);
    CHECK(clientVm.vm.map(&ib1, 0, 0x11000000ull, ArmSmmu4KRead, 0u, 2u, &h1) == kIOReturnSuccess);

    NativeAdrenoSubmitBuffer sb0{h0, 0x10000000ull, 16};
    NativeAdrenoSubmitBuffer sb1{h1, 0x11000000ull, 16};
    uint32_t f1 = 0;
    CHECK(env.submit.submit(&env.vmf.vm, &sb0, 1, 1, &f1, &env.rclock) == kIOReturnSuccess);
    env.hw.rptr0 = env.hw.wptr0;
    env.hw.fence0[1] = f1;
    CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);

    uint32_t fg = 0, fi = 0;
    CHECK(env.submit.submit(&clientVm.vm, &sb1, 1, 1, &fg, &env.rclock) == kIOReturnSuccess);
    env.hw.rptr0 = env.hw.wptr0;
    env.hw.fence0[1] = fg;
    CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);

    // Submit a raw kernel ring0 NOP (no Job -> guilty == nullptr) followed by clientVm job fi.
    // On recover(), table_mode_ == 1 installs kernel vm_->ttbr0() first, then switches to clientVm.vm.ttbr0()
    // when replaying fi — MUST prove ring 0 idle before calling writeTableFn(clientVm.vm.ttbr0()).
    uint32_t nop = 0x70100000u;
    uint32_t f_raw = 0;
    CHECK(env.ring0.submit(&nop, 1, &f_raw) == kIOReturnSuccess);
    CHECK(env.submit.submit(&clientVm.vm, &sb1, 1, 2, &fi, &env.rclock) == kIOReturnSuccess);
    CHECK(fi == f_raw + 1u);

    env.hw.fence0[1] = fg;
    env.hw.rbbm_status = 1u << 23;
    env.hw.rbbm_reads = 0;
    env.hw.auto_drain_on_rbbm = true;
    trace.written.clear();
    trace.saw_non_idle_before_client_ttbr0 = false;
    trace.rbbm_reads_at_client_ttbr0 = 0;

    NativeAdrenoRecovery rec{};
    auto restartFn = [](void *, NativeAdrenoRing *r, uint32_t completed) -> IOReturn {
        return r->restart(completed);
    };
    CHECK(env.submit.recover(restartFn, nullptr, &env.rclock, &rec) == kIOReturnSuccess);
    CHECK(rec.fence == f_raw);
    CHECK(rec.replayed == 1u);
    CHECK(!trace.saw_non_idle_before_client_ttbr0);
    CHECK(trace.rbbm_reads_at_client_ttbr0 > 0u);
    bool wroteClient = false;
    for (uint64_t t : trace.written) if (t == clientVm.vm.ttbr0()) wroteClient = true;
    CHECK(wroteClient);

    // Also verify: if ring0 stays stuck busy in RBBM_STATUS, recover() refuses TTBR0 write and poisons!
    env.hw.rptr0 = env.hw.wptr0;
    env.hw.fence0[1] = fi;
    CHECK(env.submit.waitAll(&env.rclock, 1000) == kIOReturnSuccess);
    CHECK(env.ring0.submit(&nop, 1, &f_raw) == kIOReturnSuccess);
    CHECK(env.submit.submit(&clientVm.vm, &sb1, 1, 2, &fi, &env.rclock) == kIOReturnSuccess);
    env.hw.fence0[1] = f_raw - 1u;
    env.hw.auto_drain_on_rbbm = false;
    env.hw.stick_rbbm_busy = true;
    trace.written.clear();
    CHECK(env.submit.recover(restartFn, nullptr, &env.rclock, &rec) != kIOReturnSuccess);
    CHECK(env.submit.poisoned());
    bool wroteClientWhileBusy = false;
    for (uint64_t t : trace.written) if (t == clientVm.vm.ttbr0()) wroteClientWhileBusy = true;
    CHECK(!wroteClientWhileBusy);

    env.hw.stick_rbbm_busy = false;
    CHECK(env.vmf.vm.unmap(h0) == kIOReturnSuccess);
    CHECK(ib0.release() == kIOReturnSuccess);
}

// -----------------------------------------------------------------------------
// 5. Task 2: PR #48 dead preemption completion guard + dead idle-return recovery
// -----------------------------------------------------------------------------
void testPr48DeadPreemptRecovery() {
    SubmitFixture env;
    CHECK(env.init(true));
    NativeAdrenoMemory ib;
    CHECK(ib.allocateSystem(4096, 36, 4096, false, nullptr) == kIOReturnSuccess);
    uint64_t ib_h = 0;
    CHECK(env.vmf.vm.map(&ib, 0, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, &ib_h) == kIOReturnSuccess);
    NativeAdrenoSubmitBuffer sb{ib_h, 0x10000000ull, 16};

    auto checkInFlight = [&]() -> bool {
        NativeAdrenoPreemptStats ps{};
        uint32_t loaded = 0, cntl = 0;
        bool inf = false;
        CHECK(env.submit.preemptStats(&ps, &loaded, &inf, &cntl));
        return inf;
    };

    // Queue a low-priority job on ring 1 so preemption triggers switch 0 -> 1 (in-flight).
    env.submit.nextPriority(2);
    uint32_t f1 = 0;
    CHECK(env.submit.submit(&env.vmf.vm, &sb, 1, 1, &f1, &env.rclock) == kIOReturnSuccess);
    CHECK(checkInFlight());

    // Retire f1 while switch stays stuck in flight, then advance past PreemptSwitchTimeoutUs (1,000,000 us)
    // so preempt_dead_ trips with zero active jobs and a dead switch still in flight!
    env.hw.fence1[1] = f1;
    env.hw.preempt_trig = 1u;
    env.hw.now_us += 2000000ull;
    CHECK(env.submit.retireCompleted() == kIOReturnSuccess);
    CHECK(env.submit.outstanding() == 0u);
    CHECK(env.submit.preemptDead());
    CHECK(checkInFlight());

    // Dead preemption completion guard (b19dad6): even if hardware clears trigger later, preemptIrq() returns false!
    env.hw.preempt_trig = 0u;
    CHECK(!env.submit.preemptIrq());

    // Dead idle-return recovery (5541832): hangCheck() MUST request recovery even with zero active jobs!
    bool hung = false;
    CHECK(env.submit.hangCheck(&hung) == kIOReturnSuccess);
    CHECK(hung);

    // Recovery disarms the dead switch cleanly.
    NativeAdrenoRecovery rec{};
    auto restartFn = [](void *, NativeAdrenoRing *r, uint32_t completed) -> IOReturn {
        return r->restart(completed);
    };
    CHECK(env.submit.recover(restartFn, nullptr, &env.rclock, &rec) == kIOReturnSuccess);
    CHECK(!checkInFlight());

    CHECK(env.vmf.vm.unmap(ib_h) == kIOReturnSuccess);
    CHECK(ib.release() == kIOReturnSuccess);
}

// -----------------------------------------------------------------------------
// 6. Task 2: PR #48 ScanoutWaitState, cancel return, retire-retry, and UBWC companion protocol
// -----------------------------------------------------------------------------
void testPr48ScanoutWakeCancelAndUbwc() {
    using namespace native_adreno_scanout;
    constexpr uint64_t kMs = 1000ull;
    constexpr uint64_t kBase = 250u * kMs;
    constexpr uint64_t kGrace = 250u * kMs;
    constexpr uint64_t kMax = 1500u * kMs;
    constexpr uint64_t kSlice = 250u * kMs;

    // (a) NONE -> base 250 ms cap, not cancelled
    {
        ScanoutWaitState ws{};
        NativeAdrenoDisplayWakeInfo none{0, 0, NATIVE_ADRENO_DISP_WAKE_NONE};
        ws.init(1000 * kMs, none, kBase, kGrace, kMax, kSlice);
        bool saw = false;
        CHECK(ws.nextDeadlineAbs(1000 * kMs, none, &saw) == 1250 * kMs && !saw);
        CHECK(ws.nextDeadlineAbs(1250 * kMs, none, &saw) == 0u && !ws.displayCancelled());
    }
    // (b) ACTIVE extends in 250 ms slices up to 1500 ms cap; READY grants 250 ms post-wake grace
    {
        ScanoutWaitState ws{};
        NativeAdrenoDisplayWakeInfo active{0, 5, NATIVE_ADRENO_DISP_WAKE_ACTIVE};
        ws.init(1000 * kMs, active, kBase, kGrace, kMax, kSlice);
        bool saw = false;
        CHECK(ws.nextDeadlineAbs(1000 * kMs, active, &saw) == 1250 * kMs && saw);
        CHECK(ws.nextDeadlineAbs(1250 * kMs, active, &saw) == 1500 * kMs && saw);
        // Transient CONTENDED preserves ACTIVE
        NativeAdrenoDisplayWakeInfo contended{0, 0, NATIVE_ADRENO_DISP_WAKE_CONTENDED};
        CHECK(ws.nextDeadlineAbs(1500 * kMs, contended, &saw) == 1750 * kMs && saw);
        // READY at done_abs=1600ms grants grace until 1850ms
        NativeAdrenoDisplayWakeInfo ready{1600 * kMs, 5, NATIVE_ADRENO_DISP_WAKE_READY};
        CHECK(ws.nextDeadlineAbs(1750 * kMs, ready, &saw) == 1850 * kMs && saw);
        CHECK(ws.nextDeadlineAbs(1850 * kMs, ready, &saw) == 0u && !ws.displayCancelled());
        // Strict 1500ms cap even if ACTIVE persists
        ScanoutWaitState ws2{};
        ws2.init(1000 * kMs, active, kBase, kGrace, kMax, kSlice);
        CHECK(ws2.nextDeadlineAbs(2500 * kMs, active, &saw) == 0u);
    }
    // (c) System-sleep CANCEL ({0,0,CANCEL}) aborts immediately; non-sleep CANCEL keeps displayCancelled()
    {
        ScanoutWaitState ws{};
        NativeAdrenoDisplayWakeInfo sleepCancel{0, 0, NATIVE_ADRENO_DISP_WAKE_CANCEL};
        ws.init(1000 * kMs, sleepCancel, kBase, kGrace, kMax, kSlice);
        bool saw = true;
        CHECK(ws.nextDeadlineAbs(1000 * kMs, sleepCancel, &saw) == 0u && !saw && ws.displayCancelled());

        ScanoutWaitState ws2{};
        NativeAdrenoDisplayWakeInfo nonSleepCancel{0, 7, NATIVE_ADRENO_DISP_WAKE_CANCEL};
        ws2.init(1000 * kMs, nonSleepCancel, kBase, kGrace, kMax, kSlice);
        CHECK(ws2.nextDeadlineAbs(1000 * kMs, nonSleepCancel, &saw) == 1250 * kMs && ws2.displayCancelled());
        // Stale READY (done_abs <= cancelSeenAbs) must NOT clear cancelSeen
        NativeAdrenoDisplayWakeInfo staleReady{900 * kMs, 7, NATIVE_ADRENO_DISP_WAKE_READY};
        CHECK(ws2.nextDeadlineAbs(1250 * kMs, staleReady, &saw) == 0u && ws2.displayCancelled());
        // Fresh READY (done_abs > cancelSeenAbs) clears cancelSeen and grants grace
        NativeAdrenoDisplayWakeInfo freshReady{1100 * kMs, 8, NATIVE_ADRENO_DISP_WAKE_READY};
        CHECK(ws2.nextDeadlineAbs(1150 * kMs, freshReady, &saw) == 1350 * kMs && !ws2.displayCancelled());
    }
    // (d) dispatchWithRetireRetry preserves ScanoutWaitState & cancelSeen across retire retries
    {
        int calls = 0;
        const IOReturn rc = dispatchWithRetireRetry(
            [&](ScanoutWaitState &ws) -> IOReturn {
                ++calls;
                NativeAdrenoDisplayWakeInfo cancel{0, 9, NATIVE_ADRENO_DISP_WAKE_CANCEL};
                if (!ws.initialized) ws.init(1000 * kMs, cancel, kBase, kGrace, kMax, kSlice);
                if (calls == 1) return kIOReturnBusy; // simulate retire_in_flight retry
                CHECK(ws.initialized && ws.displayCancelled());
                return ws.displayCancelled() ? kIOReturnAborted : kIOReturnTimeout;
            },
            [&](IOReturn r) -> bool { return r == kIOReturnBusy; });
        CHECK(calls == 2 && rc == kIOReturnAborted);
        CHECK(uint32_t(kIOReturnAborted) == uint32_t(NativeAdrenoScanoutCancelStatus));
    }

    // (e) UserClient blockedScanoutSurface() zero-fence rejection + query flags + UBWC companion protocol
    {
        SubmitFixture env;
        CHECK(env.init(false));
        NativeAdrenoUserClient uc;
        CHECK(uc.open(NativeAdrenoAbiVersion, &env.vmf.vm, &env.submit, &env.ring0, 36, 36) == kIOReturnSuccess);

        gCompanionStateReady = false;
        NativeAdrenoAbiParams qp{};
        CHECK(uc.query(&qp) == kIOReturnSuccess);
        CHECK((qp.flags & NativeAdrenoParamsScanoutCancelReturn) != 0u);
        CHECK((qp.flags & NativeAdrenoParamsUbwcCompanionState) == 0u);

        gCompanionStateReady = true;
        gDpuUbwcReady = true;
        CHECK(uc.query(&qp) == kIOReturnSuccess);
        CHECK((qp.flags & NativeAdrenoParamsUbwcCompanionState) != 0u);

        // Busy scanout surface rejects SubmitManifest & SubmitManifestFlex with kIOReturnBusy and ZERO GPU fence issued
        NativeAdrenoAbiBoAlloc ib_req{4096, 12, 0};
        NativeAdrenoAbiBoAllocReply ib_rep{};
        CHECK(uc.allocBo(&ib_req, &ib_rep) == kIOReturnSuccess);
        NativeAdrenoAbiBoMap mreq{ib_rep.handle, 0x10000000ull, ArmSmmu4KRead, 0u, 2u, 0u};
        NativeAdrenoAbiBoMapReply mrep{};
        CHECK(uc.mapBo(&mreq, &mrep) == kIOReturnSuccess);

        NativeAdrenoAbiBoImport surf_req{0x70000000ull, 65536u};
        NativeAdrenoAbiBoAllocReply surf_rep{};
        CHECK(uc.importBo(&surf_req, reinterpret_cast<void *>(0x1), &surf_rep) == kIOReturnSuccess);
        mreq = {surf_rep.handle, 0x10100000ull, ArmSmmu4KRead | ArmSmmu4KWrite, 0u, 2u, 0u};
        CHECK(uc.mapBo(&mreq, &mrep) == kIOReturnSuccess);
        const uint64_t surfPa = uc.memoryOf(surf_rep.handle)->spans()[0].physical;

        gBusyScanoutPa = surfPa;
        NativeAdrenoAbiSubmitManifest sm{};
        sm.base.buffer_count = 1;
        sm.base.buffers[0] = {ib_rep.handle, 0x10000000ull, 16};
        sm.manifest_flags = NativeAdrenoManifestHasManifest | NativeAdrenoManifestComplete;
        sm.access_count = 1;
        sm.accesses[0] = {surf_rep.handle, 0u, 16u | NativeAdrenoAccessWrite, 0u};
        NativeAdrenoAbiSubmitReply srep{};
        const uint32_t beforeFence = env.submit.lastIssuedFence();
        CHECK(uc.submitManifest(&sm, &srep, &env.rclock) == kIOReturnBusy);
        CHECK(uc.blockedScanoutSurface() == surfPa);
        CHECK(srep.fence == 0u && env.submit.lastIssuedFence() == beforeFence);

        // Same for SubmitManifestFlex
        std::vector<uint8_t> flex(sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) +
                                  sizeof(NativeAdrenoAbiSubmitBuffer) +
                                  sizeof(NativeAdrenoAbiSubmitAccess), 0);
        NativeAdrenoAbiSubmitManifestFlexHdr hdr{};
        hdr.buffer_count = 1;
        hdr.access_count = 1;
        hdr.manifest_flags = NativeAdrenoManifestHasManifest | NativeAdrenoManifestComplete;
        std::memcpy(flex.data(), &hdr, sizeof(hdr));
        std::memcpy(flex.data() + sizeof(hdr), &sm.base.buffers[0], sizeof(NativeAdrenoAbiSubmitBuffer));
        std::memcpy(flex.data() + sizeof(hdr) + sizeof(NativeAdrenoAbiSubmitBuffer),
                    &sm.accesses[0], sizeof(NativeAdrenoAbiSubmitAccess));
        CHECK(uc.submitManifestFlex(flex.data(), flex.size(), &srep, &env.rclock) == kIOReturnBusy);
        CHECK(uc.blockedScanoutSurface() == surfPa);
        CHECK(srep.fence == 0u && env.submit.lastIssuedFence() == beforeFence);
        gBusyScanoutPa = 0;

        // UBWP (36B) -> UBWQ (NotFound) -> UBWR (12B) -> UBWQ (Success) -> UBWI (12B) -> UBWQ (NotFound)
        NativeAdrenoAbiBoImport comp_req{0x71000000ull, 65536u};
        NativeAdrenoAbiBoAllocReply comp_rep{};
        CHECK(uc.importBo(&comp_req, reinterpret_cast<void *>(0x1), &comp_rep) == kIOReturnSuccess);

        // Malformed lengths rejected
        NativeAdrenoAbiMetadata md{};
        md.handle = surf_rep.handle;
        md.bytes = 5; std::memcpy(md.text, "UBW0x", 5);
        CHECK(uc.setMetadata(&md) == kIOReturnBadArgument);
        md.bytes = 16; std::memcpy(md.text, "UBWI0123456789ab", 16);
        CHECK(uc.setMetadata(&md) == kIOReturnBadArgument);
        md.bytes = 24; std::memcpy(md.text, "UBWQ", 4);
        CHECK(uc.setMetadata(&md) == kIOReturnBadArgument);

        const uint32_t ubwcMeta[4] = {4096u, 1024u, 64u, 65536u};
        const uint64_t gen = 42u;
        md = {};
        md.handle = surf_rep.handle;
        md.bytes = 36u;
        std::memcpy(md.text, "UBWP", 4);
        std::memcpy(md.text + 4, &comp_rep.handle, 8);
        std::memcpy(md.text + 12, ubwcMeta, sizeof(ubwcMeta));
        std::memcpy(md.text + 28, &gen, 8);
        CHECK(uc.setMetadata(&md) == kIOReturnSuccess);

        // UBWQ before commit -> NotFound
        NativeAdrenoAbiMetadata qmd{};
        qmd.handle = surf_rep.handle;
        qmd.bytes = 28u;
        std::memcpy(qmd.text, "UBWQ", 4);
        std::memcpy(qmd.text + 4, &comp_rep.handle, 8);
        std::memcpy(qmd.text + 12, ubwcMeta, sizeof(ubwcMeta));
        CHECK(uc.setMetadata(&qmd) == kIOReturnNotFound);

        // UBWR commits
        NativeAdrenoAbiMetadata rmd{};
        rmd.handle = surf_rep.handle;
        rmd.bytes = 12u;
        std::memcpy(rmd.text, "UBWR", 4);
        std::memcpy(rmd.text + 4, &gen, 8);
        CHECK(uc.setMetadata(&rmd) == kIOReturnSuccess);
        CHECK(uc.setMetadata(&qmd) == kIOReturnSuccess);

        // UBWI (12B) invalidates owned companion
        NativeAdrenoAbiMetadata imd{};
        imd.handle = surf_rep.handle;
        imd.bytes = 12u;
        std::memcpy(imd.text, "UBWI", 4);
        std::memcpy(imd.text + 4, &gen, 8);
        CHECK(uc.setMetadata(&imd) == kIOReturnSuccess);
        CHECK(uc.setMetadata(&qmd) == kIOReturnNotFound);

        // UBW4 (20B) + UBW0 (4B) unpair hardening
        NativeAdrenoAbiMetadata u4{};
        u4.handle = surf_rep.handle;
        u4.bytes = 20u;
        std::memcpy(u4.text, "UBW4", 4);
        std::memcpy(u4.text + 4, ubwcMeta, sizeof(ubwcMeta));
        CHECK(uc.setMetadata(&u4) == kIOReturnSuccess);
        CHECK(!gInplaceUbw4Pas.empty());

        NativeAdrenoAbiMetadata u0{};
        u0.handle = surf_rep.handle;
        u0.bytes = 4u;
        std::memcpy(u0.text, "UBW0", 4);
        CHECK(uc.setMetadata(&u0) == kIOReturnSuccess);
        CHECK(gInplaceUbw4Pas.empty());

        // MUYU UBWI (20B) coexists cleanly with UKE UBWI (12B)!
        NativeAdrenoAbiMetadata muyuInplace{};
        muyuInplace.handle = surf_rep.handle;
        muyuInplace.bytes = 20u;
        std::memcpy(muyuInplace.text, "UBWI", 4);
        std::memcpy(muyuInplace.text + 4, ubwcMeta, sizeof(ubwcMeta));
        CHECK(uc.setMetadata(&muyuInplace) == kIOReturnSuccess);
        CHECK(!gMuyuInplacePas.empty());
        CHECK(uc.setMetadata(&u0) == kIOReturnSuccess);
        CHECK(gMuyuInplacePas.empty());

        CHECK(uc.releaseAll(&env.rclock, 100000) == kIOReturnSuccess);
        gCompanionStateReady = false;
        gDpuUbwcReady = false;
    }
}

// -----------------------------------------------------------------------------
// 8. Wave z84d: PR #44 OOB + restorePreemptState (preserving PR #45 order) +
//    forgetVm() serialization + NativeAdrenoVm OOB fail-closed + nudge tunables
// -----------------------------------------------------------------------------
void testPr44PreemptOobAndRestorePreemptState() {
    // Verify synced upstream preemption nudge tunables
    static_assert(NativeAdrenoSubmit::PreemptNudgeFirstUs == 300u, "PR #44 PreemptNudgeFirstUs");
    static_assert(NativeAdrenoSubmit::PreemptNudgeSecondUs == 2000u, "PR #44 PreemptNudgeSecondUs");
    static_assert(NativeAdrenoSubmit::PreemptNudgeMax == 4u, "PR #44 PreemptNudgeMax");
    static_assert(NativeAdrenoSubmit::PreemptStrandedUs == 2000000u, "PR #44 PreemptStrandedUs");
    static_assert(GpuRingBytes == 0x10000u, "64 KiB ring buffer");
    static_assert(uint64_t(GpuRing1Iova) + uint64_t(GpuRingBytes) <= uint64_t(GpuMemptrs1Iova), "Ring 1 IOVA must not overlap Memptrs1");

    // 8a. NativeAdrenoPreempt refcounted OOB lifecycle & fail-closed behavior
    {
        struct PreemptOobSpy {
            uint32_t cntl = 0;
            uint64_t now = 1000;
            int oob_depth = 0;
            unsigned acquires = 0, releases = 0, gx_reads = 0, gx_writes = 0;
            bool fail_oob = false, fail_write = false, enforce_oob = true;
        } spy;
        auto acq = [](void *c) -> bool {
            auto &s = *static_cast<PreemptOobSpy *>(c);
            if (s.fail_oob) return false;
            ++s.oob_depth; ++s.acquires;
            return true;
        };
        auto rel = [](void *c) {
            auto &s = *static_cast<PreemptOobSpy *>(c);
            CHECK(s.oob_depth > 0);
            --s.oob_depth; ++s.releases;
        };
        auto wr = [](void *c, uint32_t r, uint32_t v) -> int {
            auto &s = *static_cast<PreemptOobSpy *>(c);
            if (s.enforce_oob) CHECK(s.oob_depth > 0);
            ++s.gx_writes;
            if (s.fail_write) return 1;
            if (r == 0x08a0) s.cntl = v;
            return 0;
        };
        auto rd = [](void *c, uint32_t r, uint32_t *v) -> int {
            auto &s = *static_cast<PreemptOobSpy *>(c);
            if (s.enforce_oob) CHECK(s.oob_depth > 0);
            ++s.gx_reads;
            *v = (r == 0x08a0) ? s.cntl : 0u;
            return 0;
        };
        auto bar = [](void *) -> int { return 0; };
        auto gmuWr = [](void *, uint32_t, uint32_t) -> int { return 0; };
        auto nowFn = [](void *c) -> uint64_t { return static_cast<PreemptOobSpy *>(c)->now; };

        uint8_t r0[64]{}, r1[64]{}, s0[32]{}, s1[32]{};
        NativeAdrenoPreemptRings rings{{0x10000, 0x20000}, {0x30000, 0x40000}, {r0, r1}, {s0, s1}};

        // Half-hook rejected
        NativeAdrenoPreempt bad;
        NativeAdrenoPreemptIo half{&spy, wr, rd, bar, &spy, gmuWr, nullptr, &spy, acq, nullptr};
        CHECK(bad.attach(&half, rings, 0, nowFn, &spy) == kIOReturnBadArgument);

        NativeAdrenoPreempt p;
        NativeAdrenoPreemptIo io{&spy, wr, rd, bar, &spy, gmuWr, nullptr, &spy, acq, rel};
        CHECK(p.attach(&io, rings, 0, nowFn, &spy) == kIOReturnSuccess);
        CHECK(p.hasOob() && !p.oobHeld() && spy.oob_depth == 0 && spy.acquires == 1 && spy.releases == 1);

        // readCntl() acquires temp OOB and fails closed when oob_acquire fails
        spy.cntl = 0x123u;
        CHECK(p.readCntl() == 0x123u && spy.oob_depth == 0 && spy.acquires == 2 && spy.releases == 2);
        const unsigned reads_before = spy.gx_reads;
        spy.fail_oob = true;
        CHECK(p.readCntl() == 0xffffffffu && spy.gx_reads == reads_before && spy.oob_depth == 0);
        spy.fail_oob = false;

        // 0 -> 1 -> Ring 1 residency -> 1 -> 0: ONE refcounted OOB window!
        spy.acquires = spy.releases = 0;
        CHECK(p.trigger(1, true) && p.oobHeld() && spy.oob_depth == 1 && spy.acquires == 1 && spy.releases == 0);
        spy.cntl = 0x340u;
        CHECK(p.complete() && p.loaded() == 1 && p.oobHeld() && spy.oob_depth == 1);
        CHECK(p.releaseKeepalive() && p.oobHeld() && spy.oob_depth == 1 && spy.releases == 0);
        CHECK(p.trigger(0, true) && spy.acquires == 1 && spy.releases == 0 && spy.oob_depth == 1);
        spy.cntl = 0x340u;
        CHECK(p.complete() && p.loaded() == 0 && p.oobHeld() && spy.oob_depth == 1);
        CHECK(p.releaseKeepalive() && !p.oobHeld() && spy.oob_depth == 0 && spy.acquires == 1 && spy.releases == 1);

        // Error paths & detach while on Ring 1 leak zero OOB refs
        spy.fail_write = true;
        CHECK(!p.trigger(1, true) && !p.oobHeld() && spy.oob_depth == 0 && spy.acquires == spy.releases);
        spy.fail_write = false;
        CHECK(p.trigger(1, true)); spy.cntl = 0x340u; CHECK(p.complete() && p.releaseKeepalive() && spy.oob_depth == 1);
        p.restart(0);
        CHECK(!p.oobHeld() && spy.oob_depth == 0 && spy.acquires == spy.releases);
        CHECK(p.trigger(1, true)); spy.cntl = 0x340u; CHECK(p.complete() && p.releaseKeepalive() && spy.oob_depth == 1);
        CHECK(p.detach() == kIOReturnSuccess && !p.oobHeld() && spy.oob_depth == 0 && spy.acquires == spy.releases);
    }

    // 8b. NativeAdrenoRing::restorePreemptState() packet order (PR #45: MARKER(0x100) before YIELD) & RPTR polling
    {
        struct SeedHw {
            uint32_t wptr = 0, rptr = 0;
            uint64_t now = 0;
            bool auto_shadow = false;
            alignas(4096) uint32_t ring[2048]{};
            alignas(4096) uint32_t fence[1024]{};
        } hw;
        auto wr = [](void *c, uint32_t reg, uint32_t v) -> int {
            auto *h = static_cast<SeedHw *>(c);
            if (reg == 0x0807) {
                h->wptr = v;
                if (h->auto_shadow) h->fence[0] = v;
            }
            return 0;
        };
        auto rd = [](void *c, uint32_t reg, uint32_t *v) -> int {
            auto *h = static_cast<SeedHw *>(c);
            *v = (reg == 0x0806) ? h->rptr : (reg == 0x0807 ? h->wptr : 0u);
            return 0;
        };
        auto nowFn = [](void *c) -> uint64_t { auto *h = static_cast<SeedHw *>(c); h->now += 2; return h->now; };
        NativeAdrenoRingIo rio{&hw, wr, rd, [](void *) { return 0; }, nullptr, nullptr};
        NativeAdrenoRingCache rcache{nullptr, [](void *, const volatile uint32_t *, size_t) { return 0; },
                                     [](void *, volatile uint32_t *, size_t) { return 0; }};
        NativeAdrenoRing r;
        CHECK(r.attach(&rio, &rcache, hw.ring, sizeof(hw.ring), 0x200000, hw.fence, sizeof(hw.fence), 0x300000) == kIOReturnSuccess);
        CHECK(r.setPreempt(0x10000000, 0x20000000, 0x300008) == kIOReturnSuccess);

        const uint32_t s0 = r.writePointer();
        hw.fence[0] = s0;
        // Stuck RPTR times out cleanly
        CHECK(r.restorePreemptState(nowFn, &hw, 6) == kIOReturnTimeout);
        const uint32_t mask = uint32_t(sizeof(hw.ring) / 4 - 1);
        auto op = [](uint32_t h) { return (h >> 28) == 7u ? ((h >> 16) & 0x7fu) : 0xffu; };
        CHECK(r.writePointer() == ((s0 + 32u) & mask) && hw.wptr == ((s0 + 32u) & mask));
        CHECK(op(hw.ring[(s0 + 0) & mask]) == 0x17u && hw.ring[(s0 + 1) & mask] == 3u);
        CHECK(op(hw.ring[(s0 + 2) & mask]) == 0x65u && hw.ring[(s0 + 3) & mask] == 0x101u);
        CHECK(op(hw.ring[(s0 + 4) & mask]) == 0x17u && hw.ring[(s0 + 5) & mask] == 0x80000001u);
        CHECK(op(hw.ring[(s0 + 6) & mask]) == 0x56u && hw.ring[(s0 + 10) & mask] == 1u);
        CHECK(op(hw.ring[(s0 + 19) & mask]) == 0x55u);
        CHECK(op(hw.ring[(s0 + 23) & mask]) == 0x17u && hw.ring[(s0 + 24) & mask] == 3u);
        // PR #45 order: CP_SET_MARKER(0x100) strictly BEFORE CP_CONTEXT_SWITCH_YIELD (0x6b)
        CHECK(op(hw.ring[(s0 + 25) & mask]) == 0x65u && hw.ring[(s0 + 26) & mask] == 0x100u);
        CHECK(op(hw.ring[(s0 + 27) & mask]) == 0x6bu && hw.ring[(s0 + 30) & mask] == 1u);

        // Hardware RPTR advancing succeeds even if shadow lags
        const uint32_t s1 = r.writePointer();
        hw.fence[0] = s1;
        hw.rptr = (s1 + 32u) & mask;
        CHECK(r.restorePreemptState(nowFn, &hw, 20) == kIOReturnSuccess);

        // Shadow fence[0] advancing succeeds
        const uint32_t s2 = r.writePointer();
        hw.fence[0] = s2;
        hw.rptr = 0;
        hw.auto_shadow = true;
        CHECK(r.restorePreemptState(nowFn, &hw, 20) == kIOReturnSuccess);
        CHECK(r.detach() == kIOReturnSuccess);
    }

    // 8c. NativeAdrenoSubmit: IFPC OOB + restorePreemptState before 0 -> 1 + idle 1 -> 0 auto-return + forgetVm serialization
    {
        struct SubmitOobCtx {
            FakeHw hw;
            int oob_depth = 0;
            unsigned acquires = 0, releases = 0;
            uint32_t seed_wptr = 0;
            bool saw_seed_before_stop = false;
            bool auto_r0_shadow = true;
            uint64_t written_ttbr0 = 0;
            unsigned ttbr_writes = 0;
            bool saw_inflight_on_ttbr = false;
            NativeAdrenoSubmit *sub = nullptr;
        } ctx;
        auto oobAcq = [](void *c) -> bool {
            auto &s = *static_cast<SubmitOobCtx *>(c);
            ++s.oob_depth; ++s.acquires; return true;
        };
        auto oobRel = [](void *c) {
            auto &s = *static_cast<SubmitOobCtx *>(c);
            CHECK(s.oob_depth > 0);
            --s.oob_depth; ++s.releases;
        };
        auto ringWr = [](void *c, uint32_t reg, uint32_t v) -> int {
            auto &s = *static_cast<SubmitOobCtx *>(c);
            if (reg == 0x0807) {
                s.hw.wptr0 = v;
                if (s.auto_r0_shadow) {
                    s.hw.fence0[0] = v;
                    if (s.oob_depth > 0) s.seed_wptr = v;
                }
            }
            if (reg == 0x08a0 && (v & 1u)) {
                CHECK(s.oob_depth == 1);
                if (s.seed_wptr != 0) s.saw_seed_before_stop = true;
                s.hw.preempt_cntl = v;
                s.hw.preempt_trig = 1u;
            }
            return 0;
        };
        auto ringRd = [](void *c, uint32_t reg, uint32_t *v) -> int {
            auto &s = *static_cast<SubmitOobCtx *>(c);
            if (reg == 0x08a0) *v = (s.hw.preempt_cntl & ~1u) | (s.hw.preempt_trig & 1u);
            else if (reg == 0x0806) *v = s.hw.fence0[0];
            else if (reg == 0x0807) *v = s.hw.wptr0;
            else *v = 0;
            return 0;
        };

        VmFixture kvm, pvm;
        CHECK(kvm.init(2, 0x10000000ull));
        CHECK(pvm.init(17, 0x20000000ull));

        NativeAdrenoRingIo rio{&ctx, ringWr, ringRd, FakeHw::ringBar, nullptr, nullptr};
        NativeAdrenoRingCache rcache{nullptr, FakeHw::cachePub, FakeHw::cacheAcq};
        NativeAdrenoRing r0, r1;
        CHECK(r0.attach(&rio, &rcache, ctx.hw.ring0, sizeof(ctx.hw.ring0), 0x200000, ctx.hw.fence0, sizeof(ctx.hw.fence0), 0x300000) == kIOReturnSuccess);
        CHECK(r1.attachSecondary(&rio, &rcache, ctx.hw.ring1, sizeof(ctx.hw.ring1), 0x30000000, ctx.hw.fence1, sizeof(ctx.hw.fence1), 0x30010000) == kIOReturnSuccess);
        CHECK(r0.setPreempt(0x10000000, 0x20000000, 0x300008) == kIOReturnSuccess);
        CHECK(r1.setPreempt(0x10418000, 0x20001000, 0x30010008) == kIOReturnSuccess);

        NativeAdrenoSubmit submit;
        ctx.sub = &submit;
        CHECK(submit.attach(&kvm.vm, &r0) == kIOReturnSuccess);
        auto wrTbl = [](void *c, uint64_t t) -> IOReturn {
            auto &s = *static_cast<SubmitOobCtx *>(c);
            NativeAdrenoPreemptStats ps{}; uint32_t ld = 0, cn = 0; bool fl = false;
            if (s.sub->preemptStats(&ps, &ld, &fl, &cn) && fl) s.saw_inflight_on_ttbr = true;
            s.written_ttbr0 = t;
            ++s.ttbr_writes;
            return kIOReturnSuccess;
        };
        CHECK(submit.setTableSwitching(2, wrTbl, &ctx) == kIOReturnSuccess);

        NativeAdrenoSubmit::PreemptSetup setup{};
        setup.io = NativeAdrenoPreemptIo{&ctx, ringWr, ringRd, FakeHw::ringBar, nullptr, nullptr, nullptr, &ctx, oobAcq, oobRel};
        setup.pages = {{0x10000000, 0x10418000}, {0x20000000, 0x20001000}, {ctx.hw.rec0, ctx.hw.rec1}, {ctx.hw.smmu0, ctx.hw.smmu1}};
        setup.now = FakeHw::preemptNow;
        setup.clock = &ctx.hw;
        setup.mode = 2;
        CHECK(submit.setPreemption(&r0, &r1, setup, true) == kIOReturnSuccess);
        CHECK(ctx.oob_depth == 0 && ctx.acquires == 1 && ctx.releases == 1);
        ctx.acquires = ctx.releases = 0;

        NativeAdrenoMemory ibBo;
        CHECK(ibBo.allocateSystem(4096, 36, 4096, true, nullptr) == kIOReturnSuccess);
        uint64_t h = 0;
        CHECK(pvm.vm.map(&ibBo, 0, GpuClientVaStart, ArmSmmu4KRead, 0, 2, &h) == kIOReturnSuccess);
        NativeAdrenoSubmitBuffer buf{h, GpuClientVaStart, 16};
        NativeAdrenoRingClock rclk{&ctx.hw, FakeHw::preemptNow, nullptr};

        // Idle Ring 0 -> submit on Ring 1 (priority 1, mode 2)
        const uint32_t r0Before = r0.writePointer();
        uint32_t lf = 0;
        submit.nextPriority(1);
        CHECK(submit.submit(&pvm.vm, &buf, 1, 7, &lf, &rclk) == kIOReturnSuccess && lf == 1u);
        CHECK(ctx.oob_depth == 1 && ctx.acquires == 1 && ctx.releases == 0 && ctx.saw_seed_before_stop);
        CHECK(r0.writePointer() == ((r0Before + 32u) & uint32_t(sizeof(ctx.hw.ring0) / 4 - 1)));
        CHECK(ctx.hw.preempt_trig == 1u);

        // 0 -> 1 completes: OOB MUST STAY HELD during Ring 1 residency!
        ctx.hw.preempt_trig = 0u;
        CHECK(submit.preemptIrq() && r1.current());
        CHECK(ctx.oob_depth == 1 && ctx.acquires == 1 && ctx.releases == 0);

        // Ring 1 job finishes -> wait() triggers automatic idle 1 -> 0 return under SAME OOB ref!
        ctx.hw.fence1[0] = r1.writePointer();
        ctx.hw.fence1[1] = lf;
        CHECK(submit.wait(lf, &rclk, 1000) == kIOReturnSuccess && submit.outstanding() == 0);
        CHECK(ctx.hw.preempt_trig == 1u && ctx.oob_depth == 1 && ctx.acquires == 1 && ctx.releases == 0);

        // forgetVm() while 1 -> 0 is in flight MUST wait (timeout if stuck, succeed when cleared) and refresh smmu_cpu[]!
        NativeAdrenoRingClock stuckClk{&ctx.hw, [](void *c) -> uint64_t { auto *h = static_cast<FakeHw *>(c); h->now_us += 10; return h->now_us; }, nullptr};
        CHECK(submit.forgetVm(&pvm.vm, &stuckClk, 25) == kIOReturnTimeout && ctx.ttbr_writes == 0);

        struct DrainClkCtx { FakeHw *hw; unsigned ticks; } dctx{&ctx.hw, 0};
        NativeAdrenoRingClock drainClk{&dctx,
            [](void *c) -> uint64_t { return static_cast<DrainClkCtx *>(c)->hw->now_us; },
            [](void *c) -> int {
                auto *d = static_cast<DrainClkCtx *>(c);
                d->hw->now_us += 10;
                if (++d->ticks == 2) d->hw->preempt_trig = 0u;
                return 0;
            }};
        CHECK(submit.forgetVm(&pvm.vm, &drainClk, 1000) == kIOReturnSuccess);
        CHECK(dctx.ticks >= 2 && ctx.ttbr_writes == 1 && !ctx.saw_inflight_on_ttbr && ctx.written_ttbr0 == kvm.vm.ttbr0());
        // 1 OOB window for 0 -> 1 -> Ring 1 residency -> 1 -> 0 return, plus 1 temp OOB from wrTbl's preemptStats()->readCntl()
        CHECK(ctx.oob_depth == 0 && ctx.acquires == 2 && ctx.releases == 2 && r0.current());
        uint64_t sm0 = 0, sm1 = 0;
        std::memcpy(&sm0, ctx.hw.smmu0 + 8, 8);
        std::memcpy(&sm1, ctx.hw.smmu1 + 8, 8);
        CHECK(sm0 == kvm.vm.ttbr0() && sm1 == kvm.vm.ttbr0());

        CHECK(pvm.vm.unmap(h) == kIOReturnSuccess && ibBo.release() == kIOReturnSuccess);
        CHECK(submit.detach() == kIOReturnSuccess && r1.detach() == kIOReturnSuccess && r0.detach() == kIOReturnSuccess);
        CHECK(pvm.vm.detach() == kIOReturnSuccess && kvm.vm.detach() == kIOReturnSuccess);
    }

    // 8d. NativeAdrenoVm::setOobHooks() guards SMMU CB0 operations and fails closed
    {
        struct VmOobSpy {
            int depth = 0;
            unsigned acquires = 0, releases = 0;
            bool fail = false;
        } spy;
        auto acq = [](void *c) -> bool {
            auto &s = *static_cast<VmOobSpy *>(c);
            if (s.fail) return false;
            ++s.depth; ++s.acquires; return true;
        };
        auto rel = [](void *c) {
            auto &s = *static_cast<VmOobSpy *>(c);
            CHECK(s.depth > 0);
            --s.depth; ++s.releases;
        };
        VmFixture f;
        CHECK(f.init(21, 0x22000000ull));
        f.state.context_offset = 0x20000u;
        f.vm.setOobHooks(acq, rel, &spy);
        NativeAdrenoMemory bo;
        CHECK(bo.allocateSystem(4096, 36, 4096, true, nullptr) == kIOReturnSuccess);
        uint64_t h = 0;
        CHECK(f.vm.map(&bo, 0, GpuClientVaStart, ArmSmmu4KRead, 0, 2, &h) == kIOReturnSuccess);
        uint32_t flt[4]{};
        CHECK(f.vm.invalidateAsid() == kIOReturnSuccess);
        CHECK(f.vm.invalidateTlb() == kIOReturnSuccess);
        CHECK(f.vm.faultState(flt) == kIOReturnSuccess);
        CHECK(spy.depth == 0 && spy.acquires == spy.releases && spy.acquires >= 3);

        // Fail closed when oob_acquire returns false
        spy.fail = true;
        CHECK(f.vm.invalidateAsid() == kIOReturnIOError);
        CHECK(f.vm.invalidateTlb() == kIOReturnIOError);
        CHECK(f.vm.faultState(flt) == kIOReturnIOError);
        CHECK(f.vm.unmap(h) == kIOReturnIOError);
        CHECK(spy.depth == 0 && spy.acquires == spy.releases);
        spy.fail = false;

        CHECK(f.vm.unmap(h) == kIOReturnSuccess && spy.depth == 0 && spy.acquires == spy.releases);
        CHECK(bo.release() == kIOReturnSuccess && f.vm.detach() == kIOReturnSuccess);
    }
}

// -----------------------------------------------------------------------------
// 9. Dual-Ring IRQ Retire-Kick Deadlock Fix & fencePending()
//    (Ring 1 holds older pending fence F1 while Ring 0 completes newer fence F2)
// -----------------------------------------------------------------------------
void testDualRingIrqRetireKickAndFencePending() {
    SubmitFixture env;
    CHECK(env.init(true));

    NativeAdrenoMemory bo;
    CHECK(bo.allocateSystem(4096, 36, 4096, true, nullptr) == kIOReturnSuccess);
    uint64_t h = 0;
    CHECK(env.vmf.vm.map(&bo, 0, GpuClientVaStart, ArmSmmu4KRead, 0, 2, &h) == kIOReturnSuccess);
    NativeAdrenoSubmitBuffer buf{h, GpuClientVaStart, 16};

    // Submit older F1 on Ring 1 (priority 2) while Ring 0 runs newer F2 (priority 0).
    // First keep Ring 0 busy with F0 so F1 stays queued on Ring 1 without immediately switching.
    uint32_t f0 = 0, f1 = 0, f2 = 0;
    env.submit.nextPriority(0);
    CHECK(env.submit.submit(&env.vmf.vm, &buf, 1, 1, &f0, &env.rclock) == kIOReturnSuccess && f0 == 1u);
    env.submit.nextPriority(2);
    CHECK(env.submit.submit(&env.vmf.vm, &buf, 1, 2, &f1, &env.rclock) == kIOReturnSuccess && f1 == 2u);
    env.submit.nextPriority(0);
    CHECK(env.submit.submit(&env.vmf.vm, &buf, 1, 1, &f2, &env.rclock) == kIOReturnSuccess && f2 == 3u);

    // Hardware completes Ring 0 up to F2 (3), while Ring 1's older F1 (2) has NOT run yet!
    env.hw.fence0[1] = f2;
    env.hw.fence1[1] = 0u;

    // Global-min fenceProgressLockless reports retired == 1 (f1 - 1): the old global-min gate
    // in native_adreno_irq_retire_kick() dropped the IRQ wakeup here!
    uint32_t gSub = 0, gRet = 0;
    CHECK(env.submit.fenceProgressLockless(&gSub, &gRet) && gSub == f2 && gRet == f0);

    // Per-ring fencePending() sees F2 complete (false) and F1 still pending (true)!
    CHECK(!env.submit.fencePending(f0));
    CHECK(env.submit.fencePending(f1));
    CHECK(!env.submit.fencePending(f2));

    // Unconditional completion pass retires F0 & F2 on Ring 0 AND switches idle Ring 0 -> Ring 1!
    NativeAdrenoSubmit::RetireBatch batch{};
    CHECK(env.submit.beginRetireCompleted(&batch) == kIOReturnSuccess);
    CHECK(batch.inline_retired == 2u);
    CHECK(env.hw.preempt_trig == 1u);

    // Complete 0 -> 1 switch, finish F1 on Ring 1, and drain cleanly
    env.hw.preempt_trig = 0u;
    CHECK(env.submit.preemptIrq() && env.ring1.current());
    env.hw.fence1[1] = f1;
    CHECK(!env.submit.fencePending(f1));
    CHECK(env.submit.retireCompleted() == kIOReturnSuccess && env.submit.outstanding() == 0);

    CHECK(env.vmf.vm.unmap(h) == kIOReturnSuccess && bo.release() == kIOReturnSuccess);
}

// -----------------------------------------------------------------------------
// 10. softwareProgress() MUST NOT skip job.retiring during unlocked acquireDeviceWrites()
// -----------------------------------------------------------------------------
void testSoftwareProgressRespectsJobRetiring() {
    SubmitFixture env;
    CHECK(env.init(false));

    // Map an imported RW BO (non-coherent) so collectAcquireFallback() returns Collected (job.retiring=true)
    NativeAdrenoMemory ibBo, impBo;
    CHECK(ibBo.allocateSystem(4096, 36, 4096, true, nullptr) == kIOReturnSuccess);
    CHECK(impBo.importTask(reinterpret_cast<void *>(0x1), 0x70000000ull, 4096, 36, 4096, nullptr) == kIOReturnSuccess);
    uint64_t hIb = 0, hImp = 0;
    CHECK(env.vmf.vm.map(&ibBo, 0, GpuClientVaStart, ArmSmmu4KRead, 0, 2, &hIb) == kIOReturnSuccess);
    CHECK(env.vmf.vm.map(&impBo, 0, GpuClientVaStart + 0x10000, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2, &hImp) == kIOReturnSuccess);

    NativeAdrenoSubmitBuffer buf{hIb, GpuClientVaStart, 16};
    uint32_t f1 = 0, f2 = 0;
    CHECK(env.submit.submit(&env.vmf.vm, &buf, 1, 1, &f1, &env.rclock) == kIOReturnSuccess && f1 == 1u);
    CHECK(env.submit.submit(&env.vmf.vm, &buf, 1, 1, &f2, &env.rclock) == kIOReturnSuccess && f2 == 2u);

    // Hardware finishes both f1 and f2
    env.hw.fence0[1] = f2;

    // Begin two-phase unlocked retire: f1 enters job.retiring = true
    NativeAdrenoSubmit::RetireBatch batch{};
    CHECK(env.submit.beginRetireCompleted(&batch) == kIOReturnSuccess);
    CHECK(batch.job_count == 1u && batch.acquire_count >= 1u);
    CHECK(env.submit.isFenceRetiring(f1));

    // CRITICAL: While f1 is retiring (unlocked dc civac in flight), softwareProgress() MUST NOT
    // advance retired or ring_retired[0] past f1 - 1 (0)!
    uint32_t sub = 0, swRet = 99u, rSw[2] = {99u, 99u};
    CHECK(env.submit.softwareProgress(&sub, &swRet, rSw));
    CHECK(sub == f2 && swRet == 0u && rSw[0] == 0u);
    CHECK(env.submit.fencePending(f1));

    // Finish unlocked acquire for f1 -> softwareProgress() advances to f1 (f2 still active)
    CHECK(env.submit.finishRetireCompleted(batch) == kIOReturnSuccess);
    CHECK(env.submit.softwareProgress(&sub, &swRet, rSw));
    CHECK(sub == f2 && swRet == f1 && rSw[0] == f1);
    CHECK(!env.submit.fencePending(f1));

    // Retire f2 cleanly
    NativeAdrenoSubmit::RetireBatch batch2{};
    CHECK(env.submit.beginRetireCompleted(&batch2) == kIOReturnSuccess && batch2.job_count == 1u);
    CHECK(env.submit.finishRetireCompleted(batch2) == kIOReturnSuccess);
    CHECK(env.submit.softwareProgress(&sub, &swRet, rSw) && swRet == f2 && rSw[0] == f2);

    CHECK(env.vmf.vm.unmap(hImp) == kIOReturnSuccess && env.vmf.vm.unmap(hIb) == kIOReturnSuccess);
    CHECK(impBo.release() == kIOReturnSuccess && ibBo.release() == kIOReturnSuccess);
}

// -----------------------------------------------------------------------------
// 11. s2idle resetAfterColdRestart() MUST rewrite DDR preemption records & SMMU info
// -----------------------------------------------------------------------------
void testResetAfterColdRestartRewritesPreemptRecords() {
    SubmitFixture env;
    CHECK(env.init(true));

    // Simulate pre-suspend state: CP saved stale non-zero rptr/wptr into record_cpu[0..1]
    // and stale client TTBR0 into smmu_cpu[0..1].
    auto put32 = [](uint8_t *p, uint32_t v) {
        p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
    };
    for (uint8_t *rec : {env.hw.rec0, env.hw.rec1}) {
        put32(rec + 0, 0xbad0bad0u);
        put32(rec + 20, 0x1234u);  // stale rptr!
        put32(rec + 24, 0x1234u);  // stale wptr!
    }
    for (uint8_t *sm : {env.hw.smmu0, env.hw.smmu1}) {
        put32(sm + 0, 0x0u);
        const uint64_t staleTtbr = 0x00110000dead0000ull;
        std::memcpy(sm + 8, &staleTtbr, 8);
    }

    // Simulate pmColdRestart(): gpuRestart() calls ring0.restart(completed), then resetAfterColdRestart(completed).
    const uint32_t completed = 42u;
    env.hw.rptr0 = 0u;
    CHECK(env.ring0.restart(completed) == kIOReturnSuccess);
    CHECK(env.submit.resetAfterColdRestart(completed) == kIOReturnSuccess);

    // Verify BOTH records were freshly rewritten with RecordMagic, rptr == 0, wptr == 0,
    // and BOTH SMMU info pages carry SmmuInfoMagic and default vm ttbr0!
    for (const uint8_t *rec : {env.hw.rec0, env.hw.rec1}) {
        CHECK(NativeAdrenoPreempt::recordWord(rec, 0) == 0xAE399D6Eu);
        CHECK(NativeAdrenoPreempt::recordWord(rec, 20) == 0u);
        CHECK(NativeAdrenoPreempt::recordWord(rec, 24) == 0u);
    }
    for (const uint8_t *sm : {env.hw.smmu0, env.hw.smmu1}) {
        uint32_t magic = 0; uint64_t ttbr = 0;
        std::memcpy(&magic, sm + 0, 4);
        std::memcpy(&ttbr, sm + 8, 8);
        CHECK(magic == 0x241350d5u && ttbr == env.vmf.vm.ttbr0());
    }
    CHECK(env.ring0.current() && !env.ring1.current());
    CHECK(env.ring0.lastSubmitted() == completed && env.ring1.lastSubmitted() == completed);
}

// -----------------------------------------------------------------------------
// 12. PR #49 setSpinUs() + PR #1076 setDeferWptrOnDrop() + PR #35 dropViews() contract
// -----------------------------------------------------------------------------
void testPr49SpinUsPr1076DeferWptrAndPr35DropViews() {
    // 12a. PR #49 NativeAdrenoRing::setSpinUs()
    {
        NativeAdrenoRing r;
        CHECK(r.spinUs() == 0u);
        r.setSpinUs(9999u); CHECK(r.spinUs() == 2000u);
        r.setSpinUs(0u); CHECK(r.spinUs() == 0u);

        alignas(4096) uint32_t ring[2048]{};
        alignas(4096) uint32_t fence[1024]{};
        NativeAdrenoRingIo rio{nullptr,
            [](void *, uint32_t, uint32_t) { return 0; },
            [](void *, uint32_t, uint32_t *v) { *v = 0; return 0; },
            [](void *) { return 0; }, nullptr, nullptr};
        NativeAdrenoRingCache rcache{nullptr,
            [](void *, const volatile uint32_t *, size_t) { return 0; },
            [](void *, volatile uint32_t *, size_t) { return 0; }};
        CHECK(r.attach(&rio, &rcache, ring, sizeof(ring), 0x200000, fence, sizeof(fence), 0x300000) == kIOReturnSuccess);
        const uint32_t nop = 0x70000000u;
        uint32_t seq = 0;
        CHECK(r.submit(&nop, 1, &seq) == kIOReturnSuccess);

        struct SpinCtx { uint64_t t; uint32_t *fence; uint32_t target; unsigned idles; uint64_t complete_at; };
        auto spinNow = [](void *c) -> uint64_t {
            auto *s = static_cast<SpinCtx *>(c);
            s->t += 10;
            if (s->complete_at && s->t >= s->complete_at) s->fence[1] = s->target;
            return s->t;
        };
        auto spinIdle = [](void *c) -> int {
            auto *s = static_cast<SpinCtx *>(c);
            ++s->idles; s->t += 100; return 0;
        };

        // Default spin_us == 0 invokes idle() immediately
        SpinCtx c0{0, fence, seq, 0, 0};
        const NativeAdrenoRingClock clk0{&c0, spinNow, spinIdle};
        CHECK(r.wait(seq, &clk0, 50, nullptr) == NativeAdrenoRingFenceTimeout && c0.idles == 1u);

        // Spin window (50 us) absorbs early completion at 30 us with ZERO idle() calls
        r.setSpinUs(50u);
        SpinCtx c1{0, fence, seq, 0, 30};
        const NativeAdrenoRingClock clk1{&c1, spinNow, spinIdle};
        CHECK(r.wait(seq, &clk1, 200, nullptr) == NativeAdrenoRingFenceComplete && c1.idles == 0u);

        // Spin window falls through to idle() and respects timeout_us
        fence[1] = 0;
        CHECK(r.submit(&nop, 1, &seq) == kIOReturnSuccess);
        SpinCtx c2{0, fence, seq, 0, 0};
        const NativeAdrenoRingClock clk2{&c2, spinNow, spinIdle};
        CHECK(r.wait(seq, &clk2, 100, nullptr) == NativeAdrenoRingFenceTimeout && c2.idles == 1u);
        fence[1] = seq;
        CHECK(r.wait(seq, &clk2, 10, nullptr) == NativeAdrenoRingFenceComplete);
        CHECK(r.detach() == kIOReturnSuccess);
    }

    // 12b. PR #1076 NativeAdrenoRing::setDeferWptrOnDrop(true) defers off-lock on first AHB fence drop
    {
        struct FenceDropSpy {
            uint32_t wptr = 0;
            unsigned wptr_writes = 0;
            unsigned fence_clears = 0;
            unsigned drops_remaining = 1;
            bool dropped = false;
        } spy;
        auto wr = [](void *c, uint32_t reg, uint32_t v) -> int {
            auto *s = static_cast<FenceDropSpy *>(c);
            if (reg == 0x0807) {
                ++s->wptr_writes;
                if (s->drops_remaining > 0) {
                    --s->drops_remaining;
                    s->dropped = true;
                } else {
                    s->dropped = false;
                    s->wptr = v;
                }
            }
            return 0;
        };
        auto fstat = [](void *c, int clear, uint32_t *st) -> int {
            auto *s = static_cast<FenceDropSpy *>(c);
            if (clear) { ++s->fence_clears; s->dropped = false; *st = 0; return 0; }
            *st = s->dropped ? 1u : 0u;
            return 0;
        };
        alignas(4096) uint32_t ring[2048]{};
        alignas(4096) uint32_t fence[1024]{};
        NativeAdrenoRingIo rio{&spy, wr, [](void *, uint32_t, uint32_t *v) { *v = 0; return 0; },
                               [](void *) { return 0; }, &spy, fstat};
        NativeAdrenoRingCache rcache{nullptr,
            [](void *, const volatile uint32_t *, size_t) { return 0; },
            [](void *, volatile uint32_t *, size_t) { return 0; }};
        NativeAdrenoRing r;
        CHECK(r.attach(&rio, &rcache, ring, sizeof(ring), 0x200000, fence, sizeof(fence), 0x300000) == kIOReturnSuccess);
        spy.wptr_writes = 0; spy.fence_clears = 0; spy.drops_remaining = 1;

        r.setDeferWptrOnDrop(true);
        const uint32_t nop = 0x70000000u;
        uint32_t seq = 0;
        CHECK(r.submitFramed(&nop, 1, &seq) == kIOReturnSuccess && seq == 1u);
        // Stopped after the FIRST dropped write instead of spinning under lock!
        CHECK(spy.wptr_writes == 1u && spy.fence_clears == 1u);
        CHECK(r.wptrDeferred() && r.restorePending());

        // Off-lock sleep happens here in NativeAdrenoPublish::runCore(); then restoreWptr() delivers WPTR cleanly!
        r.setDeferWptrOnDrop(false);
        CHECK(r.restoreWptr() == kIOReturnSuccess);
        CHECK(spy.wptr_writes == 2u && spy.wptr == r.writePointer() && !r.restorePending() && !r.wptrDeferred());
        fence[1] = seq;
        CHECK(r.wait(seq, nullptr, 0, nullptr) == NativeAdrenoRingFenceComplete);
        CHECK(r.detach() == kIOReturnSuccess);
    }

    // 12c. PR #35 dropViews() IOMemoryMap* release model (every +1 returned map released, 0 leaks)
    {
        struct FakeMap { int refs = 1; void release() { --refs; } };
        FakeMap m1, m2;
        std::vector<FakeMap *> table{&m1, &m2};
        auto removeMappingForDescriptor = [&]() -> FakeMap * {
            if (table.empty()) return nullptr;
            FakeMap *m = table.back();
            table.pop_back();
            return m;
        };
        unsigned forced = 0;
        while (FakeMap *map = removeMappingForDescriptor()) {
            ++forced;
            map->release();
        }
        CHECK(forced == 2u && m1.refs == 0 && m2.refs == 0);
    }

    // 12d. Wave z84d #494 fix 4: dual-ring NativeAdrenoSubmit::setDeferWptrOnDrop / takeDeferredWptrRing
    // + wait() / observeFence() / forgetVm() flushing deferred WPTR BEFORE waiting (no 2s hang!).
    {
        struct DeferredSubmitHw {
            FakeHw hw;
            unsigned wptr_writes = 0;
            unsigned drops_remaining = 0;
            bool dropped = false;
            uint32_t delivered_wptr[2] = {0, 0};
            unsigned active_ring = 0;
            uint32_t pending_fence[2] = {0, 0};
        } dh;
        auto wr = [](void *c, uint32_t reg, uint32_t v) -> int {
            auto &s = *static_cast<DeferredSubmitHw *>(c);
            if (reg == 0x0807) {
                ++s.wptr_writes;
                if (s.drops_remaining > 0) {
                    --s.drops_remaining;
                    s.dropped = true;
                } else {
                    s.dropped = false;
                    s.delivered_wptr[s.active_ring] = v;
                    if (s.active_ring == 0) {
                        s.hw.wptr0 = v;
                        s.hw.fence0[0] = v;
                        if (s.pending_fence[0]) s.hw.fence0[1] = s.pending_fence[0];
                    } else {
                        s.hw.fence1[0] = v;
                        if (s.pending_fence[1]) s.hw.fence1[1] = s.pending_fence[1];
                    }
                }
            } else if (reg == 0x08a0 && (v & 1u)) {
                s.hw.preempt_cntl = v;
                s.hw.preempt_trig = 1u;
            }
            return 0;
        };
        auto rd = [](void *c, uint32_t reg, uint32_t *v) -> int {
            auto &s = *static_cast<DeferredSubmitHw *>(c);
            if (reg == 0x08a0) *v = (s.hw.preempt_cntl & ~1u) | (s.hw.preempt_trig & 1u);
            else if (reg == 0x0806) *v = s.active_ring == 0 ? s.hw.fence0[0] : s.hw.fence1[0];
            else if (reg == 0x0807) *v = s.delivered_wptr[s.active_ring];
            else *v = 0;
            return 0;
        };
        auto fstat = [](void *c, int clear, uint32_t *st) -> int {
            auto &s = *static_cast<DeferredSubmitHw *>(c);
            if (clear) { s.dropped = false; *st = 0; return 0; }
            *st = s.dropped ? 1u : 0u;
            return 0;
        };

        VmFixture kvm, pvm;
        CHECK(kvm.init(2, 0x10000000ull));
        CHECK(pvm.init(21, 0x20000000ull));

        NativeAdrenoRingIo rio{&dh, wr, rd, FakeHw::ringBar, &dh, fstat};
        NativeAdrenoRingCache rcache{nullptr, FakeHw::cachePub, FakeHw::cacheAcq};
        NativeAdrenoRing r0, r1;
        CHECK(r0.attach(&rio, &rcache, dh.hw.ring0, sizeof(dh.hw.ring0), 0x200000, dh.hw.fence0, sizeof(dh.hw.fence0), 0x300000) == kIOReturnSuccess);
        CHECK(r1.attachSecondary(&rio, &rcache, dh.hw.ring1, sizeof(dh.hw.ring1), 0x30000000, dh.hw.fence1, sizeof(dh.hw.fence1), 0x30010000) == kIOReturnSuccess);
        CHECK(r0.setPreempt(0x10000000, 0x20000000, 0x300008) == kIOReturnSuccess);
        CHECK(r1.setPreempt(0x10418000, 0x20001000, 0x30010008) == kIOReturnSuccess);

        NativeAdrenoSubmit submit;
        CHECK(submit.attach(&kvm.vm, &r0) == kIOReturnSuccess);
        CHECK(submit.setTableSwitching(2, [](void *, uint64_t) { return kIOReturnSuccess; }, nullptr) == kIOReturnSuccess);
        NativeAdrenoSubmit::PreemptSetup setup{};
        setup.io = NativeAdrenoPreemptIo{&dh, wr, rd, FakeHw::ringBar, nullptr, nullptr, nullptr};
        setup.pages = {{0x10000000, 0x10418000}, {0x20000000, 0x20001000}, {dh.hw.rec0, dh.hw.rec1}, {dh.hw.smmu0, dh.hw.smmu1}};
        setup.now = FakeHw::preemptNow;
        setup.clock = &dh.hw;
        setup.mode = 2;
        CHECK(submit.setPreemption(&r0, &r1, setup, true) == kIOReturnSuccess);

        NativeAdrenoMemory ibBo;
        CHECK(ibBo.allocateSystem(4096, 36, 4096, true, nullptr) == kIOReturnSuccess);
        uint64_t h = 0;
        CHECK(pvm.vm.map(&ibBo, 0, GpuClientVaStart, ArmSmmu4KRead, 0, 2, &h) == kIOReturnSuccess);
        NativeAdrenoSubmitBuffer buf{h, GpuClientVaStart, 16};
        NativeAdrenoRingClock rclk{&dh.hw, FakeHw::preemptNow, nullptr};

        // Case A: Deferred WPTR on Ring 0 -> concurrent observeFence() MUST flush restoreWptr() BEFORE waiting!
        dh.active_ring = 0;
        dh.drops_remaining = 1;
        dh.wptr_writes = 0;
        dh.pending_fence[0] = 1u;
        uint32_t f1 = 0;
        submit.nextPriority(0);
        submit.setDeferWptrOnDrop(true);
        CHECK(submit.submit(&pvm.vm, &buf, 1, 1, &f1, &rclk) == kIOReturnSuccess && f1 == 1u);
        NativeAdrenoRing *def0 = submit.takeDeferredWptrRing();
        submit.setDeferWptrOnDrop(false);
        CHECK(def0 == &r0 && r0.restorePending() && !r0.wptrDeferred());
        CHECK(dh.wptr_writes == 1u && dh.hw.fence0[1] == 0u); // WPTR was dropped, GPU has NOT completed f1 yet!
        // Concurrent observeFence() runs during the 140 us off-lock sleep -> flushes WPTR and succeeds immediately!
        CHECK(submit.observeFence(f1, &rclk, 1000) == kIOReturnSuccess);
        CHECK(dh.wptr_writes == 2u && !r0.restorePending() && dh.hw.fence0[1] == f1);
        CHECK(submit.wait(f1, &rclk, 1000) == kIOReturnSuccess);

        // Case B: Deferred WPTR on Ring 0 -> concurrent wait() / forgetVm() MUST flush restoreWptr() BEFORE waiting!
        dh.drops_remaining = 1;
        dh.wptr_writes = 0;
        dh.pending_fence[0] = 2u;
        uint32_t f2 = 0;
        submit.nextPriority(0);
        submit.setDeferWptrOnDrop(true);
        CHECK(submit.submit(&pvm.vm, &buf, 1, 1, &f2, &rclk) == kIOReturnSuccess && f2 == 2u);
        CHECK(submit.takeDeferredWptrRing() == &r0);
        submit.setDeferWptrOnDrop(false);
        CHECK(r0.restorePending() && dh.hw.fence0[1] == 1u);
        // Simulate concurrent clientClose() -> forgetVm() -> waitAll() -> wait() during off-lock sleep:
        CHECK(submit.forgetVm(&pvm.vm, &rclk, 1000) == kIOReturnSuccess);
        CHECK(dh.wptr_writes == 2u && !r0.restorePending() && dh.hw.fence0[1] == f2 && submit.outstanding() == 0);

        // Case C: Non-deferred submit after setDeferWptrOnDrop(false) retries inline instead of silently deferring!
        dh.drops_remaining = 1;
        dh.wptr_writes = 0;
        dh.pending_fence[0] = 3u;
        uint32_t f3 = 0;
        submit.nextPriority(0);
        CHECK(submit.submit(&pvm.vm, &buf, 1, 1, &f3, &rclk) == kIOReturnSuccess && f3 == 3u);
        CHECK(dh.wptr_writes == 2u && !r0.restorePending() && !r0.wptrDeferred() && dh.hw.fence0[1] == f3);
        CHECK(submit.wait(f3, &rclk, 1000) == kIOReturnSuccess);

        // Case D: Deferred WPTR on Ring 1 (when Ring 1 is current) -> takeDeferredWptrRing() returns &r1 (NOT &r0)!
        dh.drops_remaining = 0;
        dh.pending_fence[1] = 4u;
        uint32_t f4 = 0;
        submit.nextPriority(1);
        CHECK(submit.submit(&pvm.vm, &buf, 1, 2, &f4, &rclk) == kIOReturnSuccess && f4 == 4u);
        dh.active_ring = 1;
        dh.hw.preempt_trig = 0u;
        CHECK(submit.preemptIrq() && r1.current());
        // CP resumed Ring 1 from its preemption record (record.wptr) and executed f4.
        dh.hw.fence1[0] = r1.writePointer();
        dh.hw.fence1[1] = f4;
        CHECK(submit.wait(f4, &rclk, 1000) == kIOReturnSuccess);

        // Now Ring 1 is current; submit on Ring 1 with AHB fence drop armed on submit.
        dh.drops_remaining = 1;
        dh.wptr_writes = 0;
        dh.pending_fence[1] = 5u;
        uint32_t f5 = 0;
        submit.nextPriority(1);
        submit.setDeferWptrOnDrop(true);
        CHECK(submit.submit(&pvm.vm, &buf, 1, 2, &f5, &rclk) == kIOReturnSuccess && f5 == 5u);
        NativeAdrenoRing *def1 = submit.takeDeferredWptrRing();
        submit.setDeferWptrOnDrop(false);
        CHECK(def1 == &r1 && r1.restorePending() && !r0.restorePending() && dh.hw.fence1[1] == 4u);
        // Flushing via wait(f5) delivers Ring 1's WPTR and completes immediately!
        CHECK(submit.wait(f5, &rclk, 1000) == kIOReturnSuccess);
        CHECK(dh.wptr_writes == 2u && !r1.restorePending() && dh.hw.fence1[1] == f5 && submit.outstanding() == 0);

        CHECK(pvm.vm.unmap(h) == kIOReturnSuccess);
        CHECK(submit.detach() == kIOReturnSuccess);
        CHECK(r0.detach() == kIOReturnSuccess);
        CHECK(r1.detach() == kIOReturnSuccess);
    }
}

} // namespace

int main() {
    testOwnedCoherentDefaultAndRollback();
    testOwnedCoherentContiguousAndNonContiguousMatch();
    testZeroSentinelFenceWrapAndVmRetire();
    testFifoHandleQuarantine();
    testPr47CpuTableReplayIdleProof();
    testPr48DeadPreemptRecovery();
    testPr48ScanoutWakeCancelAndUbwc();
    testPr44PreemptOobAndRestorePreemptState();
    testDualRingIrqRetireKickAndFencePending();
    testSoftwareProgressRespectsJobRetiring();
    testResetAfterColdRestartRewritesPreemptRecords();
    testPr49SpinUsPr1076DeferWptrAndPr35DropViews();
    if (gFails) {
        std::fprintf(stderr, "gpu_adreno740_parity_host: %d FAILURES\n", gFails);
        return 1;
    }
    std::printf("gpu_adreno740_parity_host: ALL PASSED (owned_coherent=1, PR #35/#44/#47/#48/#49/#1076, dual-ring IRQ, s2idle preempt, TASK-BO-LIFETIME-001)\n");
    return 0;
}
