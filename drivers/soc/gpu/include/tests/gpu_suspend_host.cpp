// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for MuyuGpuSuspend.h (SM8635 Adreno 735 IOPM suspend/resume).
// Run with -Wall -Wextra -Werror -fsanitize=address,undefined.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "MuyuGpuSuspend.h"

using namespace muyu_gpu_suspend;

namespace {

struct MockRig {
    uint64_t now = 1000000ull;
    bool ready = true;
    bool poisoned = false;
    int drainRc = 0;
    bool stopTimersOk = true;
    int hfiRc = 0;
    int rsccRc = 0;
    int gbifRc = 0;
    int gateRc = 0;
    bool cxWillCollapse = true;
    int restoreRc = 0;
    int wakeRc = 0;
    int coldRestartRc = 0;

    uint32_t rbbmMask = kGpuRbbmInt0MaskDefault;
    uint32_t rbbmClears = 0;
    uint32_t gmu2HostMask = ~kGmu2HostCm3FaultMask;
    uint32_t gmu2HostClears = 0;
    uint32_t aoIrqMask = ~kGmuAoFatalMask;
    uint32_t aoIrqClears = 0;
    uint32_t powerCounterEn = 1u;
    uint32_t cxMiscMask = kCxMiscIntGpuCcIrq;
    uint32_t cxMiscClears = 0;
    uint32_t cxMiscMaskReads = 0;

    uint32_t mmioWrites = 0;
    uint32_t pauses = 0;
    uint32_t unpauses = 0;
    bool isPaused = false;
    bool suspendFailed = false;
    uint32_t failSets = 0;
    uint32_t failClears = 0;
    uint32_t pendingCount = 0;
    HfiDiag diag{};
    uint32_t drains = 0;
    uint32_t timerStops = 0;
    uint32_t timerStarts = 0;
    uint32_t irqDisables = 0;
    uint32_t irqEnables = 0;
    uint32_t oobReleases = 0;
    uint32_t oobRestores = 0;
    bool gxOn = true;
    uint32_t gxChecks = 0;
    uint32_t gpuMmioWrites = 0;
    uint32_t hfiCalls = 0;
    uint32_t rsccCalls = 0;
    uint32_t gbifCalls = 0;
    uint32_t gates = 0;
    uint32_t restores = 0;
    uint32_t wakes = 0;
    uint32_t coldRestarts = 0;

    std::vector<std::string> log;
    std::vector<uint32_t> cxMiscMaskWrites;

    void resetLog() { log.clear(); }

    static uint64_t sNow(void *c) {
        auto *r = static_cast<MockRig *>(c);
        r->now += 2500ull;  // 2.5 ms per step
        return r->now;
    }
    static bool sReady(void *c) { return static_cast<MockRig *>(c)->ready; }
    static bool sPoisoned(void *c) { return static_cast<MockRig *>(c)->poisoned; }
    static void sPause(void *c, bool p) {
        auto *r = static_cast<MockRig *>(c);
        r->isPaused = p;
        if (p) ++r->pauses;
        else ++r->unpauses;
        r->log.push_back(p ? "pause_submits" : "resume_submits");
    }
    static void sCaptureDiag(void *c, HfiDiag *out) {
        auto *r = static_cast<MockRig *>(c);
        if (out) *out = r->diag;
    }
    static void sSetFailed(void *c, bool failed) {
        auto *r = static_cast<MockRig *>(c);
        r->suspendFailed = failed;
        if (failed) ++r->failSets;
        else ++r->failClears;
    }
    static uint32_t sPending(void *c) {
        return static_cast<MockRig *>(c)->pendingCount;
    }
    static int sDrain(void *c, uint32_t) {
        auto *r = static_cast<MockRig *>(c);
        ++r->drains;
        r->log.push_back("drain");
        return r->drainRc;
    }
    static bool sStopTimers(void *c, uint32_t) {
        auto *r = static_cast<MockRig *>(c);
        ++r->timerStops;
        r->log.push_back("stop_timers");
        return r->stopTimersOk;
    }
    static void sStartTimers(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->timerStarts;
        r->log.push_back("start_timers");
    }
    static void sSetIrq(void *c, bool en) {
        auto *r = static_cast<MockRig *>(c);
        if (en) ++r->irqEnables;
        else ++r->irqDisables;
        r->log.push_back(en ? "irq_on" : "irq_off");
    }
    static void sReleaseOob(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->oobReleases;
        r->log.push_back("oob_release");
    }
    static void sRestoreOob(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->oobRestores;
        r->log.push_back("oob_restore");
    }
    static bool sIsGxOn(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->gxChecks;
        r->log.push_back("gx_check");
        return r->gxOn;
    }
    static int sReadReg(void *c, RegWin win, uint32_t byteOff, uint32_t *out) {
        auto *r = static_cast<MockRig *>(c);
        if (win == WinGpu && byteOff == kGpuRegRbbmInt0Mask * 4u) {
            *out = r->rbbmMask;
            return 0;
        }
        if (win == WinCxMisc && byteOff == kCxMiscInt0MaskByte) {
            ++r->cxMiscMaskReads;
            *out = r->cxMiscMask;
            return 0;
        }
        *out = 0u;
        return 0;
    }
    static int sWriteReg(void *c, RegWin win, uint32_t byteOff, uint32_t val) {
        auto *r = static_cast<MockRig *>(c);
        ++r->mmioWrites;
        if (win == WinGpu) {
            ++r->gpuMmioWrites;
            if (byteOff == kGpuRegRbbmInt0Mask * 4u) {
                r->rbbmMask = val;
                r->log.push_back(val == 0u ? "rbbm_mask_0" : "rbbm_mask_restore");
            } else if (byteOff == kGpuRegRbbmIntClearCmd * 4u) {
                ++r->rbbmClears;
            }
            return 0;
        }
        if (win == WinGmu) {
            if (byteOff == gmuRegByte(kGmuRegPowerCounterEnable)) {
                r->powerCounterEn = val;
                r->log.push_back(val == 0u ? "gmu_ctr_off" : "gmu_ctr_on");
            } else if (byteOff == gmuRegByte(kGmuRegGmu2HostMask)) {
                r->gmu2HostMask = val;
                r->log.push_back(val == 0xffffffffu ? "g2h_mask_all" : "g2h_mask_restore");
            } else if (byteOff == gmuRegByte(kGmuRegGmu2HostClr)) {
                ++r->gmu2HostClears;
            } else if (byteOff == gmuRegByte(kGmuRegAoIrqMask)) {
                r->aoIrqMask = val;
            } else if (byteOff == gmuRegByte(kGmuRegAoIrqClr)) {
                ++r->aoIrqClears;
            }
            return 0;
        }
        if (win == WinCxMisc) {
            if (byteOff == kCxMiscInt0MaskByte) {
                r->cxMiscMask = val;
                r->cxMiscMaskWrites.push_back(val);
                r->log.push_back(val == 0u ? "cxmisc_mask_0" : "cxmisc_mask_restore");
            } else if (byteOff == kCxMiscIntClearCmdByte) {
                ++r->cxMiscClears;
            }
            return 0;
        }
        return 0;
    }
    static void sBarrier(void *) {}
    static int sHfi(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->hfiCalls;
        r->log.push_back("hfi_slumber");
        return r->hfiRc;
    }
    static int sRscc(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->rsccCalls;
        r->log.push_back("rscc_sleep");
        return r->rsccRc;
    }
    static int sGbif(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->gbifCalls;
        r->log.push_back("gbif_halt");
        return r->gbifRc;
    }
    static int sGate(void *c, bool *collapsed) {
        auto *r = static_cast<MockRig *>(c);
        ++r->gates;
        r->log.push_back("gate_cx_clocks");
        if (r->gateRc != 0) return r->gateRc;
        if (collapsed) *collapsed = r->cxWillCollapse;
        return 0;
    }
    static int sRestore(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->restores;
        r->log.push_back("restore_cx_clocks");
        return r->restoreRc;
    }
    static int sWake(void *c, uint32_t) {
        auto *r = static_cast<MockRig *>(c);
        ++r->wakes;
        r->log.push_back("wake_gmu");
        return r->wakeRc;
    }
    static int sColdRestart(void *c) {
        auto *r = static_cast<MockRig *>(c);
        ++r->coldRestarts;
        r->log.push_back("cold_restart");
        return r->coldRestartRc;
    }

    Ops ops() const {
        return Ops{
            sNow, sReady, sPoisoned, sPause, sDrain, sStopTimers, sStartTimers,
            sSetIrq, sReleaseOob, sRestoreOob, sIsGxOn, sReadReg, sWriteReg, sBarrier,
            sHfi, sRscc, sGbif, sGate, sRestore, sWake, sColdRestart,
            nullptr, nullptr, sCaptureDiag, sSetFailed, sPending
        };
    }
};

static size_t indexOf(const std::vector<std::string> &v, const char *key) {
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == key) return i;
    }
    assert(false && "expected step missing from log");
    return v.size();
}

static void testDefaultOffZeroWrites() {
    MockRig rig;
    Machine m;
    Config cfg{};  // enabled defaults to false!
    assert(!cfg.enabled);
    m.configure(cfg);
    assert(m.suspend(rig.ops(), &rig) == ErrorCode::Disabled);
    assert(m.resume(rig.ops(), &rig) == ErrorCode::Disabled);
    assert(rig.mmioWrites == 0u);
    assert(rig.pauses == 0u && rig.unpauses == 0u && rig.drains == 0u);
    assert(rig.timerStops == 0u && rig.timerStarts == 0u);
    assert(rig.gates == 0u && rig.restores == 0u && rig.wakes == 0u);
    assert(rig.log.empty());
    assert(m.stats().enabled == 0u && m.stats().suspends == 0u && m.stats().resumes == 0u);
    puts("PASS: default-off performs 0 MMIO writes and 0 callbacks");
}

static void testDrainTimeoutAndPoisonAbort() {
    MockRig rig;
    Machine m;
    Config cfg{};
    cfg.enabled = true;
    m.configure(cfg);

    rig.drainRc = -2;  // timeout
    assert(m.suspend(rig.ops(), &rig) == ErrorCode::DrainTimeout);
    assert(m.phase() == Phase::Active);
    assert(m.stats().drain_aborts == 1u && m.stats().failures == 1u);
    assert(m.stats().suspends == 0u);
    assert(rig.pauses == 1u && rig.unpauses == 1u);
    assert(rig.mmioWrites == 0u && rig.gates == 0u && rig.timerStops == 0u);

    rig.poisoned = true;
    Ops baseOps = rig.ops();
    baseOps.coldRestart = nullptr;  // verify bare abort path when no coldRestart hook is wired
    assert(m.suspend(baseOps, &rig) == ErrorCode::Poisoned);
    assert(m.phase() == Phase::Active);
    assert(m.stats().failures == 2u);
    assert(rig.mmioWrites == 0u && rig.gates == 0u);
    puts("PASS: drain timeout and poisoned GPU abort cleanly keeping clocks on");
}

static void testPauseTimersBeforeDrainAndPoisonRecovery() {
    MockRig rig;
    uint32_t drainPauses = 0u, drainResumes = 0u;
    bool pauseDrainOk = true;
    struct ExtCtx {
        MockRig *rig;
        uint32_t *drainPauses;
        uint32_t *drainResumes;
        bool *pauseDrainOk;
    } ext{&rig, &drainPauses, &drainResumes, &pauseDrainOk};
    auto sPauseForDrain = [](void *c, uint32_t) -> bool {
        auto *e = static_cast<ExtCtx *>(c);
        ++(*e->drainPauses);
        e->rig->log.push_back("pause_timers_for_drain");
        return *e->pauseDrainOk;
    };
    auto sResumeAfterDrain = [](void *c) {
        auto *e = static_cast<ExtCtx *>(c);
        ++(*e->drainResumes);
        e->rig->log.push_back("resume_timers_after_drain");
    };
    auto makeOps = [&]() {
        Ops o{};
        o.nowUs = [](void *c) { return MockRig::sNow(static_cast<ExtCtx *>(c)->rig); };
        o.isReady = [](void *c) { return MockRig::sReady(static_cast<ExtCtx *>(c)->rig); };
        o.isPoisoned = [](void *c) { return MockRig::sPoisoned(static_cast<ExtCtx *>(c)->rig); };
        o.pauseSubmits = [](void *c, bool p) { MockRig::sPause(static_cast<ExtCtx *>(c)->rig, p); };
        o.drainSubmits = [](void *c, uint32_t t) { return static_cast<ExtCtx *>(c)->rig->drainRc; (void)t; };
        o.stopTimers = [](void *c, uint32_t) {
            auto *r = static_cast<ExtCtx *>(c)->rig;
            ++r->timerStops;
            r->log.push_back("stop_timers");
            return r->stopTimersOk;
        };
        o.startTimers = [](void *c) {
            auto *r = static_cast<ExtCtx *>(c)->rig;
            ++r->timerStarts;
            r->log.push_back("start_timers");
        };
        o.setIrqEnabled = [](void *c, bool en) {
            auto *r = static_cast<ExtCtx *>(c)->rig;
            if (en) ++r->irqEnables;
            else ++r->irqDisables;
            r->log.push_back(en ? "irq_on" : "irq_off");
        };
        o.releaseOobVotes = [](void *c) {
            auto *r = static_cast<ExtCtx *>(c)->rig;
            ++r->oobReleases;
            r->log.push_back("oob_release");
        };
        o.restoreOobVotes = [](void *c) {
            auto *r = static_cast<ExtCtx *>(c)->rig;
            ++r->oobRestores;
            r->log.push_back("oob_restore");
        };
        o.isGxOn = [](void *c) { return static_cast<ExtCtx *>(c)->rig->gxOn; };
        o.readReg = [](void *c, RegWin w, uint32_t off, uint32_t *out) {
            return MockRig::sReadReg(static_cast<ExtCtx *>(c)->rig, w, off, out);
        };
        o.writeReg = [](void *c, RegWin w, uint32_t off, uint32_t v) {
            return MockRig::sWriteReg(static_cast<ExtCtx *>(c)->rig, w, off, v);
        };
        o.barrier = [](void *c) { MockRig::sBarrier(static_cast<ExtCtx *>(c)->rig); };
        o.hfiPrepareSlumber = [](void *c) { return MockRig::sHfi(static_cast<ExtCtx *>(c)->rig); };
        o.gateClocksAndCollapseCx = [](void *c, bool *col) {
            return MockRig::sGate(static_cast<ExtCtx *>(c)->rig, col);
        };
        o.restoreCxAndClocks = [](void *c) { return MockRig::sRestore(static_cast<ExtCtx *>(c)->rig); };
        o.wakeGmu = [](void *c, uint32_t t) { return MockRig::sWake(static_cast<ExtCtx *>(c)->rig, t); };
        o.coldRestart = [](void *c) {
            auto *r = static_cast<ExtCtx *>(c)->rig;
            r->poisoned = false;
            return MockRig::sColdRestart(r);
        };
        o.captureDiag = [](void *c, HfiDiag *d) { MockRig::sCaptureDiag(static_cast<ExtCtx *>(c)->rig, d); };
        o.setSuspendFailed = [](void *c, bool f) {
            auto *r = static_cast<ExtCtx *>(c)->rig;
            r->suspendFailed = f;
            if (f) ++r->failSets;
            else ++r->failClears;
        };
        o.pendingSubmits = [](void *c) { return static_cast<ExtCtx *>(c)->rig->pendingCount; };
        o.pauseTimersForDrain = sPauseForDrain;
        o.resumeTimersAfterDrain = sResumeAfterDrain;
        return o;
    };

    // Wrap drainSubmits so ordering appears in log.
    auto makeLoggingOps = [&]() {
        Ops o = makeOps();
        o.drainSubmits = [](void *c, uint32_t) -> int {
            auto *r = static_cast<ExtCtx *>(c)->rig;
            ++r->drains;
            r->log.push_back("drain");
            return r->drainRc;
        };
        return o;
    };

    Machine m;
    Config cfg{};
    cfg.enabled = true;
    m.configure(cfg);

    // 1. Normal suspend pauses timers BEFORE drain while keeping IRQ alive until stop_timers.
    assert(m.suspend(makeLoggingOps(), &ext) == ErrorCode::Ok);
    const auto &okLog = rig.log;
    assert(indexOf(okLog, "pause_submits") < indexOf(okLog, "pause_timers_for_drain"));
    assert(indexOf(okLog, "pause_timers_for_drain") < indexOf(okLog, "drain"));
    assert(indexOf(okLog, "drain") < indexOf(okLog, "stop_timers"));
    assert(indexOf(okLog, "stop_timers") < indexOf(okLog, "irq_off"));
    assert(m.resume(makeLoggingOps(), &ext) == ErrorCode::Ok);

    // 2. Drain timeout resumes timers cleanly without cold restart.
    rig.resetLog();
    rig.drainRc = -2;
    drainResumes = 0u;
    rig.coldRestarts = 0u;
    assert(m.suspend(makeLoggingOps(), &ext) == ErrorCode::DrainTimeout);
    assert(m.phase() == Phase::Active);
    assert(drainResumes == 1u && rig.coldRestarts == 0u && !rig.isPaused);
    assert(indexOf(rig.log, "drain") < indexOf(rig.log, "resume_timers_after_drain"));

    // 3. Drain poisoned (-1, becoming poisoned mid-drain) executes full stopTimers -> mask -> disable IRQ -> coldRestart -> restore.
    rig.resetLog();
    rig.drainRc = -1;
    rig.poisoned = false;
    rig.coldRestarts = 0u;
    rig.timerStops = 0u;
    rig.timerStarts = 0u;
    assert(m.suspend(makeLoggingOps(), &ext) == ErrorCode::Poisoned);
    assert(m.phase() == Phase::Active);
    assert(!rig.poisoned && !rig.isPaused && rig.coldRestarts == 1u);
    assert(rig.timerStops == 1u && rig.timerStarts == 1u);
    assert(indexOf(rig.log, "drain") < indexOf(rig.log, "stop_timers"));
    assert(indexOf(rig.log, "stop_timers") < indexOf(rig.log, "rbbm_mask_0"));
    assert(indexOf(rig.log, "rbbm_mask_0") < indexOf(rig.log, "irq_off"));
    assert(indexOf(rig.log, "irq_off") < indexOf(rig.log, "cold_restart"));
    assert(indexOf(rig.log, "cold_restart") < indexOf(rig.log, "rbbm_mask_restore"));
    assert(indexOf(rig.log, "rbbm_mask_restore") < indexOf(rig.log, "irq_on"));
    assert(indexOf(rig.log, "irq_on") < indexOf(rig.log, "start_timers"));

    // 4. Pre-drain isPoisoned()==true also runs full recovery rather than bare failKeepOn.
    rig.resetLog();
    rig.drainRc = 0;
    rig.poisoned = true;
    rig.coldRestarts = 0u;
    assert(m.suspend(makeLoggingOps(), &ext) == ErrorCode::Poisoned);
    assert(m.phase() == Phase::Active && !rig.poisoned && rig.coldRestarts == 1u && !rig.isPaused);

    // 5. Failed coldRestart on Poisoned enters Phase::Failed with ColdRestartFailed.
    rig.resetLog();
    rig.poisoned = true;
    rig.coldRestartRc = -1;
    assert(m.suspend(makeLoggingOps(), &ext) == ErrorCode::ColdRestartFailed);
    assert(m.phase() == Phase::Failed && rig.suspendFailed && !rig.isPaused);
    puts("PASS: W35-A pause-timers-before-drain and poisoned full recovery");
}

static void testNormalOrderAndCxMiscMask() {
    MockRig rig;
    rig.cxMiscMask = 0x80000001u;
    Machine m;
    Config cfg{};
    cfg.enabled = true;
    cfg.cxMiscIntMaskEnabled = true;
    cfg.hasRsccSleep = true;
    cfg.hasGbifHaltAck = true;
    m.configure(cfg);

    bool collapsed = false;
    assert(m.suspend(rig.ops(), &rig, &collapsed) == ErrorCode::Ok);
    assert(collapsed);
    assert(m.phase() == Phase::Suspended);
    assert(m.stats().suspends == 1u && m.stats().cx_collapsed == 1u);
    assert(m.savedCxMiscMask() == 0x80000001u);

    // Exact kOff ordering checks
    const auto &sl = rig.log;
    assert(indexOf(sl, "pause_submits") < indexOf(sl, "drain"));
    assert(indexOf(sl, "drain") < indexOf(sl, "stop_timers"));
    assert(indexOf(sl, "stop_timers") < indexOf(sl, "rbbm_mask_0"));
    assert(indexOf(sl, "rbbm_mask_0") < indexOf(sl, "irq_off"));
    assert(indexOf(sl, "irq_off") < indexOf(sl, "gmu_ctr_off"));
    assert(indexOf(sl, "gmu_ctr_off") < indexOf(sl, "oob_release"));
    assert(indexOf(sl, "oob_release") < indexOf(sl, "hfi_slumber"));
    assert(indexOf(sl, "hfi_slumber") < indexOf(sl, "rscc_sleep"));
    assert(indexOf(sl, "rscc_sleep") < indexOf(sl, "gbif_halt"));
    assert(indexOf(sl, "gbif_halt") < indexOf(sl, "g2h_mask_all"));
    assert(indexOf(sl, "g2h_mask_all") < indexOf(sl, "cxmisc_mask_0"));
    assert(indexOf(sl, "cxmisc_mask_0") < indexOf(sl, "gate_cx_clocks"));

    // Active-high mask checks: GMU/AO masked with 0xffffffff, CX_MISC masked with 0!
    assert(rig.gmu2HostMask == 0xffffffffu);
    assert(rig.aoIrqMask == 0xffffffffu);
    assert(rig.cxMiscMask == 0u);
    assert(rig.cxMiscClears == 1u);
    assert(rig.cxMiscMaskReads >= 2u);  // initial read + flush readback

    // Double-suspend idempotency
    const uint32_t writesBefore = rig.mmioWrites;
    assert(m.suspend(rig.ops(), &rig) == ErrorCode::Ok);
    assert(rig.mmioWrites == writesBefore && m.stats().suspends == 1u);

    // Resume exact reverse ordering
    rig.resetLog();
    bool cold = true;
    assert(m.resume(rig.ops(), &rig, &cold) == ErrorCode::Ok);
    assert(!cold);
    assert(m.phase() == Phase::Active);
    assert(m.stats().resumes == 1u && m.stats().cold_restarts == 0u);
    const auto &rl = rig.log;
    assert(indexOf(rl, "restore_cx_clocks") < indexOf(rl, "wake_gmu"));
    assert(indexOf(rl, "wake_gmu") < indexOf(rl, "cxmisc_mask_restore"));
    assert(indexOf(rl, "cxmisc_mask_restore") < indexOf(rl, "g2h_mask_restore"));
    assert(indexOf(rl, "g2h_mask_restore") < indexOf(rl, "gmu_ctr_on"));
    assert(indexOf(rl, "gmu_ctr_on") < indexOf(rl, "rbbm_mask_restore"));
    assert(indexOf(rl, "rbbm_mask_restore") < indexOf(rl, "irq_on"));
    assert(indexOf(rl, "irq_on") < indexOf(rl, "start_timers"));
    assert(indexOf(rl, "start_timers") < indexOf(rl, "resume_submits"));

    // Restored masks match saved values
    assert(rig.cxMiscMask == 0x80000001u);
    assert(rig.cxMiscClears == 2u);
    assert(rig.gmu2HostMask == ~kGmu2HostCm3FaultMask);
    assert(rig.aoIrqMask == ~kGmuAoFatalMask);
    assert(rig.rbbmMask == kGpuRbbmInt0MaskDefault);

    // Double-resume idempotency
    const uint32_t writesAfter = rig.mmioWrites;
    assert(m.resume(rig.ops(), &rig) == ErrorCode::Ok);
    assert(rig.mmioWrites == writesAfter && m.stats().resumes == 1u);
    puts("PASS: normal kOff->kOn exact order, CX_MISC save/0/restore, and idempotency");
}

static void testCxMiscFallbackBit31AndColdRestart() {
    MockRig rig;
    rig.cxMiscMask = 0u;  // simulate zero initial CX_MISC mask -> wake must restore bit 31!
    rig.wakeRc = -1;      // simulate slumber wake timeout/failure
    Machine m;
    Config cfg{};
    cfg.enabled = true;
    cfg.cxMiscIntMaskEnabled = true;
    m.configure(cfg);

    assert(m.suspend(rig.ops(), &rig) == ErrorCode::Ok);
    assert(m.savedCxMiscMask() == 0u);
    assert(rig.cxMiscMask == 0u);

    bool cold = false;
    assert(m.resume(rig.ops(), &rig, &cold) == ErrorCode::Ok);
    assert(cold);
    assert(m.phase() == Phase::Active);
    assert(m.stats().cold_restarts == 1u);
    assert(rig.coldRestarts == 1u);
    assert(rig.cxMiscMask == kCxMiscIntGpuCcIrq);
    assert(m.stats().resumes == 1u);

    // Now test both wake AND cold restart failing -> phase Failed, submits blocked via setSuspendFailed,
    // while gSuspendPaused IS cleared because CX was already restored (no clientClose deadlock).
    rig.coldRestartRc = -1;
    assert(m.suspend(rig.ops(), &rig) == ErrorCode::Ok);
    assert(rig.isPaused);
    const uint32_t unpausesBefore = rig.unpauses;
    assert(m.resume(rig.ops(), &rig, &cold) == ErrorCode::ColdRestartFailed);
    assert(m.phase() == Phase::Failed);
    assert(m.stats().cold_restarts == 2u);
    assert(m.stats().failures == 1u);
    assert(rig.suspendFailed && rig.failSets == 1u);
    assert(!rig.isPaused && !m.isPaused() && rig.unpauses == unpausesBefore + 1u);
    puts("PASS: CX_MISC bit31 fallback and slumber-wake -> cold-restart fallback");
}

static void testHfiFailureRollback() {
    // Case 1: HFI fails after publish (-1, poisoned) -> wakeGmu fails -> coldRestart -> OOB restore -> gxOn check -> RBBM restore.
    {
        MockRig rig;
        rig.hfiRc = -1;
        rig.wakeRc = -1;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        assert(m.suspend(rig.ops(), &rig) == ErrorCode::HfiFailed);
        assert(m.phase() == Phase::Active);
        assert(m.stats().failures == 1u && m.stats().suspends == 0u);
        assert(m.stats().cold_restarts == 1u);
        assert(rig.wakes == 1u && rig.coldRestarts == 1u);
        assert(rig.oobRestores == 1u && rig.gxChecks == 2u);
        assert(rig.gates == 0u);
        assert(rig.rbbmMask == kGpuRbbmInt0MaskDefault);
        assert(rig.powerCounterEn == 1u);
        assert(rig.irqEnables == 1u);
        assert(rig.timerStarts == 1u);
        assert(rig.unpauses == 1u);
        const auto &l = rig.log;
        const size_t oobIdx = indexOf(l, "oob_restore");
        assert(indexOf(l, "cold_restart") < oobIdx);
        size_t gxAfterOob = l.size();
        for (size_t i = oobIdx + 1; i < l.size(); ++i) {
            if (l[i] == "gx_check") { gxAfterOob = i; break; }
        }
        assert(gxAfterOob < l.size());
        assert(gxAfterOob < indexOf(l, "rbbm_mask_restore"));
    }
    // Case 2: HFI refused before publish (-2, unpoisoned) -> no wake/cold-restart, still restores OOB & checks gxOn.
    {
        MockRig rig;
        rig.hfiRc = -2;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        assert(m.suspend(rig.ops(), &rig) == ErrorCode::HfiFailed);
        assert(m.phase() == Phase::Active);
        assert(rig.wakes == 0u && rig.coldRestarts == 0u);
        assert(rig.oobRestores == 1u && rig.gxChecks == 2u);
        assert(rig.unpauses == 1u);
    }
    // Case 3: GX stays off during rollback -> MUST NOT touch WinGpu registers (SError risk), enters Failed,
    // blocks new submits via setSuspendFailed, keeps timers stopped, and STILL clears gSuspendPaused
    // because CX was NOT collapsed (prevents clientClose 30s WindowServer crash loop).
    {
        MockRig rig;
        rig.hfiRc = -2;
        rig.gxOn = false;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        assert(m.suspend(rig.ops(), &rig) == ErrorCode::ColdRestartFailed);
        assert(m.phase() == Phase::Failed);
        assert(rig.gxChecks == 2u);
        // GX was off for the entire suspend+rollback path: zero WinGpu MMIO writes (no SError risk)!
        assert(rig.gpuMmioWrites == 0u);
        assert(rig.timerStarts == 0u);
        assert(rig.suspendFailed && !rig.isPaused && !m.isPaused() && rig.unpauses == 1u);
    }
    puts("PASS: HFI fail/refuse rollback restores OOB, cold-restarts when poisoned, and checks gxOn");
}

static void testPartialRcgParkRollback() {
    // gateClocksAndCollapseCx fails (e.g. HUB RCG park failed after GMU RCG parked + HFI slumber succeeded)
    // -> must restore clocks, wake GMU (or cold-restart), restore OOB, check gxOn before resuming timers/submits.
    {
        MockRig rig;
        rig.gateRc = -1;
        rig.wakeRc = -1;  // force cold restart fallback
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        assert(m.suspend(rig.ops(), &rig) == ErrorCode::ClockGateFailed);
        assert(m.phase() == Phase::Active);
        assert(rig.hfiCalls == 1u && rig.gates == 1u);
        assert(rig.restores == 1u && rig.wakes == 1u && rig.coldRestarts == 1u);
        assert(rig.oobRestores == 1u && rig.gxChecks == 2u);
        assert(rig.timerStarts == 1u && rig.unpauses == 1u);
        const auto &l = rig.log;
        assert(indexOf(l, "gate_cx_clocks") < indexOf(l, "restore_cx_clocks"));
        assert(indexOf(l, "restore_cx_clocks") < indexOf(l, "wake_gmu"));
        assert(indexOf(l, "wake_gmu") < indexOf(l, "cold_restart"));
        assert(indexOf(l, "cold_restart") < indexOf(l, "oob_restore"));
        assert(indexOf(l, "oob_restore") < indexOf(l, "resume_submits"));
    }
    // If clock restore fails during rollback -> enter Failed and leave submits paused.
    {
        MockRig rig;
        rig.gateRc = -1;
        rig.restoreRc = -1;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        assert(m.suspend(rig.ops(), &rig) == ErrorCode::ColdRestartFailed);
        assert(m.phase() == Phase::Failed);
        assert(rig.restores == 1u && rig.wakes == 0u && rig.unpauses == 0u);
    }
    puts("PASS: partial RCG park failure restores clocks and wakes/cold-restarts GMU before resuming");
}

static void testCxMiscDisabledByDefault() {
    MockRig rig;
    rig.cxMiscMask = 0x80000001u;
    Machine m;
    Config cfg{};
    cfg.enabled = true;
    assert(!cfg.cxMiscIntMaskEnabled);  // default OFF (muyu-gpu-suspend-cxmisc=0)
    m.configure(cfg);

    assert(m.suspend(rig.ops(), &rig) == ErrorCode::Ok);
    assert(m.resume(rig.ops(), &rig) == ErrorCode::Ok);
    assert(rig.cxMiscMaskReads == 0u);
    assert(rig.cxMiscMaskWrites.empty());
    assert(rig.cxMiscClears == 0u);
    assert(rig.cxMiscMask == 0x80000001u);
    puts("PASS: cxMiscIntMaskEnabled=false performs zero CX_MISC reads or writes");
}

struct MockCc {
    uint32_t regs[0xa000 / 4]{};
    uint32_t hwCtrlReads = 0;
    uint32_t cfgGdscrReads = 0;
    bool keepCxOn = false;
    bool keepCxOffOnWake = false;
    bool requireRootEnForUpdate = false;
    bool rcgUpdateStuck = false;
    bool hwCtrlStuckZeroOnWake = false;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
};

static int ccRead(void *c, unsigned, uint32_t off, uint32_t *out) {
    auto *m = static_cast<MockCc *>(c);
    if (off == GPB_CC_CX_GDS_HW_CTRL) {
        ++m->hwCtrlReads;
        if (m->keepCxOn) *out = GPB_GDSC_PWR_ON;
        else if (m->keepCxOffOnWake || m->hwCtrlStuckZeroOnWake) *out = 0u;
        else *out = m->regs[off / 4u];
        return 0;
    }
    if (off == kGpbCcCxCfgGdscr) {
        ++m->cfgGdscrReads;
        if (m->keepCxOn) *out = kGpbGdscPowerUpComplete;
        else if (m->keepCxOffOnWake) *out = 0u;
        else *out = m->regs[off / 4u];
        return 0;
    }
    if (off == GPB_CC_GMU_RCGR || off == GPB_CC_HUB_RCGR) {
        uint32_t v = m->regs[off / 4u];
        // Hardware clears ROOT_OFF only while ROOT_EN is asserted; UPDATE latches only when ROOT_EN=1 (unless stuck).
        if (v & GPB_RCG_ROOT_EN) v &= ~GPB_RCG_ROOT_OFF;
        else v |= GPB_RCG_ROOT_OFF;
        if (!m->rcgUpdateStuck && (!m->requireRootEnForUpdate || (v & GPB_RCG_ROOT_EN))) {
            v &= ~GPB_RCG_UPDATE;
        }
        *out = v;
        return 0;
    }
    *out = m->regs[off / 4u];
    return 0;
}
static int ccWrite(void *c, unsigned, uint32_t off, uint32_t v) {
    auto *m = static_cast<MockCc *>(c);
    m->writes.push_back({off, v});
    m->regs[off / 4u] = v;
    if (off == GPB_CC_CX_GDSCR && !m->keepCxOn && !m->keepCxOffOnWake) {
        if (!m->hwCtrlStuckZeroOnWake) {
            m->regs[GPB_CC_CX_GDS_HW_CTRL / 4u] = (v & GPB_GDSC_SW_COLLAPSE) ? 0u : GPB_GDSC_PWR_ON;
        }
        m->regs[kGpbCcCxCfgGdscr / 4u] = (v & GPB_GDSC_SW_COLLAPSE) ? 0u : kGpbGdscPowerUpComplete;
    }
    return 0;
}

static void testRcgParkAndGdscHelpers() {
    MockCc cc{};
    cc.requireRootEnForUpdate = true;
    cc.regs[GPB_CC_GMU_RCGR / 4u] = GPB_RCG_ROOT_OFF;
    cc.regs[(GPB_CC_GMU_RCGR + 4u) / 4u] = (3u << 8) | 3u;
    cc.regs[GPB_CC_CX_GDSCR / 4u] = GPB_GDSC_PWR_ON;
    cc.regs[GPB_CC_CX_GDS_HW_CTRL / 4u] = GPB_GDSC_PWR_ON;
    cc.regs[kGpbCcCxCfgGdscr / 4u] = kGpbGdscPowerUpComplete;
    gpb_io io{&cc, ccRead, ccWrite, nullptr};

    // parkRcgOnXo MUST assert GPB_RCG_ROOT_EN before writing CFG and UPDATE, then clear ROOT_EN cleanly.
    assert(parkRcgOnXo(&io, GPB_CC_GMU_RCGR) == 0);
    assert(cc.writes.size() == 4u);
    assert(cc.writes[0].first == GPB_CC_GMU_RCGR && (cc.writes[0].second & GPB_RCG_ROOT_EN) != 0u);
    assert(cc.writes[1].first == GPB_CC_GMU_RCGR + 4u && (cc.writes[1].second & kRcgXoClearMask) == 0u);
    assert(cc.writes[2].first == GPB_CC_GMU_RCGR &&
           (cc.writes[2].second & (GPB_RCG_ROOT_EN | GPB_RCG_UPDATE)) == (GPB_RCG_ROOT_EN | GPB_RCG_UPDATE));
    assert(cc.writes[3].first == GPB_CC_GMU_RCGR && (cc.writes[3].second & GPB_RCG_ROOT_EN) == 0u);
    assert((cc.regs[(GPB_CC_GMU_RCGR + 4u) / 4u] & kRcgXoClearMask) == 0u);
    assert((cc.regs[GPB_CC_GMU_RCGR / 4u] & GPB_RCG_ROOT_EN) == 0u);

    // Even when UPDATE times out, ROOT_EN MUST be cleared before returning.
    cc.writes.clear();
    cc.rcgUpdateStuck = true;
    unsigned polls = 0u;
    assert(parkRcgOnXo(&io, GPB_CC_GMU_RCGR, &polls) == 1 && polls == 500u);
    assert((cc.regs[GPB_CC_GMU_RCGR / 4u] & GPB_RCG_ROOT_EN) == 0u);
    cc.rcgUpdateStuck = false;

    bool collapsed = false;
    assert(collapseCxGdsc(&io, &collapsed) == 0 && collapsed);
    assert((cc.regs[GPB_CC_CX_GDSCR / 4u] & GPB_GDSC_SW_COLLAPSE) != 0u);

    // restoreCxGdsc MUST poll CFG_GDSCR (0x9090) bit 16 (POWER_UP_COMPLETE), succeeding even if
    // GPB_CC_CX_GDS_HW_CTRL bit 31 (PWR_ON) remains 0.
    cc.hwCtrlStuckZeroOnWake = true;
    cc.regs[GPB_CC_CX_GDS_HW_CTRL / 4u] = 0u;
    cc.regs[GPB_CC_CX_GDSCR / 4u] &= ~GPB_GDSC_PWR_ON;
    cc.cfgGdscrReads = 0u;
    const uint32_t hwReadsBefore = cc.hwCtrlReads;
    assert(restoreCxGdsc(&io) == 0);
    assert(cc.cfgGdscrReads >= 1u && cc.hwCtrlReads == hwReadsBefore);
    assert((cc.regs[GPB_CC_CX_GDSCR / 4u] & GPB_GDSC_SW_COLLAPSE) == 0u);
    assert((cc.regs[GPB_CC_CX_GDSCR / 4u] & (GPB_GDSC_RETAIN_MEM | GPB_GDSC_RETAIN_PERIPH | GPB_GDSC_RETAIN_FF)) ==
           (GPB_GDSC_RETAIN_MEM | GPB_GDSC_RETAIN_PERIPH | GPB_GDSC_RETAIN_FF));
    cc.hwCtrlStuckZeroOnWake = false;

    // Conversely, if CFG_GDSCR bit 16 stays 0 even when GDS_HW_CTRL bit 31 is 1, restoreCxGdsc MUST time out.
    cc.keepCxOffOnWake = true;
    cc.regs[GPB_CC_CX_GDS_HW_CTRL / 4u] = GPB_GDSC_PWR_ON;
    cc.regs[kGpbCcCxCfgGdscr / 4u] = 0u;
    assert(restoreCxGdsc(&io) == 1);
    cc.keepCxOffOnWake = false;

    // Another voter keeps CX on
    cc.keepCxOn = true;
    cc.regs[GPB_CC_CX_GDSCR / 4u] = GPB_GDSC_PWR_ON;
    assert(collapseCxGdsc(&io, &collapsed) == 0 && !collapsed);
    puts("PASS: RCG XO park (ROOT_EN) and CX GDSC collapse/restore (CFG_GDSCR bit 16) helpers");
}

static void testTelemetryFormatting() {
    char buf[512] = {};
    int n = Machine::formatSuspendLine(buf, sizeof buf, ErrorCode::Ok, Phase::Active, Phase::Suspended,
                                       12u, "ok", true, 0x80000001u, true);
    assert(n > 0 && n < 220);
    n = Machine::formatResumeLine(buf, sizeof buf, ErrorCode::Ok, Phase::Suspended, Phase::Active,
                                  18u, true, 0x80000000u);
    assert(n > 0 && n < 220);
    Stats s{};
    s.enabled = 1; s.state = 0; s.suspends = 5; s.resumes = 5; s.cold_restarts = 1;
    s.cx_collapsed = 4; s.cx_mask_saved = 0x80000000u; s.last_ms = 18;
    s.hfi_st = 7; s.hfi_err = 0xdeadu; s.busy_reason = BusyPhaseFailed; s.fail_stage = FailHfi;
    s.first_err = static_cast<int32_t>(ErrorCode::ColdRestartFailed);
    s.first_fail_stage = FailColdRestart;
    s.first_busy_reason = BusyDrainPending;
    n = Machine::formatStatsLine(buf, sizeof buf, s);
    assert(n > 0 && n < 400);
    assert(strstr(buf, "sus=5") && strstr(buf, "res=5") && strstr(buf, "cold=1"));
    assert(strstr(buf, "hst=7") && strstr(buf, "herr=0xdead") && strstr(buf, "br=3") && strstr(buf, "fs=4"));
    assert(strstr(buf, "ferr=15") && strstr(buf, "ffs=10") && strstr(buf, "fbr=4"));
    puts("PASS: telemetry lines fit < 220 B and stats line includes all counters & HFI/Busy diag");
}

static void testPauseGuardAndBusyPhasePreservation() {
    // Regression for Wave C Stage 3:
    // 1. HfiFailed + coldRestart failure transitions to Phase::Failed, clears gSuspendPaused (CX is ON!),
    //    and blocks new submits via setSuspendFailed(true).
    // 2. Subsequent suspend() hits Busy: MUST preserve Phase::Failed (never corrupt back to Active!),
    //    preserve last_ms, record busy_reason=BusyPhaseFailed & busy_detail=ColdRestartFailed, and
    //    ensure gSuspendPaused remains cleared.
    MockRig rig;
    rig.hfiRc = -1;
    rig.wakeRc = -1;
    rig.coldRestartRc = -1;
    rig.diag.hfi_st = 7;
    rig.diag.hfi_err = 0x1234u;
    rig.diag.hfi_q0_rw = 0x00040004u;
    rig.diag.hfi_q1_rw = 0x00000004u;
    rig.diag.gx_status = 0x3u;
    rig.diag.oob_ifpc = 0x5u;
    Machine m;
    Config cfg{};
    cfg.enabled = true;
    m.configure(cfg);

    assert(m.suspend(rig.ops(), &rig) == ErrorCode::ColdRestartFailed);
    assert(m.phase() == Phase::Failed);
    assert(!rig.isPaused && !m.isPaused());
    assert(rig.unpauses == 1u && rig.suspendFailed);
    assert(m.stats().hfi_st == 7 && m.stats().hfi_err == 0x1234u);
    assert(m.stats().hfi_q0_rw == 0x00040004u && m.stats().hfi_q1_rw == 0x00000004u);
    assert(m.stats().gx_status == 0x3u && m.stats().oob_ifpc == 0x5u);
    assert(m.stats().fail_stage == FailColdRestart && m.stats().pause_stuck == 0u);
    assert(m.stats().first_err == static_cast<int32_t>(ErrorCode::ColdRestartFailed));
    assert(m.stats().first_fail_stage == FailColdRestart);
    const uint32_t firstMs = m.stats().last_ms;

    // Second suspend attempt returns Busy while keeping Phase::Failed and cleared pause flag.
    rig.diag.hfi_pending = 0xdeadbeefu;  // MUST NOT overwrite original failure diag snapshot
    assert(m.suspend(rig.ops(), &rig) == ErrorCode::Busy);
    assert(m.phase() == Phase::Failed);
    assert(m.stats().failures == 2u);
    assert(m.stats().last_err == static_cast<int32_t>(ErrorCode::Busy));
    assert(m.stats().busy_reason == BusyPhaseFailed);
    assert(m.stats().busy_detail == static_cast<uint32_t>(ErrorCode::ColdRestartFailed));
    assert(m.stats().first_err == static_cast<int32_t>(ErrorCode::ColdRestartFailed));
    assert(m.stats().first_fail_stage == FailColdRestart);
    assert(m.stats().hfi_pending == 0u);
    assert(m.stats().last_ms == firstMs);
    assert(!rig.isPaused && !m.isPaused() && rig.unpauses == 2u);

    // Drain timeout records BusyDrainPending + pending count and releases pause.
    MockRig rig2;
    rig2.drainRc = -2;
    rig2.pendingCount = 5u;
    Machine m2;
    m2.configure(cfg);
    assert(m2.suspend(rig2.ops(), &rig2) == ErrorCode::DrainTimeout);
    assert(!rig2.isPaused && !m2.isPaused());
    assert(m2.stats().busy_reason == BusyDrainPending && m2.stats().busy_detail == 5u);
    assert(m2.stats().fail_stage == FailDrain);

    // Resume on Phase::Failed keeps Phase::Failed and releases pause when !cxPowerDown.
    assert(m.resume(rig.ops(), &rig) == ErrorCode::Busy);
    assert(m.phase() == Phase::Failed);
    assert(!rig.isPaused && !m.isPaused());

    // Resume where restoreCxAndClocks fails sets cxPowerDown=true and keeps pause set.
    MockRig rig3;
    rig3.cxWillCollapse = false;
    rig3.restoreRc = -1;
    Machine m3;
    m3.configure(cfg);
    assert(m3.suspend(rig3.ops(), &rig3) == ErrorCode::Ok);
    assert(m3.resume(rig3.ops(), &rig3) == ErrorCode::CxPowerFailed);
    assert(m3.phase() == Phase::Failed && m3.isCxPowerDown() && m3.isPaused() && rig3.isPaused);
    puts("PASS: PauseGuard clears gSuspendPaused on HfiFailed/Phase::Failed/Busy/DrainTimeout and preserves Phase::Failed");
}

}  // namespace

static void testWinGpuGuardedByGxAndOob() {
    struct GxRig : MockRig {
        bool acquireOk = true;
        uint32_t acquires = 0;
        uint32_t releases = 0;
        static bool sAcq(void *c) {
            auto *r = static_cast<GxRig *>(c);
            ++r->acquires;
            if (r->acquireOk) r->log.push_back("gx_acquire");
            return r->acquireOk;
        }
        static void sRel(void *c) {
            auto *r = static_cast<GxRig *>(c);
            ++r->releases;
            r->log.push_back("gx_release");
        }
        Ops gxOps() const {
            Ops o = ops();
            o.acquireGx = sAcq;
            o.releaseGx = sRel;
            return o;
        }
    };

    // 1. suspend() with acquireGx failing MUST NOT touch WinGpu MMIO and rolls back cleanly.
    {
        GxRig rig;
        rig.acquireOk = false;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);
        assert(m.suspend(rig.gxOps(), &rig) == ErrorCode::OobFailed);
        assert(m.phase() == Phase::Active);
        assert(rig.gpuMmioWrites == 0u);
        assert(rig.acquires == 1u && rig.releases == 0u);
        assert(rig.timerStarts == 1u && rig.unpauses == 1u);
    }

    // 2. suspend() with isGxOn=false (without acquireGx) skips WinGpu MMIO safely (zero SError).
    {
        GxRig rig;
        rig.gxOn = false;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);
        assert(m.suspend(rig.ops(), &rig) == ErrorCode::Ok);
        assert(rig.gpuMmioWrites == 0u);
        assert(rig.gxChecks == 1u);
        // resume() with isGxOn=false MUST NOT touch WinGpu MMIO and fails cleanly.
        assert(m.resume(rig.ops(), &rig) == ErrorCode::WakeFailed);
        assert(m.phase() == Phase::Failed);
        assert(rig.gpuMmioWrites == 0u);
        assert(rig.gxChecks == 2u);
    }

    // 3. Normal suspend + resume wraps WinGpu RBBM accesses in acquireGx/releaseGx.
    {
        GxRig rig;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);
        assert(m.suspend(rig.gxOps(), &rig) == ErrorCode::Ok);
        assert(rig.acquires == 1u && rig.releases == 1u);
        assert(rig.gpuMmioWrites == 2u);
        assert(m.resume(rig.gxOps(), &rig) == ErrorCode::Ok);
        assert(rig.acquires == 2u && rig.releases == 2u);
        assert(rig.gpuMmioWrites == 4u);
    }
    puts("PASS: WinGpu RBBM accesses guarded by acquireGx/releaseGx and isGxOn on suspend & resume");
}

static void testRestoreCxGdscClearsSwCollapseUnconditionally() {
    MockCc cc{};
    // Simulate another voter keeping CX powered ON (PWR_ON=1) while our SW_COLLAPSE bit is still set.
    cc.keepCxOn = true;
    cc.regs[GPB_CC_CX_GDSCR / 4u] = GPB_GDSC_PWR_ON | GPB_GDSC_SW_COLLAPSE;
    cc.regs[GPB_CC_CX_GDS_HW_CTRL / 4u] = GPB_GDSC_PWR_ON;
    cc.regs[kGpbCcCxCfgGdscr / 4u] = kGpbGdscPowerUpComplete;
    gpb_io io{&cc, ccRead, ccWrite, nullptr};

    assert(restoreCxGdsc(&io) == 0);
    // MUST have cleared SW_COLLAPSE unconditionally even though PWR_ON was already 1!
    assert((cc.regs[GPB_CC_CX_GDSCR / 4u] & GPB_GDSC_SW_COLLAPSE) == 0u);
    assert((cc.regs[GPB_CC_CX_GDSCR / 4u] & GPB_GDSC_PWR_ON) != 0u);
    puts("PASS: restoreCxGdsc clears GPB_GDSC_SW_COLLAPSE unconditionally even when gdsc_on=1");
}

static void testColdRestartPrereqsHandlesLatchedHfiBit0() {
    struct PrereqRig {
        uint32_t reset = 0u;
        uint32_t tcm = 1u;
        uint32_t rsccBusy = 0u;
        uint32_t hfi = 0x1u;  // latched HFI_READY=1 when CX did NOT collapse
        uint32_t hfiClears = 0u;
        bool hfiStuck = false;
        static int sRd(void *c, RegWin win, uint32_t off, uint32_t *out) {
            auto *r = static_cast<PrereqRig *>(c);
            if (win == WinGmu && off == gmuRegByte(kGmuRegCm3SysReset)) *out = r->reset;
            else if (win == WinCxMisc && off == kCxMiscRegTcmRetCntl * 4u) *out = r->tcm;
            else if (win == WinRscc && off == kRsccRegSeqBusyDrv0 * 4u) *out = r->rsccBusy;
            else if (win == WinGmu && off == gmuRegByte(kGmuRegHfiCtrlStatus)) *out = r->hfi;
            else *out = 0u;
            return 0;
        }
        static int sWr(void *c, RegWin win, uint32_t off, uint32_t val) {
            auto *r = static_cast<PrereqRig *>(c);
            if (win == WinGmu && off == gmuRegByte(kGmuRegCm3SysReset)) r->reset = val;
            else if (win == WinCxMisc && off == kCxMiscRegTcmRetCntl * 4u) r->tcm = val;
            else if (win == WinGmu && off == gmuRegByte(kGmuRegHfiCtrlStatus)) {
                ++r->hfiClears;
                if (!r->hfiStuck) r->hfi = val;
            }
            return 0;
        }
        static void sBar(void *) {}
    };

    PrereqRig ok{};
    Ops ops{};
    ops.readReg = PrereqRig::sRd;
    ops.writeReg = PrereqRig::sWr;
    ops.barrier = PrereqRig::sBar;
    uint32_t rst = 0, tcm = 1, rscc = 1, hfi = 1;
    assert(prepareColdRestartPrereqs(ops, &ok, 500u, &rst, &tcm, &rscc, &hfi));
    assert(ok.hfiClears >= 1u && rst == 1u && tcm == 0u && rscc == 0u && (hfi & 1u) == 0u);

    PrereqRig stuck{};
    stuck.hfiStuck = true;
    assert(!prepareColdRestartPrereqs(ops, &stuck, 300u, &rst, &tcm, &rscc, &hfi));
    assert((hfi & 1u) == 1u);

    // Simulate SM8635 read-only HFI_CTRL_STATUS[0] that clears ONLY when HFI_CTRL_INIT (0x1f986) is cleared.
    struct RoStatusRig {
        uint32_t reset = 0u;
        uint32_t tcm = 1u;
        uint32_t rsccBusy = 0u;
        uint32_t hfiStatus = 0x1u;
        uint32_t hfiInit = 0x1u;
        uint32_t keepalive = 1u;
        uint32_t pwrCtr = 1u;
        static int sRd(void *c, RegWin win, uint32_t off, uint32_t *out) {
            auto *r = static_cast<RoStatusRig *>(c);
            if (win == WinGmu && off == gmuRegByte(kGmuRegCm3SysReset)) *out = r->reset;
            else if (win == WinCxMisc && off == kCxMiscRegTcmRetCntl * 4u) *out = r->tcm;
            else if (win == WinRscc && off == kRsccRegSeqBusyDrv0 * 4u) *out = r->rsccBusy;
            else if (win == WinGmu && off == gmuRegByte(kGmuRegHfiCtrlStatus)) *out = r->hfiStatus;
            else if (win == WinGmu && off == gmuRegByte(kGmuRegHfiCtrlInit)) *out = r->hfiInit;
            else *out = 0u;
            return 0;
        }
        static int sWr(void *c, RegWin win, uint32_t off, uint32_t val) {
            auto *r = static_cast<RoStatusRig *>(c);
            if (win == WinGmu && off == gmuRegByte(kGmuRegCm3SysReset)) r->reset = val;
            else if (win == WinCxMisc && off == kCxMiscRegTcmRetCntl * 4u) r->tcm = val;
            else if (win == WinGmu && off == gmuRegByte(kGmuRegKeepalive)) r->keepalive = val;
            else if (win == WinGmu && off == gmuRegByte(kGmuRegPowerCounterEnable)) r->pwrCtr = val;
            else if (win == WinGmu && off == gmuRegByte(kGmuRegHfiCtrlInit)) {
                r->hfiInit = val;
                if (val == 0u) r->hfiStatus = 0u;
            }
            // Writes to kGmuRegHfiCtrlStatus are intentionally ignored (read-only status).
            return 0;
        }
        static void sBar(void *) {}
    } ro{};
    Ops roOps{};
    roOps.readReg = RoStatusRig::sRd;
    roOps.writeReg = RoStatusRig::sWr;
    roOps.barrier = RoStatusRig::sBar;
    assert(prepareColdRestartPrereqs(roOps, &ro, 500u, &rst, &tcm, &rscc, &hfi));
    assert(ro.hfiInit == 0u && ro.keepalive == 0u && ro.pwrCtr == 0u && ro.reset == 1u && ro.tcm == 0u);
    assert((hfi & 1u) == 0u);
    puts("PASS: prepareColdRestartPrereqs clears HFI_CTRL_INIT/keepalive/pwrCtr and read-only HFI_CTRL_STATUS[0]");
}

static void testZ35bColdRestartDiagPostRecoveryAndTransientStop() {
    struct RecRig : MockRig {
        std::vector<bool> postRecCalls;
        bool flipGxOffOnColdRestart = false;
        static int sColdFlip(void *c) {
            auto *r = static_cast<RecRig *>(c);
            ++r->coldRestarts;
            r->log.push_back("cold_restart");
            if (r->coldRestartRc == 0) {
                r->poisoned = false;
                if (r->flipGxOffOnColdRestart) r->gxOn = false;
            }
            return r->coldRestartRc;
        }
        static void sPostRec(void *c, bool ok) {
            auto *r = static_cast<RecRig *>(c);
            r->postRecCalls.push_back(ok);
            r->log.push_back(ok ? "post_rec_ok" : "post_rec_fail");
        }
        Ops recOps() const {
            Ops o = ops();
            o.coldRestart = sColdFlip;
            o.postRecovery = sPostRec;
            return o;
        }
    };

    Config cfg{};
    cfg.enabled = true;

    // 1. Transient stopTimers timeout inside recoverFromPoisoned stays Phase::Active (NEVER st=4!).
    {
        RecRig rig;
        rig.poisoned = true;
        rig.stopTimersOk = false;
        rig.diag.oob_ifpc = 0x5u;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.recOps(), &rig) == ErrorCode::TimerTimeout);
        assert(m.phase() == Phase::Active);
        assert(m.stats().fail_stage == FailTimers);
        assert(m.stats().cold_restarts == 0u && rig.coldRestarts == 0u);
        assert(m.stats().first_err == static_cast<int32_t>(ErrorCode::TimerTimeout));
        assert(m.stats().first_fail_stage == FailTimers);
        assert(rig.timerStarts == 1u && !rig.isPaused && !rig.suspendFailed);
        assert(rig.postRecCalls.empty());
    }

    // 2. Poisoned recovery must NOT call releaseOobVotes() before coldRestart() (avoids
    //    HOST2GMU_INTR_SET 1<<29/1<<31 latching cm3=0x8000 on CM3 cold boot) and fires
    //    postRecovery(true) strictly AFTER gxReady/rbbm_mask_restore is confirmed.
    {
        RecRig rig;
        rig.drainRc = -1;
        rig.diag.oob_ifpc = 0x5u;
        rig.diag.hfi_poisoned = 1u;
        rig.diag.hfi_pending = 0x60020eu;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.recOps(), &rig) == ErrorCode::Poisoned);
        assert(m.phase() == Phase::Active);
        assert(rig.postRecCalls.size() == 1u && rig.postRecCalls[0] == true);
        assert(rig.oobReleases == 0u);
        for (const auto &step : rig.log) assert(step != "oob_release");
        assert(indexOf(rig.log, "rbbm_mask_restore") < indexOf(rig.log, "post_rec_ok"));
        assert(indexOf(rig.log, "post_rec_ok") < indexOf(rig.log, "start_timers"));
    }

    // 3. coldRestart succeeds (returns 0) BUT gxReady==false afterwards: postRecovery(false) MUST fire
    //    (NEVER postRecovery(true)!), and first_err preserves ColdRestartFailed across 200+ Busy sleeps.
    {
        RecRig rig;
        rig.drainRc = -1;
        rig.diag.oob_ifpc = 0x5u;
        rig.diag.hfi_poisoned = 1u;
        rig.diag.hfi_pending = 0x60020eu;
        rig.flipGxOffOnColdRestart = true;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.recOps(), &rig) == ErrorCode::ColdRestartFailed);
        assert(m.phase() == Phase::Failed);
        assert(rig.postRecCalls.size() == 1u && rig.postRecCalls[0] == false);
        assert(m.stats().first_err == static_cast<int32_t>(ErrorCode::ColdRestartFailed));
        assert(m.stats().first_fail_stage == FailColdRestart);
        assert(m.stats().hfi_pending == 0x60020eu && m.stats().oob_ifpc == 0x5u);

        // Simulate 215 subsequent Busy sleeps (Sample 2: fail=216, err=6, br=3, bd=6).
        rig.diag.hfi_pending = 0u;
        rig.diag.oob_ifpc = 0u;
        assert(m.resume(rig.recOps(), &rig) == ErrorCode::Busy);
        for (int i = 0; i < 215; ++i) {
            assert(m.suspend(rig.recOps(), &rig) == ErrorCode::Busy);
        }
        assert(m.stats().failures == 216u);
        assert(m.stats().last_err == static_cast<int32_t>(ErrorCode::Busy));
        assert(m.stats().busy_reason == BusyPhaseFailed);
        assert(m.stats().busy_detail == static_cast<uint32_t>(ErrorCode::Busy));
        assert(m.stats().first_err == static_cast<int32_t>(ErrorCode::ColdRestartFailed));
        assert(m.stats().first_fail_stage == FailColdRestart);
        assert(m.stats().hfi_pending == 0x60020eu && m.stats().oob_ifpc == 0x5u);
    }

    // 4. resume() coldRestart succeeds (returns 0) BUT gxReady==false afterwards: postRecovery(false) fires.
    {
        RecRig rig;
        rig.wakeRc = -1;
        rig.flipGxOffOnColdRestart = true;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.recOps(), &rig) == ErrorCode::Ok);
        assert(m.resume(rig.recOps(), &rig) == ErrorCode::WakeFailed);
        assert(m.phase() == Phase::Failed);
        assert(rig.postRecCalls.size() == 1u && rig.postRecCalls[0] == false);
        assert(m.stats().first_err == static_cast<int32_t>(ErrorCode::WakeFailed));
        assert(m.stats().first_fail_stage == FailPostWakeGx);
    }

    // 5. rollbackBeforeCxGate() coldRestart succeeds BUT gxReady==false afterwards: postRecovery(false) fires.
    {
        RecRig rig;
        rig.hfiRc = -1;
        rig.wakeRc = -1;
        rig.flipGxOffOnColdRestart = true;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.recOps(), &rig) == ErrorCode::ColdRestartFailed);
        assert(m.phase() == Phase::Failed);
        assert(rig.postRecCalls.size() == 1u && rig.postRecCalls[0] == false);
    }
    puts("PASS: Z35-B cold-restart OOB release, postRecovery gated on gxReady, transient abort, and first_err preservation");
}

static void testKeepaliveRefcountRace() {
    struct KaRig {
        uint32_t keepalive = 0u;
        uint32_t writes1 = 0u;
        uint32_t writes0 = 0u;
        uint32_t fenceVal = 0u;
        static int sRd(void *c, uint32_t dword, uint32_t *out) {
            auto *r = static_cast<KaRig *>(c);
            if (dword == muyu_gpu_ifpc::kGmuRegAoAhbFenceCtrl) *out = r->fenceVal;
            else *out = r->keepalive;
            return 0;
        }
        static int sWr(void *c, uint32_t dword, uint32_t val) {
            auto *r = static_cast<KaRig *>(c);
            if (dword == muyu_gpu_ifpc::kGmuRegKeepalive) {
                r->keepalive = val;
                if (val) ++r->writes1;
                else ++r->writes0;
            }
            return 0;
        }
        static void sBar(void *) {}
        static void sDelay(void *, uint32_t) {}
    };

    KaRig rig{};
    muyu_gpu_ifpc::Ops ops{KaRig::sRd, KaRig::sWr, KaRig::sBar, KaRig::sDelay};
    muyu_gpu_ifpc::KeepaliveRef ref{};

    // Concurrent gpuIrq + logFaultIrq overlap: keepalive must stay 1 until BOTH exit.
    assert(ref.enter(&ops, &rig) == 0);
    assert(ref.count() == 1u && rig.keepalive == 1u && rig.writes1 == 1u && rig.writes0 == 0u);
    assert(ref.enter(&ops, &rig) == 0);
    assert(ref.count() == 2u && rig.keepalive == 1u && rig.writes1 == 1u && rig.writes0 == 0u);
    assert(ref.exit(&ops, &rig) == 0);
    assert(ref.count() == 1u && rig.keepalive == 1u && rig.writes0 == 0u);
    assert(ref.exit(&ops, &rig) == 0);
    assert(ref.count() == 0u && rig.keepalive == 0u && rig.writes0 == 1u);

    // Fence timeout on 0->1 rolls back keepalive=0 and keeps count=0.
    rig.fenceVal = 1u;
    assert(ref.enter(&ops, &rig, 3u) != 0);
    assert(ref.count() == 0u && rig.keepalive == 0u);

    // Quiesced reset clears keepalive & refcount.
    assert(ref.reset(&ops, &rig) == 0);
    assert(ref.count() == 0u && rig.keepalive == 0u);
    puts("PASS: KeepaliveRef prevents premature kGmuRegKeepalive (0x1f8c3) drop on overlap");
}

static void testGpbGmuClocksOnSmmuVoteClk() {
    struct ClockRig {
        uint32_t gccVote = 0u;
        uint32_t gccGpu[0x200 / 4]{};
        uint32_t gpucc[0xa000 / 4]{};
        unsigned smmuPollCount = 0u;
        unsigned smmuClrAfterPolls = 3u;
        bool smmuStuckOff = false;
        bool smmuWriteSeen = false;
        static int sRd(void *c, unsigned win, uint32_t off, uint32_t *out) {
            auto *r = static_cast<ClockRig *>(c);
            if (win == GPB_WIN_GCC_VOTE) {
                *out = r->gccVote;
                return 0;
            }
            if (win == GPB_WIN_GCC_GPU) {
                *out = (off < sizeof r->gccGpu) ? r->gccGpu[off / 4u] : 0u;
                return 0;
            }
            if (win == GPB_WIN_GPUCC) {
                if (off == GPB_CC_SMMU_VOTE_CLK) {
                    uint32_t v = r->gpucc[off / 4u];
                    if ((v & GPB_CBCR_ENABLE) && !r->smmuStuckOff) {
                        if (++r->smmuPollCount >= r->smmuClrAfterPolls) {
                            v &= ~GPB_CBCR_CLK_OFF;
                            r->gpucc[off / 4u] = v;
                        }
                    }
                    *out = v;
                    return 0;
                }
                if (off == GPB_CC_CX_GMU_CLK) {
                    uint32_t v = r->gpucc[off / 4u];
                    if (v & GPB_CBCR_ENABLE) v &= ~GPB_CBCR_CLK_OFF;
                    *out = v;
                    return 0;
                }
                if (off == GPB_CC_PLL1 + GPB_PLL_MODE) {
                    uint32_t v = r->gpucc[off / 4u];
                    if (r->gpucc[(GPB_CC_PLL1 + GPB_PLL_OPMODE) / 4u] & GPB_PLL_RUN) v |= GPB_PLL_LOCK_DET;
                    *out = v;
                    return 0;
                }
                if (off == GPB_CC_HUB_RCGR || off == GPB_CC_GMU_RCGR) {
                    *out = r->gpucc[off / 4u] & ~(GPB_RCG_ROOT_OFF | GPB_RCG_UPDATE);
                    return 0;
                }
                *out = (off < sizeof r->gpucc) ? r->gpucc[off / 4u] : 0u;
                return 0;
            }
            return -1;
        }
        static int sWr(void *c, unsigned win, uint32_t off, uint32_t val) {
            auto *r = static_cast<ClockRig *>(c);
            if (win == GPB_WIN_GCC_VOTE) {
                r->gccVote = val;
                return 0;
            }
            if (win == GPB_WIN_GCC_GPU && off < sizeof r->gccGpu) {
                r->gccGpu[off / 4u] = val;
                return 0;
            }
            if (win == GPB_WIN_GPUCC && off < sizeof r->gpucc) {
                if (off == GPB_CC_SMMU_VOTE_CLK && (val & GPB_CBCR_ENABLE)) r->smmuWriteSeen = true;
                r->gpucc[off / 4u] = val;
                return 0;
            }
            return -1;
        }
    };

    // Case 1: CX collapsed -> GPB_CC_SMMU_VOTE_CLK disabled with CLK_OFF=1; clears after 3 polls.
    {
        ClockRig rig{};
        rig.gpucc[GPB_CC_CX_GDSCR / 4u] = GPB_GDSC_PWR_ON;
        rig.gpucc[GPB_CC_SMMU_VOTE_CLK / 4u] = GPB_CBCR_CLK_OFF;
        rig.gpucc[GPB_CC_CX_GMU_CLK / 4u] = GPB_CBCR_CLK_OFF;
        gpb_io io{&rig, ClockRig::sRd, ClockRig::sWr, nullptr};
        gpb_result r{};
        r.cc = GPB_DONE;
        r.cfg_ahb_after = GPB_CBCR_ENABLE;
        r.cx_gdscr = GPB_GDSC_PWR_ON;
        gpb_gmu_clocks k{};
        gpb_read_gmu_clocks(&io, &r, &k);
        gpb_gmu_clock_on o{};
        gpb_gmu_clocks_on(&io, &r, &k, &o);
        assert(o.step == 7u && o.failed == 0);
        assert(rig.smmuWriteSeen);
        assert(gpb_clock_on(o.cc_smmu) && (o.cc_smmu & GPB_CBCR_ENABLE));
        assert(gpb_clock_on(o.cx_gmu) && (o.cx_gmu & GPB_CBCR_ENABLE));
        assert(rig.smmuPollCount >= 3u);
        assert((rig.gccVote & GPB_GPLL0_VOTES) == GPB_GPLL0_VOTES);
    }

    // Case 2: GPB_CC_SMMU_VOTE_CLK stays CLK_OFF=1 -> step 6 times out with failed==1.
    {
        ClockRig rig{};
        rig.smmuStuckOff = true;
        rig.gpucc[GPB_CC_CX_GDSCR / 4u] = GPB_GDSC_PWR_ON;
        rig.gpucc[GPB_CC_SMMU_VOTE_CLK / 4u] = GPB_CBCR_CLK_OFF;
        rig.gpucc[GPB_CC_CX_GMU_CLK / 4u] = GPB_CBCR_CLK_OFF;
        gpb_io io{&rig, ClockRig::sRd, ClockRig::sWr, nullptr};
        gpb_result r{};
        r.cc = GPB_DONE;
        r.cfg_ahb_after = GPB_CBCR_ENABLE;
        r.cx_gdscr = GPB_GDSC_PWR_ON;
        gpb_gmu_clocks k{};
        gpb_read_gmu_clocks(&io, &r, &k);
        gpb_gmu_clock_on o{};
        gpb_gmu_clocks_on(&io, &r, &k, &o);
        assert(o.step == 6u && o.failed == 1);
        assert(rig.smmuWriteSeen);
        assert(!gpb_clock_on(o.cc_smmu));
    }

    // Case 3: GPB_CC_SMMU_VOTE_CLK already enabled and running -> succeeds immediately without write.
    {
        ClockRig rig{};
        rig.gpucc[GPB_CC_CX_GDSCR / 4u] = GPB_GDSC_PWR_ON;
        rig.gpucc[GPB_CC_SMMU_VOTE_CLK / 4u] = GPB_CBCR_ENABLE;
        rig.gpucc[GPB_CC_CX_GMU_CLK / 4u] = GPB_CBCR_ENABLE;
        gpb_io io{&rig, ClockRig::sRd, ClockRig::sWr, nullptr};
        gpb_result r{};
        r.cc = GPB_DONE;
        r.cfg_ahb_after = GPB_CBCR_ENABLE;
        r.cx_gdscr = GPB_GDSC_PWR_ON;
        gpb_gmu_clocks k{};
        gpb_read_gmu_clocks(&io, &r, &k);
        gpb_gmu_clock_on o{};
        gpb_gmu_clocks_on(&io, &r, &k, &o);
        assert(o.step == 7u && o.failed == 0);
        assert(!rig.smmuWriteSeen);
        assert(gpb_clock_on(o.cc_smmu));
    }
    puts("PASS: Z35-C gpb_gmu_clocks_on enables GPB_CC_SMMU_VOTE_CLK and polls CLK_OFF==0");
}

static void testZ46TurnipSuspendOobAndCxPowerHelpers() {
    // 1. Exhaustive truth table for shouldIssueOobGxOnAcquire / shouldDropOobGxOnRelease.
    assert(shouldIssueOobGxOnAcquire(/*ifpcWanted=*/true, /*gxCurrentlyOn=*/true) == true);
    assert(shouldIssueOobGxOnAcquire(/*ifpcWanted=*/true, /*gxCurrentlyOn=*/false) == true);
    assert(shouldIssueOobGxOnAcquire(/*ifpcWanted=*/false, /*gxCurrentlyOn=*/true) == false);
    assert(shouldIssueOobGxOnAcquire(/*ifpcWanted=*/false, /*gxCurrentlyOn=*/false) == true);
    assert(shouldDropOobGxOnRelease(/*ifpcWanted=*/true) == true);
    assert(shouldDropOobGxOnRelease(/*ifpcWanted=*/false) == false);

    // 2. isCxPoweredOn() matches restoreCxGdsc() (accepts GDS_HW_CTRL bit 31 OR CFG_GDSCR bit 16).
    {
        MockCc cc{};
        gpb_io io{&cc, ccRead, ccWrite, nullptr};
        uint32_t hw = 0, cfg = 0;

        // Both off -> false.
        cc.regs[GPB_CC_CX_GDS_HW_CTRL / 4u] = 0u;
        cc.regs[kGpbCcCxCfgGdscr / 4u] = 0u;
        assert(!isCxPoweredOn(&io, &hw, &cfg));
        assert(hw == 0u && cfg == 0u);

        // GDS_HW_CTRL bit 31 == 0 while CFG_GDSCR bit 16 (POWER_UP_COMPLETE) == 1 -> true.
        cc.hwCtrlStuckZeroOnWake = true;
        cc.regs[kGpbCcCxCfgGdscr / 4u] = kGpbGdscPowerUpComplete;
        assert(isCxPoweredOn(&io, &hw, &cfg));
        assert(hw == 0u && cfg == kGpbGdscPowerUpComplete);
        cc.hwCtrlStuckZeroOnWake = false;

        // GDS_HW_CTRL bit 31 == 1 while CFG_GDSCR == 0 -> true.
        cc.regs[GPB_CC_CX_GDS_HW_CTRL / 4u] = GPB_GDSC_PWR_ON;
        cc.regs[kGpbCcCxCfgGdscr / 4u] = 0u;
        assert(isCxPoweredOn(&io, &hw, &cfg));
        assert(hw == GPB_GDSC_PWR_ON && cfg == 0u);

        // Null io -> fail-closed false.
        assert(!isCxPoweredOn(nullptr, &hw, &cfg));
    }

    // 3. Reproduce exact Z43b telemetry signature: sus=1 res=0 fail=1 err=15 fs=10
    //    (suspend succeeds with CX collapse, resume restoreCxAndClocks succeeds, wakeGmu fails,
    //    coldRestart fails e.g. Turnip SMMU ArmSmmu4KBusy -> FailColdRestart / ColdRestartFailed).
    {
        MockRig rig;
        rig.cxWillCollapse = true;
        rig.wakeRc = -1;
        rig.coldRestartRc = -1;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        bool collapsed = false;
        assert(m.suspend(rig.ops(), &rig, &collapsed) == ErrorCode::Ok);
        assert(collapsed && m.phase() == Phase::Suspended);

        bool cold = false;
        assert(m.resume(rig.ops(), &rig, &cold) == ErrorCode::ColdRestartFailed);
        assert(m.phase() == Phase::Failed);
        assert(!m.isPaused() && !rig.isPaused);  // CX restored -> never strand clientClose()
        assert(rig.suspendFailed);

        const Stats &s = m.stats();
        assert(s.suspends == 1u && s.resumes == 0u && s.failures == 1u);
        assert(s.last_err == 15 && s.fail_stage == 10u);
        assert(s.first_err == 15 && s.first_fail_stage == 10u);
        char line[512] = {};
        Machine::formatStatsLine(line, sizeof line, s);
        assert(strstr(line, "sus=1 res=0 fail=1") != nullptr);
        assert(strstr(line, "err=15") != nullptr);
        assert(strstr(line, "fs=10") != nullptr);
        assert(strstr(line, "ferr=15 ffs=10") != nullptr);
    }

    // 4. Full Turnip-mode (ifpcWanted=false) vs IFPC-enabled (ifpcWanted=true) suspend->resume
    //    simulation verifying OOB_GPU_SET ownership across pmAcquireGx/pmReleaseGx and 3 cycles.
    struct TurnipOobRig : MockRig {
        bool ifpcWanted = false;
        bool oobGpuSetHeld = true;
        uint32_t oobSetCalls = 0;
        uint32_t oobClearCalls = 0;

        bool keepGxOnAfterRelease = false;

        static void sRelOob(void *c) {
            auto *r = static_cast<TurnipOobRig *>(c);
            ++r->oobReleases;
            r->oobGpuSetHeld = false;
            ++r->oobClearCalls;
            if (!r->keepGxOnAfterRelease) r->gxOn = false;
            r->log.push_back("oob_release");
        }
        static void sResOob(void *c) {
            auto *r = static_cast<TurnipOobRig *>(c);
            ++r->oobRestores;
            if (!r->ifpcWanted) {
                // Must re-assert OOB_GPU_SET unconditionally on rollback even if gxOn() still
                // reads true microseconds after pmReleaseOobVotes() dropped OOB_GPU_SET (#312).
                r->oobGpuSetHeld = true;
                ++r->oobSetCalls;
                r->gxOn = true;
            }
            r->log.push_back("oob_restore");
        }
        static bool sAcqGx(void *c) {
            auto *r = static_cast<TurnipOobRig *>(c);
            const bool need = shouldIssueOobGxOnAcquire(r->ifpcWanted, r->gxOn);
            if (need) {
                r->oobGpuSetHeld = true;
                ++r->oobSetCalls;
                r->gxOn = true;
            }
            return r->gxOn;
        }
        static void sRelGx(void *c) {
            auto *r = static_cast<TurnipOobRig *>(c);
            if (shouldDropOobGxOnRelease(r->ifpcWanted)) {
                r->oobGpuSetHeld = false;
                ++r->oobClearCalls;
                r->gxOn = false;
            }
        }
        static int sColdOk(void *c) {
            auto *r = static_cast<TurnipOobRig *>(c);
            ++r->coldRestarts;
            // Mirrors pmColdRestart(): acquires OOB_GPU_SET for hw_init; drops it only if ifpcWanted.
            r->oobGpuSetHeld = true;
            ++r->oobSetCalls;
            r->gxOn = true;
            if (r->ifpcWanted) {
                r->oobGpuSetHeld = false;
                ++r->oobClearCalls;
                r->gxOn = false;
            }
            r->log.push_back("cold_restart");
            return 0;
        }
        Ops turnipOps() const {
            Ops o = ops();
            o.releaseOobVotes = sRelOob;
            o.restoreOobVotes = sResOob;
            o.acquireGx = sAcqGx;
            o.releaseGx = sRelGx;
            o.coldRestart = sColdOk;
            return o;
        }
    };

    // 4a. Turnip default (ifpcWanted=false): 3 full CX-collapse cycles keep OOB_GPU_SET held after resume!
    {
        TurnipOobRig rig;
        rig.ifpcWanted = false;
        rig.oobGpuSetHeld = true;
        rig.gxOn = true;
        rig.cxWillCollapse = true;
        rig.wakeRc = -1;  // CX collapsed -> always goes through coldRestart
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        for (unsigned cycle = 1u; cycle <= 3u; ++cycle) {
            const uint32_t setsBefore = rig.oobSetCalls;
            const uint32_t clearsBefore = rig.oobClearCalls;
            bool collapsed = false;
            assert(m.suspend(rig.turnipOps(), &rig, &collapsed) == ErrorCode::Ok);
            assert(collapsed && !rig.oobGpuSetHeld && !rig.gxOn);
            // During suspend with !ifpcWanted: 0 redundant OOB sets in acquireGx, exactly 1 clear in releaseOobVotes.
            assert(rig.oobSetCalls == setsBefore);
            assert(rig.oobClearCalls == clearsBefore + 1u);

            bool cold = false;
            assert(m.resume(rig.turnipOps(), &rig, &cold) == ErrorCode::Ok);
            assert(cold && m.phase() == Phase::Active);
            // CRITICAL: after resume with !ifpcWanted, OOB_GPU_SET MUST stay HELD and GX ON!
            assert(rig.oobGpuSetHeld && rig.gxOn);
            assert(rig.rbbmMask == kGpuRbbmInt0MaskDefault);
            assert(rig.oobSetCalls == setsBefore + 1u);      // only coldRestart acquired it
            assert(rig.oobClearCalls == clearsBefore + 1u);  // pmReleaseGx did NOT drop it!
        }
        assert(m.stats().suspends == 3u && m.stats().resumes == 3u && m.stats().failures == 0u);
        assert(m.stats().cold_restarts == 3u && m.stats().cx_collapsed == 3u);
    }

    // 4b. IFPC enabled (ifpcWanted=true): 3 full CX-collapse cycles acquire OOB for RBBM restore and release it!
    {
        TurnipOobRig rig;
        rig.ifpcWanted = true;
        rig.oobGpuSetHeld = false;
        rig.gxOn = false;
        rig.cxWillCollapse = true;
        rig.wakeRc = -1;
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        for (unsigned cycle = 1u; cycle <= 3u; ++cycle) {
            bool collapsed = false;
            assert(m.suspend(rig.turnipOps(), &rig, &collapsed) == ErrorCode::Ok);
            assert(collapsed && !rig.oobGpuSetHeld && !rig.gxOn);

            bool cold = false;
            assert(m.resume(rig.turnipOps(), &rig, &cold) == ErrorCode::Ok);
            assert(cold && m.phase() == Phase::Active);
            // With IFPC enabled, pmReleaseGx drops OOB_GPU_SET after restoring RBBM_INT_0_MASK.
            assert(!rig.oobGpuSetHeld && !rig.gxOn);
            assert(rig.rbbmMask == kGpuRbbmInt0MaskDefault);
        }
        assert(m.stats().suspends == 3u && m.stats().resumes == 3u && m.stats().failures == 0u);
    }

    // 4c. Regression for #312: !ifpcWanted suspend rollback when hfiPrepareSlumber fails (-2)
    //     microseconds after releaseOobVotes() while gxOn() STILL reads true:
    //     restoreOobVotes() MUST unconditionally re-assert OOB_GPU_SET so GX cannot collapse later!
    {
        TurnipOobRig rig;
        rig.ifpcWanted = false;
        rig.oobGpuSetHeld = true;
        rig.gxOn = true;
        rig.keepGxOnAfterRelease = true;  // GX has not collapsed yet right after releaseOobVotes()
        rig.hfiRc = -2;                   // BusyHfiPending -> rollbackBeforeCxGate(needGmuWake=false)
        Machine m;
        Config cfg{};
        cfg.enabled = true;
        m.configure(cfg);

        assert(m.suspend(rig.turnipOps(), &rig) == ErrorCode::HfiFailed);
        assert(m.phase() == Phase::Active);
        assert(rig.oobReleases == 1u && rig.oobRestores == 1u);
        assert(rig.oobGpuSetHeld && rig.gxOn);
        assert(rig.oobClearCalls == 1u && rig.oobSetCalls == 1u);
        assert(rig.rbbmMask == kGpuRbbmInt0MaskDefault);
    }
    puts("PASS: Z46 Turnip err=15/fs=10 repro, OOB_GPU_SET hold on !ifpc, HFI -2 rollback, IFPC release, and isCxPoweredOn");
}

static void testZ51Spi332StormGuardAndIrqResetting() {
    // 1. Direct policy helper checks for gpuHwInit() RBBM_INT_0_MASK selection.
    assert(hwInitRbbmIntMask(/*keepIrqMasked=*/true) == 0u);
    assert(hwInitRbbmIntMask(/*keepIrqMasked=*/false) == kGpuRbbmInt0MaskDefault);

    // Hardware-faithful model of GIC SPI 332 + gGpuIrqResetting + gPmKeepIrqMasked + gpuHwInit().
    struct Spi332StormRig : MockRig {
        bool gicSpi332Enabled = true;
        bool gpuIrqResetting = false;
        bool irqDeferredPaused = false;
        bool pmKeepIrqMasked = false;
        bool levelLinePending = false;
        bool failPostRestartRestore = false;
        bool dropGxAfterColdRestart = false;
        uint32_t stormViolations = 0;
        uint32_t hwInitCalls = 0;
        uint32_t hwInitUnmaskedCalls = 0;
        uint32_t servicedIrqs = 0;

        void checkStormInvariant() {
            // Level-IRQ storm window: GIC SPI 332 enabled while gGpuIrqResetting==1 causes
            // gpuIrq() to return early without writing RBBM_INT_CLEAR_CMD.
            if (gicSpi332Enabled && gpuIrqResetting) ++stormViolations;
            if (pmKeepIrqMasked && rbbmMask != 0u) ++stormViolations;
        }

        void fireGpuIrqEvent() {
            levelLinePending = true;
            if (gicSpi332Enabled && rbbmMask != 0u && levelLinePending) {
                if (gpuIrqResetting) {
                    ++stormViolations;
                } else {
                    levelLinePending = false;
                    ++servicedIrqs;
                }
            }
        }

        void runGpuHwInit() {
            ++hwInitCalls;
            const bool keepMasked = pmKeepIrqMasked;
            if (!keepMasked) gpuIrqResetting = false;
            const uint32_t mask = hwInitRbbmIntMask(keepMasked);
            rbbmMask = mask;
            if (mask == 0u) {
                ++rbbmClears;
                levelLinePending = false;
            } else {
                ++hwInitUnmaskedCalls;
            }
            checkStormInvariant();
        }

        static void sSetIrq332(void *c, bool en) {
            auto *r = static_cast<Spi332StormRig *>(c);
            if (!en) {
                ++r->irqDisables;
                r->log.push_back("irq_off");
                r->irqDeferredPaused = true;
                // Disable GIC SPI 332 strictly BEFORE setting gGpuIrqResetting = 1.
                r->gicSpi332Enabled = false;
                r->checkStormInvariant();
                r->gpuIrqResetting = true;
                r->checkStormInvariant();
            } else {
                ++r->irqEnables;
                r->log.push_back("irq_on");
                // Clear pending status and ensure RBBM_INT_0_MASK != 0 while SPI 332 is still disabled.
                if (r->gxOn) {
                    ++r->rbbmClears;
                    r->levelLinePending = false;
                    if (r->rbbmMask == 0u) r->rbbmMask = kGpuRbbmInt0MaskDefault;
                }
                // Clear gGpuIrqResetting strictly BEFORE re-enabling GIC SPI 332.
                r->gpuIrqResetting = false;
                r->irqDeferredPaused = false;
                r->checkStormInvariant();
                r->gicSpi332Enabled = true;
                r->checkStormInvariant();
            }
        }

        static int sColdRestart332(void *c) {
            auto *r = static_cast<Spi332StormRig *>(c);
            ++r->coldRestarts;
            r->log.push_back("cold_restart");
            // Mirrors pmColdRestart() RAII PmColdRestartGuard around gpuRestart() + post-restart restore.
            r->pmKeepIrqMasked = true;
            r->runGpuHwInit();
            // Simulate a CP/RBBM/SMMU IRQ occurring right after gpuHwInit() during CP_ME_INIT /
            // muyu_gpu_turnip_after_cold_restart(). Must cause ZERO storm!
            r->fireGpuIrqEvent();
            r->checkStormInvariant();
            const int rc = r->failPostRestartRestore ? -1 : r->coldRestartRc;
            if (rc == 0) {
                r->poisoned = false;
                if (r->dropGxAfterColdRestart) r->gxOn = false;
            }
            r->pmKeepIrqMasked = false;
            r->checkStormInvariant();
            return rc;
        }

        Ops spiOps() const {
            Ops o = ops();
            o.setIrqEnabled = sSetIrq332;
            o.coldRestart = sColdRestart332;
            return o;
        }
    };

    Config cfg{};
    cfg.enabled = true;

    // 2. Pass path: pmSetIrqEnabled(false) -> gpuHwInit(keepIrqMasked=true) -> pmColdRestart pass -> pmSetIrqEnabled(true).
    {
        Spi332StormRig rig;
        rig.wakeRc = -1;  // Force coldRestart path on resume
        Machine m;
        m.configure(cfg);

        assert(m.suspend(rig.spiOps(), &rig) == ErrorCode::Ok);
        assert(!rig.gicSpi332Enabled && rig.gpuIrqResetting && rig.rbbmMask == 0u);
        rig.fireGpuIrqEvent();
        assert(rig.stormViolations == 0u);

        bool cold = false;
        assert(m.resume(rig.spiOps(), &rig, &cold) == ErrorCode::Ok);
        assert(cold && m.phase() == Phase::Active);
        assert(rig.hwInitCalls == 1u && rig.hwInitUnmaskedCalls == 0u);
        assert(rig.stormViolations == 0u);
        assert(rig.gicSpi332Enabled && !rig.gpuIrqResetting && !rig.irqDeferredPaused && !rig.pmKeepIrqMasked);
        assert(rig.rbbmMask == kGpuRbbmInt0MaskDefault);
        // Post-resume IRQ fires and is serviced cleanly.
        rig.fireGpuIrqEvent();
        assert(rig.servicedIrqs == 1u && rig.stormViolations == 0u);
    }

    // 3. Fail path (coldRestart fails after gpuHwInit, e.g. Turnip post-restart restore failure):
    //    Phase::Failed MUST keep GIC SPI 332 disabled + RBBM_INT_0_MASK == 0 + zero storm window!
    {
        Spi332StormRig rig;
        rig.wakeRc = -1;
        rig.failPostRestartRestore = true;
        Machine m;
        m.configure(cfg);

        assert(m.suspend(rig.spiOps(), &rig) == ErrorCode::Ok);
        assert(m.resume(rig.spiOps(), &rig) == ErrorCode::ColdRestartFailed);
        assert(m.phase() == Phase::Failed);
        assert(rig.hwInitCalls == 1u && rig.hwInitUnmaskedCalls == 0u);
        assert(!rig.gicSpi332Enabled && rig.gpuIrqResetting && !rig.pmKeepIrqMasked);
        assert(rig.rbbmMask == 0u);
        // Even if hardware asserts an IRQ after Phase::Failed, SPI 332 and RBBM mask are both 0 -> zero storm.
        rig.fireGpuIrqEvent();
        assert(rig.stormViolations == 0u && rig.servicedIrqs == 0u);
    }

    // 4. Fail path (resume !gxReady after coldRestart -> Phase::Failed): SPI 332 disabled, RBBM_INT_0_MASK == 0, zero storm.
    {
        Spi332StormRig rig;
        rig.wakeRc = -1;
        rig.dropGxAfterColdRestart = true;
        Machine m;
        m.configure(cfg);

        assert(m.suspend(rig.spiOps(), &rig) == ErrorCode::Ok);
        assert(m.resume(rig.spiOps(), &rig) == ErrorCode::WakeFailed);
        assert(m.phase() == Phase::Failed);
        assert(!rig.gicSpi332Enabled && rig.gpuIrqResetting && !rig.pmKeepIrqMasked);
        assert(rig.rbbmMask == 0u);
        rig.fireGpuIrqEvent();
        assert(rig.stormViolations == 0u);
    }

    // 5. Poisoned suspend recovery: both pass (-> Active with SPI 332 re-enabled) and fail (-> Failed with SPI 332 disabled).
    {
        Spi332StormRig rig;
        rig.poisoned = true;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.spiOps(), &rig) == ErrorCode::Poisoned);
        assert(m.phase() == Phase::Active);
        assert(rig.hwInitCalls == 1u && rig.hwInitUnmaskedCalls == 0u);
        assert(rig.gicSpi332Enabled && !rig.gpuIrqResetting && rig.rbbmMask == kGpuRbbmInt0MaskDefault);
        assert(rig.stormViolations == 0u);
        rig.fireGpuIrqEvent();
        assert(rig.servicedIrqs == 1u && rig.stormViolations == 0u);
    }
    {
        Spi332StormRig rig;
        rig.poisoned = true;
        rig.failPostRestartRestore = true;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.spiOps(), &rig) == ErrorCode::ColdRestartFailed);
        assert(m.phase() == Phase::Failed);
        assert(!rig.gicSpi332Enabled && rig.gpuIrqResetting && rig.rbbmMask == 0u);
        rig.fireGpuIrqEvent();
        assert(rig.stormViolations == 0u);
    }

    // 6. HFI failure rollback: both pass (-> Active with SPI 332 re-enabled) and fail (-> Failed with SPI 332 disabled).
    {
        Spi332StormRig rig;
        rig.hfiRc = -1;
        rig.wakeRc = -1;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.spiOps(), &rig) == ErrorCode::HfiFailed);
        assert(m.phase() == Phase::Active);
        assert(rig.gicSpi332Enabled && !rig.gpuIrqResetting && rig.rbbmMask == kGpuRbbmInt0MaskDefault);
        assert(rig.stormViolations == 0u);
    }
    {
        Spi332StormRig rig;
        rig.hfiRc = -1;
        rig.wakeRc = -1;
        rig.failPostRestartRestore = true;
        Machine m;
        m.configure(cfg);
        assert(m.suspend(rig.spiOps(), &rig) == ErrorCode::ColdRestartFailed);
        assert(m.phase() == Phase::Failed);
        assert(!rig.gicSpi332Enabled && rig.gpuIrqResetting && rig.rbbmMask == 0u);
        rig.fireGpuIrqEvent();
        assert(rig.stormViolations == 0u);
    }

    puts("PASS: Z51 SPI 332 storm guard, hwInitRbbmIntMask(keepIrqMasked), and gGpuIrqResetting invariants");
}

int main() {
    testDefaultOffZeroWrites();
    testDrainTimeoutAndPoisonAbort();
    testNormalOrderAndCxMiscMask();
    testCxMiscFallbackBit31AndColdRestart();
    testHfiFailureRollback();
    testPartialRcgParkRollback();
    testCxMiscDisabledByDefault();
    testRcgParkAndGdscHelpers();
    testWinGpuGuardedByGxAndOob();
    testRestoreCxGdscClearsSwCollapseUnconditionally();
    testColdRestartPrereqsHandlesLatchedHfiBit0();
    testKeepaliveRefcountRace();
    testPauseGuardAndBusyPhasePreservation();
    testTelemetryFormatting();
    testPauseTimersBeforeDrainAndPoisonRecovery();
    testZ35bColdRestartDiagPostRecoveryAndTransientStop();
    testGpbGmuClocksOnSmmuVoteClk();
    testZ46TurnipSuspendOobAndCxPowerHelpers();
    testZ51Spi332StormGuardAndIrqResetting();
    puts("ALL MuyuGpuSuspend host tests passed");
    return 0;
}
