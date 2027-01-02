// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave z84c host unit tests (ASan/UBSan) for the 3 GPU post-s2idle wake-reboot fixes (#449):
//   1. #449 P0 #2a: isSuspendBlockedMethod(NativeAdrenoMethodGetTimestamp) == true
//   2. #449 P0 #2b: timerReadGmu() collapsed / restarting guard (zero unclocked GMU CX MMIO)
//   3. #449 P0 #1:  pmColdRestart() secure SMMU CP aperture re-open + failure path (OOB release, no gpuRestart)
//   4. #449 P1 #4:  native_adreno_fence_timeout() / background HW touch suspend guard
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>

#include "MuyuGpuSuspend.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoSuspendGate.h"
#include "NativeAdrenoTimer.h"

namespace {
using muyu_gpu_suspend::AuxGate;

using native_adreno_suspend_gate::allowBackgroundHwTouch;
using native_adreno_suspend_gate::isSubmitMethod;
using native_adreno_suspend_gate::isSuspendBlockedMethod;
using native_adreno_suspend_gate::runFenceTimeoutLocked;

void testGetTimestampSuspendBlockedMethod()
{
    // #449 P0 #2: selector 7 (GetTimestamp) reads GMU_ALWAYS_ON_COUNTER_L/H (CX MMIO)
    // and MUST be gated by the suspend gate alongside Submit/BoMap/BoFree/CloseQueue/WaitFence.
    assert(NativeAdrenoMethodGetTimestamp == 7);
    assert(isSuspendBlockedMethod(NativeAdrenoMethodGetTimestamp) == true);

    // Existing blocked methods remain blocked.
    assert(isSubmitMethod(NativeAdrenoMethodSubmit));
    assert(isSubmitMethod(NativeAdrenoMethodSubmitManifest));
    assert(isSubmitMethod(NativeAdrenoMethodSubmitManifestFlex));
    assert(isSuspendBlockedMethod(NativeAdrenoMethodSubmit));
    assert(isSuspendBlockedMethod(NativeAdrenoMethodSubmitManifest));
    assert(isSuspendBlockedMethod(NativeAdrenoMethodSubmitManifestFlex));
    assert(isSuspendBlockedMethod(NativeAdrenoMethodBoMap));
    assert(isSuspendBlockedMethod(NativeAdrenoMethodBoFree));
    assert(isSuspendBlockedMethod(NativeAdrenoMethodCloseQueue));
    assert(isSuspendBlockedMethod(NativeAdrenoMethodWaitFence));

    // Pure software / metadata methods do not touch GPU/GMU/SMMU MMIO and remain unblocked.
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodQuery));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodBoAlloc));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodGetStatus));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodSetMetadata));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodGetMetadata));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodCreateQueue));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodBoCpuMap));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodBoCpuUnmap));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodGetDeviceInfo));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodBoImport));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodSetPriority));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodNote));
    assert(!isSuspendBlockedMethod(NativeAdrenoMethodGetSurfaceGen));

    puts("PASS: isSuspendBlockedMethod(NativeAdrenoMethodGetTimestamp) == true (+ ABI selector audit)");
}

struct FakeGmuTimerEnv {
    AuxGate gate;
    uint32_t lowVal = 0x12345678u;
    uint32_t highVal = 0x0000abcdu;
    unsigned mmioReads = 0u;
    unsigned observedReadersDuringRead = 0u;

    static int readCb(void *cookie, uint32_t byteOffset, uint32_t *value)
    {
        auto *env = static_cast<FakeGmuTimerEnv *>(cookie);
        return muyu_gpu_suspend::readGmuTimerGuarded(
            env->gate, byteOffset, value,
            [env](uint32_t off, uint32_t *out) -> int {
                ++env->mmioReads;
                env->observedReadersDuringRead = env->gate.readers();
                if (off == NativeAdrenoTimer::gmuLowOffset()) {
                    *out = env->lowVal;
                    return 0;
                }
                if (off == NativeAdrenoTimer::gmuHighOffset()) {
                    *out = env->highVal;
                    return 0;
                }
                return -1;
            });
    }
};

void testTimerReadGmuCollapsedAndRestartGuard()
{
    FakeGmuTimerEnv env{};
    NativeAdrenoTimer::setGmuBaseDelta(0x68000u);  // SM8635 / SM7675 delta -> 0x16220 / 0x16224
    assert(NativeAdrenoTimer::gmuLowOffset() == 0x16220u);
    assert(NativeAdrenoTimer::gmuHighOffset() == 0x16224u);

    const NativeAdrenoTimeIo io{&env, FakeGmuTimerEnv::readCb};
    NativeAdrenoTimer timer;
    assert(timer.attach(&io, NativeAdrenoTimeGmu) == kIOReturnSuccess);

    // 1. Active CX + not restarting: reads succeed, aux reader count balances back to 0.
    uint64_t ticks = 0ull;
    assert(timer.read(&ticks) == kIOReturnSuccess);
    assert(ticks == ((uint64_t(env.highVal) << 32) | env.lowVal));
    assert(env.mmioReads == 3u);  // high, low, high
    assert(env.observedReadersDuringRead == 1u);
    assert(env.gate.readers() == 0u);

    // 2. CX collapsed: returns -1 / kIOReturnIOError with ZERO MMIO reads!
    env.mmioReads = 0u;
    assert(env.gate.close(AuxGate::Sleep, [] { return false; }));
    uint32_t raw = 0xdeadbeefu;
    assert(FakeGmuTimerEnv::readCb(&env, 0x16220u, &raw) == -1);
    assert(raw == 0xdeadbeefu);
    assert(env.mmioReads == 0u);
    assert(env.gate.readers() == 0u);

    ticks = 0x55555555ull;
    assert(timer.read(&ticks) == kIOReturnIOError);
    assert(ticks == 0ull);
    assert(env.mmioReads == 0u);
    assert(env.gate.readers() == 0u);

    // 3. CX active, gpuRestarting == 1: returns -1 / kIOReturnIOError with ZERO MMIO reads!
    env.gate.open(AuxGate::Sleep);
    assert(env.gate.close(AuxGate::Reset, [] { return false; }));
    assert(FakeGmuTimerEnv::readCb(&env, 0x16220u, &raw) == -1);
    assert(timer.read(&ticks) == kIOReturnIOError);
    assert(env.mmioReads == 0u);
    assert(env.gate.readers() == 0u);

    // 4. Null output pointer rejected cleanly before touching MMIO.
    env.gate.open(AuxGate::Reset);
    assert(FakeGmuTimerEnv::readCb(&env, 0x16220u, nullptr) == -1);
    assert(env.mmioReads == 0u);
    assert(env.gate.readers() == 0u);

    // 5. After CX & restart clear, reads succeed again.
    assert(timer.read(&ticks) == kIOReturnSuccess);
    assert(ticks == ((uint64_t(env.highVal) << 32) | env.lowVal));
    assert(env.mmioReads == 3u);
    assert(env.gate.readers() == 0u);

    puts("PASS: timerReadGmu() collapsed + gpuRestarting guard (zero unclocked GMU CX MMIO)");
}

// Hold a real timer callback across suspend. Exercise timeout rollback,
// subsequent drain, nested reset exclusion and a failed clock restore.
void testSuspendWithActiveReader()
{
    using namespace muyu_gpu_suspend;
    struct Context {
        AuxGate gate;
        std::atomic<bool> inside{false}, release{false};
        bool timeout = true, failRestore = false;
        unsigned collapses = 0;
    } ctx;
    Config cfg{};
    cfg.enabled = true;
    cfg.hasHfiSlumber = false;
    cfg.collapseCxGdsc = true;
    Machine machine;
    machine.configure(cfg);
    Ops ops{};
    ops.stopTimers = [](void *cookie, uint32_t) {
        auto &c = *static_cast<Context *>(cookie);
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        return c.gate.close(AuxGate::Sleep, [&]() {
            assert(!c.gate.enter());
            assert(!c.gate.close(AuxGate::Reset, [] { return false; }));
            if (c.timeout) return false;
            c.release.store(true);
            std::this_thread::yield();
            return std::chrono::steady_clock::now() < limit;
        });
    };
    ops.startTimers = [](void *cookie) {
        static_cast<Context *>(cookie)->gate.open(AuxGate::Sleep);
    };
    ops.gateClocksAndCollapseCx = [](void *cookie, bool *off) {
        auto &c = *static_cast<Context *>(cookie);
        assert(c.gate.quiesced(AuxGate::Sleep) && !c.inside.load());
        ++c.collapses;
        *off = true;
        return 0;
    };
    ops.restoreCxAndClocks = [](void *cookie) {
        auto &c = *static_cast<Context *>(cookie);
        assert(!c.gate.enter());
        return c.failRestore ? -1 : 0;
    };
    std::thread reader([&] {
        uint32_t result = 0;
        int rc = readGmuTimerGuarded(ctx.gate, 0, &result, [&](uint32_t, uint32_t *) {
            ctx.inside.store(true);
            while (!ctx.release.load()) std::this_thread::yield();
            ctx.inside.store(false);
            return -1; // Even an MMIO error must drop the reference.
        });
        assert(rc == -1);
    });
    while (!ctx.inside.load()) std::this_thread::yield();
    assert(machine.suspend(ops, &ctx) == ErrorCode::TimerTimeout);
    assert(machine.phase() == Phase::Active && ctx.collapses == 0 && ctx.gate.readers() == 1);
    assert(ctx.gate.enter());
    ctx.gate.leave();
    ctx.timeout = false;
    assert(machine.suspend(ops, &ctx) == ErrorCode::Ok);
    reader.join();
    assert(ctx.collapses == 1 && !ctx.gate.enter());
    assert(machine.resume(ops, &ctx) == ErrorCode::Ok);
    assert(ctx.gate.enter());
    ctx.gate.leave();
    assert(ctx.gate.close(AuxGate::Reset, [] { return false; }));
    assert(machine.suspend(ops, &ctx) == ErrorCode::TimerTimeout);
    assert(ctx.gate.quiesced(AuxGate::Reset));
    ctx.gate.open(AuxGate::Reset);
    ctx.failRestore = true;
    assert(machine.suspend(ops, &ctx) == ErrorCode::Ok);
    assert(machine.resume(ops, &ctx) != ErrorCode::Ok);
    assert(machine.phase() == Phase::Failed && !ctx.gate.enter());
}

void testConcurrentAdmission()
{
    AuxGate gate;
    std::atomic<bool> done{false}, off{false};
    std::atomic<unsigned> admitted{0}, blocked{0};
    auto read = [&] {
        while (!done.load()) {
            if (!gate.enter()) {
                ++blocked;
                std::this_thread::yield();
                continue;
            }
            assert(!off.load());
            ++admitted;
            assert(!off.load());
            gate.leave();
        }
    };
    std::thread a(read), b(read), c(read), d(read);
    while (!admitted.load()) std::this_thread::yield();
    for (unsigned i = 0; i < 10000; ++i) {
        const auto owner = i % 2 ? AuxGate::Reset : AuxGate::Sleep;
        assert(gate.close(owner, [] { std::this_thread::yield(); return true; }));
        off.store(true);
        if (!i) while (!blocked.load()) std::this_thread::yield();
        assert(gate.quiesced(owner) && !gate.enter());
        off.store(false);
        gate.open(owner);
    }
    done.store(true);
    a.join(); b.join(); c.join(); d.join();
    assert(gate.readers() == 0);
    printf("PASS: 10000 sleep/reset cycles, %u admitted, %u blocked\n",
           admitted.load(), blocked.load());
}

enum class ColdStep : uint8_t {
    ReprogramSmmu,
    SetActlr,
    OpenCpAperture,
    ClearOobGpuSet,
    GpuRestart,
    ResetSubmit,
};

struct FakeColdRestartCtx {
    bool turnipMode = false;
    bool ifpcWanted = true;
    volatile uint32_t aperture[4] = {1u, 0u, 0u, 2u};
    uint32_t nextApertureAvail = 1u;
    uint32_t nextApertureRc = 0u;
    std::vector<ColdStep> steps;
    uint64_t now = 1000ull;

    int runColdRestart()
    {
        steps.push_back(ColdStep::ReprogramSmmu);
        steps.push_back(ColdStep::SetActlr);
        if (!muyu_gpu_suspend::reopenCpApertureForColdRestart(
                turnipMode, &aperture[0], &aperture[1], ifpcWanted,
                [this]() {
                    steps.push_back(ColdStep::OpenCpAperture);
                    aperture[0] = nextApertureAvail;
                    aperture[1] = nextApertureRc;
                },
                [this]() {
                    steps.push_back(ColdStep::ClearOobGpuSet);
                })) {
            return -1;
        }
        steps.push_back(ColdStep::GpuRestart);
        steps.push_back(ColdStep::ResetSubmit);
        return 0;
    }

    static uint64_t nowUs(void *c) { return static_cast<FakeColdRestartCtx *>(c)->now; }
    static bool isReady(void *) { return true; }
    static int wakeGmuFail(void *, uint32_t) { return -1; }
    static int coldRestartCb(void *c) { return static_cast<FakeColdRestartCtx *>(c)->runColdRestart(); }
    static int gateCxOk(void *, bool *cx) { if (cx) *cx = true; return 0; }
    static int restoreCxOk(void *) { return 0; }
    static bool isGxOn(void *) { return true; }
};

void testPmColdRestartCpApertureReopenAndFailure()
{
    // Pure predicate truth table for shouldReopenCpAperture().
    assert(muyu_gpu_suspend::shouldReopenCpAperture(false, 1u) == true);
    assert(muyu_gpu_suspend::shouldReopenCpAperture(true, 1u) == false);
    assert(muyu_gpu_suspend::shouldReopenCpAperture(false, 0u) == false);
    assert(muyu_gpu_suspend::shouldReopenCpAperture(false, 0x80000001u) == false);
    assert(muyu_gpu_suspend::shouldReopenCpAperture(false, 0x80000000u) == false);

    // 1. Non-Turnip mode with boot-available aperture: re-opens strictly AFTER SetActlr and BEFORE GpuRestart.
    {
        FakeColdRestartCtx ctx{};
        ctx.turnipMode = false;
        ctx.ifpcWanted = true;
        ctx.aperture[0] = 1u;
        ctx.aperture[1] = 0u;
        ctx.nextApertureAvail = 1u;
        ctx.nextApertureRc = 0u;
        assert(ctx.runColdRestart() == 0);
        assert(ctx.steps.size() == 5u);
        assert(ctx.steps[0] == ColdStep::ReprogramSmmu);
        assert(ctx.steps[1] == ColdStep::SetActlr);
        assert(ctx.steps[2] == ColdStep::OpenCpAperture);
        assert(ctx.steps[3] == ColdStep::GpuRestart);
        assert(ctx.steps[4] == ColdStep::ResetSubmit);
    }

    // 2. Non-Turnip mode failure (rc != 0, ifpcWanted=true): releases OOB_GPU_SET, aborts BEFORE gpuRestart(),
    //    and drives Machine::resume() into ErrorCode::ColdRestartFailed / Phase::Failed.
    {
        FakeColdRestartCtx ctx{};
        ctx.turnipMode = false;
        ctx.ifpcWanted = true;
        ctx.aperture[0] = 1u;
        ctx.aperture[1] = 0u;
        ctx.nextApertureAvail = 1u;
        ctx.nextApertureRc = 0xfffffffeu;  // TZ SMC error

        muyu_gpu_suspend::Machine m;
        muyu_gpu_suspend::Config cfg{};
        cfg.enabled = true;
        cfg.hasHfiSlumber = false;
        cfg.collapseCxGdsc = true;
        m.configure(cfg);

        muyu_gpu_suspend::Ops ops{};
        ops.nowUs = FakeColdRestartCtx::nowUs;
        ops.isReady = FakeColdRestartCtx::isReady;
        ops.gateClocksAndCollapseCx = FakeColdRestartCtx::gateCxOk;
        ops.restoreCxAndClocks = FakeColdRestartCtx::restoreCxOk;
        ops.wakeGmu = FakeColdRestartCtx::wakeGmuFail;
        ops.coldRestart = FakeColdRestartCtx::coldRestartCb;
        ops.isGxOn = FakeColdRestartCtx::isGxOn;

        bool collapsed = false;
        assert(m.suspend(ops, &ctx, &collapsed) == muyu_gpu_suspend::ErrorCode::Ok);
        assert(collapsed);
        bool cold = false;
        assert(m.resume(ops, &ctx, &cold) == muyu_gpu_suspend::ErrorCode::ColdRestartFailed);
        assert(!cold);
        assert(m.stats().cold_restarts == 1u);
        assert(m.phase() == muyu_gpu_suspend::Phase::Failed);

        assert(ctx.steps.size() == 4u);
        assert(ctx.steps[0] == ColdStep::ReprogramSmmu);
        assert(ctx.steps[1] == ColdStep::SetActlr);
        assert(ctx.steps[2] == ColdStep::OpenCpAperture);
        assert(ctx.steps[3] == ColdStep::ClearOobGpuSet);
        // GpuRestart and ResetSubmit must NEVER run against a closed TZ aperture!
    }

    // 3. Non-Turnip mode failure with ifpcWanted=false: aborts BEFORE gpuRestart() without calling ClearOobGpuSet.
    {
        FakeColdRestartCtx ctx{};
        ctx.turnipMode = false;
        ctx.ifpcWanted = false;
        ctx.aperture[0] = 1u;
        ctx.nextApertureAvail = 0x80000001u;
        ctx.nextApertureRc = 0xffffffffu;
        assert(ctx.runColdRestart() == -1);
        assert(ctx.steps.size() == 3u);
        assert(ctx.steps[2] == ColdStep::OpenCpAperture);
    }

    // 4. Turnip mode: skips openCpAperture() even if aperture[0] == 1.
    {
        FakeColdRestartCtx ctx{};
        ctx.turnipMode = true;
        ctx.aperture[0] = 1u;
        assert(ctx.runColdRestart() == 0);
        assert(ctx.steps.size() == 4u);
        assert(ctx.steps[0] == ColdStep::ReprogramSmmu);
        assert(ctx.steps[1] == ColdStep::SetActlr);
        assert(ctx.steps[2] == ColdStep::GpuRestart);
        assert(ctx.steps[3] == ColdStep::ResetSubmit);
    }

    // 5. Non-Turnip mode with boot-unavailable aperture (avail==0 or MSB set): skips openCpAperture().
    {
        FakeColdRestartCtx ctx{};
        ctx.turnipMode = false;
        ctx.aperture[0] = 0u;
        assert(ctx.runColdRestart() == 0);
        assert(ctx.steps.size() == 4u);
        assert(ctx.steps[2] == ColdStep::GpuRestart);
    }

    puts("PASS: pmColdRestart() CP aperture re-open ordering, Turnip skip, and TZ failure path");
}

void testFenceTimeoutAndBackgroundHwSuspendGuard()
{
    // Exhaustive truth table for allowBackgroundHwTouch(paused, failed) used by
    // native_adreno_fence_timeout(), native_adreno_preempt_irq(), nativeAdrenoRetireWorker().
    assert(allowBackgroundHwTouch(false, false) == true);
    assert(allowBackgroundHwTouch(true, false) == false);
    assert(allowBackgroundHwTouch(false, true) == false);
    assert(allowBackgroundHwTouch(true, true) == false);

    unsigned retireCalls = 0u;
    unsigned kickCalls = 0u;
    auto retireFn = [&]() { ++retireCalls; };
    auto kickFn = [&]() { ++kickCalls; };

    // 1. Paused during suspend/resume: ZERO retireCompleted() and ZERO ring->kick() (CP_RB_WPTR MMIO).
    assert(runFenceTimeoutLocked(/*suspendPaused=*/true, /*suspendFailed=*/false,
                                 /*retireInFlight=*/false, retireFn, kickFn) == false);
    assert(retireCalls == 0u && kickCalls == 0u);

    // 2. Permanent suspend failure: ZERO retireCompleted() and ZERO ring->kick().
    assert(runFenceTimeoutLocked(/*suspendPaused=*/false, /*suspendFailed=*/true,
                                 /*retireInFlight=*/false, retireFn, kickFn) == false);
    assert(retireCalls == 0u && kickCalls == 0u);

    // 3. Both paused and failed: ZERO calls.
    assert(runFenceTimeoutLocked(/*suspendPaused=*/true, /*suspendFailed=*/true,
                                 /*retireInFlight=*/false, retireFn, kickFn) == false);
    assert(retireCalls == 0u && kickCalls == 0u);

    // 4. Active and retire idle: runs both retireCompleted() and ring->kick().
    assert(runFenceTimeoutLocked(/*suspendPaused=*/false, /*suspendFailed=*/false,
                                 /*retireInFlight=*/false, retireFn, kickFn) == true);
    assert(retireCalls == 1u && kickCalls == 1u);

    // 5. Active with retire in flight: skips retireCompleted(), still kicks ring.
    assert(runFenceTimeoutLocked(/*suspendPaused=*/false, /*suspendFailed=*/false,
                                 /*retireInFlight=*/true, retireFn, kickFn) == true);
    assert(retireCalls == 1u && kickCalls == 2u);

    puts("PASS: native_adreno_fence_timeout() + background HW touch suspend guards");
}

}  // namespace

int main()
{
    testSuspendWithActiveReader();
    testConcurrentAdmission();
    testGetTimestampSuspendBlockedMethod();
    testTimerReadGmuCollapsedAndRestartGuard();
    testPmColdRestartCpApertureReopenAndFailure();
    testFenceTimeoutAndBackgroundHwSuspendGuard();
    puts("gpu_s2idle_wake_reboot_fixes_host: PASS (6 tests)");
    return 0;
}
