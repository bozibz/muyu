// SPDX-License-Identifier: BSD-2-Clause-Patent
// Muyu rear sensor identification only. No mode, lens, flash, CSI or DMA operations.
#pragma once

#include "CciMaster.h"
#include "MuyuRearCamcc.h"

namespace muyu_cam {

// Sequence numbers are the board's camera.ko msm_camera_power_seq_type.
// A rail's value of one selects its DT voltage, not one microvolt.
enum class RearAction : uint8_t {
    Clock = 0, Analog = 1, Digital = 2, Io = 3, Custom1 = 6, Reset = 8, Bob = 13,
};

struct RearStep {
    RearAction action;
    uint32_t value;
    uint8_t delayMs;
};

inline constexpr const SensorSupplySpec *rearSupply(RearAction action)
{
    switch (action) {
    case RearAction::Analog:  return &kRearSupplySpecs[0];
    case RearAction::Io:      return &kRearSupplySpecs[1];
    case RearAction::Digital: return &kRearSupplySpecs[2];
    case RearAction::Custom1: return &kRearSupplySpecs[4];
    case RearAction::Bob:     return &kRearSupplySpecs[5];
    default:                  return nullptr;
    }
}

// OS4.0.4.0.XOYCNXM rear sensorDriverData. Distinct from the DT list
// of available supplies. The actuator has no part in an ID read.
inline constexpr RearStep kRearProbeUp[] = {
    {RearAction::Bob,     rearSupply(RearAction::Bob)->minUv, 1},
    {RearAction::Custom1, rearSupply(RearAction::Custom1)->minUv, 1},
    {RearAction::Reset,   0, 1},
    {RearAction::Io,      1, 1},
    {RearAction::Digital, 1, 0},
    {RearAction::Analog,  1, 1},
    {RearAction::Reset,   1, 1},
    {RearAction::Clock,   kRearSensorRoute.mclkHz, 12},
};
inline constexpr RearStep kRearProbeDown[] = {
    {RearAction::Clock,   0, 0},
    {RearAction::Reset,   0, 1},
    {RearAction::Analog,  0, 2},
    {RearAction::Digital, 0, 0},
    {RearAction::Io,      0, 0},
    {RearAction::Custom1, 0, 0},
    {RearAction::Bob,     0, 0},
};

inline constexpr uint32_t kRearProbeUpCount = sizeof kRearProbeUp / sizeof *kRearProbeUp;
inline constexpr uint32_t kRearProbeDownCount = sizeof kRearProbeDown / sizeof *kRearProbeDown;
// The vendor's frequency value 3 is FAST_PLUS. The local enum has no
// CUSTOM entry, so do not cast the vendor value to CciMode.
inline constexpr CciMode kRearProbeBusMode = CciMode::kFastPlus;

// claim() confirms the cold, exclusive CCI0 block, common clocks, pinmux
// and parent votes. It owns nothing on failure. Each device operation
// returns an acknowledgement. Off is idempotent and drops only our lease,
// including a possibly partially applied enable. finishCci() must ensure
// the block is idle even after incomplete init or an unacknowledged halt.
// release() restores the pre-claim state. A failed cleanup must be retried
// on the same object before issuing another transaction.
struct RearProbeOps {
    void *ctx;
    bool (*claim)(void *, const BoardSensorRoute &, uint32_t cciSourceHz);
    bool (*supply)(void *, const SensorSupplySpec &, bool on);
    bool (*reset)(void *, uint16_t pin, bool high);
    bool (*clock)(void *, const BoardSensorRoute &, uint32_t hz);
    void (*delayMs)(void *, uint32_t ms);
    bool (*finishCci)(void *);
    bool (*release)(void *);
    CciIo io;
    // With a CAM_CC backend, claim/release own parents and pins only.
    // Otherwise the external owner manages CCI0 and supplies clock().
    RearCamcc *camcc = nullptr;
};

// This result cannot be passed as a SensorIdEntry. Reading an ID alone
// cannot authorize a streaming mode, its memory layout or a CMIO client.
struct RearIdResult {
    Status status = Status::kDisabled;
    Status primary = Status::kDisabled;
    CciResult cci = CciResult::kNotReady;
    uint16_t samples[2]{};
    unsigned reads = 0;
    unsigned applied = 0;
};

class RearIdProbe {
public:
    explicit RearIdProbe(const RearProbeOps &ops) : ops_(ops), cci_(ops.io) {}
    RearIdProbe(const RearIdProbe &) = delete;
    RearIdProbe &operator=(const RearIdProbe &) = delete;

    bool retained() const { return held_; }

    RearIdResult run(bool requested)
    {
        RearIdResult result{};
        if (held_ || (ops_.camcc && ops_.camcc->retained())) {
            result.primary = result.status = Status::kInvalidState;
            return result;
        }
        if (!requested) return result;
        if (!ops_.claim || !ops_.release || !ops_.supply || !ops_.reset ||
            (ops_.camcc ? (!ops_.camcc->valid() || ops_.clock) : !ops_.clock) ||
            !ops_.delayMs || !ops_.finishCci || !ops_.io.rd || !ops_.io.wr || !ops_.io.udelay) {
            result.primary = result.status = Status::kBadArg;
            return result;
        }
        if (!ops_.claim(ops_.ctx, kRearSensorRoute, kRearCciSourceHz)) {
            result.primary = result.status = Status::kVoteError;
            return result;
        }
        held_ = true;
        result.primary = ops_.camcc && !ops_.camcc->enableCci() ? Status::kVoteError : identify(result);
        result.status = finish() ? result.primary : Status::kRollbackPartial;
        return result;
    }

    bool finish()
    {
        if (!held_) return true;
        if (cciActive_) {
            if (ops_.camcc && !ops_.camcc->busLive()) return false;
            cci_.quiesce(0);
            if (!ops_.finishCci(ops_.ctx) || !cci_.coldIdle()) return false;
            cciActive_ = false;
        }
        for (const auto &step : kRearProbeDown) {
            const uint32_t mask = bit(step.action);
            if (!(pending_ & mask)) continue;
            if (!execute(step)) return false;
            pending_ &= ~mask;
        }
        if (pending_ || (ops_.camcc && !ops_.camcc->releaseCci()) || !ops_.release(ops_.ctx)) return false;
        held_ = false;
        return true;
    }

private:
    static constexpr uint32_t bit(RearAction a) { return 1u << static_cast<unsigned>(a); }

    bool execute(const RearStep &s)
    {
        bool ok;
        if (s.action == RearAction::Clock) {
            ok = ops_.camcc ? ops_.camcc->setMclk(s.value) : ops_.clock(ops_.ctx, kRearSensorRoute, s.value);
        } else if (s.action == RearAction::Reset) {
            ok = ops_.reset(ops_.ctx, kRearSensorRoute.resetGpio, s.value != 0);
        } else {
            const auto *rail = rearSupply(s.action);
            ok = rail && ops_.supply(ops_.ctx, *rail, s.value != 0);
        }
        if (ok && s.delayMs) ops_.delayMs(ops_.ctx, s.delayMs);
        return ok;
    }

    Status identify(RearIdResult &out)
    {
        if (!cci_.coldIdle()) return Status::kBusError;
        for (const auto &s : kRearProbeUp) {
            pending_ |= bit(s.action);
            if (!execute(s)) return Status::kVoteError;
            ++out.applied;
        }
        if (ops_.camcc && !ops_.camcc->busLive()) return Status::kVoteError;
        if (!cci_.coldIdle()) return Status::kBusError;
        cciActive_ = true;
        out.cci = cci_.init(*cciTiming(kRearCciSourceHz == 37500000u, kRearProbeBusMode));
        if (out.cci != CciResult::kOk) return Status::kBusError;
        for (unsigned i = 0; i < 2; ++i) {
            if (ops_.camcc && !ops_.camcc->busLive()) return Status::kVoteError;
            // A stale FIFO entry cannot be attributed to this select/read.
            if (ops_.io.rd(ops_.io.ctx, cciReadLevel(kRearCciMaster))) {
                out.cci = CciResult::kBadRead;
                return Status::kBusError;
            }
            uint8_t id[2]{};
            out.cci = cci_.readReg(kRearSensorI2cAddr7, kRearChipIdReg, 2, id, sizeof id);
            if (out.cci != CciResult::kOk) return Status::kBusError;
            out.samples[i] = static_cast<uint16_t>(parseBeChipId(id, sizeof id));
            ++out.reads;
            if (out.samples[i] != kRearExpectedChipId)
                return i == 0 ? Status::kUnknownChipId : Status::kBusError;
        }
        return Status::kOk;
    }

    RearProbeOps ops_;
    CciMaster cci_;
    uint32_t pending_ = 0;
    bool cciActive_ = false;
    bool held_ = false;
};

} // namespace muyu_cam
