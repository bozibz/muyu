// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 IOPM suspend/resume state machine and SM8635 (Adreno 735 / gen7_11_0)
// GMU slumber + CX/GPUCC register sequence helpers for MuyuGpu.
//
// Clean-room implementation matching repo license. Zero hardware access here;
// GpuPowerProbe.cpp supplies MMIO/timer/cold-restart callbacks and MuyuGpu.cpp
// binds IOPM setPowerState(). The optional RSCC pair is off by default.
#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

#include "GpuPowerBoard.h"
#include "MuyuGpuIfpc.h"

namespace muyu_gpu_suspend {

// ---- Verified SM8635 Adreno 735 window & register constants ----
// Sources: ShengGmuSource.h, GpuPowerBoard.h, GpuPowerProbe.cpp, MuyuGpuIfpc.h,
//          NativeAdrenoA740HwInit.h.
static constexpr uint64_t kGmuCoreBase = 0x03d68000ull;
static constexpr uint32_t kGmuCoreDelta = 0x68000u;
static constexpr uint32_t gmuRegByte(uint32_t dword) { return dword * 4u - kGmuCoreDelta; }

// GMU core dword offsets (ShengGmuSource.h / GpuPowerProbe.cpp / MuyuGpuIfpc.h).
static constexpr uint32_t kGmuRegCm3SysReset = 0x1f800u;
static constexpr uint32_t kGmuRegPowerCounterEnable = 0x1f840u;  // GpuPowerProbe.cpp:2415
static constexpr uint32_t kGmuRegKeepalive = muyu_gpu_ifpc::kGmuRegKeepalive;  // 0x1f8c3
static constexpr uint32_t kGmuRegSptpracPwrClkStatus = 0x1f8d0u;  // GpuPowerProbe.cpp:339
static constexpr uint32_t kGmuRegFalIntf = 0x1f8f0u;
static constexpr uint32_t kGmuRegFalNextIntf = 0x1f8f1u;
static constexpr uint32_t kGmuRegHfiCtrlStatus = 0x1f980u;
static constexpr uint32_t kGmuRegHfiCtrlInit = 0x1f986u;
static constexpr uint32_t kGmuRegGmu2HostClr = 0x1f991u;
static constexpr uint32_t kGmuRegGmu2HostInfo = 0x1f992u;
static constexpr uint32_t kGmuRegGmu2HostMask = 0x1f993u;
static constexpr uint32_t kGmuRegHost2GmuSet = 0x1f994u;
static constexpr uint32_t kGmuRegGeneral9 = 0x1f9ceu;
static constexpr uint32_t kGmuRegAoBusyStatus = muyu_gpu_ifpc::kGmuRegAoBusyStatus;  // 0x23b03
static constexpr uint32_t kGmuRegAoIrqClr = 0x23b04u;
static constexpr uint32_t kGmuRegAoIrqStatus = 0x23b05u;
static constexpr uint32_t kGmuRegAoIrqMask = 0x23b06u;
static constexpr uint32_t kGmuRegAoAhbFenceCtrl = muyu_gpu_ifpc::kGmuRegAoAhbFenceCtrl;  // 0x23b10
static constexpr uint32_t kGmuRegAhbFenceStatus = muyu_gpu_ifpc::kGmuRegAhbFenceStatus;  // 0x23b13
static constexpr uint32_t kGmuRegAhbFenceStatusClr = muyu_gpu_ifpc::kGmuRegAhbFenceStatusClr;  // 0x23b14

// GMU interrupt masks (active-high MASK: 1 = masked, 0 = enabled).
static constexpr uint32_t kGmu2HostCm3FaultMask = (1u << 23);  // GpuPowerProbe.cpp:2852
static constexpr uint32_t kGmuAoFatalMask = 0x29u;              // ShengGmuSource.h (bits 0,3,5)

// OOB handshake bits in HOST2GMU_INTR_SET / GMU2HOST_INTR_INFO (GpuPowerProbe.cpp:395-406).
static constexpr uint32_t kOobGpuSetReqBit = 30u;
static constexpr uint32_t kOobGpuSetAckBit = 31u;
static constexpr uint32_t kOobGpuSetClrBit = 31u;
static constexpr uint32_t kOobPerfReqBit = 28u;
static constexpr uint32_t kOobPerfAckBit = 30u;
static constexpr uint32_t kOobPerfClrBit = 29u;

// Verified HFI message ID used by GpuPowerProbe.cpp:2356,2866.
static constexpr uint32_t kHfiMsgGxBwPerfVote = 30u;

// Verified GPU (0x03d00000) dword offsets (NativeAdrenoA740HwInit.h / MuyuGpuIfpc.h).
static constexpr uint32_t kGpuRegRbbmIntClearCmd = 0x00037u;
static constexpr uint32_t kGpuRegRbbmInt0Mask = 0x00038u;
static constexpr uint32_t kGpuRegRbbmInt0Status = 0x00201u;
static constexpr uint32_t kGpuRegRbbmStatus = 0x00210u;
static constexpr uint32_t kGpuRegCpSqeCntl = 0x00808u;
static constexpr uint32_t kGpuRegGbifHalt = 0x03c45u;
static constexpr uint32_t kGpuRbbmInt0MaskDefault = muyu_gpu_ifpc::kRbbmInt0MaskDefault;  // 0x33d283c2

// Verified RSCC (0x03d50000) dword offsets (ShengGmuSource.h).
static constexpr uint32_t kRsccRegStatus0Drv0 = 0x4u;       // byte 0x10
static constexpr uint32_t kRsccRegOverrideStart = 0x100u;   // byte 0x400
static constexpr uint32_t kRsccRegSeqBusyDrv0 = 0x101u;     // byte 0x404

// Verified CX_MISC (0x03d9e000) dword offsets (ShengGmuSource.h).
static constexpr uint32_t kCxMiscRegTcmRetCntl = 0x39u;     // byte 0xe4

// ---- CX_MISC interrupt mask registers (confirmed vs erhai-full 190aa67f, MIT, A830Regs.h:603-604) ----
// Byte offsets relative to 0x03d9e000: INT_CLEAR_CMD = 0xc4 (dword 0x31),
// INT_0_MASK = 0xcc (dword 0x33). CX_MISC_INT_0_MASK is an active-high ENABLE register
// (1 = enabled, 0 = masked!), unlike GMU2HOST_INTR_MASK / AO_HOST_INTERRUPT_MASK
// (1 = masked, 0 = enabled). Writing 0xffffffff here unmasks all 32 CX_MISC lines.
// Gated behind opt-in boot-arg `muyu-gpu-suspend-cxmisc=1` (default 0) for staged
// SM8635 silicon validation.
static constexpr uint32_t kCxMiscIntClearCmdByte = 0xc4u;   // dword 0x31 (4bbec15c)
static constexpr uint32_t kCxMiscInt0MaskByte = 0xccu;      // dword 0x33 (4bbec15c)
static constexpr uint32_t kCxMiscIntGpuCcIrq = (1u << 31);  // bit 31 GPU_CC IRQ (4bbec15c)

// OS4.0.4.0 msm_kgsl.ko: gen7_gmu_power_off and gen7_hwsched_gmu_power_off.
static constexpr uint32_t kHfiMsgPrepareSlumber = 33u;

// UNVERIFIED SM8635: GBIF_HALT_ACK (0x03c46, A6XX/A7XX right after verified 0x03c45).
static constexpr uint32_t kGpuRegGbifHaltAck = 0x03c46u;

// OS4.0.4.0 gen7_rscc_sleep_sequence / gen7_rscc_wakeup_sequence.
// GMU addresses are GPU register dwords. RSCC uses its own mapping.
static constexpr uint32_t kGmuRegRscRequest = 0x23b07u;
static constexpr uint32_t kGmuRegRscAck = 0x23b08u;
static constexpr uint32_t kGmuRegIdleCheck = 0x23b0cu;
static constexpr uint32_t kRsccStatusSleepBit = (1u << 16);

// GPUCC RCG parking helper constants (GpuPowerBoard.h offsets, verified SM8635).
// Matches clk_rcg2_shared_disable mechanism: clear SRC_SEL/HID_DIV/MODE to park on XO
// and latch via CMD_UPDATE, without writing back a PLL rate unlatched.
static constexpr uint32_t kRcgXoClearMask = GPB_RCG_CFG_CLEAR;

// ---- State Machine Types ----
enum class Phase : uint8_t {
    Active = 0,
    Suspending = 1,
    Suspended = 2,
    Resuming = 3,
    Failed = 4,
};

enum class ErrorCode : int32_t {
    Ok = 0,
    Disabled = 1,
    NotReady = 2,
    AlreadyState = 3,
    DrainTimeout = 4,
    Poisoned = 5,
    Busy = 6,
    TimerTimeout = 7,
    OobFailed = 8,
    HfiFailed = 9,
    RsccFailed = 10,
    GbifFailed = 11,
    ClockGateFailed = 12,
    CxPowerFailed = 13,
    WakeFailed = 14,
    ColdRestartFailed = 15,
    IoError = 16,
};

struct Config {
    bool enabled = false;               // Default-on boot-arg `muyu-gpu-suspend` (MuyuGpu default 1; =0 rolls back)
    bool cxMiscIntMaskEnabled = false;  // Opt-in boot-arg `muyu-gpu-suspend-cxmisc=1` (default 0)
    bool hasHfiSlumber = true;          // Send HFI PREPARE_SLUMBER (33) if callback provided
    bool hasRsccSleep = false;          // Off by default until SM8635 RSCC sleep sequence is silicon-verified
    bool hasGbifHaltAck = false;        // Off by default until SM8635 GBIF_HALT_ACK (0x3c46) is verified
    bool collapseCxGdsc = true;         // Collapse verified GPB_CC_CX_GDSCR (0x908c) on suspend
    uint32_t drainTimeoutUs = 250000u;
    uint32_t timerWaitTimeoutUs = 200000u;
    uint32_t gmuWakeTimeoutUs = 100000u;
};

struct HfiDiag {
    int32_t hfi_st = -1;         // AdrenoHfiStatus, or -1 if never sent
    uint32_t hfi_err = 0;        // ACK firmware error word (packet[2])
    uint32_t hfi_poisoned = 0;
    uint32_t hfi_ctrl = 0;       // kGmuRegHfiCtrlStatus
    uint32_t hfi_pending = 0;    // AdrenoHfi.pending_header
    uint32_t hfi_skipped = 0;    // AdrenoHfi.skipped
    uint32_t hfi_skip_code = 0;  // AdrenoHfi.skipped_code
    uint32_t hfi_q0_rw = 0;      // (q0_read << 16) | q0_write
    uint32_t hfi_q1_rw = 0;      // (q1_read << 16) | q1_write
    uint32_t g2h_info = 0;       // kGmuRegGmu2HostInfo
    uint32_t ao_busy = 0;        // kGmuRegAoBusyStatus
    uint32_t gx_status = 0;      // kGmuRegSptpracPwrClkStatus
    uint32_t ahb_fence = 0;      // (ctrl << 16) | status
    uint32_t oob_ifpc = 0;       // b0=ifpcWanted b1=perfHeld b2=ifpcActive b3=rsccBusy b4=voteMode
};

enum BusyReason : uint32_t {
    BusyNone = 0,
    BusySuspending = 1,
    BusyResuming = 2,
    BusyPhaseFailed = 3,
    BusyDrainPending = 4,
    BusyHfiPending = 5,
    BusyNotReady = 6,
};

enum FailStage : uint32_t {
    FailNone = 0,
    FailDrain = 1,
    FailTimers = 2,
    FailOobGx = 3,
    FailHfi = 4,
    FailRscc = 5,
    FailGbif = 6,
    FailGate = 7,
    FailRestore = 8,
    FailWake = 9,
    FailColdRestart = 10,
    FailPostWakeGx = 11,
};

struct Stats {
    uint32_t enabled = 0;
    uint32_t state = 0;          // Phase
    uint32_t suspends = 0;
    uint32_t resumes = 0;
    uint32_t failures = 0;
    uint32_t drain_aborts = 0;
    uint32_t cold_restarts = 0;
    uint32_t cx_collapsed = 0;
    uint32_t cx_mask_saved = 0;
    int32_t last_err = 0;        // ErrorCode
    uint32_t last_ms = 0;
    int32_t hfi_st = -1;
    uint32_t hfi_err = 0;
    uint32_t hfi_poisoned = 0;
    uint32_t hfi_ctrl = 0;
    uint32_t hfi_pending = 0;
    uint32_t hfi_skipped = 0;
    uint32_t hfi_skip_code = 0;
    uint32_t hfi_q0_rw = 0;
    uint32_t hfi_q1_rw = 0;
    uint32_t g2h_info = 0;
    uint32_t ao_busy = 0;
    uint32_t gx_status = 0;
    uint32_t ahb_fence = 0;
    uint32_t oob_ifpc = 0;
    uint32_t busy_reason = 0;
    uint32_t busy_detail = 0;
    uint32_t fail_stage = 0;
    uint32_t pause_stuck = 0;
    int32_t first_err = 0;         // Root ErrorCode (never overwritten by subsequent BusyPhaseFailed)
    uint32_t first_fail_stage = 0; // Root FailStage
    uint32_t first_busy_reason = 0;// Root BusyReason
};

// Window IDs passed to Ops::readReg / writeReg (abstracted for host testing).
enum RegWin : uint8_t {
    WinGmu = 0,
    WinRscc = 1,
    WinGpu = 2,
    WinCxMisc = 3,
};

struct Ops {
    uint64_t (*nowUs)(void *ctx);
    bool (*isReady)(void *ctx);
    bool (*isPoisoned)(void *ctx);
    void (*pauseSubmits)(void *ctx, bool paused);
    // Returns 0 on drained, -1 on poisoned, -2 on timeout.
    int (*drainSubmits)(void *ctx, uint32_t timeoutUs);
    // Stops DCVS, mailbox, and hangcheck timers and waits for active ticks.
    bool (*stopTimers)(void *ctx, uint32_t timeoutUs);
    void (*startTimers)(void *ctx);
    // Enables/disables GPU SPI delivery (GIC/handler gate).
    void (*setIrqEnabled)(void *ctx, bool enabled);
    // Releases OOB_PERF / OOB_GPU_SET votes (suspend) or re-acquires as needed on rollback.
    void (*releaseOobVotes)(void *ctx);
    void (*restoreOobVotes)(void *ctx);
    // Optional GX power check so rollback never touches WinGpu registers when GX is off.
    bool (*isGxOn)(void *ctx);
    // Optional MMIO accessors (WinGmu/WinRscc/WinGpu/WinCxMisc byte offsets).
    int (*readReg)(void *ctx, RegWin win, uint32_t byteOff, uint32_t *out);
    int (*writeReg)(void *ctx, RegWin win, uint32_t byteOff, uint32_t val);
    void (*barrier)(void *ctx);
    // Optional GMU/RSCC/GBIF slumber steps.
    // hfiPrepareSlumber: 0 success, -1 error/poisoned (wake/cold-restart needed), -2 refused before publish (HFI clean).
    int (*hfiPrepareSlumber)(void *ctx);
    int (*rsccSleep)(void *ctx);
    int (*gbifHalt)(void *ctx);
    // Parks GPUCC GMU/Hub RCGs on XO (keeping AON branches on) and collapses CX GDSC.
    // `*cxCollapsedOut` is set true only if GPB_CC_CX_GDS_HW_CTRL confirms PWR_ON=0.
    int (*gateClocksAndCollapseCx)(void *ctx, bool *cxCollapsedOut);
    // Exact reverse: restores CX GDSC, GCC GPLL0 votes, PLL0/PLL1, Hub/GMU RCGs, GPUCC branches.
    int (*restoreCxAndClocks)(void *ctx);
    // Attempts warm slumber wake; non-zero triggers coldRestart fallback.
    int (*wakeGmu)(void *ctx, uint32_t timeoutUs);
    // Clean cold-restart fallback when slumber wake fails/times out.
    int (*coldRestart)(void *ctx);
    // Optional OOB_GPU_SET hold/release so WinGpu RBBM accesses never race IFPC/GX collapse.
    bool (*acquireGx)(void *ctx) = nullptr;
    void (*releaseGx)(void *ctx) = nullptr;
    // Optional rich HFI/GMU/IFPC diagnostic snapshot & separate submit-failed gate.
    void (*captureDiag)(void *ctx, HfiDiag *out) = nullptr;
    void (*setSuspendFailed)(void *ctx, bool failed) = nullptr;
    uint32_t (*pendingSubmits)(void *ctx) = nullptr;
    // Optional pre-drain timer pause/resume (pauses DCVS, heartbeat, hangcheck and blocks
    // IFPC collapse while keeping IRQ, mailbox, and retirement alive).
    bool (*pauseTimersForDrain)(void *ctx, uint32_t timeoutUs) = nullptr;
    void (*resumeTimersAfterDrain)(void *ctx) = nullptr;
    // Optional post-recovery fence-page notification: called with ok=true ONLY after gxReady==true
    // is confirmed post-coldRestart, or ok=false if coldRestart or post-restart gxReady failed.
    void (*postRecovery)(void *ctx, bool ok) = nullptr;
};

// CX CFG_GDSCR sits at GPB_CC_CX_GDSCR + 4 (0x9090 on SM8635 cliffs); bit 16 is POWER_UP_COMPLETE.
// Ref: yzddmr6/onepluspad-2pro-macos Sm8750GpuPower.c (c5dee36, MIT).
static constexpr uint32_t kGpbCcCxCfgGdscr = GPB_CC_CX_GDSCR + 4u;
static constexpr uint32_t kGpbGdscPowerUpComplete = (1u << 16);

// Pure policy helpers for pmAcquireGx / pmReleaseGx OOB_GPU_SET management:
// - When IFPC is enabled (`ifpcWanted == true`), GX may collapse at any time so pmAcquireGx()
//   must always assert OOB_GPU_SET and pmReleaseGx() must clear it afterward.
// - When IFPC is disabled (`ifpcWanted == false`, Turnip mode default), OOB_GPU_SET is the
//   sole vote keeping GX powered during Active state: avoid redundant OOB_GPU_SET asserts when
//   GX is already on, and NEVER drop OOB_GPU_SET in pmReleaseGx() (otherwise Machine::resume()
//   step 4 clears OOB_GPU_SET right after pmColdRestart()/pmWakeGmu() acquired it!).
inline bool shouldIssueOobGxOnAcquire(bool ifpcWanted, bool gxCurrentlyOn) {
    return ifpcWanted || !gxCurrentlyOn;
}
inline bool shouldDropOobGxOnRelease(bool ifpcWanted) {
    return ifpcWanted;
}

// Pure policy helper for gpuHwInit() RBBM_INT_0_MASK selection:
// While PM cold-restart keeps GIC SPI 332 and gGpuIrqResetting gated (keepIrqMasked == true),
// gpuHwInit() MUST keep RBBM_INT_0_MASK == 0 so no level-triggered SPI 332 can assert until
// Machine::resume() / pmSetIrqEnabled(true) clears pending status, restores the mask, clears
// gGpuIrqResetting, and re-enables GIC SPI 332.
inline uint32_t hwInitRbbmIntMask(bool keepIrqMasked) {
    return keepIrqMasked ? 0u : kGpuRbbmInt0MaskDefault;
}

// Pure helper: check whether CX GDSC is powered on, consistent with restoreCxGdsc()
// (accepts either GDS_HW_CTRL bit 31 PWR_ON or CFG_GDSCR bit 16 POWER_UP_COMPLETE).
inline bool isCxPoweredOn(const gpb_io *io, uint32_t *hwCtrlOut = nullptr, uint32_t *cfgOut = nullptr) {
    if (hwCtrlOut) *hwCtrlOut = 0u;
    if (cfgOut) *cfgOut = 0u;
    if (!io || !io->read32) return false;
    uint32_t hw = 0u, cfg = 0u;
    const bool hwOk = (io->read32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDS_HW_CTRL, &hw) == 0);
    const bool cfgOk = (io->read32(io->cookie, GPB_WIN_GPUCC, kGpbCcCxCfgGdscr, &cfg) == 0);
    if (hwCtrlOut) *hwCtrlOut = hw;
    if (cfgOut) *cfgOut = cfg;
    return (hwOk && gpb_gdsc_on(hw)) || (cfgOk && (cfg & kGpbGdscPowerUpComplete) != 0u);
}

// PR #20 silent CXSD collapse check: ShengGmuColdStart sets CX_MISC_TCM_RET_CNTL (0x39 / 0xe4) = 1.
// If SoC CXSD silently collapsed CX during sleep, TCM_RET_CNTL resets to 0 (!= 1), meaning GMU TCM
// and SMMU context were wiped and warm wake MUST escalate to cold restart.
inline bool isTcmRetentionIntact(const Ops &ops, void *ctx, uint32_t *tcmOut = nullptr) {
    if (tcmOut) *tcmOut = 0u;
    if (!ops.readReg) return false;
    uint32_t tcm = 0u;
    if (ops.readReg(ctx, WinCxMisc, kCxMiscRegTcmRetCntl * 4u, &tcm) != 0) return false;
    if (tcmOut) *tcmOut = tcm;
    return tcm == 1u;
}

// Pure helper: park a single GPUCC RCG on XO (src_sel=0, hid_div=0, mode=0),
// matching Linux clk_rcg2_shared_disable & Sm8750GpuPower.c::park():
// assert GPB_RCG_ROOT_EN before switching CFG to XO + UPDATE so the RCG latches even when
// all downstream branches are gated, then clear GPB_RCG_ROOT_EN before returning.
inline int parkRcgOnXo(const gpb_io *io, uint32_t rcgr, unsigned *pollsOut = nullptr) {
    if (!io || !io->read32 || !io->write32) return -1;
    uint32_t cfg = 0, cmd = 0;
    if (io->read32(io->cookie, GPB_WIN_GPUCC, rcgr, &cmd)) return -1;
    if (io->write32(io->cookie, GPB_WIN_GPUCC, rcgr, cmd | GPB_RCG_ROOT_EN)) return -1;
    for (unsigned i = 0; i < 500u; ++i) {
        if (io->read32(io->cookie, GPB_WIN_GPUCC, rcgr, &cmd)) return -1;
        if (!(cmd & GPB_RCG_ROOT_OFF)) break;
        if (io->delay_us) io->delay_us(io->cookie, 1u);
    }
    if (io->read32(io->cookie, GPB_WIN_GPUCC, rcgr + 4u, &cfg)) {
        (void)io->write32(io->cookie, GPB_WIN_GPUCC, rcgr, cmd & ~GPB_RCG_ROOT_EN);
        return -1;
    }
    if (io->write32(io->cookie, GPB_WIN_GPUCC, rcgr + 4u, cfg & ~kRcgXoClearMask)) {
        (void)io->write32(io->cookie, GPB_WIN_GPUCC, rcgr, cmd & ~GPB_RCG_ROOT_EN);
        return -1;
    }
    if (io->read32(io->cookie, GPB_WIN_GPUCC, rcgr, &cmd)) return -1;
    if (io->write32(io->cookie, GPB_WIN_GPUCC, rcgr, cmd | GPB_RCG_UPDATE)) {
        (void)io->write32(io->cookie, GPB_WIN_GPUCC, rcgr, cmd & ~GPB_RCG_ROOT_EN);
        return -1;
    }
    int rc = 1;  // timeout unless UPDATE clears
    for (unsigned i = 0; i < 500u; ++i) {
        if (pollsOut) ++(*pollsOut);
        if (io->read32(io->cookie, GPB_WIN_GPUCC, rcgr, &cmd)) return -1;
        if (!(cmd & GPB_RCG_UPDATE)) {
            rc = 0;
            break;
        }
        if (io->delay_us) io->delay_us(io->cookie, 1u);
    }
    if (io->write32(io->cookie, GPB_WIN_GPUCC, rcgr, cmd & ~GPB_RCG_ROOT_EN)) return -1;
    return rc;
}

// Pure helper: request CX GDSC collapse via SW_COLLAPSE bit and poll HW_CTRL PWR_ON.
// Returns 0 even if another voter keeps CX powered (sets *collapsedOut = false); -1 on IO error.
inline int collapseCxGdsc(const gpb_io *io, bool *collapsedOut) {
    if (collapsedOut) *collapsedOut = false;
    if (!io || !io->read32 || !io->write32) return -1;
    uint32_t gdscr = 0;
    if (io->read32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, &gdscr)) return -1;
    if (io->write32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, gdscr | GPB_GDSC_SW_COLLAPSE)) return -1;
    uint32_t hw = 0;
    for (unsigned waited = 0;; waited += 10u) {
        if (io->read32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDS_HW_CTRL, &hw)) return -1;
        if (!gpb_gdsc_on(hw)) {
            if (collapsedOut) *collapsedOut = true;
            return 0;
        }
        if (waited >= GPB_GDSC_POLL_US) return 0;  // another voter kept CX on
        if (io->delay_us) io->delay_us(io->cookie, 10u);
    }
}

// Pure helper: restore CX GDSC matching GpuPowerBoard.h mode 3 & Sm8750GpuPower.c.
// ALWAYS clears GPB_GDSC_SW_COLLAPSE unconditionally regardless of gpb_gdsc_on(gdscr):
// if another voter kept CX powered on while our SW_COLLAPSE bit was set, returning early
// would strand SW_COLLAPSE=1 and collapse CX the instant the other voter releases.
// Polls CFG_GDSCR (0x9090) bit 16 (POWER_UP_COMPLETE) rather than GDS_HW_CTRL bit 31 (PWR_ON).
inline int restoreCxGdsc(const gpb_io *io) {
    if (!io || !io->read32 || !io->write32) return -1;
    uint32_t gdscr = 0;
    if (io->read32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, &gdscr)) return -1;
    const bool wasOn = gpb_gdsc_on(gdscr);
    if (io->write32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, gdscr & ~GPB_GDSC_SW_COLLAPSE)) return -1;
    if (io->delay_us) io->delay_us(io->cookie, 1u);
    uint32_t cfg = 0;
    for (unsigned waited = 0;; waited += 10u) {
        if (io->read32(io->cookie, GPB_WIN_GPUCC, kGpbCcCxCfgGdscr, &cfg)) return -1;
        if (cfg & kGpbGdscPowerUpComplete) break;
        if (waited >= GPB_GDSC_POLL_US) return 1;  // timeout
        if (io->delay_us) io->delay_us(io->cookie, 10u);
    }
    if (wasOn) return 0;  // CX stayed powered; SW_COLLAPSE is now cleared.
    if (io->read32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, &gdscr)) return -1;
    const uint32_t retain = gdscr | GPB_GDSC_RETAIN_MEM | GPB_GDSC_RETAIN_PERIPH;
    if (io->write32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, retain)) return -1;
    if (io->delay_us) io->delay_us(io->cookie, 1u);
    if (io->write32(io->cookie, GPB_WIN_GPUCC, GPB_CC_CX_GDSCR, retain | GPB_GDSC_RETAIN_FF)) return -1;
    if (io->delay_us) io->delay_us(io->cookie, 1u);
    return 0;
}

// Pure helper: enforce ShengGmu.c cold-restart preconditions before ShengGmuColdStart():
//   CM3_SYSRESET == 1, TCM_RET_CNTL == 0, RSCC_SEQ_BUSY_DRV0 == 0, HFI_CTRL_STATUS[0] == 0.
// REG_GMU_HFI_CTRL_STATUS (0x1f980) is read-only status on SM8635; clear REG_GMU_HFI_CTRL_INIT
// (0x1f986), keepalive (0x1f8c3), and busy counter (0x1f840) as well as asserting CM3_SYSRESET=1
// so a latched HFI_READY bit clears cleanly when CX did NOT collapse.
inline bool prepareColdRestartPrereqs(const Ops &ops, void *ctx, uint32_t timeoutUs = 10000u,
                                      uint32_t *resetOut = nullptr, uint32_t *tcmOut = nullptr,
                                      uint32_t *rsccBusyOut = nullptr, uint32_t *hfiOut = nullptr,
                                      void (*delayUs)(void *ctx, uint32_t us) = nullptr) {
    if (!ops.readReg || !ops.writeReg) return false;
    (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegPowerCounterEnable), 0u);
    (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegKeepalive), 0u);
    (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegHfiCtrlInit), 0u);
    (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegCm3SysReset), 1u);
    (void)ops.writeReg(ctx, WinCxMisc, kCxMiscRegTcmRetCntl * 4u, 0u);
    if (ops.barrier) ops.barrier(ctx);

    uint32_t hfiInit = 0u;
    if (ops.readReg(ctx, WinGmu, gmuRegByte(kGmuRegHfiCtrlStatus), &hfiInit) == 0 && (hfiInit & 1u)) {
        (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegHfiCtrlInit), 0u);
        (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegHfiCtrlStatus), hfiInit & ~1u);
        if (ops.barrier) ops.barrier(ctx);
    }

    const uint32_t stepUs = 100u;
    const uint32_t maxPolls = (timeoutUs / stepUs) + 1u;
    uint32_t reset = 0u, tcm = 1u, rsccBusy = 1u, hfi = 1u;
    for (uint32_t poll = 0; poll < maxPolls; ++poll) {
        (void)ops.readReg(ctx, WinGmu, gmuRegByte(kGmuRegCm3SysReset), &reset);
        (void)ops.readReg(ctx, WinCxMisc, kCxMiscRegTcmRetCntl * 4u, &tcm);
        (void)ops.readReg(ctx, WinRscc, kRsccRegSeqBusyDrv0 * 4u, &rsccBusy);
        (void)ops.readReg(ctx, WinGmu, gmuRegByte(kGmuRegHfiCtrlStatus), &hfi);
        if (reset == 1u && tcm == 0u && rsccBusy == 0u && (hfi & 1u) == 0u) {
            if (resetOut) *resetOut = reset;
            if (tcmOut) *tcmOut = tcm;
            if (rsccBusyOut) *rsccBusyOut = rsccBusy;
            if (hfiOut) *hfiOut = hfi;
            return true;
        }
        if ((hfi & 1u) != 0u) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegHfiCtrlInit), 0u);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegHfiCtrlStatus), hfi & ~1u);
            if (ops.barrier) ops.barrier(ctx);
        }
        if (delayUs) delayUs(ctx, stepUs);
    }
    if (resetOut) *resetOut = reset;
    if (tcmOut) *tcmOut = tcm;
    if (rsccBusyOut) *rsccBusyOut = rsccBusy;
    if (hfiOut) *hfiOut = hfi;
    return false;
}

// Pure helper (#449 P0 #1): determine whether pmColdRestart() must re-open the secure
// GPU SMMU CP aperture (qcom_scm_set_gpu_smmu_aperture(0)) after CX GDSC collapse.
// Only needed in non-Turnip mode (table_mode_ == 2 uses CP_SMMU_TABLE_UPDATE 0x53)
// when boot-time availability succeeded (avail != 0 && bit 31 == 0).
inline constexpr bool shouldReopenCpAperture(bool turnipMode, uint32_t apertureAvail) {
    return !turnipMode && apertureAvail != 0u && (apertureAvail >> 31) == 0u;
}

// Pure helper (#449 P0 #1): re-open the secure GPU SMMU CP aperture before gpuRestart().
// If re-opening fails (rc != 0 or avail cleared/errored), releases OOB_GPU_SET when
// ifpcWanted is set and returns false so pmColdRestart() aborts before any CP_SMMU_TABLE_UPDATE.
template <typename OpenFn, typename ClearOobFn>
inline bool reopenCpApertureForColdRestart(bool turnipMode,
                                           volatile uint32_t *apertureAvail,
                                           volatile uint32_t *apertureRc,
                                           bool ifpcWanted,
                                           OpenFn &&openFn,
                                           ClearOobFn &&clearOobFn) {
    if (!apertureAvail || !apertureRc) return true;
    if (!shouldReopenCpAperture(turnipMode, *apertureAvail)) return true;
    openFn();
    const uint32_t avail = *apertureAvail;
    const uint32_t rc = *apertureRc;
    if (rc != 0u || avail == 0u || (avail >> 31) != 0u) {
        if (ifpcWanted) clearOobFn();
        return false;
    }
    return true;
}

// Admission and the reader count share a single atomic word. A reader either
// increments before close (and must drain) or sees a closed gate. Sleep owns
// the gate across suspend, rollback and cold recovery; ordinary resets cannot
// reopen it. No lock is held across register access.
class AuxGate {
public:
    enum Owner : uint32_t { Sleep = 1u << 31, Reset = 1u << 30 };

    bool enter() {
        uint32_t old = __atomic_load_n(&state_, __ATOMIC_RELAXED);
        while (old < CountMask) {
            if (__atomic_compare_exchange_n(&state_, &old, old + 1u, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return true;
        }
        return false;
    }
    void leave() { __atomic_fetch_sub(&state_, 1u, __ATOMIC_RELEASE); }

    template<class Wait>
    bool close(Owner owner, Wait wait) {
        uint32_t old = __atomic_load_n(&state_, __ATOMIC_RELAXED);
        // Bound admission retries as well as the subsequent drain. A busy
        // gate is a recoverable abort, never permission to touch the clocks.
        for (unsigned attempts = 0; ; ++attempts) {
            if ((old & ~CountMask) || attempts == 1024u) return false;
            if (__atomic_compare_exchange_n(&state_, &old, old | owner, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) break;
        }
        while (readers()) {
            if (!wait()) {
                open(owner);
                return false;
            }
        }
        return true;
    }
    void open(Owner owner) { __atomic_fetch_and(&state_, ~uint32_t(owner), __ATOMIC_RELEASE); }
    uint32_t readers() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE) & CountMask; }
    bool quiesced(Owner owner) const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE) == owner; }

private:
    static constexpr uint32_t CountMask = Reset - 1u;
    uint32_t state_ = 0;
};

template <typename ReadFn>
inline int readGmuTimerGuarded(AuxGate &gate, uint32_t byteOffset, uint32_t *value, ReadFn readFn) {
    if (!value || !gate.enter()) return -1;
    const int result = readFn(byteOffset, value);
    gate.leave();
    return result;
}

class Machine {
public:
    void configure(const Config &cfg) {
        cfg_ = cfg;
        stats_.enabled = cfg.enabled ? 1u : 0u;
        stats_.state = static_cast<uint32_t>(phase_);
    }

    const Config &config() const { return cfg_; }
    Phase phase() const { return phase_; }
    bool isPaused() const { return paused_; }
    bool isCxPowerDown() const { return cxPowerDown_; }
    const Stats &stats() const { return stats_; }
    uint32_t savedCxMiscMask() const { return savedCxMiscMask_; }
    uint32_t savedRbbmMask() const { return savedRbbmMask_; }

    ErrorCode suspend(const Ops &ops, void *ctx, bool *cxCollapsedOut = nullptr) {
        if (cxCollapsedOut) *cxCollapsedOut = false;
        if (!cfg_.enabled) {
            stats_.last_err = static_cast<int32_t>(ErrorCode::Disabled);
            return ErrorCode::Disabled;
        }
        if (phase_ == Phase::Suspended) {
            return ErrorCode::Ok;  // Idempotent no-op
        }
        if (phase_ != Phase::Active) {
            // Do NOT call failKeepOn() here: that previously corrupted Phase::Failed back to
            // Phase::Active while leaving gSuspendPaused=1, timers stopped, and IRQs masked.
            stats_.busy_detail = static_cast<uint32_t>(stats_.last_err);
            if (phase_ == Phase::Suspending) stats_.busy_reason = BusySuspending;
            else if (phase_ == Phase::Resuming) stats_.busy_reason = BusyResuming;
            else stats_.busy_reason = BusyPhaseFailed;
            ++stats_.failures;
            stats_.last_err = static_cast<int32_t>(ErrorCode::Busy);
            // If power is NOT collapsed, guarantee pause waiters are woken on Busy.
            if (phase_ == Phase::Failed && !cxPowerDown_) {
                setPaused(ops, ctx, false);
            } else {
                captureDiagIntoStats(ops, ctx);
            }
            recordFirstFailure(ErrorCode::Busy, stats_.fail_stage, stats_.busy_reason);
            return ErrorCode::Busy;
        }
        if (ops.isReady && !ops.isReady(ctx)) {
            stats_.busy_reason = BusyNotReady;
            stats_.busy_detail = 0u;
            stats_.last_err = static_cast<int32_t>(ErrorCode::NotReady);
            return ErrorCode::NotReady;
        }
        const uint64_t t0 = ops.nowUs ? ops.nowUs(ctx) : 0ull;
        setPhase(Phase::Suspending);

        // RAII scope guard: ANY exit that does not reach Phase::Suspended clears
        // gSuspendPaused and wakes clientClose() waiters unless CX is actually powered down.
        struct PauseGuard {
            Machine *self;
            const Ops *ops;
            void *ctx;
            bool armed = false;
            bool released = false;
            PauseGuard(Machine *s, const Ops *o, void *c) : self(s), ops(o), ctx(c) {}
            void arm() {
                armed = true;
                released = false;
                self->setPaused(*ops, ctx, true);
            }
            void releaseNow() {
                if (!released) {
                    released = true;
                    armed = false;
                    self->setPaused(*ops, ctx, false);
                }
            }
            void disarm() { armed = false; }
            ~PauseGuard() {
                if (armed && !released && !self->cxPowerDown_) {
                    self->setPaused(*ops, ctx, false);
                }
            }
        } pauseGuard(this, &ops, ctx);

        if (ops.isPoisoned && ops.isPoisoned(ctx)) {
            pauseGuard.arm();
            stats_.fail_stage = FailDrain;
            captureDiagIntoStats(ops, ctx);
            if (ops.coldRestart) {
                const RecoverResult rr = recoverFromPoisoned(ops, ctx, /*timersStopped=*/false);
                if (rr == RecoverResult::TransientAbort) {
                    stats_.fail_stage = FailTimers;
                    pauseGuard.releaseNow();
                    return failKeepOn(ErrorCode::TimerTimeout, t0, ops, ctx);
                }
                if (rr == RecoverResult::HardFail) {
                    stats_.fail_stage = FailColdRestart;
                    captureDiagIntoStats(ops, ctx);
                    if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
                    pauseGuard.releaseNow();
                    return failHard(ErrorCode::ColdRestartFailed, t0, ops, ctx);
                }
            }
            pauseGuard.releaseNow();
            return failKeepOn(ErrorCode::Poisoned, t0, ops, ctx);
        }

        // 1. Block new submissions, pause DCVS/heartbeat/hangcheck (keeping IRQ & retirement alive),
        //    block IFPC collapse, then drain in-flight submits/fences (bounded).
        pauseGuard.arm();
        if (ops.pauseTimersForDrain) {
            if (!ops.pauseTimersForDrain(ctx, cfg_.timerWaitTimeoutUs)) {
                stats_.fail_stage = FailTimers;
                if (ops.resumeTimersAfterDrain) ops.resumeTimersAfterDrain(ctx);
                pauseGuard.releaseNow();
                return failKeepOn(ErrorCode::TimerTimeout, t0, ops, ctx);
            }
        }
        if (ops.drainSubmits) {
            const int drc = ops.drainSubmits(ctx, cfg_.drainTimeoutUs);
            if (drc != 0) {
                ++stats_.drain_aborts;
                stats_.fail_stage = FailDrain;
                stats_.busy_reason = (drc == -1) ? BusyNone : BusyDrainPending;
                stats_.busy_detail = ops.pendingSubmits ? ops.pendingSubmits(ctx) : 0u;
                captureDiagIntoStats(ops, ctx);
                if (drc == -1 && ops.coldRestart) {
                    // Do NOT leave poisoned_=true and return Phase::Active via bare failKeepOn;
                    // run full stopTimers -> disable IRQ -> mask -> coldRestart -> restore.
                    const RecoverResult rr = recoverFromPoisoned(ops, ctx, /*timersStopped=*/false);
                    if (rr == RecoverResult::TransientAbort) {
                        stats_.fail_stage = FailTimers;
                        pauseGuard.releaseNow();
                        return failKeepOn(ErrorCode::TimerTimeout, t0, ops, ctx);
                    }
                    if (rr == RecoverResult::HardFail) {
                        stats_.fail_stage = FailColdRestart;
                        captureDiagIntoStats(ops, ctx);
                        if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
                        pauseGuard.releaseNow();
                        return failHard(ErrorCode::ColdRestartFailed, t0, ops, ctx);
                    }
                    pauseGuard.releaseNow();
                    return failKeepOn(ErrorCode::Poisoned, t0, ops, ctx);
                }
                if (ops.resumeTimersAfterDrain) ops.resumeTimersAfterDrain(ctx);
                pauseGuard.releaseNow();
                return failKeepOn(drc == -1 ? ErrorCode::Poisoned : ErrorCode::DrainTimeout, t0, ops, ctx);
            }
        }

        // 2. Stop remaining timers (mailbox / IRQ-deferred) and wait for active ticks.
        if (ops.stopTimers && !ops.stopTimers(ctx, cfg_.timerWaitTimeoutUs)) {
            stats_.fail_stage = FailTimers;
            if (ops.startTimers) ops.startTimers(ctx);
            else if (ops.resumeTimersAfterDrain) ops.resumeTimersAfterDrain(ctx);
            pauseGuard.releaseNow();
            return failKeepOn(ErrorCode::TimerTimeout, t0, ops, ctx);
        }

        // 3. Save, mask, and clear GPU RBBM IRQ, then gate IRQ delivery.
        // Hold OOB_GPU_SET (if provided) and verify isGxOn before touching WinGpu MMIO (SError risk).
        savedRbbmMask_ = kGpuRbbmInt0MaskDefault;
        if (ops.readReg && ops.writeReg) {
            const bool heldGx = ops.acquireGx ? ops.acquireGx(ctx) : true;
            if (!heldGx) {
                stats_.fail_stage = FailOobGx;
                captureDiagIntoStats(ops, ctx);
                if (ops.startTimers) ops.startTimers(ctx);
                pauseGuard.releaseNow();
                return failKeepOn(ErrorCode::OobFailed, t0, ops, ctx);
            }
            if (!ops.isGxOn || ops.isGxOn(ctx)) {
                uint32_t curRbbm = 0;
                if (ops.readReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, &curRbbm) == 0 && curRbbm != 0u)
                    savedRbbmMask_ = curRbbm;
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, 0u);
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmIntClearCmd * 4u, 0xffffffffu);
                (void)ops.readReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, &curRbbm);  // flush posted write
                if (ops.barrier) ops.barrier(ctx);
            }
            if (ops.acquireGx && ops.releaseGx) ops.releaseGx(ctx);
        }
        if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, false);

        // 4. Stop GMU busy counter and release OOB holds.
        if (ops.writeReg) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegPowerCounterEnable), 0u);
            if (ops.barrier) ops.barrier(ctx);
        }
        if (ops.releaseOobVotes) ops.releaseOobVotes(ctx);

        // 5. Optional HFI PREPARE_SLUMBER (guarded), RSCC sleep (guarded), GBIF halt (guarded).
        bool hfiSlumberSucceeded = false;
        if (cfg_.hasHfiSlumber && ops.hfiPrepareSlumber) {
            const int hrc = ops.hfiPrepareSlumber(ctx);
            if (hrc != 0) {
                stats_.fail_stage = FailHfi;
                if (hrc == -2) stats_.busy_reason = BusyHfiPending;
                captureDiagIntoStats(ops, ctx);
                const bool needWakeOrCold = (hrc != -2);
                if (!rollbackBeforeCxGate(ops, ctx, /*needClockRestore=*/false, needWakeOrCold)) {
                    stats_.fail_stage = FailColdRestart;
                    if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
                    pauseGuard.releaseNow();
                    return failHard(ErrorCode::ColdRestartFailed, t0, ops, ctx);
                }
                pauseGuard.releaseNow();
                return failKeepOn(ErrorCode::HfiFailed, t0, ops, ctx);
            }
            hfiSlumberSucceeded = true;
        }
        if (cfg_.hasRsccSleep) {
            if (!hfiSlumberSucceeded || !ops.rsccSleep || ops.rsccSleep(ctx) != 0) {
                stats_.fail_stage = FailRscc;
                captureDiagIntoStats(ops, ctx);
                if (!rollbackBeforeCxGate(ops, ctx, /*needClockRestore=*/false, hfiSlumberSucceeded)) {
                    stats_.fail_stage = FailColdRestart;
                    if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
                    pauseGuard.releaseNow();
                    return failHard(ErrorCode::ColdRestartFailed, t0, ops, ctx);
                }
                pauseGuard.releaseNow();
                return failKeepOn(ErrorCode::RsccFailed, t0, ops, ctx);
            }
        }
        if (cfg_.hasGbifHaltAck && ops.gbifHalt) {
            if (ops.gbifHalt(ctx) != 0) {
                stats_.fail_stage = FailGbif;
                captureDiagIntoStats(ops, ctx);
                if (!rollbackBeforeCxGate(ops, ctx, /*needClockRestore=*/false, hfiSlumberSucceeded)) {
                    stats_.fail_stage = FailColdRestart;
                    if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
                    pauseGuard.releaseNow();
                    return failHard(ErrorCode::ColdRestartFailed, t0, ops, ctx);
                }
                pauseGuard.releaseNow();
                return failKeepOn(ErrorCode::GbifFailed, t0, ops, ctx);
            }
        }

        // 6. Mask & clear GMU2HOST / AO IRQs (1 = masked) and CX_MISC_INT_0_MASK (0 = masked!).
        if (ops.writeReg) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegGmu2HostMask), 0xffffffffu);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegAoIrqMask), 0xffffffffu);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegGmu2HostClr), 0xffffffffu);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegAoIrqClr), 0xffffffffu);
        }
        if (cfg_.cxMiscIntMaskEnabled && ops.readReg && ops.writeReg) {
            uint32_t origMask = 0u;
            if (ops.readReg(ctx, WinCxMisc, kCxMiscInt0MaskByte, &origMask) == 0) {
                savedCxMiscMask_ = origMask;
                stats_.cx_mask_saved = origMask;
            }
            // Active-high ENABLE mask: 0 disables all 32 CX_MISC lines (erhai 4bbec15c mechanism).
            (void)ops.writeReg(ctx, WinCxMisc, kCxMiscInt0MaskByte, 0u);
            (void)ops.writeReg(ctx, WinCxMisc, kCxMiscIntClearCmdByte, 0xffffffffu);
            uint32_t flush = 0u;
            (void)ops.readReg(ctx, WinCxMisc, kCxMiscInt0MaskByte, &flush);
        }
        if (ops.barrier) ops.barrier(ctx);

        // 7. Park GPUCC RCGs on XO (keeping AON branches on) and request CX GDSC collapse.
        bool cxCollapsed = false;
        if (ops.gateClocksAndCollapseCx) {
            if (ops.gateClocksAndCollapseCx(ctx, &cxCollapsed) != 0) {
                // Partial RCG park or GDSC collapse may have run; always restore clocks,
                // wake/cold-restart GMU, and restore CX_MISC/GMU IRQ masks before unmasking IRQs.
                stats_.fail_stage = FailGate;
                bool clockRestoreFailed = false;
                if (!rollbackBeforeCxGate(ops, ctx, /*needClockRestore=*/true,
                                          /*needGmuWake=*/true, /*needCxMiscRestore=*/true,
                                          &clockRestoreFailed)) {
                    stats_.fail_stage = clockRestoreFailed ? FailRestore : FailColdRestart;
                    if (clockRestoreFailed) {
                        cxPowerDown_ = true;  // CX may genuinely be powered down.
                    }
                    if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
                    if (!cxPowerDown_) pauseGuard.releaseNow();
                    else pauseGuard.disarm();
                    return failHard(ErrorCode::ColdRestartFailed, t0, ops, ctx);
                }
                pauseGuard.releaseNow();
                return failKeepOn(ErrorCode::ClockGateFailed, t0, ops, ctx);
            }
        }
        cxPowerDown_ = cxCollapsed;
        if (cxCollapsed) ++stats_.cx_collapsed;
        if (cxCollapsedOut) *cxCollapsedOut = cxCollapsed;

        ++stats_.suspends;
        stats_.busy_reason = BusyNone;
        stats_.busy_detail = 0u;
        stats_.fail_stage = FailNone;
        stats_.last_err = static_cast<int32_t>(ErrorCode::Ok);
        captureDiagIntoStats(ops, ctx);
        recordDuration(t0, ops, ctx);
        setPhase(Phase::Suspended);
        pauseGuard.disarm();
        return ErrorCode::Ok;
    }

    ErrorCode resume(const Ops &ops, void *ctx, bool *coldRestartedOut = nullptr) {
        if (coldRestartedOut) *coldRestartedOut = false;
        if (!cfg_.enabled) {
            stats_.last_err = static_cast<int32_t>(ErrorCode::Disabled);
            return ErrorCode::Disabled;
        }
        if (phase_ == Phase::Active) {
            return ErrorCode::Ok;  // Idempotent no-op
        }
        if (phase_ != Phase::Suspended) {
            stats_.busy_detail = static_cast<uint32_t>(stats_.last_err);
            stats_.busy_reason = (phase_ == Phase::Failed) ? BusyPhaseFailed : BusySuspending;
            stats_.last_err = static_cast<int32_t>(ErrorCode::Busy);
            if (phase_ == Phase::Failed && !cxPowerDown_) {
                setPaused(ops, ctx, false);
            }
            recordFirstFailure(ErrorCode::Busy, stats_.fail_stage, stats_.busy_reason);
            return ErrorCode::Busy;
        }

        const uint64_t t0 = ops.nowUs ? ops.nowUs(ctx) : 0ull;
        setPhase(Phase::Resuming);

        // 1. Restore CX GDSC, GCC GPLL0 votes, PLL0/PLL1, Hub/GMU RCGs, and GPUCC branches.
        if (ops.restoreCxAndClocks && ops.restoreCxAndClocks(ctx) != 0) {
            if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, false);
            cxPowerDown_ = true;  // CX may still be powered down; keep gSuspendPaused set.
            ++stats_.failures;
            stats_.fail_stage = FailRestore;
            stats_.last_err = static_cast<int32_t>(ErrorCode::CxPowerFailed);
            if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
            recordDuration(t0, ops, ctx);
            setPhase(Phase::Failed);
            return ErrorCode::CxPowerFailed;
        }
        cxPowerDown_ = false;  // CX is now powered on.

        // 2. Wake GMU from slumber; on failure/timeout perform clean cold-restart fallback.
        bool didColdRestart = false;
        int wakeRc = 0;
        if (ops.wakeGmu) {
            wakeRc = ops.wakeGmu(ctx, cfg_.gmuWakeTimeoutUs);
        }
        if (wakeRc != 0) {
            ++stats_.cold_restarts;
            didColdRestart = true;
            if (!ops.coldRestart || ops.coldRestart(ctx) != 0) {
                if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, false);
                ++stats_.failures;
                stats_.fail_stage = FailColdRestart;
                stats_.last_err = static_cast<int32_t>(ErrorCode::ColdRestartFailed);
                recordFirstFailure(ErrorCode::ColdRestartFailed, FailColdRestart, stats_.busy_reason);
                captureDiagIntoStats(ops, ctx);
                if (ops.postRecovery) ops.postRecovery(ctx, false);
                if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
                setPaused(ops, ctx, false);  // CX is ON; never strand clientClose().
                recordDuration(t0, ops, ctx);
                setPhase(Phase::Failed);
                return ErrorCode::ColdRestartFailed;
            }
        }
        if (coldRestartedOut) *coldRestartedOut = didColdRestart;

        // 3. Restore CX_MISC_INT_0_MASK (saved value or bit 31) and GMU IRQ masks with readback flush.
        restoreCxMiscAndGmuIrqs(ops, ctx);

        // 4. Re-arm GMU busy counter, restore RBBM_INT_0_MASK, clear pending IRQs, re-enable SPI delivery.
        // Hold OOB_GPU_SET (if provided) and verify isGxOn before touching WinGpu MMIO (SError risk).
        if (ops.writeReg) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegPowerCounterEnable), 1u);
            const bool heldGx = ops.acquireGx ? ops.acquireGx(ctx) : true;
            const bool gxReady = heldGx && (!ops.isGxOn || ops.isGxOn(ctx));
            if (gxReady) {
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmIntClearCmd * 4u, 0xffffffffu);
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u,
                                   savedRbbmMask_ ? savedRbbmMask_ : kGpuRbbmInt0MaskDefault);
                uint32_t flush = 0u;
                if (ops.readReg) (void)ops.readReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, &flush);
                if (ops.barrier) ops.barrier(ctx);
            }
            if (ops.acquireGx && heldGx && ops.releaseGx) ops.releaseGx(ctx);
            if (!gxReady) {
                if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, false);
                ++stats_.failures;
                stats_.fail_stage = FailPostWakeGx;
                stats_.last_err = static_cast<int32_t>(ErrorCode::WakeFailed);
                recordFirstFailure(ErrorCode::WakeFailed, FailPostWakeGx, stats_.busy_reason);
                captureDiagIntoStats(ops, ctx);
                if (didColdRestart && ops.postRecovery) ops.postRecovery(ctx, false);
                if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, true);
                setPaused(ops, ctx, false);  // CX is ON; never strand clientClose().
                recordDuration(t0, ops, ctx);
                setPhase(Phase::Failed);
                return ErrorCode::WakeFailed;
            }
        }
        if (didColdRestart && ops.postRecovery) ops.postRecovery(ctx, true);
        if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, true);

        // 5. Resume DCVS / mailbox / hangcheck timers and re-open submissions.
        if (ops.startTimers) ops.startTimers(ctx);
        if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, false);
        setPaused(ops, ctx, false);

        ++stats_.resumes;
        stats_.busy_reason = BusyNone;
        stats_.busy_detail = 0u;
        stats_.fail_stage = FailNone;
        stats_.last_err = static_cast<int32_t>(ErrorCode::Ok);
        recordDuration(t0, ops, ctx);
        setPhase(Phase::Active);
        return ErrorCode::Ok;
    }

    // Single-line concise telemetry (< 220 B) for IOLog.
    static int formatSuspendLine(char *buf, size_t size, ErrorCode rc, Phase before, Phase after,
                                 uint32_t ms, const char *drainLabel, bool cxCollapsed,
                                 uint32_t maskBefore, bool cxMiscUnverified) {
        return snprintf(buf, size,
                        "MuyuGpu: pm kOff ok=%u st=%u->%u ms=%u drain=%s cx=%s mask=%#x->0 err=%d%s\n",
                        rc == ErrorCode::Ok ? 1u : 0u,
                        static_cast<unsigned>(before), static_cast<unsigned>(after),
                        ms, drainLabel ? drainLabel : "ok",
                        cxCollapsed ? "col" : "on",
                        maskBefore, static_cast<int>(rc),
                        cxMiscUnverified ? " cxmisc=unver" : "");
    }

    static int formatResumeLine(char *buf, size_t size, ErrorCode rc, Phase before, Phase after,
                                uint32_t ms, bool coldRestarted, uint32_t maskAfter) {
        return snprintf(buf, size,
                        "MuyuGpu: pm kOn ok=%u st=%u->%u ms=%u wake=%s mask=0->%#x err=%d\n",
                        rc == ErrorCode::Ok ? 1u : 0u,
                        static_cast<unsigned>(before), static_cast<unsigned>(after),
                        ms, coldRestarted ? "cold" : "slumber",
                        maskAfter, static_cast<int>(rc));
    }

    static int formatStatsLine(char *buf, size_t size, const Stats &s) {
        return snprintf(buf, size,
                        "en=%u st=%u sus=%u res=%u fail=%u abort=%u cold=%u cxcol=%u mask=%#x err=%d ms=%u "
                        "hst=%d herr=%#x hpois=%u hctrl=%#x hpend=%#x hskip=%u hskc=%#x "
                        "q0=%#x q1=%#x g2h=%#x aob=%#x gxs=%#x ahbf=%#x oobi=%#x br=%u bd=%u fs=%u pst=%u "
                        "ferr=%d ffs=%u fbr=%u",
                        s.enabled, s.state, s.suspends, s.resumes, s.failures, s.drain_aborts,
                        s.cold_restarts, s.cx_collapsed, s.cx_mask_saved, s.last_err, s.last_ms,
                        s.hfi_st, s.hfi_err, s.hfi_poisoned, s.hfi_ctrl, s.hfi_pending,
                        s.hfi_skipped, s.hfi_skip_code, s.hfi_q0_rw, s.hfi_q1_rw,
                        s.g2h_info, s.ao_busy, s.gx_status, s.ahb_fence, s.oob_ifpc,
                        s.busy_reason, s.busy_detail, s.fail_stage, s.pause_stuck,
                        s.first_err, s.first_fail_stage, s.first_busy_reason);
    }

    uint32_t restoredCxMiscMaskValue() const {
        return savedCxMiscMask_ ? savedCxMiscMask_ : kCxMiscIntGpuCcIrq;
    }

private:
    void setPhase(Phase p) {
        phase_ = p;
        stats_.state = static_cast<uint32_t>(p);
    }

    void recordDuration(uint64_t t0, const Ops &ops, void *ctx) {
        if (!ops.nowUs) return;
        const uint64_t t1 = ops.nowUs(ctx);
        stats_.last_ms = (t1 >= t0) ? static_cast<uint32_t>((t1 - t0) / 1000ull) : 0u;
    }

    void recordFirstFailure(ErrorCode err, uint32_t failStage, uint32_t busyReason) {
        if (stats_.first_err != 0) return;
        stats_.first_err = static_cast<int32_t>(err);
        stats_.first_fail_stage = failStage;
        stats_.first_busy_reason = busyReason;
    }

    ErrorCode failKeepOn(ErrorCode err, uint64_t t0 = 0ull, const Ops &ops = {}, void *ctx = nullptr) {
        ++stats_.failures;
        stats_.last_err = static_cast<int32_t>(err);
        recordFirstFailure(err, stats_.fail_stage, stats_.busy_reason);
        if (t0 && ops.nowUs) recordDuration(t0, ops, ctx);
        setPhase(Phase::Active);
        return err;
    }

    ErrorCode failHard(ErrorCode err, uint64_t t0, const Ops &ops, void *ctx) {
        if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, false);
        ++stats_.failures;
        stats_.last_err = static_cast<int32_t>(err);
        recordFirstFailure(err, stats_.fail_stage, stats_.busy_reason);
        if (t0 && ops.nowUs) recordDuration(t0, ops, ctx);
        setPhase(Phase::Failed);
        return err;
    }

    void restoreCxMiscAndGmuIrqs(const Ops &ops, void *ctx) {
        if (cfg_.cxMiscIntMaskEnabled && ops.writeReg) {
            const uint32_t target = restoredCxMiscMaskValue();
            (void)ops.writeReg(ctx, WinCxMisc, kCxMiscIntClearCmdByte, 0xffffffffu);
            (void)ops.writeReg(ctx, WinCxMisc, kCxMiscInt0MaskByte, target);
            if (ops.readReg) {
                uint32_t flush = 0u;
                (void)ops.readReg(ctx, WinCxMisc, kCxMiscInt0MaskByte, &flush);
            }
        }
        if (ops.writeReg) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegGmu2HostClr), 0xffffffffu);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegGmu2HostMask), ~kGmu2HostCm3FaultMask);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegAoIrqClr), 0xffffffffu);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegAoIrqMask), ~kGmuAoFatalMask);
            if (ops.barrier) ops.barrier(ctx);
        }
    }

    void setPaused(const Ops &ops, void *ctx, bool paused) {
        paused_ = paused;
        stats_.pause_stuck = paused ? 1u : 0u;
        if (ops.pauseSubmits) ops.pauseSubmits(ctx, paused);
    }

    void captureDiagIntoStats(const Ops &ops, void *ctx) {
        if (!ops.captureDiag) return;
        HfiDiag d{};
        ops.captureDiag(ctx, &d);
        stats_.hfi_st = d.hfi_st;
        stats_.hfi_err = d.hfi_err;
        stats_.hfi_poisoned = d.hfi_poisoned;
        stats_.hfi_ctrl = d.hfi_ctrl;
        stats_.hfi_pending = d.hfi_pending;
        stats_.hfi_skipped = d.hfi_skipped;
        stats_.hfi_skip_code = d.hfi_skip_code;
        stats_.hfi_q0_rw = d.hfi_q0_rw;
        stats_.hfi_q1_rw = d.hfi_q1_rw;
        stats_.g2h_info = d.g2h_info;
        stats_.ao_busy = d.ao_busy;
        stats_.gx_status = d.gx_status;
        stats_.ahb_fence = d.ahb_fence;
        stats_.oob_ifpc = d.oob_ifpc;
    }

    enum class RecoverResult : uint8_t {
        Ok = 0,
        TransientAbort = 1,
        HardFail = 2,
    };

    // Full recovery path when suspend() encounters Poisoned before or during drain:
    // stopTimers -> mask RBBM -> disable IRQ -> mask GMU/AO/CX_MISC -> coldRestart -> restore.
    // Do NOT call releaseOobVotes() before coldRestart(): writing HOST2GMU_INTR_SET (1<<29 / 1<<31)
    // latches pending HOST2GMU IRQs that trigger cm3=0x8000 on CM3 cold boot (matching 286baca).
    // Transient stopTimers timeout returns TransientAbort (stay Phase::Active) instead of FailColdRestart.
    RecoverResult recoverFromPoisoned(const Ops &ops, void *ctx, bool timersStopped) {
        if (!timersStopped && ops.stopTimers && !ops.stopTimers(ctx, cfg_.timerWaitTimeoutUs)) {
            if (ops.startTimers) ops.startTimers(ctx);
            else if (ops.resumeTimersAfterDrain) ops.resumeTimersAfterDrain(ctx);
            return RecoverResult::TransientAbort;
        }
        savedRbbmMask_ = kGpuRbbmInt0MaskDefault;
        if (ops.readReg && ops.writeReg) {
            const bool heldGx = ops.acquireGx ? ops.acquireGx(ctx) : true;
            if (heldGx && (!ops.isGxOn || ops.isGxOn(ctx))) {
                uint32_t curRbbm = 0;
                if (ops.readReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, &curRbbm) == 0 && curRbbm != 0u)
                    savedRbbmMask_ = curRbbm;
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, 0u);
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmIntClearCmd * 4u, 0xffffffffu);
                (void)ops.readReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, &curRbbm);
                if (ops.barrier) ops.barrier(ctx);
            }
            if (ops.acquireGx && heldGx && ops.releaseGx) ops.releaseGx(ctx);
        }
        if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, false);
        if (ops.writeReg) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegPowerCounterEnable), 0u);
            if (ops.barrier) ops.barrier(ctx);
        }
        if (ops.writeReg) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegGmu2HostMask), 0xffffffffu);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegAoIrqMask), 0xffffffffu);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegGmu2HostClr), 0xffffffffu);
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegAoIrqClr), 0xffffffffu);
        }
        if (cfg_.cxMiscIntMaskEnabled && ops.readReg && ops.writeReg) {
            uint32_t origMask = 0u;
            if (ops.readReg(ctx, WinCxMisc, kCxMiscInt0MaskByte, &origMask) == 0) {
                savedCxMiscMask_ = origMask;
                stats_.cx_mask_saved = origMask;
            }
            (void)ops.writeReg(ctx, WinCxMisc, kCxMiscInt0MaskByte, 0u);
            (void)ops.writeReg(ctx, WinCxMisc, kCxMiscIntClearCmdByte, 0xffffffffu);
            uint32_t flush = 0u;
            (void)ops.readReg(ctx, WinCxMisc, kCxMiscInt0MaskByte, &flush);
        }
        if (ops.barrier) ops.barrier(ctx);

        ++stats_.cold_restarts;
        if (!ops.coldRestart || ops.coldRestart(ctx) != 0) {
            if (ops.postRecovery) ops.postRecovery(ctx, false);
            return RecoverResult::HardFail;
        }
        restoreCxMiscAndGmuIrqs(ops, ctx);
        if (ops.restoreOobVotes) ops.restoreOobVotes(ctx);
        if (ops.writeReg) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegPowerCounterEnable), 1u);
            const bool heldGx = ops.acquireGx ? ops.acquireGx(ctx) : true;
            const bool gxReady = heldGx && (!ops.isGxOn || ops.isGxOn(ctx));
            if (gxReady) {
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmIntClearCmd * 4u, 0xffffffffu);
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u,
                                   savedRbbmMask_ ? savedRbbmMask_ : kGpuRbbmInt0MaskDefault);
                if (ops.readReg) {
                    uint32_t flush = 0u;
                    (void)ops.readReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, &flush);
                }
            }
            if (ops.acquireGx && heldGx && ops.releaseGx) ops.releaseGx(ctx);
            if (!gxReady) {
                if (ops.postRecovery) ops.postRecovery(ctx, false);
                return RecoverResult::HardFail;
            }
            if (ops.barrier) ops.barrier(ctx);
        }
        if (ops.postRecovery) ops.postRecovery(ctx, true);
        if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, true);
        if (ops.startTimers) ops.startTimers(ctx);
        else if (ops.resumeTimersAfterDrain) ops.resumeTimersAfterDrain(ctx);
        if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, false);
        return RecoverResult::Ok;
    }

    // Returns true iff hardware was cleanly returned to Active-safe state so timers and
    // submissions may safely resume. Returns false if clock restore or GMU wake/cold-restart
    // failed (caller must transition to Phase::Failed; caller's PauseGuard clears pause unless
    // *clockRestoreFailedOut is true).
    bool rollbackBeforeCxGate(const Ops &ops, void *ctx, bool needClockRestore, bool needGmuWake,
                              bool needCxMiscRestore = false, bool *clockRestoreFailedOut = nullptr) {
        if (clockRestoreFailedOut) *clockRestoreFailedOut = false;
        if (needClockRestore && ops.restoreCxAndClocks) {
            if (ops.restoreCxAndClocks(ctx) != 0) {
                if (clockRestoreFailedOut) *clockRestoreFailedOut = true;
                return false;
            }
        }
        bool didColdRestart = false;
        if (needGmuWake) {
            int wakeRc = ops.wakeGmu ? ops.wakeGmu(ctx, cfg_.gmuWakeTimeoutUs) : 0;
            if (wakeRc != 0) {
                ++stats_.cold_restarts;
                didColdRestart = true;
                if (!ops.coldRestart || ops.coldRestart(ctx) != 0) {
                    if (ops.postRecovery) ops.postRecovery(ctx, false);
                    return false;
                }
            }
        }
        if (needCxMiscRestore) restoreCxMiscAndGmuIrqs(ops, ctx);
        if (ops.restoreOobVotes) ops.restoreOobVotes(ctx);
        if (ops.writeReg) {
            (void)ops.writeReg(ctx, WinGmu, gmuRegByte(kGmuRegPowerCounterEnable), 1u);
            const bool heldGx = ops.acquireGx ? ops.acquireGx(ctx) : true;
            const bool gxReady = heldGx && (!ops.isGxOn || ops.isGxOn(ctx));
            if (gxReady) {
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmIntClearCmd * 4u, 0xffffffffu);
                (void)ops.writeReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u,
                                   savedRbbmMask_ ? savedRbbmMask_ : kGpuRbbmInt0MaskDefault);
                if (ops.readReg) {
                    uint32_t flush = 0u;
                    (void)ops.readReg(ctx, WinGpu, kGpuRegRbbmInt0Mask * 4u, &flush);
                }
            }
            if (ops.acquireGx && heldGx && ops.releaseGx) ops.releaseGx(ctx);
            if (!gxReady) {
                if (didColdRestart && ops.postRecovery) ops.postRecovery(ctx, false);
                // GX is unexpectedly off after rollback; never touch WinGpu MMIO (SError risk).
                return false;
            }
            if (ops.barrier) ops.barrier(ctx);
        }
        if (didColdRestart && ops.postRecovery) ops.postRecovery(ctx, true);
        if (ops.setIrqEnabled) ops.setIrqEnabled(ctx, true);
        if (ops.startTimers) ops.startTimers(ctx);
        if (ops.setSuspendFailed) ops.setSuspendFailed(ctx, false);
        return true;
    }

    Config cfg_{};
    Phase phase_ = Phase::Active;
    Stats stats_{};
    bool paused_ = false;
    bool cxPowerDown_ = false;
    uint32_t savedCxMiscMask_ = 0u;
    uint32_t savedRbbmMask_ = kGpuRbbmInt0MaskDefault;
};

}  // namespace muyu_gpu_suspend
