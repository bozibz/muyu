// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraRing.h - Clean-room freestanding 3x16 MiB ring buffer manager and
// ABI v2 UserClient state contract for MuyuCamera (SM8635, muyu).
//
// Zero heap allocations inside the state machine; all methods use < 512 B stack.
// Hardware probe/stream/lens callbacks fail closed until verified live FDT and
// vendor module register tables are populated (待对照 muyu 实时 FDT/厂商模块核实).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "MuyuCameraABI.h"

namespace muyu_cam {

// ---------------------------------------------------------------------------
// ABI v2 ring / userclient status codes (mapped to IOReturn in MuyuCamera.cpp)
// ---------------------------------------------------------------------------
enum class RingStatus : int32_t {
    kOk           = 0,
    kBadArg       = -1,
    kBusy         = -2,
    kNotOpen      = -3,
    kInvalidState = -4,
    kTimeout      = -5,
    kAborted      = -6,
    kNoMemory     = -7,
    kUnsupported  = -8,
    kNotReady     = -9,
};

enum class RingSlotState : uint8_t {
    kFree    = 0,
    kWriting = 1,
    kReady   = 2,
    kLeased  = 3,
};

struct LiveRingSlot {
    RingSlotState       state = RingSlotState::kFree;
    uint64_t            readyOrder = 0ULL;
    MuyuCameraLiveFrame meta{};
};

// Optional hardware callbacks wired by MuyuCameraUserClient or host tests.
// Any null callback fails closed cleanly (no fabricated hardware state).
struct LiveHardwareOps {
    void *ctx = nullptr;
    int (*startStream)(void *ctx, uint32_t sensor, uint32_t antiBandingHz, uint32_t *outFailedStep) = nullptr;
    int (*stopStream)(void *ctx, uint32_t sensor, bool *outCleanOff) = nullptr;
    int (*moveLens)(void *ctx, uint32_t position) = nullptr;
};

// ---------------------------------------------------------------------------
// Pure geometry & argument validation helpers
// ---------------------------------------------------------------------------
inline bool isValidLiveSensor(uint32_t sensor)
{
    return sensor == kMuyuCameraRear || sensor == kMuyuCameraFront;
}

inline bool isValidAntiBandingHz(uint32_t hz)
{
    return hz == 0U || hz == 50U || hz == 60U;
}

inline bool isValidLensTarget(uint32_t pos)
{
    return pos == kMuyuCameraLensKeep || pos <= kMuyuCameraLensMax;
}

inline bool ringSlotOffset(uint32_t slot, uint64_t slotBytes, uint64_t ringBytes, uint64_t *outOffset)
{
    if (!outOffset || slot >= kMuyuCameraSlots || slotBytes == 0ULL) return false;
    if (slotBytes > UINT64_MAX / kMuyuCameraSlots) return false;
    const uint64_t totalNeed = slotBytes * kMuyuCameraSlots;
    if (ringBytes < totalNeed) return false;
    *outOffset = static_cast<uint64_t>(slot) * slotBytes;
    return true;
}

inline bool validateLiveFrameGeometry(const MuyuCameraLiveFrame &f, uint32_t expectedSensor,
                                      uint64_t slotBytes)
{
    if (f.version != kMuyuCameraLiveVersion) return false;
    if (f.sensor != expectedSensor || !isValidLiveSensor(f.sensor)) return false;
    if (f.width < 8U || f.height < 8U) return false;
    if ((f.width & 3U) != 0U || (f.height & 1U) != 0U) return false;
    if (f.bayer > kMuyuCameraGbrg) return false;
    if (f.black >= 1023U) return false;
    const uint64_t minStride = static_cast<uint64_t>(f.width / 4U) * 5ULL;
    if (static_cast<uint64_t>(f.stride) < minStride) return false;
    if (static_cast<uint64_t>(f.stride) > UINT64_MAX / static_cast<uint64_t>(f.height)) return false;
    const uint64_t imageBytes = static_cast<uint64_t>(f.stride) * static_cast<uint64_t>(f.height);
    if (imageBytes > static_cast<uint64_t>(f.bytes)) return false;
    if (static_cast<uint64_t>(f.bytes) > slotBytes) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Single-owner exclusive live stream arbiter across UserClient connections
// ---------------------------------------------------------------------------
// Called under the service lock. A single allocation may run unlocked.
// A cancelled allocation stays reserved until its caller returns, even across wake.
class LiveStartGate {
public:
    bool reserve(const void *client) {
        if (!client || pending_ || paused_) return false;
        pending_ = client;
        cancelled_ = false;
        return true;
    }
    void cancel(const void *client) {
        if (pending_ == client) cancelled_ = true;
    }
    void pause() { paused_ = true; cancelled_ = true; }
    void resume() { paused_ = false; }
    bool finish(const void *client) {
        if (!client || pending_ != client) return false;
        pending_ = nullptr;
        return !cancelled_ && !paused_;
    }
private:
    const void *pending_ = nullptr;
    bool paused_ = false;
    bool cancelled_ = false;
};

class LiveSessionArbiter {
public:
    void reset() { owner_ = nullptr; }

    RingStatus acquire(void *owner)
    {
        if (!owner) return RingStatus::kBadArg;
        if (owner_ != nullptr) {
            return (owner_ == owner) ? RingStatus::kInvalidState : RingStatus::kBusy;
        }
        owner_ = owner;
        return RingStatus::kOk;
    }

    void release(void *owner)
    {
        if (owner && owner_ == owner) {
            owner_ = nullptr;
        }
    }

    bool isOwner(const void *owner) const { return owner != nullptr && owner_ == owner; }
    bool isBusy() const { return owner_ != nullptr; }

private:
    void *owner_ = nullptr;
};

// ---------------------------------------------------------------------------
// 3-slot (3x16 MiB) live ring buffer manager for one UserClient connection
// ---------------------------------------------------------------------------
class LiveRingManager {
public:
    explicit LiveRingManager(uint64_t slotBytes = kMuyuCameraSlotBytes)
        : slotBytes_(slotBytes ? slotBytes : kMuyuCameraSlotBytes)
    {
        reset();
    }

    void reset()
    {
        startedOnce_ = false;
        closed_ = false;
        antiBandingHz_ = 50U;
        nextSequence_ = 0ULL;
        nextReadyOrder_ = 0ULL;
        memset(&status_, 0, sizeof(status_));
        status_.version = kMuyuCameraLiveVersion;
        memset(&lens_, 0, sizeof(lens_));
        lens_.version = kMuyuCameraLiveVersion;
        lens_.state = kMuyuCameraLensOff;
        for (uint32_t i = 0U; i < kMuyuCameraSlots; ++i) {
            slots_[i] = LiveRingSlot{};
        }
    }

    uint64_t slotBytes() const { return slotBytes_; }
    uint64_t ringBytes() const { return slotBytes_ * static_cast<uint64_t>(kMuyuCameraSlots); }
    uint32_t antiBandingHz() const { return antiBandingHz_; }
    uint32_t state() const { return status_.state; }
    uint32_t sensor() const { return status_.sensor; }
    bool     isStartedOnce() const { return startedOnce_; }
    bool     isStreaming() const { return status_.state == kMuyuCameraStreaming && !closed_; }
    bool     isActive() const
    {
        return !closed_ &&
               (status_.state == kMuyuCameraStarting || status_.state == kMuyuCameraStreaming);
    }

    RingStatus setAntiBandingHz(uint32_t hz)
    {
        if (!isValidAntiBandingHz(hz)) return RingStatus::kBadArg;
        antiBandingHz_ = hz;
        return RingStatus::kOk;
    }

    // ABI v2: Start owns one sensor and one ring until Stop/close.
    // A connection starts at most once.
    RingStatus beginStart(const MuyuCameraLiveStartArgs &args)
    {
        if (closed_) return RingStatus::kNotOpen;
        if (args.version != kMuyuCameraLiveVersion || !isValidLiveSensor(args.sensor)) {
            return RingStatus::kBadArg;
        }
        if (startedOnce_) return RingStatus::kBusy;

        startedOnce_ = true;
        memset(&status_, 0, sizeof(status_));
        status_.version = kMuyuCameraLiveVersion;
        status_.sensor = args.sensor;
        status_.state = kMuyuCameraStarting;
        memset(&lens_, 0, sizeof(lens_));
        lens_.version = kMuyuCameraLiveVersion;
        lens_.state = kMuyuCameraLensOff;
        nextSequence_ = 0ULL;
        nextReadyOrder_ = 0ULL;
        for (uint32_t i = 0U; i < kMuyuCameraSlots; ++i) {
            slots_[i] = LiveRingSlot{};
        }
        return RingStatus::kOk;
    }

    RingStatus markStreaming()
    {
        if (closed_) return RingStatus::kNotOpen;
        if (status_.state != kMuyuCameraStarting) return RingStatus::kInvalidState;
        status_.state = kMuyuCameraStreaming;
        return RingStatus::kOk;
    }

    // Record a fatal fault (guard/SMMU/HW step). Permanently forces fault-closed teardown
    // (cleanOff = 0) and rejects further frame production, leases, and lens moves.
    void failFaultClosed(uint32_t failedStep, bool guardFault, bool smmuFault)
    {
        if (failedStep != 0U && status_.failedStep == 0U) {
            status_.failedStep = failedStep;
        }
        if (guardFault) status_.guardFault = 1U;
        if (smmuFault)  status_.smmuFault = 1U;
        status_.cleanOff = 0U;
        status_.state = kMuyuCameraFailed;
        if (lens_.state == kMuyuCameraLensOn) {
            lens_.state = kMuyuCameraLensFailed;
        }
    }

    void recordAeSample()
    {
        if (isStreaming()) {
            ++status_.aeSamples;
        }
    }

    void recordPacedFrame()
    {
        if (isStreaming()) {
            ++status_.paced;
        }
    }

    // Producer side: claim a slot for DMA/synthetic write.
    // Prefers a kFree slot; on overflow evicts the oldest unleased kReady slot and
    // increments status.dropped. Never overwrites a kLeased or kWriting slot.
    RingStatus acquireWriteSlot(uint32_t *outSlot)
    {
        if (!outSlot) return RingStatus::kBadArg;
        if (!isStreaming()) return RingStatus::kInvalidState;

        for (uint32_t i = 0U; i < kMuyuCameraSlots; ++i) {
            if (slots_[i].state == RingSlotState::kFree) {
                slots_[i].state = RingSlotState::kWriting;
                *outSlot = i;
                return RingStatus::kOk;
            }
        }

        // Ring full of unread frames: evict the oldest kReady slot only.
        uint32_t victim = kMuyuCameraSlots;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0U; i < kMuyuCameraSlots; ++i) {
            if (slots_[i].state == RingSlotState::kReady && slots_[i].readyOrder < oldest) {
                oldest = slots_[i].readyOrder;
                victim = i;
            }
        }
        if (victim < kMuyuCameraSlots) {
            ++status_.dropped;
            slots_[victim].state = RingSlotState::kWriting;
            slots_[victim].readyOrder = 0ULL;
            memset(&slots_[victim].meta, 0, sizeof(slots_[victim].meta));
            *outSlot = victim;
            return RingStatus::kOk;
        }

        // Every slot is currently kLeased or kWriting: drop frame safely without touching leases.
        ++status_.dropped;
        return RingStatus::kBusy;
    }

    RingStatus cancelWriteSlot(uint32_t slot)
    {
        if (slot >= kMuyuCameraSlots) return RingStatus::kBadArg;
        if (slots_[slot].state != RingSlotState::kWriting) return RingStatus::kInvalidState;
        slots_[slot].state = RingSlotState::kFree;
        slots_[slot].readyOrder = 0ULL;
        memset(&slots_[slot].meta, 0, sizeof(slots_[slot].meta));
        return RingStatus::kOk;
    }

    // Producer side: publish a completed frame in a kWriting slot -> kReady.
    RingStatus publishSlot(uint32_t slot, const MuyuCameraLiveFrame &inFrame)
    {
        if (!isStreaming()) return RingStatus::kInvalidState;
        if (slot >= kMuyuCameraSlots) return RingStatus::kBadArg;
        if (slots_[slot].state != RingSlotState::kWriting) return RingStatus::kInvalidState;

        MuyuCameraLiveFrame f = inFrame;
        f.version = kMuyuCameraLiveVersion;
        f.sensor = status_.sensor;
        f.slot = slot;
        if (!validateLiveFrameGeometry(f, status_.sensor, slotBytes_)) {
            (void)cancelWriteSlot(slot);
            return RingStatus::kBadArg;
        }

        f.sequence = ++nextSequence_;
        f.drops = status_.dropped;
        ++status_.produced;

        slots_[slot].meta = f;
        slots_[slot].readyOrder = ++nextReadyOrder_;
        slots_[slot].state = RingSlotState::kReady;
        return RingStatus::kOk;
    }

    bool hasReadySlot() const
    {
        for (uint32_t i = 0U; i < kMuyuCameraSlots; ++i) {
            if (slots_[i].state == RingSlotState::kReady) return true;
        }
        return false;
    }

    // Consumer side (kMuyuCameraLiveWait): lease the oldest kReady slot -> kLeased.
    RingStatus tryLeaseFrame(MuyuCameraLiveFrame *outFrame)
    {
        if (!outFrame) return RingStatus::kBadArg;
        if (closed_) return RingStatus::kNotOpen;
        if (status_.state == kMuyuCameraFailed) return RingStatus::kAborted;
        if (status_.state == kMuyuCameraStopped) return RingStatus::kNotOpen;
        if (status_.state != kMuyuCameraStreaming && status_.state != kMuyuCameraStarting) {
            return RingStatus::kInvalidState;
        }

        uint32_t pick = kMuyuCameraSlots;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0U; i < kMuyuCameraSlots; ++i) {
            if (slots_[i].state == RingSlotState::kReady && slots_[i].readyOrder < oldest) {
                oldest = slots_[i].readyOrder;
                pick = i;
            }
        }
        if (pick >= kMuyuCameraSlots) {
            return RingStatus::kTimeout;
        }

        slots_[pick].state = RingSlotState::kLeased;
        *outFrame = slots_[pick].meta;
        return RingStatus::kOk;
    }

    // Consumer side (kMuyuCameraLiveRelease): return leased slot matching exact sequence.
    RingStatus releaseSlot(const MuyuCameraLiveReleaseArgs &args)
    {
        if (closed_) return RingStatus::kNotOpen;
        if (args.version != kMuyuCameraLiveVersion || args.slot >= kMuyuCameraSlots) {
            return RingStatus::kBadArg;
        }
        LiveRingSlot &s = slots_[args.slot];
        if (s.state != RingSlotState::kLeased) return RingStatus::kInvalidState;
        if (s.meta.sequence != args.sequence) return RingStatus::kBadArg;

        s.state = RingSlotState::kFree;
        s.readyOrder = 0ULL;
        memset(&s.meta, 0, sizeof(s.meta));
        return RingStatus::kOk;
    }

    // Configure rear lens actuator state and factory EEPROM bytes (if verified on device).
    void configureLens(bool available, const uint8_t stored[6])
    {
        lens_.version = kMuyuCameraLiveVersion;
        if (stored) {
            memcpy(lens_.stored, stored, sizeof(lens_.stored));
        } else {
            memset(lens_.stored, 0, sizeof(lens_.stored));
        }
        if (available && status_.sensor == kMuyuCameraRear && isStreaming()) {
            lens_.state = kMuyuCameraLensOn;
        } else if (status_.state == kMuyuCameraFailed) {
            lens_.state = kMuyuCameraLensFailed;
        } else {
            lens_.state = kMuyuCameraLensOff;
        }
    }

    // Consumer side (kMuyuCameraLiveLens): validate bounds and query or command lens move.
    RingStatus handleLens(const MuyuCameraLiveLensArgs &args, uint64_t nowTicks,
                          MuyuCameraLiveLensState *outState,
                          int (*moveHwCb)(void *, uint32_t), void *cbCtx)
    {
        if (!outState) return RingStatus::kBadArg;
        if (closed_) return RingStatus::kNotOpen;
        if (args.version != kMuyuCameraLiveVersion || !isValidLensTarget(args.position)) {
            return RingStatus::kBadArg;
        }

        lens_.version = kMuyuCameraLiveVersion;
        if (args.position != kMuyuCameraLensKeep &&
            status_.sensor == kMuyuCameraRear &&
            isStreaming() &&
            lens_.state == kMuyuCameraLensOn) {
            if (!moveHwCb || moveHwCb(cbCtx, args.position) != 0) {
                lens_.state = kMuyuCameraLensFailed;
            } else {
                lens_.position = args.position;
                ++lens_.moves;
                lens_.movedTicks = nowTicks;
            }
        }

        *outState = lens_;
        return RingStatus::kOk;
    }

    void getStatus(MuyuCameraLiveStatus *outStatus) const
    {
        if (!outStatus) return;
        *outStatus = status_;
        outStatus->version = kMuyuCameraLiveVersion;
    }

    // Fault-closed stop/teardown: clears all slot leases and seals the session.
    void stop(bool hwCleanOff, MuyuCameraLiveStatus *outStatus)
    {
        const bool hadFault = (status_.state == kMuyuCameraFailed ||
                               status_.failedStep != 0U ||
                               status_.guardFault != 0U ||
                               status_.smmuFault != 0U);
        for (uint32_t i = 0U; i < kMuyuCameraSlots; ++i) {
            slots_[i].state = RingSlotState::kFree;
            slots_[i].readyOrder = 0ULL;
            memset(&slots_[i].meta, 0, sizeof(slots_[i].meta));
        }
        if (hadFault) {
            status_.state = kMuyuCameraFailed;
            status_.cleanOff = 0U;
            lens_.state = kMuyuCameraLensFailed;
        } else {
            if (startedOnce_) {
                status_.state = kMuyuCameraStopped;
            }
            status_.cleanOff = (hwCleanOff && startedOnce_) ? 1U : 0U;
            lens_.state = kMuyuCameraLensOff;
        }
        closed_ = true;
        if (outStatus) {
            getStatus(outStatus);
        }
    }

    RingSlotState slotState(uint32_t slot) const
    {
        return (slot < kMuyuCameraSlots) ? slots_[slot].state : RingSlotState::kFree;
    }

private:
    uint64_t                slotBytes_ = kMuyuCameraSlotBytes;
    bool                    startedOnce_ = false;
    bool                    closed_ = false;
    uint32_t                antiBandingHz_ = 50U;
    uint64_t                nextSequence_ = 0ULL;
    uint64_t                nextReadyOrder_ = 0ULL;
    MuyuCameraLiveStatus    status_{};
    MuyuCameraLiveLensState lens_{};
    LiveRingSlot            slots_[kMuyuCameraSlots]{};
};

// ---------------------------------------------------------------------------
// Unified ABI v2 selector dispatcher (selectors 2..7) shared by UserClient
// and host tests. Note: blocking wait loop for LiveWait is owned by the caller.
// ---------------------------------------------------------------------------
inline RingStatus dispatchLiveSelector(uint32_t selector,
                                       const void *inBuf, size_t inSize,
                                       void *outBuf, size_t *outSize,
                                       LiveRingManager &ring,
                                       LiveSessionArbiter &arbiter,
                                       void *ownerToken,
                                       const LiveHardwareOps &hw,
                                       uint64_t nowTicks)
{
    switch (selector) {
    case kMuyuCameraLiveStart: {
        if (!inBuf || inSize != sizeof(MuyuCameraLiveStartArgs)) return RingStatus::kBadArg;
        MuyuCameraLiveStartArgs args{};
        memcpy(&args, inBuf, sizeof(args));
        if (args.version != kMuyuCameraLiveVersion || !isValidLiveSensor(args.sensor)) {
            return RingStatus::kBadArg;
        }
        if (ring.isStartedOnce()) return RingStatus::kBusy;

        const RingStatus arbRc = arbiter.acquire(ownerToken);
        if (arbRc != RingStatus::kOk) return arbRc;

        const RingStatus stRc = ring.beginStart(args);
        if (stRc != RingStatus::kOk) {
            arbiter.release(ownerToken);
            return stRc;
        }

        // Fail closed if hardware start callback is unverified/unwired.
        uint32_t failedStep = 0U;
        if (!hw.startStream) {
            ring.failFaultClosed(1U, false, false);
            ring.stop(false, nullptr);
            arbiter.release(ownerToken);
            return RingStatus::kUnsupported;
        }
        const int hwRc = hw.startStream(hw.ctx, args.sensor, ring.antiBandingHz(), &failedStep);
        if (hwRc != 0) {
            ring.failFaultClosed(failedStep ? failedStep : 1U, false, false);
            ring.stop(false, nullptr);
            arbiter.release(ownerToken);
            return RingStatus::kNotReady;
        }

        const RingStatus runRc = ring.markStreaming();
        if (runRc != RingStatus::kOk) {
            bool ignoredClean = false;
            if (hw.stopStream) (void)hw.stopStream(hw.ctx, args.sensor, &ignoredClean);
            ring.failFaultClosed(2U, false, false);
            ring.stop(false, nullptr);
            arbiter.release(ownerToken);
            return runRc;
        }
        if (outSize) *outSize = 0U;
        return RingStatus::kOk;
    }

    case kMuyuCameraLiveStop: {
        if (outBuf && outSize && *outSize < sizeof(MuyuCameraLiveStatus)) {
            return RingStatus::kBadArg;
        }
        bool hwCleanOff = false;
        if (arbiter.isOwner(ownerToken)) {
            if (hw.stopStream) {
                const int rc = hw.stopStream(hw.ctx, ring.sensor(), &hwCleanOff);
                if (rc != 0) hwCleanOff = false;
            }
            arbiter.release(ownerToken);
        }
        MuyuCameraLiveStatus st{};
        ring.stop(hwCleanOff, &st);
        if (outBuf && outSize) {
            memcpy(outBuf, &st, sizeof(st));
            *outSize = sizeof(st);
        }
        return RingStatus::kOk;
    }

    case kMuyuCameraLiveInfo: {
        if (!outBuf || !outSize || *outSize < sizeof(MuyuCameraLiveStatus)) {
            return RingStatus::kBadArg;
        }
        MuyuCameraLiveStatus st{};
        ring.getStatus(&st);
        memcpy(outBuf, &st, sizeof(st));
        *outSize = sizeof(st);
        return RingStatus::kOk;
    }

    case kMuyuCameraLiveWait: {
        if (!outBuf || !outSize || *outSize < sizeof(MuyuCameraLiveFrame)) {
            return RingStatus::kBadArg;
        }
        MuyuCameraLiveFrame frame{};
        const RingStatus rc = ring.tryLeaseFrame(&frame);
        if (rc != RingStatus::kOk) return rc;
        memcpy(outBuf, &frame, sizeof(frame));
        *outSize = sizeof(frame);
        return RingStatus::kOk;
    }

    case kMuyuCameraLiveRelease: {
        if (!inBuf || inSize != sizeof(MuyuCameraLiveReleaseArgs)) return RingStatus::kBadArg;
        MuyuCameraLiveReleaseArgs args{};
        memcpy(&args, inBuf, sizeof(args));
        if (outSize) *outSize = 0U;
        return ring.releaseSlot(args);
    }

    case kMuyuCameraLiveLens: {
        if (!inBuf || inSize != sizeof(MuyuCameraLiveLensArgs) ||
            !outBuf || !outSize || *outSize < sizeof(MuyuCameraLiveLensState)) {
            return RingStatus::kBadArg;
        }
        MuyuCameraLiveLensArgs args{};
        memcpy(&args, inBuf, sizeof(args));
        MuyuCameraLiveLensState st{};
        const RingStatus rc = ring.handleLens(args, nowTicks, &st, hw.moveLens, hw.ctx);
        if (rc != RingStatus::kOk) return rc;
        memcpy(outBuf, &st, sizeof(st));
        *outSize = sizeof(st);
        return RingStatus::kOk;
    }

    default:
        return RingStatus::kUnsupported;
    }
}

} // namespace muyu_cam
