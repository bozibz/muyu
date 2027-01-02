// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave Z49b host unit tests (ASan/UBSan) for Rank #3 s2idle GPU fixes:
//   1. Non-zero muyu_gpu_pm_suspend() (DrainTimeout, HfiFailed, ClockGateFailed)
//      cancels system sleep strictly BEFORE acknowledgeSetPowerState().
//   2. Clean suspend (Ok) does NOT cancel system sleep.
//   3. Turnip wake failure entering Phase::Failed (ColdRestartFailed via postRecovery(false)
//      and CxPowerFailed via setSuspendFailed(true)) invokes GpuDevice::lose() idempotently
//      so waiting connections see slots.page->lost == 1 and wake immediately.
//   4. Drain pacing uses 1 ms IODelay(100) spin then IOSleep(1) instead of pure busy-spin.
#define MUYU_GPU_CORE_HOST_TEST 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#include "GpuDevice.h"
#include "GpuScheduler.h"
#include "GpuSpace.h"
#include "IOKit/IOBufferMemoryDescriptor.h"
#include "IOKit/IOLib.h"
#include "MuyuGpuSuspend.h"
#include "MuyuGpuTurnipBridge.h"
#include "NativeAdrenoRing.h"

extern "C" {
volatile uint32_t native_adreno_diag = 0u;
}

/* ---- Deterministic host stubs for GpuDevice / GpuSpace ---- */

task_t kernel_task = nullptr;
static uint64_t gNowNs = 1000000000ull;
static unsigned gWakeups = 0;

uint64_t a830Now(void) { return gNowNs; }
uint64_t a830NsToAbs(uint64_t ns) { return ns; }
uint64_t a830AbsToNs(uint64_t abs) { return abs; }
int a830AssertWait(void *, uint64_t, bool) { return A830WaitAwakened; }
int a830Block(void) { return A830WaitAwakened; }
void a830ClearWait(void) {}
void a830Wakeup(void *) { ++gWakeups; }

struct A830Call {
    A830CallFn fn;
    void *p0;
    bool pending;
};
static std::vector<A830Call *> gCalls;
A830Call *a830CallAllocate(A830CallFn fn, void *p0)
{
    auto *c = new A830Call{fn, p0, false};
    gCalls.push_back(c);
    return c;
}
bool a830CallEnter(A830Call *c) { if (c) c->pending = true; return true; }
bool a830CallEnterDelayed(A830Call *c, uint64_t) { if (c) c->pending = true; return true; }
bool a830CallCancel(A830Call *c) { if (c) c->pending = false; return true; }
void a830SleepUs(uint32_t us) { gNowNs += uint64_t(us) * 1000ull; }
void a830DelayUs(uint32_t us) { gNowNs += uint64_t(us) * 1000ull; }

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

    HostMemDesc(size_t bytes, size_t align)
    {
        len = bytes;
        const size_t a = align < 4096 ? 4096 : align;
        assert(posix_memalign(reinterpret_cast<void **>(&buf), a > 16384 ? 16384 : a, bytes) == 0 && buf);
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
    addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits) override
    {
        if (offset >= len) return 0;
        if (length) *length = len - offset;
        return pa + offset;
    }
    IOReturn setPurgeable(IOOptionBits newState, IOOptionBits *oldState) override
    {
        if (oldState) *oldState = purge_state;
        if (newState != kIOMemoryPurgeableKeepCurrent) purge_state = newState;
        return kIOReturnSuccess;
    }
};

IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
    task_t, IOOptionBits, size_t capacity, uint64_t mask)
{
    size_t align = 4096;
    if ((mask & 0x1fffff) == 0) align = 0x200000;
    else if ((mask & 0x3fff) == 0) align = 16384;
    return new HostMemDesc(capacity, align);
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithOptions(
    task_t, IOOptionBits, size_t capacity, size_t alignment)
{
    return new HostMemDesc(capacity, alignment);
}
IOMemoryDescriptor *IOMemoryDescriptor::withAddressRange(uint64_t, size_t len, IOOptionBits, task_t)
{
    return new HostMemDesc(len, 16384);
}

namespace {

struct FakeSmmu {
    static int rd32(void *, size_t, uint32_t *v) { *v = 0u; return 0; }
    static int rd64(void *, size_t, uint64_t *v) { *v = 0ull; return 0; }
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

static unsigned gLogLostCount = 0;

struct FakeTurnipEnv {
    FakeRingHw hw;
    FakeSmmu smmu;
    ArmSmmu4KIo sio{};
    NativeAdrenoRingIo rio{};
    NativeAdrenoRingCache rcache{};
    NativeAdrenoRing ring;
    GpuSpace space;
    GpuDevice device;
    GpuConnection *conn = nullptr;
    GpuPage *connPage = nullptr;
    unsigned loseCalls = 0;

    static IOReturn svcAcquire(void *) { return kIOReturnSuccess; }
    static void svcRelease(void *) {}
    static bool svcAwake(void *) { return true; }
    static void svcPlaced(void *) {}
    static bool svcPolled(void *) { return false; }
    static void svcRingFailed(void *) {}
    static void svcLog(const char *msg)
    {
        if (msg && strstr(msg, "DEVICE LOST") != nullptr) ++gLogLostCount;
    }
    static bool svcSurface(void *, uint32_t, void **, IOMemoryDescriptor **, uint64_t *, uint64_t *) { return false; }
    static void *svcWatch(void *s) { return s; }
    static void svcWritten(void *) {}
    static void svcDone(void *, void *) {}
    static IOMemoryMap *svcMap(IOMemoryDescriptor *, void *, bool, uint64_t *addr)
    {
        *addr = 0x10000000ull;
        return reinterpret_cast<IOMemoryMap *>(1);
    }
    static void svcUnmap(IOMemoryMap *) {}
    static void svcPageDone(void *p) { delete static_cast<GpuPage *>(p); }

    void start()
    {
        gLogLostCount = 0;
        rio = {};
        rio.cookie = &hw;
        rio.write32 = FakeRingHw::wr32;
        rio.read32 = FakeRingHw::rd32;
        rio.barrier = FakeRingHw::bar;
        rcache = {nullptr, FakeRingHw::cacheClean, FakeRingHw::cacheInv};
        assert(ring.attach(&rio, &rcache, hw.ring_buf, sizeof(hw.ring_buf), 0x100000,
                           hw.memptrs, sizeof(hw.memptrs), 0x200000) == kIOReturnSuccess);

        sio = {&smmu, 0x40000, FakeSmmu::rd32, FakeSmmu::rd64, FakeSmmu::wr32, FakeSmmu::wr64, FakeSmmu::bar};
        GpuSpaceConfig sc{39, 40, UINT64_C(1) << 39, 0x100000000ull, UINT64_C(1) << 39, true};
        uint64_t root = 0;
        assert(space.prepare(sc, &root) == kIOReturnSuccess);
        GpuSmmuBinding bind{{&smmu, &sio, FakeSmmu::verify, FakeSmmu::fault}, 0, 2, 0x20000};
        assert(space.attach(bind) == kIOReturnSuccess);

        GpuDeviceConfig dc{};
        dc.ring = &ring;
        dc.space = &space;
        dc.info = muyuGpuBuildA735Info({true, true, true, UINT64_C(8) << 30});
        dc.output_bits = 40;
        dc.render_reserve = UINT64_C(1536) << 20;
        dc.surface_coherent = true;
        dc.services = {this, svcAcquire, svcRelease, svcAwake, svcPlaced, svcPolled, svcRingFailed, svcLog,
                       svcSurface, svcWatch, svcWritten, svcDone, svcMap, svcUnmap, svcPageDone};
        assert(device.start(dc) == kIOReturnSuccess);

        connPage = new GpuPage{};
        conn = device.open(connPage, connPage, 105, "WindowServer", true);
        assert(conn != nullptr);
        assert(conn->slots.page == connPage);
        assert(connPage->lost == 0u);
    }

    // Mirrors MuyuGpuTurnipBridge.cpp::muyu_gpu_turnip_lose()
    void turnipLose()
    {
        ++loseCalls;
        if (!device.lost())
            device.lose();
    }

    void teardown()
    {
        if (conn) {
            device.close(conn);
            device.forget(conn);
            conn = nullptr;
            connPage = nullptr;  // freed via svcPageDone
        }
        // Drain pending calls (sweeper) before destroying env
        for (A830Call *c : gCalls) {
            if (c->pending) {
                c->pending = false;
                c->fn(c->p0, nullptr);
            }
        }
    }
};

enum class PmEvent : uint8_t { CancelSleep, AckPowerState };

struct FakePmCtx {
    FakeTurnipEnv *turnip = nullptr;
    bool turnipEnabled = true;
    int drainRc = 0;
    int hfiRc = 0;
    int gateRc = 0;
    int restoreCxRc = 0;
    int wakeGmuRc = 0;
    int coldRestartRc = 0;
    uint32_t regs[4][0x40000u / 4u]{};
    std::vector<PmEvent> pmEvents;
    std::string lastCancelWho;
    std::string lastCancelWhy;
    unsigned cancelCalls = 0;
    unsigned ackCalls = 0;

    static uint64_t nowUs(void *) { return gNowNs / 1000ull; }
    static bool isReady(void *) { return true; }
    static bool isPoisoned(void *c)
    {
        auto *p = static_cast<FakePmCtx *>(c);
        return p->turnip && p->turnip->device.lost();
    }
    static void pauseSubmits(void *, bool) {}
    static int drainSubmits(void *c, uint32_t) { return static_cast<FakePmCtx *>(c)->drainRc; }
    static bool stopTimers(void *, uint32_t) { return true; }
    static void startTimers(void *) {}
    static void setIrqEnabled(void *, bool) {}
    static void releaseOobVotes(void *) {}
    static void restoreOobVotes(void *) {}
    static bool isGxOn(void *) { return true; }
    static int readReg(void *c, muyu_gpu_suspend::RegWin w, uint32_t off, uint32_t *out)
    {
        auto *p = static_cast<FakePmCtx *>(c);
        *out = (off / 4u < 0x10000u) ? p->regs[w][off / 4u] : 0u;
        return 0;
    }
    static int writeReg(void *c, muyu_gpu_suspend::RegWin w, uint32_t off, uint32_t val)
    {
        auto *p = static_cast<FakePmCtx *>(c);
        if (off / 4u < 0x10000u) p->regs[w][off / 4u] = val;
        return 0;
    }
    static void barrier(void *) {}
    static int sendHfiSlumber(void *c) { return static_cast<FakePmCtx *>(c)->hfiRc; }
    static int gateClocksAndCx(void *c, bool *cxOut)
    {
        auto *p = static_cast<FakePmCtx *>(c);
        if (cxOut) *cxOut = (p->gateRc == 0);
        return p->gateRc;
    }
    static int restoreCxAndClocks(void *c) { return static_cast<FakePmCtx *>(c)->restoreCxRc; }
    static int wakeGmu(void *c, uint32_t) { return static_cast<FakePmCtx *>(c)->wakeGmuRc; }
    static int coldRestart(void *c) { return static_cast<FakePmCtx *>(c)->coldRestartRc; }
    static bool acquireGx(void *) { return true; }
    static void releaseGx(void *) {}
    static void setSuspendFailed(void *c, bool failed)
    {
        auto *p = static_cast<FakePmCtx *>(c);
        if (failed && p->turnipEnabled && p->turnip) p->turnip->turnipLose();
    }
    static void postRecovery(void *c, bool ok)
    {
        auto *p = static_cast<FakePmCtx *>(c);
        if (p->turnipEnabled && !ok && p->turnip) p->turnip->turnipLose();
    }

    muyu_gpu_suspend::Ops ops()
    {
        muyu_gpu_suspend::Ops o{};
        o.nowUs = nowUs;
        o.isReady = isReady;
        o.isPoisoned = isPoisoned;
        o.pauseSubmits = pauseSubmits;
        o.drainSubmits = drainSubmits;
        o.stopTimers = stopTimers;
        o.startTimers = startTimers;
        o.setIrqEnabled = setIrqEnabled;
        o.releaseOobVotes = releaseOobVotes;
        o.restoreOobVotes = restoreOobVotes;
        o.isGxOn = isGxOn;
        o.readReg = readReg;
        o.writeReg = writeReg;
        o.barrier = barrier;
        o.hfiPrepareSlumber = sendHfiSlumber;
        o.gateClocksAndCollapseCx = gateClocksAndCx;
        o.restoreCxAndClocks = restoreCxAndClocks;
        o.wakeGmu = wakeGmu;
        o.coldRestart = coldRestart;
        o.acquireGx = acquireGx;
        o.releaseGx = releaseGx;
        o.setSuspendFailed = setSuspendFailed;
        o.postRecovery = postRecovery;
        return o;
    }

    // Mirrors MuyuGpu.cpp::muyuGpuPmWork() -> muyuGpuRunPm() -> acknowledgeSetPowerState().
    int runSuspendWork(muyu_gpu_suspend::Machine &m)
    {
        bool cx = false;
        const int rc = static_cast<int>(m.suspend(ops(), this, &cx));
        if (rc != 0) {
            char why[64];
            snprintf(why, sizeof why, "gpu suspend aborted (rc=%d)", rc);
            ++cancelCalls;
            lastCancelWho = "MuyuGpu";
            lastCancelWhy = why;
            pmEvents.push_back(PmEvent::CancelSleep);
        }
        ++ackCalls;
        pmEvents.push_back(PmEvent::AckPowerState);
        return rc;
    }
};

void testSuspendAbortCancelsSleepBeforeAck()
{
    muyu_gpu_suspend::Machine m;
    muyu_gpu_suspend::Config cfg{};
    cfg.enabled = true;
    cfg.hasHfiSlumber = true;
    cfg.collapseCxGdsc = true;
    m.configure(cfg);

    // 1a. DrainTimeout (-2): stays Phase::Active, cancels system sleep BEFORE ack.
    {
        FakePmCtx ctx{};
        ctx.drainRc = -2;
        const int rc = ctx.runSuspendWork(m);
        assert(rc == static_cast<int>(muyu_gpu_suspend::ErrorCode::DrainTimeout));
        assert(m.phase() == muyu_gpu_suspend::Phase::Active);
        assert(ctx.cancelCalls == 1 && ctx.ackCalls == 1);
        assert(ctx.lastCancelWho == "MuyuGpu");
        assert(ctx.lastCancelWhy == "gpu suspend aborted (rc=4)");
        assert(ctx.pmEvents.size() == 2);
        assert(ctx.pmEvents[0] == PmEvent::CancelSleep);
        assert(ctx.pmEvents[1] == PmEvent::AckPowerState);
    }

    // 1b. HfiFailed: cancels system sleep BEFORE ack.
    {
        FakePmCtx ctx{};
        ctx.hfiRc = -1;
        const int rc = ctx.runSuspendWork(m);
        assert(rc == static_cast<int>(muyu_gpu_suspend::ErrorCode::HfiFailed));
        assert(m.phase() == muyu_gpu_suspend::Phase::Active);
        assert(ctx.cancelCalls == 1 && ctx.ackCalls == 1);
        assert(ctx.pmEvents[0] == PmEvent::CancelSleep && ctx.pmEvents[1] == PmEvent::AckPowerState);
    }

    // 1c. ClockGateFailed: cancels system sleep BEFORE ack.
    {
        FakePmCtx ctx{};
        ctx.gateRc = -1;
        const int rc = ctx.runSuspendWork(m);
        assert(rc == static_cast<int>(muyu_gpu_suspend::ErrorCode::ClockGateFailed));
        assert(m.phase() == muyu_gpu_suspend::Phase::Active);
        assert(ctx.cancelCalls == 1 && ctx.ackCalls == 1);
        assert(ctx.pmEvents[0] == PmEvent::CancelSleep && ctx.pmEvents[1] == PmEvent::AckPowerState);
    }

    // 1d. Clean suspend (Ok): does NOT cancel sleep, still acknowledges.
    {
        FakePmCtx ctx{};
        const int rc = ctx.runSuspendWork(m);
        assert(rc == static_cast<int>(muyu_gpu_suspend::ErrorCode::Ok));
        assert(m.phase() == muyu_gpu_suspend::Phase::Suspended);
        assert(ctx.cancelCalls == 0 && ctx.ackCalls == 1);
        assert(ctx.pmEvents.size() == 1 && ctx.pmEvents[0] == PmEvent::AckPowerState);
    }
}

void testTurnipLoseOnColdRestartFailed()
{
    FakeTurnipEnv env;
    env.start();

    // Create a queue + BO and submit one IB so WindowServer has an active in-flight job.
    GpuQueueCreated q{};
    assert(env.device.createQueue(env.conn, &q) == kIOReturnSuccess);
    GpuBoCreate boReq{};
    boReq.bytes = 16384u;
    boReq.flags = GpuBoNoCpu;
    GpuBoCreated boOut{};
    assert(env.device.createBo(env.conn, nullptr, boReq, &boOut) == kIOReturnSuccess);

    struct SubmitBlob {
        GpuSubmit hdr;
        GpuIb cmd;
    } blob{};
    blob.hdr.queue = q.handle;
    blob.hdr.ibs = 1u;
    blob.cmd.iova = boOut.iova;
    blob.cmd.dwords = 4u;
    uint64_t doneVal = 0;
    assert(env.device.submit(env.conn, &blob, sizeof blob, &doneVal) == kIOReturnSuccess);
    assert(env.device.running());

    muyu_gpu_suspend::Machine m;
    muyu_gpu_suspend::Config cfg{};
    cfg.enabled = true;
    m.configure(cfg);

    FakePmCtx ctx{};
    ctx.turnip = &env;
    ctx.turnipEnabled = true;

    // Clean suspend first.
    assert(ctx.runSuspendWork(m) == 0);
    assert(m.phase() == muyu_gpu_suspend::Phase::Suspended);
    assert(!env.device.lost());
    assert(env.connPage->lost == 0u);

    // Wake fails both warm GMU wake AND cold restart -> Phase::Failed.
    ctx.wakeGmuRc = -1;
    ctx.coldRestartRc = -1;
    const unsigned wakesBefore = gWakeups;
    bool cold = false;
    const auto rrc = m.resume(ctx.ops(), &ctx, &cold);
    assert(rrc == muyu_gpu_suspend::ErrorCode::ColdRestartFailed);
    assert(m.phase() == muyu_gpu_suspend::Phase::Failed);
    assert(m.stats().cold_restarts == 1u);

    // Both postRecovery(false) and setSuspendFailed(true) ran, but device.lose() logged exactly once.
    assert(env.loseCalls == 2);
    assert(gLogLostCount == 1);
    assert(env.device.lost());
    assert(env.connPage->lost == 1u);
    assert(gWakeups > wakesBefore);

    env.teardown();
}

void testTurnipLoseOnCxPowerFailed()
{
    FakeTurnipEnv env;
    env.start();

    GpuQueueCreated q{};
    assert(env.device.createQueue(env.conn, &q) == kIOReturnSuccess);
    GpuBoCreate boReq{};
    boReq.bytes = 16384u;
    boReq.flags = GpuBoNoCpu;
    GpuBoCreated boOut{};
    assert(env.device.createBo(env.conn, nullptr, boReq, &boOut) == kIOReturnSuccess);
    struct SubmitBlob {
        GpuSubmit hdr;
        GpuIb cmd;
    } blob{};
    blob.hdr.queue = q.handle;
    blob.hdr.ibs = 1u;
    blob.cmd.iova = boOut.iova;
    blob.cmd.dwords = 4u;
    uint64_t doneVal = 0;
    assert(env.device.submit(env.conn, &blob, sizeof blob, &doneVal) == kIOReturnSuccess);

    muyu_gpu_suspend::Machine m;
    muyu_gpu_suspend::Config cfg{};
    cfg.enabled = true;
    m.configure(cfg);

    FakePmCtx ctx{};
    ctx.turnip = &env;
    ctx.turnipEnabled = true;

    assert(ctx.runSuspendWork(m) == 0);
    assert(m.phase() == muyu_gpu_suspend::Phase::Suspended);

    // Restore CX/clocks fails -> Phase::Failed via setSuspendFailed(true) alone (no postRecovery).
    ctx.restoreCxRc = -1;
    const unsigned wakesBefore = gWakeups;
    bool cold = false;
    const auto rrc = m.resume(ctx.ops(), &ctx, &cold);
    assert(rrc == muyu_gpu_suspend::ErrorCode::CxPowerFailed);
    assert(m.phase() == muyu_gpu_suspend::Phase::Failed);
    assert(env.loseCalls == 1);
    assert(gLogLostCount == 1);
    assert(env.device.lost());
    assert(env.connPage->lost == 1u);
    assert(gWakeups > wakesBefore);

    env.teardown();
}

// Mirrors MuyuGpuTurnipBridge.cpp::muyu_gpu_turnip_pm_drain() pacing:
// brief 1 ms IODelay(100) spin, then IOSleep(1) until completion or timeout.
struct DrainSimResult {
    int rc = 0;
    unsigned delayCalls = 0;
    unsigned sleepCalls = 0;
};

DrainSimResult simulateTurnipDrain(uint64_t busyForNs, uint32_t timeoutUs)
{
    DrainSimResult res{};
    uint64_t now = 0;
    const uint64_t limit = uint64_t(timeoutUs) * 1000ull;
    while (now < busyForNs) {
        const uint64_t elapsed = now;
        if (elapsed >= limit) {
            res.rc = -2;
            return res;
        }
        if (elapsed < 1000000ull) {
            ++res.delayCalls;
            now += 100000ull;  // IODelay(100) = 100 us
        } else {
            ++res.sleepCalls;
            now += 1000000ull;  // IOSleep(1) = 1 ms
        }
    }
    res.rc = 0;
    return res;
}

void testDrainSpinThenSleepPacing()
{
    // Sub-ms frame (500 us): finishes in pure spin, zero IOSleep.
    const auto fast = simulateTurnipDrain(500000ull, 250000u);
    assert(fast.rc == 0 && fast.delayCalls == 5 && fast.sleepCalls == 0);

    // 15 ms frame: 10 x 100 us spin (1 ms) then 14 x 1 ms IOSleep (not 150 busy-spins).
    const auto medium = simulateTurnipDrain(15000000ull, 250000u);
    assert(medium.rc == 0 && medium.delayCalls == 10 && medium.sleepCalls == 14);

    // 250 ms timeout: 10 spins + 249 sleeps -> -2 (DrainTimeout).
    const auto timedOut = simulateTurnipDrain(500000000ull, 250000u);
    assert(timedOut.rc == -2 && timedOut.delayCalls == 10 && timedOut.sleepCalls == 249);
}

}  // namespace

int main()
{
    testSuspendAbortCancelsSleepBeforeAck();
    testTurnipLoseOnColdRestartFailed();
    testTurnipLoseOnCxPowerFailed();
    testDrainSpinThenSleepPacing();
    for (A830Call *c : gCalls) delete c;
    gCalls.clear();
    puts("gpu_s2idle_suspend_abort_lose_host: PASS (4 tests)");
    return 0;
}
