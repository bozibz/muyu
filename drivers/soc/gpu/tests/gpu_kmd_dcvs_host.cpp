/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests (ASan + UBSan) for Wave Z44 GPU KMD + DCVS + Track 3 items. */
#include <assert.h>
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>

#include "ArmSmmu4K.h"
#include "ArmSmmu4KPaged.h"
#include "ArmSmmu4KProgram.h"
#include "GpuDevice.h"
#include "GpuMemory.h"
#include "GpuSpace.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"
#include "MuyuGpuGovernor.h"
#include "MuyuGpuIfpc.h"
#include "MuyuGpuTurnipBridge.h"
#include "NativeAdrenoGlBroker.h"
#include "NativeAdrenoRing.h"
#include "../../../common/power/MuyuBusArbiter.h"

/* Real diagnostic symbols referenced by NativeAdrenoRing.cpp. */
extern "C" {
volatile uint32_t native_adreno_diag = 0u;
extern volatile uint32_t native_adreno_ring_log[4][4 + 112];
extern volatile uint32_t native_adreno_ring_log_count;
}

/* Deterministic host stubs for GpuMemory / GpuSpace / GpuDevice. */
task_t kernel_task = nullptr;
static uint64_t gNowAbs = 1000000000ull;
uint64_t a830Now(void) { return gNowAbs; }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
int a830AssertWait(void *, uint64_t, bool) { return A830WaitAwakened; }
int a830Block(void) { return A830WaitAwakened; }
void a830ClearWait(void) {}
void a830Wakeup(void *) {}
struct A830Call { A830CallFn fn; void *p0; };
A830Call *a830CallAllocate(A830CallFn fn, void *p0) { return new A830Call{fn, p0}; }
bool a830CallEnter(A830Call *) { return true; }
bool a830CallEnterDelayed(A830Call *, uint64_t) { return true; }
bool a830CallCancel(A830Call *) { return true; }
void a830SleepUs(uint32_t) {}
void a830DelayUs(uint32_t) {}

size_t GpuCpuPageBytes() { return 16384u; }
bool GpuCpuPagesFit() { return true; }
IOReturn GpuCacheMaintain(void *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheMaintainPhysical(const GpuSpan *, size_t, GpuCacheOperation) { return kIOReturnSuccess; }
IOReturn GpuCacheSetWriteCombined(const GpuSpan *, size_t, bool, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheReassertWriteCombined(const GpuSpan *, size_t, uint32_t *, bool) { return kIOReturnSuccess; }
IOReturn GpuCacheRestoreDefault(const GpuSpan *, size_t, bool) { return kIOReturnSuccess; }
bool GpuPagesUncached(const GpuSpan *, size_t) { return false; }

static uint64_t gNextPhys = 0x200000000ull;
struct HostMemDesc : public IOBufferMemoryDescriptor {
    uint8_t *buf = nullptr;
    size_t len = 0;
    uint64_t pa = 0;
    uint32_t refs = 1;
    IOOptionBits purge_state = kIOMemoryPurgeableNonVolatile;
    HostMemDesc(size_t bytes, size_t align) {
        len = bytes;
        const size_t a = align < 4096 ? 4096 : align;
        assert(posix_memalign(reinterpret_cast<void **>(&buf), a, bytes) == 0 && buf);
        memset(buf, 0, bytes);
        pa = (gNextPhys + a - 1) & ~uint64_t(a - 1);
        gNextPhys = pa + bytes + 0x10000;
    }
    ~HostMemDesc() override { free(buf); }
    void retain() override { ++refs; }
    void release() override { if (--refs == 0) delete this; }
    IOReturn prepare(IODirection) override { return kIOReturnSuccess; }
    IOReturn complete(IODirection) override { return kIOReturnSuccess; }
    void *getBytesNoCopy() override { return buf; }
    size_t getLength() const override { return len; }
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override {
        if (offset >= len) return 0;
        if (length) *length = len - offset;
        return pa + offset;
    }
    IOReturn setPurgeable(IOOptionBits newState, IOOptionBits *oldState) override {
        if (oldState) *oldState = purge_state;
        if (newState != kIOMemoryPurgeableKeepCurrent) purge_state = newState;
        return kIOReturnSuccess;
    }
};
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
    task_t, IOOptionBits, size_t capacity, uint64_t mask) {
    return new HostMemDesc(capacity, (mask & 0x3fff) == 0 ? 16384 : 4096);
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(
    task_t, IOOptionBits, size_t capacity, size_t alignment) {
    return new HostMemDesc(capacity, alignment);
}
IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t) {
    return new HostMemDesc(len, 16384);
}

static void checkEq(bool cond, const char *msg, int line)
{
    if (!cond) {
        fprintf(stderr, "FAIL line %d: %s\n", line, msg);
        exit(1);
    }
}
#define CHECK(expr) checkEq((expr), #expr, __LINE__)

/* ---- 1. Turnip IFPC default off & idle != slumber ---- */
static void testIfpcDefaultsAndCollapsePolicy()
{
    CHECK(muyuGpuTurnipDefaultIfpc(true) == 0u);
    CHECK(muyuGpuTurnipDefaultIfpc(false) == 1u);

    MuyuGpuTurnipDcvsDecision dec{};
    dec.idle = true;
    dec.wantSlumber = false;
    dec.inputWake = false;
    /* 64 ms idle alone MUST NOT short-circuit slumberMs=4000 into collapse. */
    CHECK(!muyuGpuTurnipShouldAllowCollapse(dec, false));

    dec.wantSlumber = true;
    CHECK(muyuGpuTurnipShouldAllowCollapse(dec, false));
    CHECK(!muyuGpuTurnipShouldAllowCollapse(dec, true));

    dec.inputWake = true;
    CHECK(!muyuGpuTurnipShouldAllowCollapse(dec, false));
}

/* ---- 2. Lock-free svcAcquire() / MuyuGpuTurnipPowerGate ---- */
struct FakeIfpc {
    std::atomic<uint32_t> holdCalls{0};
    std::atomic<uint32_t> collapseCalls{0};
    static void hold(void *c) { static_cast<FakeIfpc *>(c)->holdCalls.fetch_add(1, std::memory_order_acq_rel); }
    static void collapse(void *c) { static_cast<FakeIfpc *>(c)->collapseCalls.fetch_add(1, std::memory_order_acq_rel); }
};

static void testLockFreePowerGate()
{
    FakeIfpc fx;
    MuyuGpuTurnipPowerGate gate;

    /* IFPC disabled: GxUp immediately, zero hold calls. */
    gate.init(false);
    CHECK(gate.gxState() == MuyuGpuTurnipPowerGate::GxUp);
    for (int i = 0; i < 1000; ++i) {
        CHECK(gate.acquire(false, false, FakeIfpc::hold, &fx) == kIOReturnSuccess);
        CHECK(gate.ringUsers() == 1u);
        gate.release();
        CHECK(gate.ringUsers() == 0u);
    }
    CHECK(fx.holdCalls.load() == 0u);
    CHECK(!gate.tryCollapse(false, FakeIfpc::collapse, &fx));

    /* Rejected states. */
    CHECK(gate.acquire(true, false, FakeIfpc::hold, &fx) == kIOReturnNotResponding);
    gate.setSuspended(true);
    CHECK(gate.acquire(false, false, FakeIfpc::hold, &fx) == kIOReturnNotReady);
    gate.setSuspended(false);
    gate.setRecovering(true);
    CHECK(gate.acquire(false, false, FakeIfpc::hold, &fx) == kIOReturnNotReady);
    gate.setRecovering(false);

    /* IFPC enabled: starts GxCollapsed -> first acquire wakes once, next 999 are lock-free (0 hold calls). */
    gate.init(true);
    CHECK(gate.gxState() == MuyuGpuTurnipPowerGate::GxCollapsed);
    CHECK(gate.acquire(false, true, FakeIfpc::hold, &fx) == kIOReturnSuccess);
    CHECK(fx.holdCalls.load() == 1u);
    CHECK(gate.gxState() == MuyuGpuTurnipPowerGate::GxUp);

    /* While a ring user holds acquire(), tryCollapse() MUST abort! */
    CHECK(!gate.tryCollapse(true, FakeIfpc::collapse, &fx));
    CHECK(fx.collapseCalls.load() == 0u);
    CHECK(gate.gxState() == MuyuGpuTurnipPowerGate::GxUp);
    gate.release();

    for (int i = 0; i < 999; ++i) {
        CHECK(gate.acquire(false, true, FakeIfpc::hold, &fx) == kIOReturnSuccess);
        gate.release();
    }
    CHECK(fx.holdCalls.load() == 1u); /* zero slow-path calls while GxUp! */

    /* Idle collapse succeeds with 0 ring users; next acquire wakes again. */
    CHECK(gate.tryCollapse(true, FakeIfpc::collapse, &fx));
    CHECK(fx.collapseCalls.load() == 1u);
    CHECK(gate.gxState() == MuyuGpuTurnipPowerGate::GxCollapsed);
    CHECK(gate.acquire(false, true, FakeIfpc::hold, &fx) == kIOReturnSuccess);
    CHECK(fx.holdCalls.load() == 2u);
    gate.release();

    /* tryBeginRecovery() mutual exclusion: exactly ONE of 4 concurrent callers wins. */
    CHECK(gate.tryBeginRecovery());
    CHECK(!gate.tryBeginRecovery());
    gate.setRecovering(false);
    std::atomic<uint32_t> recoveryWinners{0};
    std::vector<std::thread> racers;
    for (int t = 0; t < 4; ++t) {
        racers.emplace_back([&]() {
            if (gate.tryBeginRecovery())
                recoveryWinners.fetch_add(1, std::memory_order_relaxed);
        });
    }
    for (auto &r : racers) r.join();
    CHECK(recoveryWinners.load() == 1u);
    CHECK(gate.recovering());
    gate.setRecovering(false);

    /* ensureUp() waits through GxWaking until GxUp. */
    gate.init(true);
    gate.setGxStateForTest(MuyuGpuTurnipPowerGate::GxWaking);
    std::thread waker([&]() {
        std::this_thread::yield();
        gate.setGxStateForTest(MuyuGpuTurnipPowerGate::GxUp);
    });
    CHECK(gate.ensureUp(true, FakeIfpc::hold, &fx));
    waker.join();
    CHECK(gate.gxState() == MuyuGpuTurnipPowerGate::GxUp);

    /* ensureUp() waits through GxCollapsing -> GxCollapsed, then wakes via hold_gx to GxUp. */
    const uint32_t holdsBefore = fx.holdCalls.load();
    gate.setGxStateForTest(MuyuGpuTurnipPowerGate::GxCollapsing);
    std::thread collapser([&]() {
        std::this_thread::yield();
        gate.setGxStateForTest(MuyuGpuTurnipPowerGate::GxCollapsed);
    });
    CHECK(gate.ensureUp(true, FakeIfpc::hold, &fx));
    collapser.join();
    CHECK(gate.gxState() == MuyuGpuTurnipPowerGate::GxUp);
    CHECK(fx.holdCalls.load() == holdsBefore + 1u);

    /* Multi-threaded stress under ASan/UBSan. */
    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                if (gate.acquire(false, true, FakeIfpc::hold, &fx) == kIOReturnSuccess) {
                    gate.release();
                }
            }
        });
    }
    for (int i = 0; i < 200; ++i) {
        (void)gate.tryCollapse(true, FakeIfpc::collapse, &fx);
    }
    stop.store(true, std::memory_order_relaxed);
    for (auto &w : workers) w.join();
    CHECK(gate.ringUsers() == 0u);
}

/* ---- 3 & 4. noteFrame() wake + counter & 900000 L8 boost ---- */
static void testGovernorBoostAndNoteFrame()
{
    CHECK(MuyuGpuGovernor::ResumeKhz == 900000u);
    CHECK(MuyuGpuTurnipDcvs::kDefaultIdleSleepMs == 250u);
    CHECK(MuyuGpuTurnipDcvs::kDefaultIdleSleepNs == 250000000ull);
    MuyuGpuTurnipDcvsConfig cfg{};
    CHECK(cfg.touchBoostEnabled);
    CHECK(cfg.touchBoostKhz == 736000u);
    CHECK(cfg.touchHoldMs == 250u);
    CHECK(cfg.hostBusLevelKhz == 950000u);

    MuyuGpuTurnipDcvs dcvs;
    uint64_t t = 1000000000ull;
    dcvs.init(cfg, 1u, t);
    CHECK(dcvs.levelAtLeast(900000u) == 8u);
    CHECK(dcvs.frameHits() == 0u);

    const uint64_t period = 8333333ull;
    /* On-time short frame: no wake, no hit. */
    CHECK(!dcvs.noteFrame(t, t + 2000000ull, t + period, period));
    CHECK(dcvs.frameHits() == 0u);

    /* Late 9 ms frame aiming for 8.33 ms deadline -> wake=true & frameHits==1. */
    const uint64_t t2 = t + 10000000ull;
    CHECK(dcvs.noteFrame(t2, t2 + 9000000ull, t2 + period, period));
    CHECK(dcvs.frameHits() == 1u);

    /* Step idle past 64 ms -> pauses governor; next submit resumes straight to L8 (900 MHz)! */
    MuyuGpuTurnipDcvsDecision dec{};
    for (int i = 0; i < 6; ++i) {
        t += 16000000ull;
        dec = dcvs.step(t, 16000000ull, 0ull, false);
        dcvs.commitVote(dec.wantLevel, t, true);
    }
    CHECK(dec.idle);
    CHECK(dec.wantLevel == 1u);
    CHECK(!dec.wantSlumber); /* 64-96 ms idle MUST NOT trigger 4000 ms slumber! */

    /* Stale frame from before current level change returns false without bumping frameHits. */
    const uint64_t prevHits = dcvs.frameHits();
    CHECK(!dcvs.noteFrame(t - 50000000ull, t - 40000000ull, t - 45000000ull, period));
    CHECK(dcvs.frameHits() == prevHits);

    /* Resume jumps straight to L8 (900 MHz)! */
    dcvs.noteSubmit(t);
    t += 1000000ull;
    dec = dcvs.step(t, 1000000ull, 500000ull, true);
    CHECK(!dec.idle);
    CHECK(dec.wantLevel == 8u);
    dcvs.commitVote(dec.wantLevel, t, true);

    /* Input boost holds L8 (900 MHz) when not thermally capped. */
    dcvs.noteInput();
    t += 1000000ull;
    dec = dcvs.step(t, 1000000ull, 100000ull, false);
    CHECK(dec.inputWake);
    CHECK(dec.wantLevel == 8u);

    /* CPU-late light frames & already-at-ceiling frames MUST NOT spike to 1100 MHz or bump frameHits. */
    MuyuGpuTurnipDcvs lightDcvs;
    uint64_t tl = 3000000000ull;
    lightDcvs.init(cfg, 6u /* 736 MHz */, tl);
    /* 1.5 ms GPU work submitted 1.2 ms before due (CPU-late light frame): no upscale, no hit, governor < 736 MHz. */
    CHECK(!lightDcvs.noteFrame(tl, tl + 1500000ull, tl + 1200000ull, period));
    CHECK(lightDcvs.frameHits() == 0u);
    CHECK(lightDcvs.governor().khz() < 736000u);
    /* 1.9 ms on-time light frame with 2.0 ms budget: no false FrameMargin hit. */
    tl += 10000000ull;
    CHECK(!lightDcvs.noteFrame(tl, tl + 1900000ull, tl + 2000000ull, period));
    CHECK(lightDcvs.frameHits() == 0u);
    /* Already at ceiling (L11 1100 MHz): late frame cannot upscale -> no false frameHits bump. */
    lightDcvs.commitVote(11u, tl + 2000000ull, true);
    tl += 3000000ull;
    CHECK(!lightDcvs.noteFrame(tl, tl + 9000000ull, tl + period, period));
    CHECK(lightDcvs.frameHits() == 0u);
}

/* ---- 5. HFI abQuantize ---- */
static void testAbQuantize()
{
    const uint32_t top = MuyuGpuTurnipDcvs::kBwKbps[MuyuGpuTurnipDcvs::kBwLevels - 1u];
    CHECK(top == 16500000u);
    CHECK(muyuGpuAbQuantize(0u, top) == (1u << 8));
    CHECK(muyuGpuAbQuantize(1u, top) == ((1u << 16) | (1u << 8)));
    CHECK(muyuGpuAbQuantize(top, top) == ((0x4000u << 16) | (1u << 8)));
    CHECK(muyuGpuAbQuantize(top * 4u, top) == ((0xFFFEu << 16) | (1u << 8)));
    CHECK(muyuGpuAbQuantize(5u, 0u) == kMuyuGpuHfiBwNoAb);

    /* abSupported=false keeps raw bus index for backward compatibility. */
    CHECK(muyuGpuHfiBwWord(6u, false, 500u, MuyuGpuTurnipDcvs::kBwKbps, MuyuGpuTurnipDcvs::kBwLevels) == 6u);

    /* abSupported=true encodes quantized AB in [31:16], valid bit in [8], IB index in [7:0]. */
    const uint32_t half = muyuGpuHfiBwWord(6u, true, 500u, MuyuGpuTurnipDcvs::kBwKbps, MuyuGpuTurnipDcvs::kBwLevels);
    CHECK((half & 0xFFu) == 6u);
    CHECK((half & (1u << 8)) != 0u);
    CHECK((half >> 16) == 0x8000u);
}

/* ---- 6. surface-coherent default on probe pass ---- */
static void testSurfaceCoherentDefault()
{
    CHECK(muyuGpuTurnipDefaultSurfaceCoherent(true, false, 0u) == 1u);
    CHECK(muyuGpuTurnipDefaultSurfaceCoherent(true, true, 0u) == 0u);
    CHECK(muyuGpuTurnipDefaultSurfaceCoherent(true, true, 1u) == 1u);
    CHECK(muyuGpuTurnipDefaultSurfaceCoherent(false, false, 1u) == 0u);
    CHECK(muyuGpuTurnipDefaultSurfaceCoherent(false, true, 1u) == 0u);
}

/* ---- 7. Contiguous bit 52 mapping/unmapping/audit in ArmSmmu4KPaged.c ---- */
struct Pool4K {
    static constexpr size_t kCap = 64;
    alignas(4096) uint64_t pages[kCap][512];
    bool used[kCap] = {};
    static constexpr uint64_t kBase = 0x80000000ull;

    static int alloc(void *c, uint64_t *pa, volatile uint64_t **cpu) {
        auto *p = static_cast<Pool4K *>(c);
        for (size_t i = 0; i < kCap; ++i) {
            if (!p->used[i]) {
                p->used[i] = true;
                *pa = kBase + i * 4096ull;
                *cpu = p->pages[i];
                return 0;
            }
        }
        return 1;
    }
    static void rel(void *c, uint64_t pa, volatile uint64_t *) {
        auto *p = static_cast<Pool4K *>(c);
        p->used[(pa - kBase) / 4096ull] = false;
    }
    static volatile uint64_t *cpuOf(void *c, uint64_t pa) {
        auto *p = static_cast<Pool4K *>(c);
        if (pa < kBase || pa >= kBase + kCap * 4096ull || (pa & 4095ull)) return nullptr;
        return p->pages[(pa - kBase) / 4096ull];
    }
    static int pub(void *, volatile uint64_t *, size_t) { return 0; }
    static int owns(void *, uint64_t pa, uint64_t bytes) {
        return pa < kBase + kCap * 4096ull && pa + bytes > kBase;
    }
};

struct SegRuns {
    const uint64_t *pas;
    const uint64_t *lens;
    size_t count;
    static int next(void *c, uint64_t off, uint64_t *pa, uint64_t *bytes) {
        auto *s = static_cast<SegRuns *>(c);
        uint64_t at = 0;
        for (size_t i = 0; i < s->count; ++i) {
            if (off < at + s->lens[i]) {
                *pa = s->pas[i] + (off - at);
                *bytes = s->lens[i] - (off - at);
                return 0;
            }
            at += s->lens[i];
        }
        return 1;
    }
};

static void testContiguousBit52()
{
    Pool4K pool{};
    ArmSmmu4KPagedSpace sp{};
    const ArmSmmu4KPagedConfig cfg{39u, 40u, 0x100000000ull, UINT64_C(1) << 39};
    const ArmSmmu4KPagedPages ops{&pool, Pool4K::alloc, Pool4K::rel, Pool4K::cpuOf, Pool4K::pub, Pool4K::owns};
    CHECK(ArmSmmu4KPagedInit(&sp, &cfg, &ops) == ArmSmmu4KSuccess);
    const ArmSmmu4KPagedAttrs attrs{ArmSmmu4KRead | ArmSmmu4KWrite, 1u, 3u};

    /* Case A: 4 physically contiguous 16 KiB XNU pages -> 64 KiB aligned run gets bit 52 on all 16 PTEs. */
    const uint64_t pasA[4] = {0x90000000ull, 0x90004000ull, 0x90008000ull, 0x9000c000ull};
    const uint64_t lensA[4] = {16384ull, 16384ull, 16384ull, 16384ull};
    SegRuns srA{pasA, lensA, 4};
    ArmSmmu4KPagedRuns runsA{&srA, SegRuns::next};
    const uint64_t vaA = 0x100000000ull;
    size_t need = 0;
    CHECK(ArmSmmu4KPagedNeed(&sp, vaA, 65536ull, &need) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedReservation res{};
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedPlan plan{};
    CHECK(ArmSmmu4KPagedMap(&sp, &res, vaA, 65536ull, &runsA, &attrs, &plan) == ArmSmmu4KSuccess);
    for (unsigned i = 0; i < 16; ++i) {
        uint64_t desc = 0;
        CHECK(ArmSmmu4KPagedLookup(&sp, vaA + i * 4096ull, &desc) == ArmSmmu4KSuccess);
        CHECK((desc & ARM_SMMU_4K_PTE_CONTIGUOUS) != 0ull);
        CHECK((desc & ~ARM_SMMU_4K_PTE_CONTIGUOUS) == ArmSmmu4KPagedLeaf(&attrs, 0x90000000ull + i * 4096ull));
    }
    ArmSmmu4KPagedRecord recA{vaA, 65536ull, attrs, &runsA};
    ArmSmmu4KPagedAuditResult ar{};
    CHECK(ArmSmmu4KPagedAudit(&sp, &recA, 1, &ar) == ArmSmmu4KSuccess);

    /* Partial unmap of middle 16 KiB [4..7]: surviving peers MUST drop bit 52 & plan MUST be ASID. */
    uint64_t retired[4] = {};
    ArmSmmu4KPagedPlan uplan{};
    CHECK(ArmSmmu4KPagedUnmap(&sp, vaA + 16384ull, 16384ull, &attrs, retired, 4, &uplan) == ArmSmmu4KSuccess);
    CHECK(uplan.kind == ArmSmmu4KPagedTlbAsid);
    for (unsigned i = 0; i < 16; ++i) {
        uint64_t desc = 0;
        CHECK(ArmSmmu4KPagedLookup(&sp, vaA + i * 4096ull, &desc) == ArmSmmu4KSuccess);
        if (i >= 4 && i < 8) {
            CHECK(desc == 0ull);
        } else {
            CHECK((desc & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0ull);
            CHECK(desc == ArmSmmu4KPagedLeaf(&attrs, 0x90000000ull + i * 4096ull));
        }
    }

    /* Case B: Unaligned 64 KiB PA must NOT set bit 52. */
    const uint64_t pasB[1] = {0x91004000ull};
    const uint64_t lensB[1] = {65536ull};
    SegRuns srB{pasB, lensB, 1};
    ArmSmmu4KPagedRuns runsB{&srB, SegRuns::next};
    const uint64_t vaB = 0x100020000ull;
    CHECK(ArmSmmu4KPagedNeed(&sp, vaB, 65536ull, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&sp, &res, vaB, 65536ull, &runsB, &attrs, &plan) == ArmSmmu4KSuccess);
    for (unsigned i = 0; i < 16; ++i) {
        uint64_t desc = 0;
        CHECK(ArmSmmu4KPagedLookup(&sp, vaB + i * 4096ull, &desc) == ArmSmmu4KSuccess);
        CHECK((desc & ARM_SMMU_4K_PTE_CONTIGUOUS) == 0ull);
    }

    /* Case C: Audit catches a single corrupted bit 52 entry. */
    const uint64_t pasC[1] = {0x92000000ull};
    const uint64_t lensC[1] = {65536ull};
    SegRuns srC{pasC, lensC, 1};
    ArmSmmu4KPagedRuns runsC{&srC, SegRuns::next};
    const uint64_t vaC = 0x100040000ull;
    CHECK(ArmSmmu4KPagedNeed(&sp, vaC, 65536ull, &need) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedReserve(&sp, need, &res) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedMap(&sp, &res, vaC, 65536ull, &runsC, &attrs, &plan) == ArmSmmu4KSuccess);
    /* Corrupt entry 3 by clearing bit 52 via direct L3 table pointer. */
    const volatile uint64_t *l2 = Pool4K::cpuOf(&pool, sp.root[(vaC >> 30) & 511] & 0x0000fffffffff000ull);
    volatile uint64_t *l3 = const_cast<volatile uint64_t *>(Pool4K::cpuOf(&pool, l2[(vaC >> 21) & 511] & 0x0000fffffffff000ull));
    l3[((vaC >> 12) & 511) + 3] &= ~ARM_SMMU_4K_PTE_CONTIGUOUS;
    const uint64_t pasA0[1] = {0x90000000ull}, lensA0[1] = {16384ull};
    const uint64_t pasA1[1] = {0x90008000ull}, lensA1[1] = {32768ull};
    SegRuns srA0{pasA0, lensA0, 1}, srA1{pasA1, lensA1, 1};
    ArmSmmu4KPagedRuns runsA0{&srA0, SegRuns::next}, runsA1{&srA1, SegRuns::next};
    ArmSmmu4KPagedRecord recs[4] = {
        {vaA, 16384ull, attrs, &runsA0},
        {vaA + 32768ull, 32768ull, attrs, &runsA1},
        {vaB, 65536ull, attrs, &runsB},
        {vaC, 65536ull, attrs, &runsC},
    };
    CHECK(ArmSmmu4KPagedAudit(&sp, recs, 4, &ar) == ArmSmmu4KStateMismatch);
    /* Restore bit 52 -> Audit passes again. */
    l3[((vaC >> 12) & 511) + 3] |= ARM_SMMU_4K_PTE_CONTIGUOUS;
    CHECK(ArmSmmu4KPagedAudit(&sp, recs, 4, &ar) == ArmSmmu4KSuccess);

    /* Full unmap of vaC clears cleanly. */
    CHECK(ArmSmmu4KPagedUnmap(&sp, vaC, 65536ull, &attrs, retired, 4, &uplan) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedUnmap(&sp, vaB, 65536ull, &attrs, retired, 4, &uplan) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedUnmap(&sp, vaA, 16384ull, &attrs, retired, 4, &uplan) == ArmSmmu4KSuccess);
    CHECK(ArmSmmu4KPagedUnmap(&sp, vaA + 32768ull, 32768ull, &attrs, retired, 4, &uplan) == ArmSmmu4KSuccess);
    ArmSmmu4KPagedTeardown(&sp);
}

/* ---- 8. GpuSpace::invalidate() runs WITHOUT holding GpuSpace::lock_ ---- */
struct FakeSmmuTlbi {
    GpuSpace *space = nullptr;
    std::atomic<uint32_t> tlbiCalls{0};
    std::atomic<bool> reenteredOk{false};
    uint32_t regs[0x1000] = {};

    static int wr32(void *c, size_t off, uint32_t v) {
        auto *f = static_cast<FakeSmmuTlbi *>(c);
        if (off < sizeof(f->regs)) f->regs[off / 4] = v;
        /* TLBSYNC write triggers re-entrant readable()/ownerAt() on GpuSpace:
         * would DEADLOCK immediately if GpuSpace::lock_ were held during invalidate()! */
        if ((off & 0xFFFu) == 0x7F0u) {
            f->tlbiCalls.fetch_add(1, std::memory_order_relaxed);
            if (f->space) {
                (void)f->space->ownerAt(0x100000000ull);
                f->reenteredOk.store(true, std::memory_order_release);
            }
        }
        return 0;
    }
    static int rd32(void *, size_t, uint32_t *v) { *v = 0u; return 0; } /* TLBSTATUS idle immediately */
    static int wr64(void *, size_t, uint64_t) { return 0; }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0u; return 0; }
    static int bar(void *) { return 0; }
    static IOReturn verify(void *, unsigned) { return kIOReturnSuccess; }
    static IOReturn fault(void *, unsigned) { return kIOReturnSuccess; }
};

static void testGpuSpaceInvalidateOffLock()
{
    GpuSpace space;
    uint64_t root = 0;
    GpuSpaceConfig sc{39u, 40u, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
    CHECK(space.prepare(sc, &root) == kIOReturnSuccess);

    FakeSmmuTlbi smmu;
    smmu.space = &space;
    ArmSmmu4KIo io{&smmu, 0x10000u, FakeSmmuTlbi::rd32, FakeSmmuTlbi::rd64, FakeSmmuTlbi::wr32, FakeSmmuTlbi::wr64, FakeSmmuTlbi::bar};
    GpuSmmuBinding bind{{&smmu, &io, FakeSmmuTlbi::verify, FakeSmmuTlbi::fault}, 0u, 2u, 0x4000u};
    CHECK(space.attach(bind) == kIOReturnSuccess);

    GpuMemory mem;
    GpuRange range{};
    CHECK(mem.allocate(65536ull, 40u, false) == kIOReturnSuccess);
    CHECK(space.reserve(&range, 65536ull) == kIOReturnSuccess);
    CHECK(space.map(&range, mem, {ArmSmmu4KRead | ArmSmmu4KWrite, true}) == kIOReturnSuccess);

    space.unmap(&range);
    CHECK(smmu.tlbiCalls.load() >= 1u);
    CHECK(smmu.reenteredOk.load());
    space.release(&range);
    mem.release();
}

/* ---- 9. GpuDevice::describe() read-only snapshot ---- */
struct FakeRingHw {
    static int wr32(void *, uint32_t, uint32_t) { return 0; }
    static int rd32(void *, uint32_t, uint32_t *v) { *v = 0u; return 0; }
    static int bar(void *) { return 0; }
    static int pub(void *, const volatile uint32_t *, size_t) { return 0; }
    static int acq(void *, volatile uint32_t *, size_t) { return 0; }
};

static IOReturn noopAcquire(void *) { return kIOReturnSuccess; }
static void noopVoid(void *) {}
static bool noopTrue(void *) { return true; }
static bool noopFalse(void *) { return false; }
static void noopLog(const char *) {}

static void testGpuDeviceDescribeAndRingLogGate()
{
    alignas(4096) static uint8_t ring_buf[32768];
    alignas(4096) static uint8_t fence_buf[4096];
    memset(ring_buf, 0, sizeof ring_buf);
    memset(fence_buf, 0, sizeof fence_buf);
    NativeAdrenoRingIo rio{nullptr, FakeRingHw::wr32, FakeRingHw::rd32, FakeRingHw::bar, nullptr, nullptr};
    NativeAdrenoRingCache rcache{nullptr, FakeRingHw::pub, FakeRingHw::acq};
    NativeAdrenoRing ring;
    CHECK(ring.attach(&rio, &rcache, ring_buf, sizeof ring_buf, 0x10000ull, fence_buf, sizeof fence_buf, 0x20000ull) == kIOReturnSuccess);

    /* Non-diag mode (native_adreno_diag == 0): 112-dword log copy MUST be skipped. */
    const uint32_t nop = 0x70000000u;
    uint32_t f1 = 0, f2 = 0;
    __atomic_store_n(&native_adreno_diag, 0u, __ATOMIC_RELEASE);
    const uint32_t log0 = native_adreno_ring_log_count;
    CHECK(ring.submitFramed(&nop, 1, 5u, &f1) == kIOReturnSuccess);
    CHECK(native_adreno_ring_log_count == log0);

    /* Diag mode (native_adreno_diag == 1): logs record[0] == number. */
    __atomic_store_n(&native_adreno_diag, 1u, __ATOMIC_RELEASE);
    CHECK(ring.submitFramed(&nop, 1, 9u, &f2) == kIOReturnSuccess);
    CHECK(native_adreno_ring_log_count == log0 + 1u);
    CHECK(native_adreno_ring_log[log0 & 3u][0] == 9u);

    /* GpuDevice::describe() produces structured status text. */
    GpuSpace space;
    uint64_t root = 0;
    GpuSpaceConfig sc{39u, 40u, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
    CHECK(space.prepare(sc, &root) == kIOReturnSuccess);

    MuyuGpuTurnipInfoParams params{};
    params.io_coherent = true;
    params.turnip_coherent = true;
    params.surface_coherent = true;
    params.ram_bytes = UINT64_C(8) << 30;
    uint64_t reserve = 0;
    GpuInfo info = muyuGpuBuildA735Info(params, &reserve);

    GpuDeviceConfig dc{};
    dc.ring = &ring;
    dc.space = &space;
    dc.info = info;
    dc.output_bits = 40u;
    dc.render_reserve = reserve;
    dc.surface_coherent = true;
    dc.services = {nullptr, noopAcquire, noopVoid, noopTrue, noopVoid, noopFalse, noopVoid, noopLog,
                   nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

    GpuDevice dev;
    CHECK(dev.start(dc) == kIOReturnSuccess);
    char desc[1024] = {};
    const size_t len = dev.describe(desc, sizeof desc);
    CHECK(len > 0u);
    CHECK(strstr(desc, "wired ") != nullptr);
    CHECK(strstr(desc, "surfaces ") != nullptr);
    CHECK(strstr(desc, "tables ") != nullptr);
    CHECK(strstr(desc, "clocks:") != nullptr);
    CHECK(strstr(desc, "submissions:") != nullptr);
}

/* ---- 10. Wave Z53 B15: mid-window frame_ upscale, nextWindowSleepNs, AB!=0, 0ms bus up-hyst ---- */
static void testZ53DcvsAndBusArbiter()
{
    MuyuGpuTurnipDcvs dcvs;
    MuyuGpuTurnipDcvsConfig cfg{};
    cfg.floorLevel = 1u;
    cfg.topLevel = 11u;
    cfg.windowMs = 16u;
    cfg.idleMs = 64u;
    uint64_t t = 1000000000ull;
    dcvs.init(cfg, 1u, t);

    /* Mid-window noteFrame() at t+5ms must immediately ramp governorKhz/wantLevel WITHOUT waiting 16ms! */
    const uint64_t period = 8333333ull;
    dcvs.noteSubmit(t);
    CHECK(dcvs.noteFrame(t, t + 9000000ull, t + period, period));
    CHECK(dcvs.governor().khz() >= 300000u);
    const auto midDec = dcvs.step(t + 5000000ull, 5000000ull, 4000000ull, true);
    CHECK(!midDec.windowClosed);
    CHECK(midDec.voteChanged && midDec.wantLevel >= 2u);
    /* Non-window active vote MUST NOT emit AB=0 (must pass kMuyuGpuBusyNoAb -> 0xFFFF0000|bw)! */
    CHECK(midDec.busyPermille == kMuyuGpuBusyNoAb);
    const uint32_t bwWord = muyuGpuHfiBwWord(6u, true, midDec.busyPermille,
                                             MuyuGpuTurnipDcvs::kBwKbps, MuyuGpuTurnipDcvs::kBwLevels);
    CHECK(bwWord == (kMuyuGpuHfiBwNoAb | 6u));
    /* Remaining sleep deadline is lastWindowNs_ + 16ms -> 11ms, NOT a fresh 16ms! */
    CHECK(dcvs.nextWindowSleepNs(t + 5000000ull) == 11000000ull);

    /* MuyuBusArbiter: MUYU_BUS_HYST_UP_MS == 0 ramps up on FIRST call; DOWN still waits 64ms. */
    CHECK(MUYU_BUS_HYST_UP_MS == 0u);
    CHECK(MUYU_BUS_HYST_DOWN_MS == 64u);
    struct muyu_bus_hysteresis hyst = MUYU_BUS_HYST_INIT;
    struct muyu_bus_decision dec = MUYU_BUS_DECISION_INIT;
    dec.ddr_idx = 0u; dec.llcc_idx = 1u;
    CHECK(muyu_bus_hyst_update(&hyst, &dec, 1000ull));
    CHECK(hyst.cur_ddr_idx == 0u && hyst.cur_llcc_idx == 1u);
    /* Immediate ramp up on first call (0 ms up-hysteresis). */
    dec.ddr_idx = 7u; dec.llcc_idx = 5u;
    CHECK(muyu_bus_hyst_update(&hyst, &dec, 1001ull));
    CHECK(hyst.cur_ddr_idx == 7u && hyst.cur_llcc_idx == 5u && !hyst.up_pending);
    /* Down ramp still held for 64 ms. */
    dec.ddr_idx = 0u; dec.llcc_idx = 1u;
    CHECK(!muyu_bus_hyst_update(&hyst, &dec, 1010ull));
    CHECK(!muyu_bus_hyst_update(&hyst, &dec, 1073ull));
    CHECK(hyst.cur_ddr_idx == 7u && hyst.cur_llcc_idx == 5u);
    CHECK(muyu_bus_hyst_update(&hyst, &dec, 1074ull));
    CHECK(hyst.cur_ddr_idx == 0u && hyst.cur_llcc_idx == 1u);
}

/* ---- 11. Wave S1/Z82b: Proportional 2.5 ms pre-deadline rescue (no L11 thermal baking) + host BusDCVS default 0 ---- */
static void testDeadlineBoostAndHostBusDcvs()
{
    /* Verify opt-in default 0 for muyu-gpu-host-bus-vote (z82-safe rollback safety)
     * and host CX/MX rail decoupling flag helper. */
    CHECK(!muyuGpuDefaultHostBusVote(false, 0u));
    CHECK(!muyuGpuDefaultHostBusVote(false, 1u));
    CHECK(!muyuGpuDefaultHostBusVote(true, 0u));
    CHECK(muyuGpuDefaultHostBusVote(true, 1u));
    CHECK(muyuGpuHostBusVoteFlags(false, false) == 0u);
    CHECK(muyuGpuHostBusVoteFlags(false, true) == 0u);
    CHECK(muyuGpuHostBusVoteFlags(true, false) == (kMuyuGpuBusFlagActive | kMuyuGpuBusFlagDecoupleHostRails));
    CHECK(muyuGpuHostBusVoteFlags(true, true) == (kMuyuGpuBusFlagActive | kMuyuGpuBusFlagLlcc | kMuyuGpuBusFlagDecoupleHostRails));
    CHECK(muyuGpuHostBusVoteFlags(true, true, false) == (kMuyuGpuBusFlagActive | kMuyuGpuBusFlagLlcc));

    MuyuGpuTurnipDcvs dcvs;
    MuyuGpuTurnipDcvsConfig cfg{};
    CHECK(cfg.deadlineLeadUs == 2500u);
    CHECK(cfg.deadlineBoostHoldMs == 32u);
    CHECK(cfg.hostBusBusyPermille == 400u);
    CHECK(cfg.hostBusLevelKhz == 950000u);
    CHECK(cfg.hostBusReleaseIdleMs == 80u);
    cfg.floorLevel = 1u;
    cfg.topLevel = 11u;
    cfg.windowMs = 16u;
    cfg.idleMs = 64u;
    cfg.deadlineBoostEnabled = true;

    uint64_t t = 2000000000ull; /* 2.0 s */
    dcvs.init(cfg, 2u /* 353 MHz */, t);
    dcvs.noteSubmit(t);

    /* A. Reject fence == 0 (never boost on untargeted background work). */
    CHECK(!dcvs.noteDeadline(0u, t + 8000000ull, t));

    /* B. Register display fence 10 due at t + 8 ms -> trigger at t + 5.5 ms (2.5 ms lead). */
    CHECK(dcvs.noteDeadline(10u, t + 8000000ull, t));
    /* At t + 2 ms (3.5 ms before trigger): NOT triggered yet, nextServiceSleepNs schedules wakeup at t + 5.5 ms. */
    auto d = dcvs.step(t + 2000000ull, 2000000ull, 500000ull, true, 1u, 9u);
    CHECK(!d.deadlineBoostTriggered && !d.deadlineBoostActive);
    CHECK(d.nextDeadlineTriggerNs == t + 5500000ull);
    CHECK(dcvs.nextServiceSleepNs(t + 2000000ull, 16000000ull) == 3500000ull);
    CHECK(!d.hostBusBoost);

    /* C. If fence 10 retires BEFORE t + 5.5 ms, NO deadline boost triggers! */
    d = dcvs.step(t + 5500000ull, 3500000ull, 500000ull, false, 0u, 10u);
    CHECK(!d.deadlineBoostTriggered && !d.deadlineBoostActive);
    CHECK(dcvs.deadlineBoosts() == 0u);

    /* D. Light sub-ms frame submitted 2.0 ms before deadline (inside 2.5 ms lead) gets 1 ms grace:
     * retires at +0.5 ms -> ZERO false deadline boost! */
    const uint64_t tLight = t + 10000000ull;
    dcvs.noteSubmit(tLight);
    CHECK(dcvs.noteDeadline(11u, tLight + 2000000ull, tLight));
    d = dcvs.step(tLight + 200000ull, 4700000ull, 200000ull, true, 1u, 10u);
    CHECK(!d.deadlineBoostTriggered && !d.deadlineBoostActive);
    CHECK(d.nextDeadlineTriggerNs == tLight + 1000000ull);
    d = dcvs.step(tLight + 1000000ull, 800000ull, 300000ull, false, 0u, 11u);
    CHECK(!d.deadlineBoostTriggered && !d.deadlineBoostActive);
    CHECK(dcvs.deadlineBoosts() == 0u);

    /* E. Genuine pre-deadline rescue (fence 12 due at tPre + 8 ms, still unretired at tPre + 5.5 ms,
     * light busy < 65%): proportional step-up (floor touchBoostKhz=736 MHz L6, NEVER jumping to L11 1100 MHz!). */
    const uint64_t tPre = t + 20000000ull;
    dcvs.noteSubmit(tPre);
    CHECK(dcvs.noteDeadline(12u, tPre + 8000000ull, tPre));
    d = dcvs.step(tPre + 5500000ull, 14500000ull, 2000000ull, true, 1u, 11u);
    CHECK(d.deadlineBoostTriggered && d.deadlineBoostActive);
    CHECK(dcvs.deadlineBoosts() == 1u);
    CHECK(d.wantLevel == 6u); /* L6 = 736 MHz (touchBoostKhz floor), NOT L11 (1100 MHz)! */
    CHECK(d.voteChanged);
    CHECK(d.hostBusBoost && d.hostBusChanged);
    dcvs.commitVote(d.wantLevel, tPre + 5500000ull, true);
    dcvs.commitHostBusBoost(true);

    /* F. Repeated pre-deadline hits while held at L8 MUST NOT self-ratchet to L11 (1100 MHz)! */
    const uint64_t tRep = tPre + 10000000ull;
    dcvs.noteSubmit(tRep);
    CHECK(dcvs.noteDeadline(13u, tRep + 8000000ull, tRep));
    d = dcvs.step(tRep + 5500000ull, 10000000ull, 1500000ull, true, 1u, 12u);
    CHECK(d.deadlineBoostTriggered && d.deadlineBoostActive);
    CHECK(d.wantLevel < 11u); /* strictly below L11 (1100 MHz)! */
    CHECK(d.wantLevel <= MuyuGpuTurnipDcvs::kDeadlineBoostPreCapLevel);

    /* G. Short 32 ms hold expires cleanly (tRep + 5.5 ms + 32 ms = tRep + 37.5 ms). */
    d = dcvs.step(tRep + 36500000ull, 31000000ull, 500000ull, false, 0u, 13u);
    CHECK(d.deadlineBoostActive);
    d = dcvs.step(tRep + 38000000ull, 1500000ull, 0ull, false, 0u, 13u);
    CHECK(!d.deadlineBoostActive);
    dcvs.commitVote(1u, tRep + 38000000ull, true);

    /* H. Host BusDCVS holds for 80 ms hot tail after tRep + 36.5 ms (last hot), then releases cleanly. */
    d = dcvs.step(tRep + 90000000ull, 52000000ull, 0ull, false, 0u, 13u);
    CHECK(d.hostBusBoost && !d.hostBusChanged);
    d = dcvs.step(tRep + 120000000ull, 30000000ull, 0ull, false, 0u, 13u);
    CHECK(!d.hostBusBoost && d.hostBusChanged);
    dcvs.commitHostBusBoost(false);

    /* I. Actual deadline MISS (nowNs >= deadlineNs with fence still unretired) escalates to L11 (1100 MHz)! */
    const uint64_t tMiss = tRep + 130000000ull;
    dcvs.noteSubmit(tMiss);
    CHECK(dcvs.noteDeadline(14u, tMiss + 8000000ull, tMiss));
    d = dcvs.step(tMiss + 8500000ull, 8500000ull, 2000000ull, true, 1u, 13u);
    CHECK(d.deadlineBoostTriggered && d.deadlineBoostActive);
    CHECK(d.wantLevel == 11u); /* genuine miss -> escalates to maxLevel (1100 MHz)! */
    dcvs.commitVote(d.wantLevel, tMiss + 8500000ull, true);

    /* Thermal ceiling strictly caps even a missed-deadline boost. */
    dcvs.setCeilingSlot(0u, 6u); /* 736 MHz */
    d = dcvs.step(tMiss + 12000000ull, 3500000ull, 1000000ull, true, 1u, 13u);
    CHECK(d.deadlineBoostActive && d.wantLevel == 6u);
    dcvs.setCeilingSlot(0u, 0u);

    /* A subsequent light pre-deadline hit MUST NOT extend an L11 miss-boost hold past its 32 ms expiry! */
    CHECK(dcvs.noteDeadline(15u, tMiss + 28000000ull, tMiss + 20000000ull));
    d = dcvs.step(tMiss + 25500000ull, 13500000ull, 1000000ull, true, 1u, 14u);
    CHECK(d.deadlineBoostTriggered && d.deadlineBoostActive);
    /* At tMiss + 41 ms (> tMiss + 8.5 ms + 32 ms = 40.5 ms), the L11 miss-boost expires! */
    d = dcvs.step(tMiss + 41000000ull, 15500000ull, 0ull, false, 0u, 15u);
    CHECK(!d.deadlineBoostActive);

    /* J. Heavy GPU load (busyPermille >= 650) + pre-deadline hit escalates to L11 (1100 MHz)! */
    dcvs.init(cfg, 4u /* 633 MHz */, t);
    dcvs.noteSubmit(t);
    /* Close a 70% busy window (11.2 ms / 16 ms = 700 permille >= 650). */
    d = dcvs.step(t + 16000000ull, 16000000ull, 11200000ull, true, 1u, 19u);
    CHECK(d.windowClosed && d.busyPermille >= 650u);
    dcvs.commitVote(4u, t + 16000000ull, true);
    CHECK(dcvs.noteDeadline(20u, t + 24000000ull, t + 16000000ull));
    d = dcvs.step(t + 21500000ull, 5500000ull, 4000000ull, true, 1u, 19u);
    CHECK(d.deadlineBoostTriggered && d.deadlineBoostActive);
    CHECK(d.wantLevel == 11u); /* busy >= 650 -> escalates to maxLevel (1100 MHz)! */

    /* K. Proportional +2 OPP step-up when touchBoostKhz is lower (736 MHz L6):
     * L2 -> L6 (floor), L5 -> L7 (+2 OPP), L7 -> L9 (+2 OPP), L8 -> L9 (pre-cap < L11). */
    MuyuGpuTurnipDcvsConfig lowTouchCfg = cfg;
    lowTouchCfg.touchBoostKhz = 736000u; /* L6 */
    dcvs.init(lowTouchCfg, 5u /* 684 MHz */, t);
    dcvs.noteSubmit(t);
    CHECK(dcvs.noteDeadline(30u, t + 8000000ull, t));
    d = dcvs.step(t + 5500000ull, 5500000ull, 1000000ull, true, 1u, 29u);
    CHECK(d.deadlineBoostTriggered && d.wantLevel == 7u); /* L5 + 2 = L7 (835 MHz)! */

    /* L. Host BusDCVS triggers on GPU busy >= 40% even when OPP < 950 MHz (L9). */
    dcvs.init(cfg, 1u /* 255 MHz */, t);
    dcvs.setCeilingSlot(0u, 4u /* 633 MHz < 950 MHz */);
    dcvs.noteSubmit(t);
    /* Window with 45% busy (7.2 ms / 16 ms = 450 permille >= 400) -> hostBusBoost = true! */
    d = dcvs.step(t + 16000000ull, 16000000ull, 7200000ull, true, 1u, 0u);
    CHECK(d.windowClosed && d.busyPermille >= 400u);
    CHECK(MuyuGpuTurnipDcvs::khzOf(d.wantLevel) < 950000u);
    CHECK(d.hostBusBoost && d.hostBusChanged);

    /* L2. Wave z83c busHot fix: transient ResumeKhz (L8 900 MHz) wake AND high 2*last resume wake
     * MUST NOT trigger hostBusBoost while governor_.resuming(), nor on a light first window drop! */
    {
        MuyuGpuTurnipDcvs rb;
        MuyuGpuTurnipDcvsConfig rcfg = cfg;
        rcfg.slumberMs = 4000u;
        uint64_t rt = 8000000000ull;
        rb.init(rcfg, 1u, rt);
        /* Build up a prior 600 MHz ask so 2*last = 1200 MHz -> L11 on resume! */
        rb.noteSubmit(rt);
        rt += 16000000ull;
        auto rd = rb.step(rt, 16000000ull, 14400000ull /* 90% busy */, true);
        rb.commitVote(rd.wantLevel, rt, true);
        rb.commitHostBusBoost(rd.hostBusBoost);
        /* Go idle past 80 ms so hostBusBoost releases cleanly and governor_.pause() sets resuming_=true. */
        for (int i = 0; i < 8; ++i) {
            rt += 16000000ull;
            rd = rb.step(rt, 16000000ull, 0ull, false);
            rb.commitVote(rd.wantLevel, rt, true);
            rb.commitHostBusBoost(rd.hostBusBoost);
        }
        CHECK(rb.isIdle() && rb.governor().resuming() && !rb.hostBusBoostActive());

        /* Transient wake from idle: wantLevel >= L8 (900 MHz), even up to L11, MUST NOT fire hostBusBoost! */
        rb.noteSubmit(rt);
        rt += 2000000ull;
        rd = rb.step(rt, 2000000ull, 1000000ull, true);
        CHECK(!rd.idle && rb.governor().resuming());
        CHECK(rd.wantLevel >= 8u);
        CHECK(!rd.hostBusBoost && !rd.hostBusChanged);
        rb.commitVote(rd.wantLevel, rt, true);

        /* First active window closes with light 10% busy -> want drops below L9 -> STILL no hostBusBoost! */
        rt += 14000000ull;
        rd = rb.step(rt, 14000000ull, 600000ull /* total 1.6 ms / 16 ms = 100 permille */, false);
        CHECK(rd.windowClosed && !rb.governor().resuming());
        CHECK(rd.wantLevel < 9u);
        CHECK(!rd.hostBusBoost && !rd.hostBusChanged);
        rb.commitVote(rd.wantLevel, rt, true);

        /* Sustained L9 (950 MHz) demand (!resuming) DOES engage hostBusBoost! */
        rb.noteSubmit(rt);
        rt += 16000000ull;
        rb.commitVote(9u, rt, true); /* running at L9 950 MHz */
        /* 75% busy at L9 -> asks 950 MHz -> want == L9 >= 950 MHz -> busHot = true! */
        rt += 16000000ull;
        rd = rb.step(rt, 16000000ull, 12000000ull, true);
        CHECK(!rb.governor().resuming() && rd.wantLevel >= 9u);
        CHECK(rd.hostBusBoost && rd.hostBusChanged);
        rb.commitHostBusBoost(true);

        /* 80 ms quiet release tail: still held at +64 ms (enters idle), releases cleanly at +85 ms! */
        rt += 64000000ull;
        rd = rb.step(rt, 64000000ull, 0ull, false);
        CHECK(rd.idle && !rd.wantSlumber && rd.hostBusBoost && !rd.hostBusChanged);
        rt += 21000000ull;
        rd = rb.step(rt, 21000000ull, 0ull, false);
        CHECK(rd.idle && !rd.hostBusBoost && rd.hostBusChanged);
        rb.commitHostBusBoost(false);

        /* Immediate slumber release drops hostBusBoost even when hostBusReleaseIdleMs > slumberMs. */
        rcfg.hostBusReleaseIdleMs = 10000u;
        rb.init(rcfg, 9u, rt);
        rb.noteSubmit(rt);
        rt += 16000000ull;
        rd = rb.step(rt, 16000000ull, 12000000ull, true);
        CHECK(rd.hostBusBoost);
        rb.commitHostBusBoost(true);
        rt += 64000000ull;
        rd = rb.step(rt, 64000000ull, 0ull, false); /* enters idle (idleSinceNs_ = rt) */
        CHECK(rd.idle && rd.hostBusBoost);
        rt += 4000000000ull;
        rd = rb.step(rt, 4000000000ull, 0ull, false); /* crosses slumberMs=4000 < 10000ms tail */
        CHECK(rd.wantSlumber && !rd.hostBusBoost && rd.hostBusChanged);
        rb.commitHostBusBoost(false);
    }

    /* M. Rollback knob (muyu-gpu-deadline-boost=0): disables proactive deadline boost completely. */
    cfg.deadlineBoostEnabled = false;
    dcvs.init(cfg, 2u, t);
    CHECK(!dcvs.deadlineBoostEnabled());
    CHECK(!dcvs.noteDeadline(40u, t + 5000000ull, t));
    d = dcvs.step(t + 5000000ull, 5000000ull, 1000000ull, true, 1u, 39u);
    CHECK(!d.deadlineBoostTriggered && !d.deadlineBoostActive);
    CHECK(dcvs.deadlineBoosts() == 0u);
}

/* ---- 12. Wave Z83c lightweight Touch -> GPU mid-OPP wake boost (L6 736 MHz, 250 ms hold, caps, opt-out) ---- */
static void testTouchBoostMidOppCapsAndOptOut()
{
    MuyuGpuTurnipDcvs dcvs;
    MuyuGpuTurnipDcvsConfig cfg{};
    CHECK(cfg.touchBoostEnabled);
    CHECK(cfg.touchBoostKhz == 736000u);
    CHECK(cfg.touchHoldMs == 250u);

    uint64_t t = 5000000000ull;
    dcvs.init(cfg, 1u /* L1 255 MHz */, t);
    /* Park idle at L1. */
    for (int i = 0; i < 6; ++i) {
        t += 16000000ull;
        auto d = dcvs.step(t, 16000000ull, 0ull, false);
        dcvs.commitVote(d.wantLevel, t, true);
    }
    CHECK(dcvs.isIdle() && dcvs.level() == 1u);

    /* A. Touch wakes idle L1 -> L6 (736 MHz, NOT L11 thermal-baking!) and does NOT trigger host BusDCVS. */
    dcvs.noteInput();
    t += 1000000ull;
    auto d = dcvs.step(t, 1000000ull, 0ull, false);
    CHECK(d.inputWake && d.touchBoostActive);
    CHECK(d.wantLevel == 6u); /* L6 = 736 MHz */
    CHECK(d.voteChanged);
    CHECK(!d.hostBusBoost);   /* 736 MHz < 950 MHz hostBusLevelKhz -> zero spurious DDR peg */
    dcvs.commitVote(d.wantLevel, t, true);

    /* B. nextServiceSleepNs schedules wakeup at touch hold expiry (<= 250 ms, matching idleWindowMs=250). */
    const uint64_t sleepNs = dcvs.nextServiceSleepNs(t, MuyuGpuTurnipDcvs::kDefaultIdleSleepNs);
    CHECK(sleepNs <= 250000000ull && sleepNs >= 249000000ull);

    /* C. Still held at +200 ms for smooth momentum-scroll deceleration; expires cleanly at +250 ms -> L1. */
    t += 200000000ull;
    d = dcvs.step(t, 200000000ull, 0ull, false);
    CHECK(d.touchBoostActive && d.wantLevel == 6u);
    t += 50000000ull;
    d = dcvs.step(t, 50000000ull, 0ull, false);
    CHECK(!d.touchBoostActive && d.wantLevel == 1u && d.voteChanged);
    dcvs.commitVote(d.wantLevel, t, true);

    /* D. Strictly subject to thermal (slot 0), power/LPM (slot 1), user max_mhz (slot 2), and topLevel caps. */
    dcvs.setCeilingSlot(0u, 4u); /* thermal cap L4 633 MHz */
    dcvs.noteInput();
    t += 1000000ull;
    d = dcvs.step(t, 1000000ull, 0ull, false);
    CHECK(d.touchBoostActive && d.wantLevel == 4u);

    dcvs.setCeilingSlot(1u, 3u); /* power/LPM cap L3 500 MHz */
    t += 1000000ull;
    d = dcvs.step(t, 1000000ull, 0ull, false);
    CHECK(d.touchBoostActive && d.wantLevel == 3u);

    dcvs.setCeilingSlot(2u, 2u); /* user max_mhz cap L2 353 MHz */
    t += 1000000ull;
    d = dcvs.step(t, 1000000ull, 0ull, false);
    CHECK(d.touchBoostActive && d.wantLevel == 2u);

    dcvs.setCeilingSlot(0u, 0u);
    dcvs.setCeilingSlot(1u, 0u);
    dcvs.setCeilingSlot(2u, 0u);

    /* E. topLevel cap also clamps touch boost. */
    MuyuGpuTurnipDcvsConfig topCapCfg = cfg;
    topCapCfg.topLevel = 5u; /* L5 684 MHz */
    dcvs.init(topCapCfg, 1u, t);
    dcvs.noteInput();
    t += 1000000ull;
    d = dcvs.step(t, 1000000ull, 0ull, false);
    CHECK(d.touchBoostActive && d.wantLevel == 5u);

    /* F. Opt-out muyu-gpu-touch-boost=0 (touchBoostEnabled=false): completely disabled! */
    MuyuGpuTurnipDcvsConfig offCfg = cfg;
    offCfg.touchBoostEnabled = false;
    offCfg.touchHoldMs = 0u;
    dcvs.init(offCfg, 1u, t);
    CHECK(!dcvs.touchBoostEnabled());
    for (int i = 0; i < 6; ++i) {
        t += 16000000ull;
        d = dcvs.step(t, 16000000ull, 0ull, false);
        dcvs.commitVote(d.wantLevel, t, true);
    }
    CHECK(dcvs.isIdle());
    dcvs.noteInput();
    t += 1000000ull;
    d = dcvs.step(t, 1000000ull, 0ull, false);
    CHECK(!d.inputWake && !d.touchBoostActive && d.wantLevel == 1u && !d.voteChanged);
}

/* ---- 13. Wave Z83c adaptive budget/WS reserve + muyu-gpu-pt-2m policy helpers ---- */
static void testAdaptiveWsReserveAndPt2mPolicy()
{
    uint64_t reserve = 0;

    /* 6 GiB RAM: min(75%=4608 MiB, RAM-2GiB=4096 MiB) = 4096 MiB, reserve = 1024 MiB. */
    GpuInfo i6 = muyuGpuBuildA735Info({true, true, true, UINT64_C(6) << 30}, &reserve);
    CHECK(i6.budget_bytes == (UINT64_C(4096) << 20));
    CHECK(reserve == (UINT64_C(1024) << 20));

    /* 8 GiB RAM: min(75%=6144 MiB, RAM-2GiB=6144 MiB) = 6144 MiB, reserve = 1024 MiB (apps get 4096 MiB!). */
    GpuInfo i8 = muyuGpuBuildA735Info({true, true, true, UINT64_C(8) << 30}, &reserve);
    CHECK(i8.budget_bytes == (UINT64_C(6144) << 20));
    CHECK(reserve == (UINT64_C(1024) << 20));

    /* 12 GiB RAM: min(75%=9216 MiB, RAM-2GiB=10240 MiB) = 9216 MiB, reserve = 1536 MiB. */
    GpuInfo i12 = muyuGpuBuildA735Info({true, true, true, UINT64_C(12) << 30}, &reserve);
    CHECK(i12.budget_bytes == (UINT64_C(9216) << 20));
    CHECK(reserve == (UINT64_C(1536) << 20));

    /* 16 GiB RAM: 12288 MiB budget, 1536 MiB reserve. */
    GpuInfo i16 = muyuGpuBuildA735Info({true, true, true, UINT64_C(16) << 30}, &reserve);
    CHECK(i16.budget_bytes == (UINT64_C(12288) << 20));
    CHECK(reserve == (UINT64_C(1536) << 20));

    /* Boot-arg overrides: muyu-gpu-mem-cap-mib & muyu-gpu-mem-ws-reserve-mib. */
    MuyuGpuTurnipInfoParams ov{true, true, true, UINT64_C(8) << 30, 5120u, 768u};
    GpuInfo iOv = muyuGpuBuildA735Info(ov, &reserve);
    CHECK(iOv.budget_bytes == (UINT64_C(5120) << 20));
    CHECK(reserve == (UINT64_C(768) << 20));

    /* Over-budget & over-half-budget clamping. */
    MuyuGpuTurnipInfoParams clampOv{true, true, true, UINT64_C(8) << 30, 99999u, 9000u};
    GpuInfo iClamp = muyuGpuBuildA735Info(clampOv, &reserve);
    CHECK(iClamp.budget_bytes == (UINT64_C(7) << 30)); /* clamped to RAM - 1 GiB */
    CHECK(reserve == iClamp.budget_bytes / 2ull);

    /* Low cap floor (1 GiB minimum). */
    MuyuGpuTurnipInfoParams lowOv{true, true, true, UINT64_C(8) << 30, 256u, 512u};
    GpuInfo iLow = muyuGpuBuildA735Info(lowOv, &reserve);
    CHECK(iLow.budget_bytes == (UINT64_C(1024) << 20));
    CHECK(reserve == (UINT64_C(512) << 20));

    /* muyu-gpu-pt-2m default 1 (enabled) with =0 rollback, and 512 MiB / 1024 MiB RAM caps. */
    CHECK(muyuGpuDefaultPt2m(false, 0u));
    CHECK(!muyuGpuDefaultPt2m(true, 0u));
    CHECK(muyuGpuDefaultPt2m(true, 1u));
    CHECK(muyuGpuDefaultHuge2mBudgetBytes(0ull) == (UINT64_C(512) << 20));
    CHECK(muyuGpuDefaultHuge2mBudgetBytes(UINT64_C(8) << 30) == (UINT64_C(512) << 20));
    CHECK(muyuGpuDefaultHuge2mBudgetBytes(UINT64_C(12) << 30) == (UINT64_C(1024) << 20));
    CHECK(muyuGpuDefaultHuge2mBudgetBytes(UINT64_C(16) << 30) == (UINT64_C(1024) << 20));
}

/* ---- 14. Wave z84d #494 fixes 1 & 2: BoardOobState fail-closed drain timeout & boot hold lifecycle ---- */
static void testBoardOobFailClosedAndBootHold()
{
    struct MockOobHw {
        bool hwGpuSet = false;
        bool hwPerfSet = false;
        uint32_t setGpuCalls = 0;
        uint32_t clearGpuCalls = 0;
        uint32_t setPerfCalls = 0;
        uint32_t clearPerfCalls = 0;
        uint32_t delayCalls = 0;
    } hw;
    const muyu_gpu_ifpc::BoardOobOps ops{
        [](void *c) -> bool {
            auto *h = static_cast<MockOobHw *>(c);
            ++h->setGpuCalls;
            h->hwGpuSet = true;
            return true;
        },
        [](void *c) {
            auto *h = static_cast<MockOobHw *>(c);
            ++h->clearGpuCalls;
            h->hwGpuSet = false;
        },
        [](void *c) -> bool {
            auto *h = static_cast<MockOobHw *>(c);
            ++h->setPerfCalls;
            h->hwPerfSet = true;
            return true;
        },
        [](void *c) {
            auto *h = static_cast<MockOobHw *>(c);
            ++h->clearPerfCalls;
            h->hwPerfSet = false;
        },
        [](void *c, uint32_t) {
            ++static_cast<MockOobHw *>(c)->delayCalls;
        }
    };

    /* 14a (Blocker 1): boardOobRelease() drain timeout MUST NOT call clearOobGpuSet() and MUST keep
     * hwOobGpuHeld == true while ifpcActive == 0 (fail-closed). */
    {
        hw = {};
        muyu_gpu_ifpc::BoardOobState st{};
        volatile uint32_t ifpcActive = 1u;
        volatile uint32_t gxReaders = 0u;
        uint32_t transitions = 0u;

        CHECK(st.acquire(ops, &hw, &ifpcActive, &transitions));
        CHECK(st.refCount == 1u && st.hwOobGpuHeld && hw.hwGpuSet && ifpcActive == 0u && hw.setGpuCalls == 1u);

        /* Active hardirq/fault GX MMIO reader prevents drain completion. */
        gxReaders = 1u;
        CHECK(!st.release(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        /* Core safety invariant: ifpcActive == 0 NEVER coexists with dropped OOB_GPU_SET! */
        CHECK(st.refCount == 0u && st.hwOobGpuHeld && hw.hwGpuSet && ifpcActive == 0u && hw.clearGpuCalls == 0u);

        /* A subsequent acquire() re-claims the held hardware vote without redundant setOobGpuSet(). */
        CHECK(st.acquire(ops, &hw, &ifpcActive, &transitions));
        CHECK(st.refCount == 1u && st.hwOobGpuHeld && hw.hwGpuSet && hw.setGpuCalls == 1u && ifpcActive == 0u);

        /* Once the GX reader drains, release() sets ifpcActive=1 and clears OOB_GPU_SET cleanly. */
        gxReaders = 0u;
        CHECK(st.release(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        CHECK(st.refCount == 0u && !st.hwOobGpuHeld && !hw.hwGpuSet && ifpcActive == 1u && hw.clearGpuCalls == 1u);

        /* Recovery path A: drain timeout in release() followed by DCVS allowCollapse() retry once reader exits. */
        CHECK(st.acquire(ops, &hw, &ifpcActive, &transitions));
        gxReaders = 1u;
        CHECK(!st.release(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        CHECK(st.refCount == 0u && st.hwOobGpuHeld && hw.hwGpuSet && ifpcActive == 0u && hw.clearGpuCalls == 1u);
        gxReaders = 0u;
        CHECK(st.allowCollapse(ops, &hw, &gxReaders, &ifpcActive, false, false, 5u, &transitions));
        CHECK(!st.hwOobGpuHeld && !hw.hwGpuSet && ifpcActive == 1u && hw.clearGpuCalls == 2u);

        /* Recovery path B: drain timeout in release() followed by DCVS holdPerf() taking over GX wake. */
        CHECK(st.acquire(ops, &hw, &ifpcActive, &transitions));
        gxReaders = 1u;
        CHECK(!st.release(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        CHECK(st.refCount == 0u && st.hwOobGpuHeld && hw.hwGpuSet && ifpcActive == 0u && hw.clearGpuCalls == 2u);
        CHECK(st.holdPerf(ops, &hw, &ifpcActive, false, &transitions));
        CHECK(st.perfHeld && hw.hwPerfSet && !st.hwOobGpuHeld && !hw.hwGpuSet && ifpcActive == 0u && hw.clearGpuCalls == 3u);
    }

    /* 14b (Blocker 2): Real boot hold (adoptBootHold) protects mid-boot attach/unmap and post-publish live holders. */
    {
        hw = {};
        hw.hwGpuSet = true; /* mode 8 already asserted hardware OOB_GPU_SET */
        muyu_gpu_ifpc::BoardOobState st{};
        volatile uint32_t ifpcActive = 0u;
        volatile uint32_t gxReaders = 0u;
        uint32_t transitions = 0u;

        st.adoptBootHold(&ifpcActive);
        CHECK(st.refCount == 1u && st.hwOobGpuHeld && ifpcActive == 0u && hw.setGpuCalls == 0u);

        /* Mid-boot NativeAdrenoPreempt::attach() & coherenceProbe() vm->unmap() drive 1 -> 2 -> 1 without dropping OOB. */
        CHECK(st.acquire(ops, &hw, &ifpcActive, &transitions));
        CHECK(st.refCount == 2u && hw.setGpuCalls == 0u && hw.clearGpuCalls == 0u);
        CHECK(!st.release(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        CHECK(st.refCount == 1u && st.hwOobGpuHeld && hw.hwGpuSet && ifpcActive == 0u && hw.clearGpuCalls == 0u);

        /* Live post-registerService() client acquires OOB (1 -> 2) before gpuStart() drops the boot hold. */
        CHECK(st.acquire(ops, &hw, &ifpcActive, &transitions));
        CHECK(st.refCount == 2u);
        CHECK(!st.release(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        /* Boot hold dropped (2 -> 1), live client still keeps OOB_GPU_SET asserted and ifpcActive == 0! */
        CHECK(st.refCount == 1u && st.hwOobGpuHeld && hw.hwGpuSet && ifpcActive == 0u && hw.clearGpuCalls == 0u);
        /* Live client finishes (1 -> 0) -> cleanly drains and drops OOB_GPU_SET. */
        CHECK(st.release(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        CHECK(st.refCount == 0u && !st.hwOobGpuHeld && !hw.hwGpuSet && ifpcActive == 1u && hw.clearGpuCalls == 1u);

        /* Boot hold + DCVS OOB_PERF (sheng-gpu-dcvs=1): holdPerf() then boot release() clears OOB_GPU_SET while keeping ifpcActive=0. */
        hw = {};
        hw.hwGpuSet = true;
        st.reset();
        ifpcActive = 0u;
        st.adoptBootHold(&ifpcActive);
        CHECK(st.holdPerf(ops, &hw, &ifpcActive, false, &transitions));
        CHECK(st.perfHeld && st.hwOobGpuHeld && st.refCount == 1u && hw.clearGpuCalls == 0u);
        CHECK(st.release(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        CHECK(st.refCount == 0u && st.perfHeld && !st.hwOobGpuHeld && !hw.hwGpuSet && ifpcActive == 0u && hw.clearGpuCalls == 1u);

        /* pmColdRestart / GmuOobRestartGuard keepOobHeld=true prevents premature OOB drop until released. */
        hw = {};
        hw.hwGpuSet = true;
        st.reset();
        ifpcActive = 0u;
        st.adoptBootHold(&ifpcActive);
        CHECK(!st.release(ops, &hw, &gxReaders, &ifpcActive, true /* keepOobHeld */, 5u, &transitions));
        CHECK(st.refCount == 0u && st.hwOobGpuHeld && hw.hwGpuSet && ifpcActive == 0u && hw.clearGpuCalls == 0u);
        CHECK(st.tryClearOobGpuSet(ops, &hw, &gxReaders, &ifpcActive, false, 5u, &transitions));
        CHECK(!st.hwOobGpuHeld && !hw.hwGpuSet && ifpcActive == 1u && hw.clearGpuCalls == 1u);
    }
}

int main()
{
    testIfpcDefaultsAndCollapsePolicy();
    testLockFreePowerGate();
    testGovernorBoostAndNoteFrame();
    testAbQuantize();
    testSurfaceCoherentDefault();
    testContiguousBit52();
    testGpuSpaceInvalidateOffLock();
    testGpuDeviceDescribeAndRingLogGate();
    testZ53DcvsAndBusArbiter();
    testDeadlineBoostAndHostBusDcvs();
    testTouchBoostMidOppCapsAndOptOut();
    testAdaptiveWsReserveAndPt2mPolicy();
    testBoardOobFailClosedAndBootHold();
    /* Compile-time sanity check on GL broker open types referenced in NativeAdrenoPublish.cpp. */
    CHECK(uint32_t(NativeAdrenoGlSurfaceOpenType0) != uint32_t(GpuOpenType));
    CHECK(uint32_t(NativeAdrenoGlSurfaceOpenType2) != uint32_t(GpuOpenType));
    printf("gpu_kmd_dcvs_host: PASS (all 14 groups)\n");
    return 0;
}
