// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared helpers for Xiaomi Pad 7 Pro (muyu) MuyuTouch driver and host adversarial tests:
//   - GENI manual SPI chip-select command sequencing
//   - Panel coordinate orientation transform
//   - Display power state and error-recovery policy state machine
#ifndef MUYU_TOUCH_HELPERS_H
#define MUYU_TOUCH_HELPERS_H

#include <stdint.h>
#include "TouchScreenHid.h"

extern "C" {
#include "GeniSpi.h"
}

namespace muyutouch {

constexpr uint32_t kSpiCsAssert = 8u;
constexpr uint32_t kSpiCsDeassert = 9u;

enum class CsResult : int {
    Ok = 0,
    Timeout = -1,
    Busy = -2,
    Error = -3,
};

template <class Read, class Write, class DelayUs>
CsResult geniCsCommand(Read rd, Write wr, DelayUs delayUs, uint32_t opcode)
{
    // Wait briefly if a prior M_CMD is still winding down.
    for (unsigned wait = 0; wait < 2000u && (rd(SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE); ++wait) {
        delayUs(5u);
    }
    if (rd(SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE) {
        return CsResult::Busy;
    }
    wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(SE_GENI_M_CMD0, opcode << GENI_M_OPCODE_SHIFT);
    for (unsigned poll = 0; poll < 2000u; ++poll) {
        const uint32_t status = rd(SE_GENI_M_IRQ_STATUS);
        if (status & GENI_M_ERRORS) {
            wr(SE_GENI_M_IRQ_CLEAR, status);
            return CsResult::Error;
        }
        if ((status & GENI_M_CMD_DONE) && !(rd(SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE)) {
            wr(SE_GENI_M_IRQ_CLEAR, status);
            return CsResult::Ok;
        }
        delayUs(5u);
    }
    return CsResult::Timeout;
}

enum class RotationMode : uint32_t {
    FlipY = 0,
    Identity = 1,
    Rotate180 = 2,
    FlipX = 3,
};

inline void applyPanelRotation(int32_t &x, int32_t &y, uint32_t rotMode, int32_t longMax, int32_t shortMax)
{
    switch (static_cast<RotationMode>(rotMode)) {
        case RotationMode::FlipY:
            y = (shortMax - 1) - y;
            break;
        case RotationMode::Rotate180:
            x = (longMax - 1) - x;
            y = (shortMax - 1) - y;
            break;
        case RotationMode::FlipX:
            x = (longMax - 1) - x;
            break;
        case RotationMode::Identity:
        default:
            break;
    }
}

enum class DisplayPowerState : int {
    Unknown = -1,
    Off = 0,
    On = 1,
};

struct RecoveryPolicy {
    static constexpr unsigned kCancelErrorThreshold = 5u;
    static constexpr unsigned kCancelBadHdrThreshold = 5u;
    static constexpr unsigned kRecoverErrorThreshold = 50u;
    static constexpr unsigned kRecoverBadHdrThreshold = 150u;
    static constexpr unsigned kPreFrameRecoverBadHdrThreshold = 1500u;
    static constexpr uint64_t kBaseBackoffMs = 2000ULL;
    static constexpr uint64_t kMaxBackoffMs = 16000ULL;

    unsigned consecutiveErrors = 0;
    unsigned consecutiveBadHdr = 0;
    unsigned recoveryCount = 0;
    uint64_t lastRecoveryMs = 0;
    uint64_t backoffMs = kBaseBackoffMs;

    void onValidFrame()
    {
        consecutiveErrors = 0;
        consecutiveBadHdr = 0;
        backoffMs = kBaseBackoffMs;
    }

    void onPeekError()
    {
        ++consecutiveErrors;
    }

    void onBadHeader()
    {
        ++consecutiveBadHdr;
    }

    bool shouldCancelTouches() const
    {
        return consecutiveErrors >= kCancelErrorThreshold || consecutiveBadHdr >= kCancelBadHdrThreshold;
    }

    bool shouldRecover(uint64_t nowMs, bool hadValidFrames = true) const
    {
        const unsigned badHdrLimit = hadValidFrames ? kRecoverBadHdrThreshold : kPreFrameRecoverBadHdrThreshold;
        if (consecutiveErrors < kRecoverErrorThreshold && consecutiveBadHdr < badHdrLimit) {
            return false;
        }
        return lastRecoveryMs == 0 || (nowMs - lastRecoveryMs) >= backoffMs;
    }

    void onRecoveryAttempt(uint64_t nowMs)
    {
        lastRecoveryMs = nowMs;
        ++recoveryCount;
        consecutiveErrors = 0;
        consecutiveBadHdr = 0;
        if (backoffMs < kMaxBackoffMs) {
            backoffMs *= 2u;
            if (backoffMs > kMaxBackoffMs) {
                backoffMs = kMaxBackoffMs;
            }
        }
    }
};

// Clean-room active-doze re-arm state machine and idle read-rate divider.
// Mechanism reference: UniXNU-sheng/package/TouchDoze.h (commit b33607ab68f27a16f64ddf6562a2d2d1a8f6eb66).
enum class DozeAction : uint8_t {
    None = 0,
    EnterDoze = 1,
    ExitDoze = 2,
};

struct DozeRearmState {
    static constexpr uint64_t kDefaultIdleMs = 3000ULL;

    uint64_t lastActivityMs = 0;
    uint64_t idleMs = kDefaultIdleMs;
    uint64_t skipPhase = 0;
    bool armed = false;

    void reset(uint64_t nowMs)
    {
        lastActivityMs = nowMs;
        skipPhase = 0;
        armed = false;
    }

    void onActivity(uint64_t nowMs)
    {
        lastActivityMs = nowMs;
        skipPhase = 0;
    }

    bool isIdleEnough(uint64_t nowMs) const
    {
        return lastActivityMs != 0 && nowMs >= lastActivityMs && (nowMs - lastActivityMs) >= idleMs;
    }

    DozeAction step(uint64_t nowMs, bool enabled, bool active)
    {
        if (active) {
            onActivity(nowMs);
            return armed ? DozeAction::ExitDoze : DozeAction::None;
        }
        if (!enabled) {
            skipPhase = 0;
            return armed ? DozeAction::ExitDoze : DozeAction::None;
        }
        if (armed) {
            return DozeAction::None;
        }
        return isIdleEnough(nowMs) ? DozeAction::EnterDoze : DozeAction::None;
    }

    void onEnterResult(uint64_t nowMs, bool ok)
    {
        if (ok) {
            armed = true;
        } else {
            // Back off one full idle window before retrying the mailbox command.
            lastActivityMs = nowMs;
        }
    }

    void onExitComplete()
    {
        armed = false;
    }

    // Returns true if this fresh frame header may be skipped without reading the 5 KiB matrix.
    bool shouldSkipFrame(uint64_t nowMs, bool active, uint32_t idleDiv)
    {
        if (active || idleDiv <= 1u || !isIdleEnough(nowMs)) {
            skipPhase = 0;
            return false;
        }
        const bool skip = (skipPhase % idleDiv) != 0;
        ++skipPhase;
        return skip;
    }
};

// Symmetric wrap0 clock-off helper: must only run under GccVoteGuard with SPI DMA drained.
// Withdraws TM_VOTE_WRAP0_ALL from GCC+0x52008 and clears TM_CMD_RCG_ROOT_EN in TM_S4_RCG_CMD.
// Never touches shared GPLL0. Fails closed (zero MMIO writes) if lockHeld is false.
struct ClockOffResult {
    bool ok = false;
    bool lockHeld = false;
    uint32_t voteBefore = 0;
    uint32_t voteAfter = 0;
    uint32_t cmdBefore = 0;
    uint32_t cmdAfter = 0;
};

template <class Read, class Write>
ClockOffResult disableWrap0Clock(Read rd, Write wr, bool lockHeld,
                                 uint32_t voteReg, uint32_t voteMask,
                                 uint32_t rcgCmdReg, uint32_t rcgRootEnBit)
{
    ClockOffResult res{};
    res.lockHeld = lockHeld;
    if (!lockHeld) {
        return res;
    }
    res.voteBefore = rd(voteReg);
    res.voteAfter = res.voteBefore & ~voteMask;
    wr(voteReg, res.voteAfter);
    res.cmdBefore = rd(rcgCmdReg);
    res.cmdAfter = res.cmdBefore & ~rcgRootEnBit;
    wr(rcgCmdReg, res.cmdAfter);
    res.ok = true;
    return res;
}

template <class Read, class DelayUs>
bool drainSpiDmaActive(Read rd, DelayUs delayUs, uint32_t statusReg, uint32_t activeMask, unsigned maxPolls)
{
    for (unsigned poll = 0; poll < maxPolls; ++poll) {
        if ((rd(statusReg) & activeMask) == 0u) {
            return true;
        }
        delayUs(5u);
    }
    return (rd(statusReg) & activeMask) == 0u;
}

// IRQ-first THP pump policy: when GPIO 54 IRQ is live, wait for the IRQ first (with a 50 ms
// safety timeout while active, and a slow 10 s idle watchdog so 0.65 Hz ~1.54 s NT36532E doze
// wakeups incur zero blind timer SPI reads) and perform a single direct nvt_read_frame() DMA
// read instead of redundant nvt_peek_frame_header() pre-reads.
struct IrqPumpPolicy {
    static constexpr unsigned kActiveIrqWaitMs = 50u;
    static constexpr unsigned kDefaultIdleIrqWaitMs = 10000u;
    static constexpr unsigned kMinIdleIrqWaitMs = 10u;
    static constexpr unsigned kMaxIdleIrqWaitMs = 60000u;

    static unsigned clampIdleIrqWaitMs(uint32_t rawWait)
    {
        if (rawWait < kMinIdleIrqWaitMs) {
            return kMinIdleIrqWaitMs;
        }
        if (rawWait > kMaxIdleIrqWaitMs) {
            return kMaxIdleIrqWaitMs;
        }
        return static_cast<unsigned>(rawWait);
    }

    static bool useDirectIrqRead(bool irqLive, bool missDead)
    {
        return irqLive && !missDead;
    }

    static bool shouldWaitBeforeRead(bool irqLive, bool missDead, unsigned lastCounter)
    {
        return useDirectIrqRead(irqLive, missDead) && lastCounter != 0xffffffffu;
    }

    static unsigned irqWaitTimeoutMs(bool active, unsigned idleWaitMs)
    {
        if (active) {
            return idleWaitMs < kActiveIrqWaitMs ? idleWaitMs : kActiveIrqWaitMs;
        }
        return idleWaitMs;
    }

    static unsigned clampWaitMs(unsigned waitMs)
    {
        return waitMs == 0u ? 1u : waitMs;
    }

    static bool shouldSkipReadOnLatchWake(bool wokeByIrq, bool waitedForLatch)
    {
        return !wokeByIrq && waitedForLatch;
    }
};

// Active-move report rate divider: coalesces steady-state MOVE-only reports
// (noteCount == 0, unchanged contact mask) to 1/div while ALWAYS delivering
// DOWN, UP, Cancel, Palm, Full, or any contact-mask transition with 0 latency.
struct ActiveMoveDivider {
    static constexpr uint32_t kMaxDiv = 4u;
    uint32_t phase = 0;
    uint32_t lastMask = 0;
    volatile uint64_t coalesced = 0;

    void reset()
    {
        phase = 0;
        lastMask = 0;
    }

    bool shouldDeliver(uint32_t div, unsigned reportCount, unsigned noteCount, uint32_t activeMask)
    {
        if (reportCount == 0u) {
            return false;
        }
        if (activeMask == 0u) {
            phase = 0;
            lastMask = 0;
            return true;
        }
        const bool stateChange = (noteCount > 0u) || (activeMask != lastMask);
        lastMask = activeMask;
        if (stateChange || div <= 1u) {
            phase = 0;
            return true;
        }
        ++phase;
        if (phase >= div) {
            phase = 0;
            return true;
        }
        __atomic_fetch_add(&coalesced, 1u, __ATOMIC_RELAXED);
        return false;
    }
};

// Time-window latching coalescer for steady-state MOVE-only HID reports:
//   - DOWN, UP, Cancel, Palm, Full, or any contact-mask transition ALWAYS deliver
//     immediately (0 latency), discard any stale latched MOVE, and reset the window timer.
//   - Steady-state MOVE arriving < minIntervalUs since the last delivered report is
//     LATCHED (latest report bytes, scanAbs & scanUs preserved, never dropped).
//   - When the window expires (either on next frame or pump timeout), flushDue() emits
//     the latched final resting position so it is never stranded, without anchoring to
//     wakeup wall clock (eliminating wakeup jitter accumulation).
//   - Default interval matches the 120 Hz VSync period (8333 us) rather than 7800 us,
//     avoiding the ~122 ms beat wave against 8333.3 us VSync that causes double/empty buckets.
//   - On normal deadline expiry (1..2 intervals elapsed), lastDeliverUs advances to the
//     exact deadline tick (lastDeliverUs + minIntervalUs) so wakeup lag never accumulates
//     AND mid-window 240 Hz samples do not regress lastDeliverUs into a 240 Hz delay line.
//     On forced flush or stalled wakeup (>= 2 intervals late), lastDeliverUs anchors to
//     the flushed frame's scan timestamp (pendingScanUs) rather than wakeup wall clock.
//   - Uses signed 64-bit modular differences to handle UINT64_MAX wraparound cleanly while
//     guarding against small out-of-order timestamps (within kMaxOutOfOrderUs).
//   - Default interval (7000 us, strictly below 120.585 Hz = 8293 us panel period) passes
//     every steady 120 Hz frame immediately without beat-frequency hitching while still
//     coalescing >140 Hz bursts.
struct MoveLatchCoalescer {
    static constexpr uint32_t kDefaultMinIntervalUs = 7000u;  // < 8293 us (120.585 Hz): zero beat hitch
    static constexpr uint32_t kMaxMinIntervalUs = 20000u;
    static constexpr uint64_t kMaxOutOfOrderUs = 1000000ULL;

    bool hasPending = false;
    uint8_t pendingReport[kScreenReportBytes] = {};
    uint64_t pendingScanAbs = 0;
    uint64_t pendingScanUs = 0;
    bool havePendingScanUs = false;
    uint64_t lastDeliverUs = 0;
    bool haveLastDeliver = false;
    volatile uint64_t coalesced = 0;

    void reset()
    {
        hasPending = false;
        pendingScanAbs = 0;
        pendingScanUs = 0;
        havePendingScanUs = false;
        lastDeliverUs = 0;
        haveLastDeliver = false;
    }

    static bool isSmallOutOfOrder(int64_t elapsed)
    {
        return elapsed < 0 && elapsed >= -static_cast<int64_t>(kMaxOutOfOrderUs);
    }

    // Unconditionally latch a MOVE without emitting or advancing lastDeliverUs (used while
    // ReportPacer still holds pending edge reports, so strict FIFO order is preserved and the
    // latest resting position is never silently dropped).
    void latchMove(const uint8_t report[kScreenReportBytes], uint64_t scanAbs, uint64_t nowUs)
    {
        if (hasPending && havePendingScanUs &&
            isSmallOutOfOrder(static_cast<int64_t>(nowUs - pendingScanUs))) {
            __atomic_fetch_add(&coalesced, 1u, __ATOMIC_RELAXED);
            return;
        }
        for (size_t i = 0; i < kScreenReportBytes; ++i) {
            pendingReport[i] = report[i];
        }
        pendingScanAbs = scanAbs;
        pendingScanUs = nowUs;
        havePendingScanUs = true;
        hasPending = true;
        __atomic_fetch_add(&coalesced, 1u, __ATOMIC_RELAXED);
    }

    bool submitMove(const uint8_t report[kScreenReportBytes], uint64_t scanAbs,
                    uint64_t nowUs, uint32_t minIntervalUs, bool bypass)
    {
        if (bypass || minIntervalUs == 0u || !haveLastDeliver) {
            hasPending = false;
            pendingScanAbs = 0;
            pendingScanUs = 0;
            havePendingScanUs = false;
            if (!haveLastDeliver || !isSmallOutOfOrder(static_cast<int64_t>(nowUs - lastDeliverUs))) {
                lastDeliverUs = nowUs;
                haveLastDeliver = true;
            }
            return true;
        }
        const int64_t elapsed = static_cast<int64_t>(nowUs - lastDeliverUs);
        if (elapsed < -static_cast<int64_t>(kMaxOutOfOrderUs) ||
            elapsed >= static_cast<int64_t>(minIntervalUs)) {
            hasPending = false;
            pendingScanAbs = 0;
            pendingScanUs = 0;
            havePendingScanUs = false;
            lastDeliverUs = nowUs;
            haveLastDeliver = true;
            return true;
        }
        if (elapsed < 0) {
            // Out-of-order MOVE older than the last delivered frame: do not regress position or anchor.
            __atomic_fetch_add(&coalesced, 1u, __ATOMIC_RELAXED);
            return false;
        }
        if (hasPending && havePendingScanUs &&
            isSmallOutOfOrder(static_cast<int64_t>(nowUs - pendingScanUs))) {
            // Out-of-order MOVE older than the already-latched frame: keep the newer resting position.
            __atomic_fetch_add(&coalesced, 1u, __ATOMIC_RELAXED);
            return false;
        }
        for (size_t i = 0; i < kScreenReportBytes; ++i) {
            pendingReport[i] = report[i];
        }
        pendingScanAbs = scanAbs;
        pendingScanUs = nowUs;
        havePendingScanUs = true;
        hasPending = true;
        __atomic_fetch_add(&coalesced, 1u, __ATOMIC_RELAXED);
        return false;
    }

    bool flushDue(uint64_t nowUs, uint32_t minIntervalUs, bool force,
                  uint8_t outReport[kScreenReportBytes], uint64_t &outScanAbs)
    {
        if (!hasPending) {
            return false;
        }
        int64_t elapsed = 0;
        if (haveLastDeliver) {
            elapsed = static_cast<int64_t>(nowUs - lastDeliverUs);
            if (!force && minIntervalUs > 0u &&
                elapsed >= -static_cast<int64_t>(kMaxOutOfOrderUs) &&
                elapsed < static_cast<int64_t>(minIntervalUs)) {
                return false;
            }
        }
        for (size_t i = 0; i < kScreenReportBytes; ++i) {
            outReport[i] = pendingReport[i];
        }
        outScanAbs = pendingScanAbs;
        const uint64_t scanAnchorUs = havePendingScanUs ? pendingScanUs : nowUs;
        hasPending = false;
        pendingScanAbs = 0;
        pendingScanUs = 0;
        havePendingScanUs = false;
        if (!force && minIntervalUs > 0u && haveLastDeliver &&
            elapsed >= static_cast<int64_t>(minIntervalUs) &&
            elapsed < static_cast<int64_t>(minIntervalUs) * 2) {
            // Anchor to the scheduled deadline (not wakeup wall clock) so OS wakeup lag never
            // accumulates and mid-window 240 Hz samples never collapse into a 240 Hz delay line.
            lastDeliverUs = lastDeliverUs + minIntervalUs;
        } else {
            // Forced flush, first delivery, or stalled wakeup (>= 2 intervals late): anchor to
            // the flushed frame's scan timestamp (converted to us) instead of wakeup wall clock.
            lastDeliverUs = scanAnchorUs;
        }
        haveLastDeliver = true;
        return true;
    }

    uint32_t remainingUs(uint64_t nowUs, uint32_t minIntervalUs) const
    {
        if (!hasPending || minIntervalUs == 0u || !haveLastDeliver) {
            return 0u;
        }
        const int64_t elapsed = static_cast<int64_t>(nowUs - lastDeliverUs);
        if (elapsed < -static_cast<int64_t>(kMaxOutOfOrderUs) ||
            elapsed >= static_cast<int64_t>(minIntervalUs)) {
            return 0u;
        }
        if (elapsed < 0) {
            return minIntervalUs;
        }
        return static_cast<uint32_t>(minIntervalUs - static_cast<uint64_t>(elapsed));
    }

    // Exact sub-millisecond wait interval (capped to maxWaitMs * 1000 us) with zero
    // ceil-to-ms rounding drift. Returns 0 when already due or when no move is pending.
    uint32_t waitTimeoutUs(uint64_t nowUs, uint32_t minIntervalUs, uint32_t maxWaitMs) const
    {
        if (!hasPending) {
            return 0u;
        }
        const uint32_t remUs = remainingUs(nowUs, minIntervalUs);
        const uint32_t maxWaitUs = maxWaitMs > (0xffffffffu / 1000u) ? 0xffffffffu : (maxWaitMs * 1000u);
        return remUs < maxWaitUs ? remUs : maxWaitUs;
    }
};

// Unified minimum-interval HID report pacer (enforces minIntervalUs across ALL report types,
// including 2-report Palm/Cancel sequences and rapid flapping DOWN/UP/PALM edges):
//   - Normal steady-state 120 Hz / 240 Hz MOVE drags still go through MoveLatchCoalescer so
//     exact VSync deadline anchoring is preserved with zero drift.
//   - When an edge burst arrives (e.g. anyPalm emitting [cancel, release] or a flapping contact
//     bouncing faster than minIntervalUs), report[0] delivers immediately if spaced >= minIntervalUs
//     from the last delivery, and follow-up reports are FIFO-queued at >= minIntervalUs spacing.
//   - If a sustained storm fills the bounded FIFO ring, it compacts to a single wire-state
//     transition synthesized directly from lastDelivered -> latestTarget, guaranteeing zero
//     unmatched UP/Valid events for paths WindowServer never saw go DOWN.
//   - Setting minIntervalUs == 0 disables pacing for live A/B comparison.
struct ReportPacer {
    static constexpr unsigned kCapacity = 8u;
    static constexpr uint64_t kMaxOutOfOrderUs = 1000000ULL;

    struct Entry {
        uint8_t report[kScreenReportBytes] = {};
        uint64_t scanAbs = 0;
        uint64_t scanUs = 0;
    };

    Entry queue[kCapacity] = {};
    unsigned head = 0;
    unsigned count = 0;
    bool compacted = false;
    uint8_t compactTarget[kScreenReportBytes] = {};
    uint64_t compactScanAbs = 0;
    uint64_t compactScanUs = 0;

    ScreenSlot lastDelivered[kScreenSlots] = {};
    bool hasLastDelivered = false;
    uint64_t lastDeliverUs = 0;
    bool haveLastDeliver = false;
    uint64_t lastWallUs = 0;
    bool haveLastWall = false;

    volatile uint64_t queued = 0;
    volatile uint64_t dropped = 0;

    bool hasPending() const
    {
        return count > 0u || compacted;
    }

    void reset()
    {
        head = 0;
        count = 0;
        compacted = false;
        compactScanAbs = 0;
        compactScanUs = 0;
        for (unsigned s = 0; s < kScreenSlots; ++s) {
            lastDelivered[s] = ScreenSlot{};
        }
        hasLastDelivered = false;
        lastDeliverUs = 0;
        haveLastDeliver = false;
        lastWallUs = 0;
        haveLastWall = false;
    }

    void clearPending()
    {
        head = 0;
        count = 0;
        compacted = false;
        compactScanAbs = 0;
        compactScanUs = 0;
    }

    static void decodeReport(const uint8_t report[kScreenReportBytes], ScreenSlot out[kScreenSlots])
    {
        for (unsigned s = 0; s < kScreenSlots; ++s) {
            const uint8_t *p = report + 1u + s * kScreenSlotBytes;
            out[s].flags = static_cast<uint8_t>(p[0] & 0x0fu);
            out[s].contact = p[1];
            out[s].x = static_cast<uint16_t>(p[2] | (static_cast<uint16_t>(p[3]) << 8));
            out[s].y = static_cast<uint16_t>(p[4] | (static_cast<uint16_t>(p[5]) << 8));
        }
    }

    static bool isSlotTouching(const ScreenSlot &slot)
    {
        return (slot.flags & kSlotTip) != 0u && (slot.flags & kSlotValid) != 0u && slot.contact != 0u;
    }

    // Build a pathIndex-consistent single report transitioning from prev wire state to target.
    // Returns false if nothing needs to be emitted (identical wire state).
    static bool synthesizeTransition(const ScreenSlot prev[kScreenSlots],
                                     const ScreenSlot target[kScreenSlots],
                                     uint8_t outReport[kScreenReportBytes],
                                     ScreenSlot outWire[kScreenSlots])
    {
        bool changed = false;
        for (unsigned s = 0; s < kScreenSlots; ++s) {
            const bool wasDown = isSlotTouching(prev[s]);
            const bool wantDown = isSlotTouching(target[s]);
            if (wantDown) {
                outWire[s] = ScreenSlot{
                    static_cast<uint8_t>(kSlotTip | kSlotInRange | kSlotValid),
                    static_cast<uint8_t>(s + 1u),
                    target[s].x,
                    target[s].y,
                };
            } else if (wasDown) {
                outWire[s] = ScreenSlot{
                    static_cast<uint8_t>(kSlotValid),
                    static_cast<uint8_t>(s + 1u),
                    prev[s].x,
                    prev[s].y,
                };
            } else {
                outWire[s] = ScreenSlot{};
            }
            if (outWire[s].flags != prev[s].flags ||
                outWire[s].contact != prev[s].contact ||
                outWire[s].x != prev[s].x ||
                outWire[s].y != prev[s].y) {
                changed = true;
            }
        }
        if (!changed) {
            return false;
        }
        screenReport(outWire, outReport);
        return true;
    }

    void recordDelivered(const uint8_t report[kScreenReportBytes], uint64_t nowUs)
    {
        decodeReport(report, lastDelivered);
        hasLastDelivered = true;
        if (!haveLastDeliver ||
            static_cast<int64_t>(nowUs - lastDeliverUs) >= 0 ||
            static_cast<int64_t>(nowUs - lastDeliverUs) < -static_cast<int64_t>(kMaxOutOfOrderUs)) {
            lastDeliverUs = nowUs;
            haveLastDeliver = true;
        }
        if (!haveLastWall ||
            static_cast<int64_t>(nowUs - lastWallUs) >= 0 ||
            static_cast<int64_t>(nowUs - lastWallUs) < -static_cast<int64_t>(kMaxOutOfOrderUs)) {
            lastWallUs = nowUs;
            haveLastWall = true;
        }
    }

    uint32_t remainingUs(uint64_t nowUs, uint32_t minIntervalUs) const
    {
        if (minIntervalUs == 0u || (!haveLastDeliver && !haveLastWall)) {
            return 0u;
        }
        uint32_t best = 0u;
        auto consider = [&](uint64_t anchor, bool valid) {
            if (!valid) {
                return;
            }
            const int64_t elapsed = static_cast<int64_t>(nowUs - anchor);
            if (elapsed < -static_cast<int64_t>(kMaxOutOfOrderUs) ||
                elapsed >= static_cast<int64_t>(minIntervalUs)) {
                return;
            }
            const uint32_t rem = (elapsed < 0)
                ? minIntervalUs
                : static_cast<uint32_t>(minIntervalUs - static_cast<uint64_t>(elapsed));
            if (rem > best) {
                best = rem;
            }
        };
        consider(lastDeliverUs, haveLastDeliver);
        consider(lastWallUs, haveLastWall);
        return best;
    }

    bool canDeliverNow(uint64_t nowUs, uint32_t minIntervalUs) const
    {
        return remainingUs(nowUs, minIntervalUs) == 0u;
    }

    void enqueueReport(const uint8_t report[kScreenReportBytes], uint64_t scanAbs, uint64_t scanUs)
    {
        if (compacted) {
            for (size_t i = 0; i < kScreenReportBytes; ++i) {
                compactTarget[i] = report[i];
            }
            compactScanAbs = scanAbs;
            compactScanUs = scanUs;
            __atomic_fetch_add(&dropped, 1u, __ATOMIC_RELAXED);
            return;
        }
        if (count >= kCapacity) {
            // Compact sustained edge storm to a single wire-consistent transition.
            __atomic_fetch_add(&dropped, static_cast<uint64_t>(count), __ATOMIC_RELAXED);
            head = 0;
            count = 0;
            compacted = true;
            for (size_t i = 0; i < kScreenReportBytes; ++i) {
                compactTarget[i] = report[i];
            }
            compactScanAbs = scanAbs;
            compactScanUs = scanUs;
            return;
        }
        const unsigned tail = (head + count) % kCapacity;
        for (size_t i = 0; i < kScreenReportBytes; ++i) {
            queue[tail].report[i] = report[i];
        }
        queue[tail].scanAbs = scanAbs;
        queue[tail].scanUs = scanUs;
        ++count;
        __atomic_fetch_add(&queued, 1u, __ATOMIC_RELAXED);
    }

    bool popDue(uint64_t nowUs, uint32_t minIntervalUs, bool force,
                uint8_t outReport[kScreenReportBytes], uint64_t &outScanAbs)
    {
        if (!hasPending()) {
            return false;
        }
        if (!force && !canDeliverNow(nowUs, minIntervalUs)) {
            return false;
        }
        if (count > 0u) {
            Entry &e = queue[head];
            for (size_t i = 0; i < kScreenReportBytes; ++i) {
                outReport[i] = e.report[i];
            }
            outScanAbs = e.scanAbs;
            head = (head + 1u) % kCapacity;
            --count;
            recordDelivered(outReport, nowUs);
            return true;
        }
        // Compacted storm target: synthesize wire-consistent transition from lastDelivered.
        compacted = false;
        ScreenSlot target[kScreenSlots] = {};
        ScreenSlot nextWire[kScreenSlots] = {};
        decodeReport(compactTarget, target);
        if (!synthesizeTransition(lastDelivered, target, outReport, nextWire)) {
            return false;
        }
        outScanAbs = compactScanAbs;
        recordDelivered(outReport, nowUs);
        return true;
    }

    // Build a clean cancel report from lastDelivered wire state (so we never emit an unmatched
    // cancel for a slot WindowServer never saw go DOWN). If a prior cancelFrame (kSlotUntouch)
    // was already delivered and only its release remained queued, emit only the release (1 report).
    // Returns 0 if no slot is touching, 1 if release-only, else 2 (cancel + release).
    unsigned buildCancelFromWire(uint8_t outFirst[kScreenReportBytes],
                                 uint8_t outSecond[kScreenReportBytes]) const
    {
        if (!hasLastDelivered) {
            return 0u;
        }
        ScreenSlot a[kScreenSlots] = {};
        ScreenSlot b[kScreenSlots] = {};
        bool any = false;
        bool needCancel = false;
        for (unsigned s = 0; s < kScreenSlots; ++s) {
            if (!isSlotTouching(lastDelivered[s])) {
                continue;
            }
            any = true;
            if ((lastDelivered[s].flags & kSlotUntouch) == 0u) {
                needCancel = true;
            }
            a[s] = ScreenSlot{
                static_cast<uint8_t>(kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch),
                static_cast<uint8_t>(s + 1u),
                lastDelivered[s].x,
                lastDelivered[s].y,
            };
            b[s] = ScreenSlot{
                static_cast<uint8_t>(kSlotValid),
                static_cast<uint8_t>(s + 1u),
                lastDelivered[s].x,
                lastDelivered[s].y,
            };
        }
        if (!any) {
            return 0u;
        }
        if (!needCancel) {
            screenReport(b, outFirst);
            return 1u;
        }
        screenReport(a, outFirst);
        screenReport(b, outSecond);
        return 2u;
    }

    uint32_t waitTimeoutUs(uint64_t nowUs, uint32_t minIntervalUs, uint32_t maxWaitMs) const
    {
        if (!hasPending()) {
            return 0u;
        }
        const uint32_t remUs = remainingUs(nowUs, minIntervalUs);
        const uint32_t maxWaitUs = maxWaitMs > (0xffffffffu / 1000u) ? 0xffffffffu : (maxWaitMs * 1000u);
        return remUs < maxWaitUs ? remUs : maxWaitUs;
    }
};

// Toggle helper for live A/B comparison of handleReportWithTime(scanAbs, report) vs handleReport(report).
inline bool shouldUseHwTimestamp(uint32_t useHwTs)
{
    return useHwTs != 0u;
}

// Atomic inter-report timing and burst telemetry exported via machdep.muyu_touch_stats.
struct ReportTimingStats {
    static constexpr uint64_t kBurstThresholdUs = 6000u;

    uint64_t lastReportUs = 0;
    uint64_t windowStartUs = 0;
    uint32_t windowCount = 0;
    bool haveLastReport = false;
    bool haveWindow = false;

    volatile uint64_t minInterReportUs = 0;
    volatile uint64_t burstsUnder6ms = 0;
    volatile uint32_t reportsPerSec = 0;

    void reset()
    {
        lastReportUs = 0;
        windowStartUs = 0;
        windowCount = 0;
        haveLastReport = false;
        haveWindow = false;
        __atomic_store_n(&minInterReportUs, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&burstsUnder6ms, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&reportsPerSec, 0u, __ATOMIC_RELAXED);
    }

    void recordDelivery(uint64_t nowUs)
    {
        if (haveLastReport && nowUs >= lastReportUs) {
            const uint64_t dtUs = nowUs - lastReportUs;
            const uint64_t curMin = __atomic_load_n(&minInterReportUs, __ATOMIC_RELAXED);
            if (curMin == 0u || dtUs < curMin) {
                __atomic_store_n(&minInterReportUs, dtUs, __ATOMIC_RELAXED);
            }
            if (dtUs < kBurstThresholdUs) {
                __atomic_fetch_add(&burstsUnder6ms, 1u, __ATOMIC_RELAXED);
            }
        }
        lastReportUs = nowUs;
        haveLastReport = true;
        if (!haveWindow || nowUs < windowStartUs) {
            windowStartUs = nowUs;
            windowCount = 1u;
            haveWindow = true;
            return;
        }
        ++windowCount;
        const uint64_t elapsedUs = nowUs - windowStartUs;
        if (elapsedUs >= 1000000ULL) {
            const uint32_t rps = static_cast<uint32_t>((static_cast<uint64_t>(windowCount) * 1000000ULL) / elapsedUs);
            __atomic_store_n(&reportsPerSec, rps, __ATOMIC_RELAXED);
            windowStartUs = nowUs;
            windowCount = 0u;
        }
    }
};

// Lid-closed touch feed gate (clean-room matching UniXNU-sheng TouchLid.h, BSD-2-Clause-Patent).
// Closed: first frame emits Lift (cancel active contacts, do not process frame); later frames emit Skip.
// Re-opened: first frame emits Rebuild (reset touch baseline/reference before processing); later frames emit Feed.
enum class LidFeedAction : uint8_t {
    Feed = 0,
    Lift = 1,
    Skip = 2,
    Rebuild = 3,
};

struct LidFeedGate {
    bool lifted = false;

    void reset()
    {
        lifted = false;
    }

    LidFeedAction step(bool closed)
    {
        if (closed) {
            if (lifted) {
                return LidFeedAction::Skip;
            }
            lifted = true;
            return LidFeedAction::Lift;
        }
        if (lifted) {
            lifted = false;
            return LidFeedAction::Rebuild;
        }
        return LidFeedAction::Feed;
    }
};

// Configurable consecutive watchdog-reset frame detector (ported from erhai 9ba6be7d).
// On NT36532E THP frames, the exact firmware watchdog-reset byte pattern remains
// 待对照 muyu 实时 FDT/厂商模块核实, so this detector defaults to DISABLED (enabled = false)
// until configured with a verified signature byte and threshold (e.g. via muyu-touch-wdog-byte).
// When enabled and `threshold` consecutive frames fill the checked prefix with `signatureByte`,
// observe() returns true once to trigger clean firmware reload recovery.
struct WatchdogFrameDetector {
    static constexpr uint32_t kDefaultThreshold = 4u;
    static constexpr uint32_t kMinSampleLen = 4u;

    bool enabled = false;
    uint8_t signatureByte = 0u;
    uint32_t sampleLen = 16u;
    uint32_t threshold = kDefaultThreshold;
    uint32_t consecutive = 0u;
    uint32_t totalMatches = 0u;
    uint32_t triggers = 0u;

    void configure(bool enable, uint8_t sigByte, uint32_t checkLen = 16u, uint32_t consecThreshold = kDefaultThreshold)
    {
        enabled = enable;
        signatureByte = sigByte;
        sampleLen = checkLen < kMinSampleLen ? kMinSampleLen : checkLen;
        threshold = consecThreshold == 0u ? 1u : consecThreshold;
        consecutive = 0u;
    }

    void reset()
    {
        consecutive = 0u;
    }

    static bool matchesUniformByte(const uint8_t *buf, size_t len, uint8_t byte)
    {
        if (!buf || len < kMinSampleLen) {
            return false;
        }
        for (size_t i = 0; i < len; ++i) {
            if (buf[i] != byte) {
                return false;
            }
        }
        return true;
    }

    // Returns true when `threshold` consecutive frames matched `signatureByte`, signalling
    // the caller to cancel active touches/pen and reload touch firmware.
    bool observe(const uint8_t *buf, size_t len)
    {
        if (!enabled || threshold == 0u || !buf || len < kMinSampleLen) {
            consecutive = 0u;
            return false;
        }
        const size_t check = len < sampleLen ? len : sampleLen;
        if (!matchesUniformByte(buf, check, signatureByte)) {
            consecutive = 0u;
            return false;
        }
        ++totalMatches;
        ++consecutive;
        if (consecutive >= threshold) {
            consecutive = 0u;
            ++triggers;
            return true;
        }
        return false;
    }
};

}  // namespace muyutouch

#endif
