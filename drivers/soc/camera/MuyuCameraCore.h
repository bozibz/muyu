// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraCore.h - Freestanding SM8635 (muyu) camera core:
//   - Opt-in gating (muyu-camera=1, default 0)
//   - Control bus abstraction: Rear CCI v2 (cam_cci0 m1) & Front GENI SE8 I2C (qupv3_se8_i2c)
//   - Explicit, fail-closed sensor ID probe table (unknown chip ID fails closed with diagnostic)
//   - CSIPHY / CSID Gen3 / VFE_LITE / SMMU (SID 0x800 mask 0x20) helpers
//   - Pipeline state machine with strict transition validation
//   - Sleep/power hardening controller: collapses cam_cc_titan_top_gdsc (+ sub-GDSCs) and
//     withdraws MMCX/MXC/MM0/MM1 votes on sleep, with full reverse-order error rollback.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "MuyuCameraBoard.h"
#include "MuyuCameraIsp.h"

namespace muyu_cam {

// ---------------------------------------------------------------------------
// Status codes
// ---------------------------------------------------------------------------
enum class Status : int32_t {
    kOk               = 0,
    kDisabled         = -1,   // muyu-camera=0 (default)
    kBadArg           = -2,
    kInvalidState     = -3,
    kUnknownChipId    = -4,   // Sensor responded, chip ID not in verified probe table
    kUnverifiedEntry  = -5,   // Table entry exists but verifiedForMuyu == false
    kBusError         = -6,   // CCI / GENI-I2C NACK, timeout, or lock busy
    kVoteError        = -7,   // MMCX / MXC / MM0 / MM1 RPMh vote failure
    kGdscTimeout      = -8,   // GDSC uncollapse or collapse poll timed out
    kRollbackPartial  = -9,   // Error rollback itself left one or more resources stuck
    kDmaInvalid       = -10,  // Alignment (!= 256B) or > 40-bit PA violation
    kSmmuError        = -11,
    kNoFrame          = -12,
};

// ---------------------------------------------------------------------------
// Camera controller state machine
// ---------------------------------------------------------------------------
enum class CamState : uint8_t {
    kOff        = 0,
    kPoweringUp = 1,
    kReady      = 2, // Powered, sensors probed & parked idle (RST low, MCLK gated)
    kStreaming  = 3,
    kSuspended  = 4, // Sleep: GDSCs collapsed & MMCX/MXC/MM0/MM1 votes withdrawn
    kError      = 5,
};

inline bool isLegalTransition(CamState from, CamState to)
{
    if (from == to) return false;
    switch (from) {
    case CamState::kOff:
        return to == CamState::kPoweringUp || to == CamState::kError;
    case CamState::kPoweringUp:
        return to == CamState::kReady || to == CamState::kOff || to == CamState::kError;
    case CamState::kReady:
        return to == CamState::kStreaming || to == CamState::kSuspended ||
               to == CamState::kOff || to == CamState::kError;
    case CamState::kStreaming:
        return to == CamState::kReady || to == CamState::kSuspended || to == CamState::kError;
    case CamState::kSuspended:
        return to == CamState::kPoweringUp || to == CamState::kOff || to == CamState::kError;
    case CamState::kError:
        return to == CamState::kOff || to == CamState::kPoweringUp;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------
// CCI v2 command encoder & timing tables (clean-room, BSD-2-P)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kCci2OpSetParam   = 1U;
inline constexpr uint32_t kCci2OpReport     = 8U;
inline constexpr uint32_t kCci2OpWrite      = 9U;
inline constexpr uint32_t kCci2OpRead       = 10U;
inline constexpr uint32_t kCci2ReportIrqEn  = (1U << 8);
inline constexpr uint32_t kCci2MaxWriteLen  = 11U;
inline constexpr uint32_t kCci2MaxReadLen   = 12U;

enum class CciMode : uint8_t {
    kStandard = 0, // 100 kHz
    kFast     = 1, // 400 kHz
    kFastPlus = 2, // 1 MHz
};

struct CciTiming {
    uint16_t thigh;
    uint16_t tlow;
    uint16_t tsuSto;
    uint16_t tsuSta;
    uint16_t thdDat;
    uint16_t thdSta;
    uint16_t tbuf;
    uint8_t  trdhld;
    uint8_t  tsp;
};

inline const CciTiming *cciTiming(bool is37m5, CciMode mode)
{
    static constexpr CciTiming kTbl37m5[3] = {
        { 201U, 174U, 204U, 231U,  22U, 162U, 227U, 6U, 3U }, // 100 kHz
        {  38U,  56U,  40U,  40U,  22U,  35U,  62U, 6U, 3U }, // 400 kHz
        {  16U,  22U,  17U,  18U,  16U,  15U,  24U, 3U, 3U }, // 1 MHz
    };
    static constexpr CciTiming kTbl19m2[3] = {
        {  78U, 114U,  98U,  98U,  21U,  77U, 118U, 6U, 3U }, // 100 kHz
        {  20U,  28U,  21U,  21U,  13U,  18U,  32U, 6U, 3U }, // 400 kHz
        {   9U,  12U,  10U,  10U,   9U,   9U,  13U, 3U, 3U }, // 1 MHz
    };
    const uint32_t idx = static_cast<uint32_t>(mode);
    if (idx >= 3U) return nullptr;
    return is37m5 ? &kTbl37m5[idx] : &kTbl19m2[idx];
}

inline uint32_t cciEncodeWrite(uint8_t addr7, const uint8_t *buf, uint32_t len,
                               uint32_t outWords[5])
{
    if (!buf || !outWords || len == 0U || len > kCci2MaxWriteLen || addr7 > 0x7FU) return 0U;
    outWords[0] = kCci2OpSetParam | (static_cast<uint32_t>(addr7) << 4);
    uint32_t nWords = 1U;
    // Qualcomm CCI WRITE command encodes byte count directly in bits [7:4] (matches i2c-qcom-cci).
    uint32_t cur = kCci2OpWrite | (len << 4);
    uint32_t shift = 8U;
    for (uint32_t i = 0U; i < len; ++i) {
        cur |= static_cast<uint32_t>(buf[i]) << shift;
        shift += 8U;
        if (shift == 32U) {
            outWords[nWords++] = cur;
            cur = 0U;
            shift = 0U;
        }
    }
    if (shift != 0U) outWords[nWords++] = cur;
    outWords[nWords++] = kCci2OpReport | kCci2ReportIrqEn;
    return nWords;
}

inline uint32_t cciEncodeRead(uint8_t addr7, uint32_t len, uint32_t outWords[2])
{
    if (!outWords || len == 0U || len > kCci2MaxReadLen || addr7 > 0x7FU) return 0U;
    outWords[0] = kCci2OpSetParam | (static_cast<uint32_t>(addr7) << 4);
    outWords[1] = kCci2OpRead | (len << 4);
    return 2U;
}

// ---------------------------------------------------------------------------
// Unified Sensor Control Bus Ops (CCI v2 + GENI SE8 I2C)
// ---------------------------------------------------------------------------
struct ControlBusOps {
    void *ctx = nullptr;
    // Write `len` bytes to 7-bit I2C slave `addr7` on `busKind` / `busPa`. Returns 0 on success.
    int (*write)(void *ctx, ControlBusKind busKind, uint64_t busPa, uint8_t cciMaster,
                 uint8_t addr7, const uint8_t *buf, uint32_t len) = nullptr;
    // Read `len` bytes from 7-bit I2C slave `addr7`. Returns 0 on success.
    int (*read)(void *ctx, ControlBusKind busKind, uint64_t busPa, uint8_t cciMaster,
                uint8_t addr7, uint8_t *out, uint32_t len) = nullptr;
    // Optional shared bus lock (e.g. PianoSharedI2cLock for qupv3_se8_i2c).
    int  (*lock)(void *ctx, ControlBusKind busKind, uint64_t busPa) = nullptr;
    void (*unlock)(void *ctx, ControlBusKind busKind, uint64_t busPa) = nullptr;
};

struct BusGuard {
    const ControlBusOps *ops;
    ControlBusKind       kind;
    uint64_t             pa;
    bool                 held = false;

    BusGuard(const ControlBusOps *o, ControlBusKind k, uint64_t p) : ops(o), kind(k), pa(p) {
        if (!ops || bool(ops->lock) != bool(ops->unlock)) return;
        if (ops->lock) {
            held = (ops->lock(ops->ctx, kind, pa) == 0);
        } else {
            held = true;
        }
    }
    BusGuard(const BusGuard &) = delete;
    BusGuard &operator=(const BusGuard &) = delete;
    ~BusGuard() {
        if (held && ops && ops->unlock) ops->unlock(ops->ctx, kind, pa);
    }
    explicit operator bool() const { return held; }
};

inline uint32_t parseBeChipId(const uint8_t *bytes, uint8_t count)
{
    if (!bytes || count == 0U || count > 4U) return 0U;
    uint32_t v = 0U;
    for (uint8_t i = 0U; i < count; ++i) {
        v = (v << 8) | static_cast<uint32_t>(bytes[i]);
    }
    return v;
}

inline int busReadReg(const ControlBusOps &bus, const BoardSensorRoute &route,
                      uint8_t addr7, uint16_t reg, uint8_t regBytes,
                      uint8_t *out, uint32_t valBytes)
{
    if (!bus.write || !bus.read || !out || valBytes == 0U || valBytes > kCci2MaxReadLen ||
        (regBytes != 1U && regBytes != 2U) || (regBytes == 1U && reg > 0xffU) ||
        addr7 == 0U || addr7 > 0x7FU || (route.i2cAddr7 && addr7 != route.i2cAddr7) ||
        (bus.lock == nullptr) != (bus.unlock == nullptr)) {
        return static_cast<int>(Status::kBadArg);
    }
    BusGuard guard(&bus, route.busKind, route.busPa);
    if (!guard) return static_cast<int>(Status::kBusError);

    uint8_t addrBuf[2]{};
    if (regBytes == 2U) {
        addrBuf[0] = static_cast<uint8_t>(reg >> 8);
        addrBuf[1] = static_cast<uint8_t>(reg & 0xFFU);
    } else {
        addrBuf[0] = static_cast<uint8_t>(reg & 0xFFU);
    }
    int rc = bus.write(bus.ctx, route.busKind, route.busPa, route.cciMaster, addr7, addrBuf, regBytes);
    if (rc != 0) return static_cast<int>(Status::kBusError);
    rc = bus.read(bus.ctx, route.busKind, route.busPa, route.cciMaster, addr7, out, valBytes);
    return (rc == 0) ? 0 : static_cast<int>(Status::kBusError);
}

// ---------------------------------------------------------------------------
// Explicit, fail-closed Sensor ID probe table
// ---------------------------------------------------------------------------
struct SensorIdEntry {
    const char          *modelName;
    uint32_t             camIdx;          // kCamRear or kCamFront
    uint8_t              i2cAddr7;
    uint16_t             chipIdReg;
    uint8_t              regBytes;        // 1 or 2
    uint8_t              valBytes;        // 1..4
    uint32_t             expectedChipId;
    muyu_cam_isp::BayerFmt bayerFmt;
    uint32_t             rawWidth;
    uint32_t             rawHeight;
    uint32_t             rawStride;
    uint8_t              csiLanes;
    uint64_t             linkFreqHz;
    bool                 verifiedForMuyu; // Fail closed unless explicitly verified
};

// SensorIdEntry also admits a stream geometry. The separate rear identity
// transaction has no authority to populate this table or enable a stream.
inline constexpr SensorIdEntry *kDefaultProbeTable = nullptr;
inline constexpr size_t         kDefaultProbeTableCount = 0U;

struct SensorProbeResult {
    Status      status = Status::kDisabled;
    uint32_t    camIdx = 0U;
    uint8_t     i2cAddr7 = 0U;
    uint16_t    chipIdReg = 0U;
    uint32_t    observedChipId = 0U;
    const char *matchedModel = nullptr;
    const SensorIdEntry *entry = nullptr;
    char        diagnostic[128]{};
};

inline void setDiag(char dst[128], const char *msg)
{
    if (!dst || !msg) return;
    size_t i = 0U;
    while (i + 1U < 128U && msg[i] != '\0') {
        dst[i] = msg[i];
        ++i;
    }
    dst[i] = '\0';
}

inline SensorProbeResult probeSensorFailClosed(const ControlBusOps &bus,
                                                 const BoardSensorRoute &route,
                                                 const SensorIdEntry *table,
                                                 size_t tableCount)
{
    SensorProbeResult res{};
    res.camIdx = route.camIdx;

    if (!table || tableCount == 0U) {
        res.status = Status::kUnknownChipId;
        setDiag(res.diagnostic, "no verified SM8635 sensor ID entries registered (fail closed)");
        return res;
    }

    bool sawUnverifiedMatch = false;
    bool sawBusOk = false;
    uint32_t lastObserved = 0U;
    uint8_t  lastAddr = 0U;
    uint16_t lastReg = 0U;

    for (size_t i = 0U; i < tableCount; ++i) {
        const SensorIdEntry &e = table[i];
        if (e.camIdx != route.camIdx) continue;
        if (e.valBytes == 0U || e.valBytes > 4U || !e.modelName || !*e.modelName) continue;
        const uint32_t allOnes = UINT32_MAX >> (8u * (4u - e.valBytes));
        // An unpowered or stuck bus must never be accepted as a sensor.
        if (!e.expectedChipId || e.expectedChipId >= allOnes) continue;

        uint8_t rawId[4]{};
        const int rc = busReadReg(bus, route, e.i2cAddr7, e.chipIdReg, e.regBytes, rawId, e.valBytes);
        if (rc != 0) continue;

        sawBusOk = true;
        const uint32_t chipId = parseBeChipId(rawId, e.valBytes);
        lastObserved = chipId;
        lastAddr = e.i2cAddr7;
        lastReg = e.chipIdReg;

        if (chipId == e.expectedChipId) {
            if (!e.verifiedForMuyu) {
                sawUnverifiedMatch = true;
                continue;
            }
            // A single matching response may still be stale after a bus reset.
            // Reissue the register select and require the second read to agree.
            uint8_t confirm[4]{};
            if (busReadReg(bus, route, e.i2cAddr7, e.chipIdReg, e.regBytes, confirm, e.valBytes) ||
                parseBeChipId(confirm, e.valBytes) != chipId) {
                res.status = Status::kBusError;
                res.i2cAddr7 = e.i2cAddr7;
                res.chipIdReg = e.chipIdReg;
                res.observedChipId = chipId;
                setDiag(res.diagnostic, "sensor ID was not repeatable");
                return res;
            }
            res.status = Status::kOk;
            res.i2cAddr7 = e.i2cAddr7;
            res.chipIdReg = e.chipIdReg;
            res.observedChipId = chipId;
            res.matchedModel = e.modelName;
            res.entry = &e;
            setDiag(res.diagnostic, "verified sensor chip ID matched");
            return res;
        }
    }

    res.i2cAddr7 = lastAddr;
    res.chipIdReg = lastReg;
    res.observedChipId = lastObserved;

    if (sawUnverifiedMatch) {
        res.status = Status::kUnverifiedEntry;
        setDiag(res.diagnostic, "chip ID matched unverified entry (fail closed)");
    } else if (sawBusOk) {
        res.status = Status::kUnknownChipId;
        setDiag(res.diagnostic, "unknown sensor chip ID observed (fail closed)");
    } else {
        res.status = Status::kBusError;
        setDiag(res.diagnostic, "no sensor responded on control bus (fail closed)");
    }
    return res;
}

// ---------------------------------------------------------------------------
// CSIPHY / VFE DMA / SMMU validation helpers
// ---------------------------------------------------------------------------
inline uint8_t csiphySettleCnt(uint64_t linkFreqHz, uint64_t timerClkHz)
{
    if (linkFreqHz == 0ULL || timerClkHz == 0ULL) return 0x1DU;
    const uint64_t bitRate = linkFreqHz * 2ULL;
    const uint64_t tHsSettleNs = (85ULL + (6ULL * 1000000000ULL) / bitRate +
                                  145ULL + (10ULL * 1000000000ULL) / bitRate) / 2ULL;
    const uint64_t settle = (tHsSettleNs * timerClkHz) / 1000000000ULL;
    if (settle == 0ULL) return 1U;
    if (settle > 0xFFULL) return 0xFFU;
    return static_cast<uint8_t>(settle);
}

inline uint8_t csiphyLaneMask(uint8_t laneCnt, const uint8_t *lanePos)
{
    if (!lanePos || laneCnt == 0U || laneCnt > 4U) return 0U;
    uint8_t mask = 0U;
    for (uint8_t i = 0U; i < laneCnt; ++i) {
        if (lanePos[i] < 7U) mask |= static_cast<uint8_t>(1U << lanePos[i]);
    }
    // Clock lane bit (bit 7 for standard 4-lane CSIPHY)
    return static_cast<uint8_t>(mask | 0x80U);
}

inline constexpr uint64_t kVfeMaxPa = 0x0000010000000000ULL; // 40-bit PA (pa >> 8 in 32-bit reg)

inline bool validateVfeDmaBuffer(uint64_t pa, uint32_t stride, uint32_t height)
{
    if (pa == 0ULL || (pa & 0xFFULL) != 0ULL) return false;
    if (stride == 0U || height == 0U || (stride & 0x0FU) != 0ULL) return false;
    const uint64_t bytes = static_cast<uint64_t>(stride) * static_cast<uint64_t>(height);
    if (pa >= kVfeMaxPa || bytes > (kVfeMaxPa - pa)) return false;
    return true;
}

inline bool isCameraIfeSmmuSid(uint32_t sid)
{
    return (sid & ~kSmmuIfeMask) == kSmmuIfeSid;
}

// ---------------------------------------------------------------------------
// Power / GDSC / RPMh Vote Hardening Controller (sleep + error rollback)
// ---------------------------------------------------------------------------
struct PowerVotesOps {
    void *ctx = nullptr;
    // Set vote for one resource bit (kVoteBitMmcx / kVoteBitMxc / kVoteBitMm0 / kVoteBitMm1).
    // levelOrOn: for rails = vlvl (0 withdraws); for BCMs = 1 enable / 0 withdraw.
    // Returns 0 on success, negative on error.
    int (*setVote)(void *ctx, uint32_t voteBit, uint32_t levelOrOn) = nullptr;
};

struct GdscOps {
    void *ctx = nullptr;
    uint32_t (*rd32)(void *ctx, uint32_t camccOff) = nullptr;
    void     (*wr32)(void *ctx, uint32_t camccOff, uint32_t val) = nullptr;
    void     (*udelay)(void *ctx, uint32_t us) = nullptr;
    uint32_t maxPolls = 1000U;
};

struct SensorPowerOps {
    void *ctx = nullptr;
    int  (*stopStream)(void *ctx, uint32_t camIdx) = nullptr;
    void (*setResetLow)(void *ctx, uint32_t camIdx) = nullptr;
    void (*setMclkEnable)(void *ctx, uint32_t camIdx, bool enable) = nullptr;
};

struct PowerReport {
    CamState state = CamState::kOff;
    uint32_t heldVotesMask = 0U;   // Bits of VoteBit currently voted on by camera
    uint32_t activeGdscMask = 0U;  // Bits of GdscBit currently uncollapsed
    uint32_t stuckVotesMask = 0U;  // Non-zero if a rollback withdrawal failed
    uint32_t stuckGdscMask = 0U;   // Non-zero if a rollback collapse failed
    Status   lastError = Status::kOk;
    uint32_t failedStepBit = 0U;
    uint32_t powerUpCount = 0U;
    uint32_t sleepCount = 0U;
    uint32_t wakeCount = 0U;
    uint32_t rollbackCount = 0U;
};

class CameraPowerController {
public:
    CameraPowerController() = default;

    void configure(const PowerVotesOps &votes, const GdscOps &gdsc,
                   const SensorPowerOps &sensor, bool enabled)
    {
        votes_ = votes;
        gdsc_ = gdsc;
        sensor_ = sensor;
        enabled_ = enabled;
        state_ = CamState::kOff;
        heldVotes_ = 0U;
        activeGdscs_ = 0U;
        savedGdscsForWake_ = 0U;
        report_ = PowerReport{};
    }

    bool enabled() const { return enabled_; }
    CamState state() const { return state_; }
    const PowerReport &report() const { return report_; }

    // Default sub-GDSCs to bring up alongside cam_cc_titan_top_gdsc.
    static constexpr uint32_t kDefaultSubGdscs = kGdscBitIfe0 | kGdscBitSfe0;

    // Power up votes (MMCX -> MXC -> MM0 -> MM1), then cam_cc_titan_top_gdsc, then sub-GDSCs.
    // On ANY failure, rolls back everything brought up in exact reverse order.
    Status powerUp(uint32_t subGdscMask = kDefaultSubGdscs)
    {
        if (!enabled_) return fail(Status::kDisabled, 0U);
        if (!votes_.setVote || !gdsc_.rd32 || !gdsc_.wr32) return fail(Status::kBadArg, 0U);
        if (!isLegalTransition(state_, CamState::kPoweringUp)) return fail(Status::kInvalidState, 0U);

        state_ = CamState::kPoweringUp;
        syncReport();

        const uint32_t targetMask = (kGdscBitTitanTop | subGdscMask);
        Status err = Status::kOk;
        uint32_t errBit = 0U;

        // 1. Acquire RPMh votes in rail-before-BCM order.
        static constexpr struct {
            uint32_t bit;
            uint32_t level;
        } kVoteOrder[] = {
            { kVoteBitMmcx, kDefaultMmcxNeedVlvl },
            { kVoteBitMxc,  kDefaultMxcNeedVlvl  },
            { kVoteBitMm0,  1U                   },
            { kVoteBitMm1,  1U                   },
        };
        for (const auto &v : kVoteOrder) {
            if (votes_.setVote(votes_.ctx, v.bit, v.level) != 0) {
                err = Status::kVoteError;
                errBit = v.bit;
                break;
            }
            heldVotes_ |= v.bit;
        }

        // 2. Uncollapse Titan Top parent GDSC, then requested sub-GDSCs.
        if (err == Status::kOk) {
            for (size_t i = 0U; i < kGdscCount; ++i) {
                if ((targetMask & kGdscTable[i].bit) == 0U) continue;
                if (!gdscEnable(kGdscTable[i].offset)) {
                    err = Status::kGdscTimeout;
                    errBit = kGdscTable[i].bit;
                    break;
                }
                activeGdscs_ |= kGdscTable[i].bit;
            }
        }

        if (err != Status::kOk) {
            return rollbackPowerUp(err, errBit);
        }

        savedGdscsForWake_ = activeGdscs_;
        state_ = CamState::kReady;
        report_.powerUpCount++;
        report_.lastError = Status::kOk;
        report_.failedStepBit = 0U;
        syncReport();
        return Status::kOk;
    }

    Status markStreaming()
    {
        if (!enabled_) return Status::kDisabled;
        if (!isLegalTransition(state_, CamState::kStreaming)) return Status::kInvalidState;
        state_ = CamState::kStreaming;
        syncReport();
        return Status::kOk;
    }

    Status markReadyFromStream()
    {
        if (!enabled_) return Status::kDisabled;
        if (state_ != CamState::kStreaming) return Status::kInvalidState;
        quiesceSensors();
        state_ = CamState::kReady;
        syncReport();
        return Status::kOk;
    }

    // IOPM setPowerState(kOff) / Sm8750PowerContract sleep hook.
    // Order: stop streams -> RST low -> gate MCLK0/4 -> collapse sub-GDSCs (reverse) ->
    //        collapse cam_cc_titan_top_gdsc -> withdraw MM0/MM1/MXC/MMCX votes.
    // If any GDSC refuses to collapse, votes are NOT withdrawn and previously collapsed
    // GDSCs are restored so hardware is never left half-down without rail votes.
    Status enterSleep()
    {
        if (!enabled_) return Status::kOk; // Nothing powered when disabled.
        if (state_ == CamState::kSuspended || state_ == CamState::kOff) return Status::kOk;
        if (!isLegalTransition(state_, CamState::kSuspended)) return fail(Status::kInvalidState, 0U);

        // Remember active GDSCs so exitSleep() restores the same set.
        const uint32_t priorGdscs = activeGdscs_;
        savedGdscsForWake_ = priorGdscs ? priorGdscs : (kGdscBitTitanTop | kDefaultSubGdscs);

        // 1. Quiesce streaming sensors, assert RESET_N low, gate MCLK0/MCLK4.
        quiesceSensors();

        // 2. Collapse sub-GDSCs in reverse order, then cam_cc_titan_top_gdsc.
        uint32_t collapsedMask = 0U;
        Status err = Status::kOk;
        uint32_t errBit = 0U;
        for (size_t idx = kGdscCount; idx > 0U; --idx) {
            const GdscDesc &g = kGdscTable[idx - 1U];
            if ((activeGdscs_ & g.bit) == 0U) continue;
            if (!gdscDisable(g.offset)) {
                err = Status::kGdscTimeout;
                errBit = g.bit;
                break;
            }
            activeGdscs_ &= ~g.bit;
            collapsedMask |= g.bit;
        }

        if (err != Status::kOk) {
            // Never drop votes while any GDSC remains uncollapsed!
            // Restore GDSCs that we just collapsed so state stays coherent.
            report_.rollbackCount++;
            uint32_t stuck = 0U;
            for (size_t i = 0U; i < kGdscCount; ++i) {
                if ((collapsedMask & kGdscTable[i].bit) == 0U) continue;
                if (gdscEnable(kGdscTable[i].offset)) {
                    activeGdscs_ |= kGdscTable[i].bit;
                } else {
                    stuck |= kGdscTable[i].bit;
                }
            }
            report_.stuckGdscMask = stuck;
            report_.failedStepBit = errBit;
            report_.lastError = (stuck != 0U) ? Status::kRollbackPartial : err;
            state_ = (stuck != 0U) ? CamState::kError : CamState::kReady;
            syncReport();
            return report_.lastError;
        }

        // 3. Withdraw all camera RPMh votes in reverse order (MM1 -> MM0 -> MXC -> MMCX).
        static constexpr uint32_t kWithdrawOrder[] = {
            kVoteBitMm1, kVoteBitMm0, kVoteBitMxc, kVoteBitMmcx,
        };
        uint32_t stuckVotes = 0U;
        for (uint32_t vBit : kWithdrawOrder) {
            if ((heldVotes_ & vBit) == 0U) continue;
            if (votes_.setVote(votes_.ctx, vBit, 0U) == 0) {
                heldVotes_ &= ~vBit;
            } else {
                stuckVotes |= vBit;
                err = Status::kVoteError;
                if (errBit == 0U) errBit = vBit;
            }
        }

        if (stuckVotes != 0U) {
            report_.rollbackCount++;
            report_.stuckVotesMask = stuckVotes;
            report_.failedStepBit = errBit;
            report_.lastError = Status::kRollbackPartial;
            state_ = CamState::kError;
            syncReport();
            return Status::kRollbackPartial;
        }

        state_ = CamState::kSuspended;
        report_.sleepCount++;
        report_.stuckGdscMask = 0U;
        report_.stuckVotesMask = 0U;
        report_.failedStepBit = 0U;
        report_.lastError = Status::kOk;
        syncReport();
        return Status::kOk;
    }

    // IOPM setPowerState(kOn) wake hook: re-vote rails/BCMs and uncollapse GDSCs.
    Status exitSleep()
    {
        if (!enabled_) return Status::kOk;
        if (state_ == CamState::kReady || state_ == CamState::kStreaming) return Status::kOk;
        if (state_ != CamState::kSuspended) return fail(Status::kInvalidState, 0U);

        const uint32_t subMask = savedGdscsForWake_ & ~kGdscBitTitanTop;
        const Status rc = powerUp(subMask);
        if (rc == Status::kOk) {
            report_.wakeCount++;
        }
        return rc;
    }

    // Full shutdown to kOff (safe from any state, including kError / kPoweringUp).
    // Always retries reverse-order GDSC collapse and vote withdrawal when hardware remains
    // uncollapsed or votes remain held; fails closed if anything is still stuck.
    Status shutdown()
    {
        if (!enabled_) return Status::kOk;
        if (state_ == CamState::kOff && activeGdscs_ == 0U && heldVotes_ == 0U) {
            return Status::kOk;
        }
        if (state_ == CamState::kSuspended && activeGdscs_ == 0U && heldVotes_ == 0U) {
            state_ = CamState::kOff;
            syncReport();
            return Status::kOk;
        }
        if (state_ == CamState::kError || state_ == CamState::kPoweringUp ||
            state_ == CamState::kSuspended) {
            quiesceSensors();
            const Status rc = rollbackPowerUp(Status::kOk, 0U);
            if (rc == Status::kOk && activeGdscs_ == 0U && heldVotes_ == 0U) {
                report_.lastError = Status::kOk;
                report_.failedStepBit = 0U;
                report_.stuckGdscMask = 0U;
                report_.stuckVotesMask = 0U;
                state_ = CamState::kOff;
                syncReport();
            }
            return rc;
        }
        const Status rc = enterSleep();
        if (rc == Status::kOk) {
            state_ = CamState::kOff;
            syncReport();
        }
        return rc;
    }

private:
    PowerVotesOps  votes_{};
    GdscOps        gdsc_{};
    SensorPowerOps sensor_{};
    bool           enabled_ = false;
    CamState       state_ = CamState::kOff;
    uint32_t       heldVotes_ = 0U;
    uint32_t       activeGdscs_ = 0U;
    uint32_t       savedGdscsForWake_ = 0U;
    PowerReport    report_{};

    void syncReport()
    {
        report_.state = state_;
        report_.heldVotesMask = heldVotes_;
        report_.activeGdscMask = activeGdscs_;
    }

    Status fail(Status s, uint32_t bit)
    {
        report_.lastError = s;
        report_.failedStepBit = bit;
        syncReport();
        return s;
    }

    void quiesceSensors()
    {
        for (uint32_t cam = 0U; cam < kCamCount; ++cam) {
            if (sensor_.stopStream)    (void)sensor_.stopStream(sensor_.ctx, cam);
            if (sensor_.setResetLow)   sensor_.setResetLow(sensor_.ctx, cam);
            if (sensor_.setMclkEnable) sensor_.setMclkEnable(sensor_.ctx, cam, false);
        }
    }

    bool gdscEnable(uint32_t offset)
    {
        uint32_t v = gdsc_.rd32(gdsc_.ctx, offset);
        v &= ~kGdscrSwCollapseBit;
        gdsc_.wr32(gdsc_.ctx, offset, v);
        for (uint32_t i = 0U; i <= gdsc_.maxPolls; ++i) {
            const uint32_t raw = gdsc_.rd32(gdsc_.ctx, offset);
            const uint32_t cfg = gdsc_.rd32(gdsc_.ctx, offset + kGdscCfgOff);
            if ((raw & kGdscrPowerOnBit) != 0U || (cfg & kGdscCfgPwrUpAck) != 0U) {
                return true;
            }
            if (gdsc_.udelay && i < gdsc_.maxPolls) gdsc_.udelay(gdsc_.ctx, 10U);
        }
        return false;
    }

    bool gdscDisable(uint32_t offset)
    {
        uint32_t v = gdsc_.rd32(gdsc_.ctx, offset);
        v |= kGdscrSwCollapseBit;
        gdsc_.wr32(gdsc_.ctx, offset, v);
        for (uint32_t i = 0U; i <= gdsc_.maxPolls; ++i) {
            const uint32_t raw = gdsc_.rd32(gdsc_.ctx, offset);
            const uint32_t cfg = gdsc_.rd32(gdsc_.ctx, offset + kGdscCfgOff);
            if ((cfg & kGdscCfgPwrDownAck) != 0U ||
                ((cfg & kGdscCfgPwrUpAck) == 0U && (raw & kGdscrPowerOnBit) == 0U)) {
                return true;
            }
            if (gdsc_.udelay && i < gdsc_.maxPolls) gdsc_.udelay(gdsc_.ctx, 10U);
        }
        return false;
    }

    Status rollbackPowerUp(Status cause, uint32_t failedBit)
    {
        report_.rollbackCount++;
        uint32_t stuckGdscs = 0U;
        uint32_t stuckVotes = 0U;

        // 1. Collapse all GDSCs that came up, in reverse dependency order.
        for (size_t idx = kGdscCount; idx > 0U; --idx) {
            const GdscDesc &g = kGdscTable[idx - 1U];
            if ((activeGdscs_ & g.bit) == 0U) continue;
            if (gdscDisable(g.offset)) {
                activeGdscs_ &= ~g.bit;
            } else {
                stuckGdscs |= g.bit;
            }
        }

        // 2. Withdraw votes ONLY if no GDSC got stuck powered on.
        if (stuckGdscs == 0U) {
            static constexpr uint32_t kWithdrawOrder[] = {
                kVoteBitMm1, kVoteBitMm0, kVoteBitMxc, kVoteBitMmcx,
            };
            for (uint32_t vBit : kWithdrawOrder) {
                if ((heldVotes_ & vBit) == 0U) continue;
                if (votes_.setVote(votes_.ctx, vBit, 0U) == 0) {
                    heldVotes_ &= ~vBit;
                } else {
                    stuckVotes |= vBit;
                }
            }
        }

        report_.stuckGdscMask = stuckGdscs;
        report_.stuckVotesMask = stuckVotes;
        report_.failedStepBit = failedBit;
        report_.lastError = (stuckGdscs != 0U || stuckVotes != 0U)
                                ? Status::kRollbackPartial
                                : cause;
        state_ = (stuckGdscs != 0U || stuckVotes != 0U)
                     ? CamState::kError
                     : CamState::kOff;
        syncReport();
        return report_.lastError;
    }
};

} // namespace muyu_cam
