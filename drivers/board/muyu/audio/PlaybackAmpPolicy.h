// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure host-testable policies for CoreAudio playback priming anchor alignment,
// transient-tolerant AW88261 health monitoring, and serialized async amp I2C jobs.
#pragma once
#include <stdint.h>

namespace muyuaudio {

// Tracks DSP WRITE_DONE completion timestamps across priming and async amp unmute so
// CoreAudio always receives a live post-unmute zero-timestamp anchor (zero I2C skew).
struct PrimeAnchorTracker {
    static constexpr uint32_t kPrimeThreshold = 4u;

    bool priming = false;
    bool haveBase = false;
    bool unmuteRequested = false;
    bool readyNotified = false;
    uint64_t periodTicks = 0;
    uint64_t baseHost = 0;
    uint64_t lastRxTime = 0;
    uint64_t anchorHost = 0;
    uint32_t lastReturned = 0;
    uint32_t readyReturned = 0;

    void reset(uint64_t ticksPerPeriod) {
        priming = true;
        haveBase = false;
        unmuteRequested = false;
        readyNotified = false;
        periodTicks = ticksPerPeriod;
        baseHost = 0;
        lastRxTime = 0;
        anchorHost = 0;
        lastReturned = 0;
        readyReturned = 0;
    }

    // Feed each WRITE_DONE (completion count `returned` and `rxTime`).
    // Returns true once when priming reaches kPrimeThreshold and async unmute should start.
    bool onPeriodDone(uint32_t returned, uint64_t rxTime) {
        lastRxTime = rxTime;
        lastReturned = returned;
        if (!readyNotified && returned > 0u) {
            const uint64_t base = rxTime - uint64_t(returned) * periodTicks;
            if (!haveBase || int64_t(base - baseHost) < 0) {
                baseHost = base;
                haveBase = true;
            }
            if (priming && returned >= kPrimeThreshold) {
                priming = false;
                if (!unmuteRequested) {
                    unmuteRequested = true;
                    return true;
                }
            }
        }
        return false;
    }

    // Stamp the CoreAudio anchor AFTER async amps.unmute() finishes.
    // Aligned to `lastReturned` so the first pulled period (`lastReturned + 1`) lands at
    // `anchorHost + 1 * periodTicks` with zero clock skew regardless of I2C duration.
    uint64_t latchPostUnmuteAnchor(uint64_t fallbackNowHost) {
        readyReturned = lastReturned;
        if (haveBase) {
            anchorHost = baseHost + uint64_t(readyReturned) * periodTicks;
        } else if (lastRxTime) {
            anchorHost = lastRxTime;
        } else {
            anchorHost = fallbackNowHost;
        }
        readyNotified = true;
        return anchorHost;
    }

    bool shouldPull(uint32_t returned) const {
        return !priming && readyNotified && returned > readyReturned;
    }
};

enum class AmpHealthStatus : uint8_t {
    Ok = 0,
    TransientBusError,
    TransientStatusGlitch,
    HardFault,
};

enum class AmpHealthAction : uint8_t {
    Continue = 0,  // Healthy: keep streaming, recheck at 1 Hz
    RetrySoon,     // Transient failure below threshold: keep streaming, recheck sooner
    RecoverAmps,   // Threshold reached: run non-destructive async amp recovery
    AbortGraph,    // Confirmed hard fault or recovery budget exhausted: abort DSP graph
};

struct AmpHealthPolicy {
    static constexpr uint32_t kTransientThreshold = 3u;
    static constexpr uint32_t kMaxRecoveries = 2u;
    static constexpr uint64_t kNormalIntervalMs = 1000ULL;
    static constexpr uint64_t kRetryIntervalMs = 250ULL;

    uint32_t consecutiveFailures = 0;
    uint32_t transientFailures = 0;
    uint32_t recoveriesAttempted = 0;
    uint32_t recoveriesSucceeded = 0;

    void reset() {
        consecutiveFailures = 0;
        transientFailures = 0;
        recoveriesAttempted = 0;
        recoveriesSucceeded = 0;
    }

    AmpHealthAction onHealthResult(AmpHealthStatus st) {
        if (st == AmpHealthStatus::Ok) {
            consecutiveFailures = 0;
            return AmpHealthAction::Continue;
        }
        if (st == AmpHealthStatus::HardFault) {
            return AmpHealthAction::AbortGraph;
        }
        ++consecutiveFailures;
        ++transientFailures;
        if (consecutiveFailures < kTransientThreshold) {
            return AmpHealthAction::RetrySoon;
        }
        if (recoveriesAttempted < kMaxRecoveries) {
            ++recoveriesAttempted;
            consecutiveFailures = 0;
            return AmpHealthAction::RecoverAmps;
        }
        return AmpHealthAction::AbortGraph;
    }

    AmpHealthAction onRecoveryResult(bool ok, bool hardFault = false) {
        if (ok) {
            ++recoveriesSucceeded;
            consecutiveFailures = 0;
            return AmpHealthAction::Continue;
        }
        if (hardFault) return AmpHealthAction::AbortGraph;
        if (recoveriesAttempted < kMaxRecoveries) {
            ++recoveriesAttempted;
            return AmpHealthAction::RecoverAmps;
        }
        return AmpHealthAction::AbortGraph;
    }
};

enum class AmpJobKind : uint8_t {
    None = 0,
    Mute = 1,
    PowerMuted = 2,
    Unmute = 3,
    Recover = 4,
    SetAtten = 5,
    Health = 6,
};

struct AmpJobResult {
    bool powerMutedDone = false;
    bool powerMutedOk = false;
    bool unmuteDone = false;
    bool unmuteOk = false;
    bool recoverDone = false;
    bool recoverOk = false;
    bool recoverHardFault = false;
    bool attenDone = false;
    bool attenOk = false;
    bool attenUncertain = false;
    uint16_t attenValue = 0;
    bool healthDone = false;
    AmpHealthStatus healthStatus = AmpHealthStatus::Ok;
    bool muteDone = false;
    bool muteOk = false;
    bool hasReport = false;
    uint16_t status[4] = {};
    uint16_t temp[4] = {};
};

struct AmpJobRequest {
    AmpJobKind kind = AmpJobKind::None;
    uint32_t sessionGen = 0;
    uint16_t atten = 0;
    unsigned acfSlot = 0;
};

// Fixed-size, coalescing, priority-ordered serialized queue for offloading bit-banged
// AW88261 I2C off the GLINK worker thread. Caller holds external mutex around all methods.
struct AmpJobQueueState {
    static constexpr uint32_t kBitMute = 1u << 0;
    static constexpr uint32_t kBitPowerMuted = 1u << 1;
    static constexpr uint32_t kBitUnmute = 1u << 2;
    static constexpr uint32_t kBitRecover = 1u << 3;
    static constexpr uint32_t kBitSetAtten = 1u << 4;
    static constexpr uint32_t kBitHealth = 1u << 5;

    uint32_t pendingMask = 0;
    uint32_t sessionGen = 1;
    bool workerScheduled = false;
    bool draining = false;
    AmpJobKind inFlight = AmpJobKind::None;
    uint16_t pendingAtten = 0;
    uint16_t recoverAtten = 0;
    unsigned recoverAcfSlot = 0;
    AmpJobResult completed{};

    bool isBusy(AmpJobKind kind) const {
        return inFlight == kind || (pendingMask & bitFor(kind)) != 0u;
    }

    static uint32_t bitFor(AmpJobKind kind) {
        switch (kind) {
            case AmpJobKind::Mute: return kBitMute;
            case AmpJobKind::PowerMuted: return kBitPowerMuted;
            case AmpJobKind::Unmute: return kBitUnmute;
            case AmpJobKind::Recover: return kBitRecover;
            case AmpJobKind::SetAtten: return kBitSetAtten;
            case AmpJobKind::Health: return kBitHealth;
            case AmpJobKind::None: return 0u;
        }
        return 0u;
    }

    // Returns true if the caller should kick/enter the worker thread_call.
    bool submit(AmpJobKind kind, uint16_t atten = 0, unsigned acfSlot = 0) {
        if (draining || kind == AmpJobKind::None) return false;
        if (kind == AmpJobKind::Mute) {
            // Mute preempts pending playback-enable/maintenance jobs so we never unmute after stop/abort.
            pendingMask &= ~(kBitUnmute | kBitRecover | kBitSetAtten | kBitHealth);
            completed.unmuteDone = false;
            completed.recoverDone = false;
            completed.healthDone = false;
            completed.attenDone = false;
        } else if (kind == AmpJobKind::Recover) {
            pendingMask &= ~kBitHealth;
            recoverAtten = atten;
            recoverAcfSlot = acfSlot;
        } else if (kind == AmpJobKind::SetAtten) {
            pendingAtten = atten;
        }
        pendingMask |= bitFor(kind);
        if (!workerScheduled) {
            workerScheduled = true;
            return true;
        }
        return false;
    }

    // Worker pops highest-priority pending job. Returns false when idle or draining.
    bool popNext(AmpJobRequest &out) {
        if (draining || !pendingMask) {
            inFlight = AmpJobKind::None;
            workerScheduled = false;
            return false;
        }
        static constexpr AmpJobKind kPriority[] = {
            AmpJobKind::Mute,
            AmpJobKind::PowerMuted,
            AmpJobKind::Unmute,
            AmpJobKind::Recover,
            AmpJobKind::SetAtten,
            AmpJobKind::Health,
        };
        for (AmpJobKind k : kPriority) {
            const uint32_t bit = bitFor(k);
            if (pendingMask & bit) {
                pendingMask &= ~bit;
                inFlight = k;
                out.kind = k;
                out.sessionGen = sessionGen;
                out.atten = (k == AmpJobKind::Recover) ? recoverAtten : pendingAtten;
                out.acfSlot = recoverAcfSlot;
                return true;
            }
        }
        inFlight = AmpJobKind::None;
        workerScheduled = false;
        return false;
    }

    // Worker publishes completion for `req`. Stale generations (from before drain/reset) are ignored.
    bool finishJob(const AmpJobRequest &req, bool ok, AmpHealthStatus healthStatus,
                   bool hardFault, const uint16_t status[4], const uint16_t temp[4]) {
        inFlight = AmpJobKind::None;
        if (draining || req.sessionGen != sessionGen) return false;
        if (status && temp) {
            for (unsigned i = 0; i < 4u; ++i) {
                completed.status[i] = status[i];
                completed.temp[i] = temp[i];
            }
            completed.hasReport = true;
        }
        switch (req.kind) {
            case AmpJobKind::PowerMuted:
                completed.powerMutedDone = true;
                completed.powerMutedOk = ok;
                break;
            case AmpJobKind::Unmute:
                completed.unmuteDone = true;
                completed.unmuteOk = ok;
                break;
            case AmpJobKind::Recover:
                completed.recoverDone = true;
                completed.recoverOk = ok;
                completed.recoverHardFault = hardFault;
                break;
            case AmpJobKind::SetAtten:
                completed.attenDone = true;
                completed.attenOk = ok;
                completed.attenUncertain = hardFault;
                completed.attenValue = req.atten;
                break;
            case AmpJobKind::Health:
                completed.healthDone = true;
                completed.healthStatus = healthStatus;
                break;
            case AmpJobKind::Mute:
                completed.muteDone = true;
                completed.muteOk = ok;
                break;
            case AmpJobKind::None:
                return false;
        }
        return true;
    }

    AmpJobResult takeCompleted() {
        const AmpJobResult snap = completed;
        completed = {};
        return snap;
    }

    void beginDrain() {
        draining = true;
        pendingMask = 0;
        ++sessionGen;
        completed = {};
    }

    void endDrain() {
        draining = false;
        workerScheduled = false;
        inFlight = AmpJobKind::None;
        completed = {};
    }

    void resetSession() {
        pendingMask = 0;
        ++sessionGen;
        completed = {};
    }
};

enum class AmpUnmuteDispatch : uint8_t {
    AsyncQueued = 0,
    SyncSucceeded,
    SyncFailed,
};

// Bounded 3-attempt synchronous unmute helper (short-circuits immediately on HardFault).
template <typename UnmuteFn, typename IsHardFaultFn, typename SleepFn>
inline bool runAmpUnmuteWithRetry(UnmuteFn &&unmuteFn, IsHardFaultFn &&isHardFaultFn,
                                  SleepFn &&sleepFn, bool *hardFaultOut = nullptr) {
    if (hardFaultOut) *hardFaultOut = false;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        if (unmuteFn()) return true;
        if (isHardFaultFn()) {
            if (hardFaultOut) *hardFaultOut = true;
            break;
        }
        if (attempt + 1u < 3u) sleepFn(2000u);
    }
    return false;
}

// Dispatches Unmute asynchronously when the amp worker is available, or falls back
// synchronously when workerReady == false (!ampLock || !ampCall) so unmute() is
// never silently dropped (consistent with pollAsyncPowerMuted / plan.amps_on).
template <typename KickFn, typename UnmuteFn, typename IsHardFaultFn, typename SleepFn>
inline AmpUnmuteDispatch dispatchAmpUnmute(bool workerReady, AmpJobQueueState &queue,
                                           KickFn &&kickFn, UnmuteFn &&unmuteFn,
                                           IsHardFaultFn &&isHardFaultFn, SleepFn &&sleepFn,
                                           bool *hardFaultOut = nullptr) {
    if (hardFaultOut) *hardFaultOut = false;
    if (workerReady) {
        if (queue.submit(AmpJobKind::Unmute)) kickFn();
        return AmpUnmuteDispatch::AsyncQueued;
    }
    return runAmpUnmuteWithRetry(unmuteFn, isHardFaultFn, sleepFn, hardFaultOut)
               ? AmpUnmuteDispatch::SyncSucceeded
               : AmpUnmuteDispatch::SyncFailed;
}

template <typename KickFn, typename MuteFn>
inline bool dispatchAmpMute(bool workerReady, AmpJobQueueState &queue, KickFn &&kickFn,
                            MuteFn &&muteFn) {
    if (workerReady) {
        if (queue.submit(AmpJobKind::Mute)) kickFn();
        return true;
    }
    return muteFn();
}

}  // namespace muyuaudio
