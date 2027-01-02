// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// CciMaster.h - Clean-room polled Qualcomm CCI master 1 controller for SM8635 (muyu)
// cam_cci0 @ 0x0AC15000 (rear S5KJN1SQ03 sensor control bus).
//
// Hardware protocol reference: Qualcomm CCI register specification (muyu live FDT:
// cam_cci0 @ 0x0AC15000, size 0x1000, master 1, GPIO 72/73). No IRQ is attached;
// status bits are polled and cleared explicitly.
// Note: exact SM8635 cam_cci0 IRQ bit layout and reset masks remain
// 待对照 muyu 实时 FDT/厂商模块核实 until exercised by a live read-only probe.
#pragma once

#include <stdint.h>

#include "MuyuCameraCore.h"

namespace muyu_cam {

// Standard Qualcomm CCI v2 register offsets relative to cam_cci0 base (0x0AC15000).
inline constexpr uint32_t kCciHwVersion      = 0x000U;
inline constexpr uint32_t kCciResetCmd       = 0x004U;
inline constexpr uint32_t kCciQueueStart     = 0x008U;
inline constexpr uint32_t kCciHaltReq        = 0x034U;
inline constexpr uint32_t kCciResetAll       = 0x0F73F3F7U;
inline constexpr uint32_t kCciResetM0        = 0x000003F1U;
inline constexpr uint32_t kCciResetM1        = 0x0003F001U;

inline constexpr uint32_t cciSclCtl(unsigned m)    { return 0x100U + 0x100U * m; }
inline constexpr uint32_t cciSdaCtl0(unsigned m)   { return 0x104U + 0x100U * m; }
inline constexpr uint32_t cciSdaCtl1(unsigned m)   { return 0x108U + 0x100U * m; }
inline constexpr uint32_t cciSdaCtl2(unsigned m)   { return 0x10CU + 0x100U * m; }
inline constexpr uint32_t cciMiscCtl(unsigned m)   { return 0x110U + 0x100U * m; }
inline constexpr uint32_t cciReadData(unsigned m)  { return 0x118U + 0x100U * m; }
inline constexpr uint32_t cciReadLevel(unsigned m) { return 0x11CU + 0x100U * m; }

inline constexpr uint32_t cciExecCount(unsigned m, unsigned q) { return 0x300U + 0x200U * m + 0x100U * q; }
inline constexpr uint32_t cciCurCount(unsigned m, unsigned q)  { return 0x304U + 0x200U * m + 0x100U * q; }
inline constexpr uint32_t cciLoad(unsigned m, unsigned q)      { return 0x310U + 0x200U * m + 0x100U * q; }

inline constexpr uint32_t kCciIrqGlobalClear = 0xC00U;
inline constexpr uint32_t kCciIrqMask        = 0xC04U;
inline constexpr uint32_t kCciIrqClear       = 0xC08U;
inline constexpr uint32_t kCciIrqStatus      = 0xC0CU;

inline constexpr uint32_t cciRdDone(unsigned m)              { return 1U << (12U * m); }
inline constexpr uint32_t cciQReport(unsigned m, unsigned q) { return 1U << (12U * m + 4U + 4U * q); }
inline constexpr uint32_t kCciRstDone                        = 1U << 24;
inline constexpr uint32_t cciHaltAck(unsigned m)             { return 1U << (25U + m); }
inline constexpr uint32_t cciNack(unsigned m, unsigned q)    { return 1U << (27U + 2U * m + q); }
inline constexpr uint32_t cciErrors(unsigned m)              { return m ? 0x60EE6000U : 0x18000EE6U; }

inline constexpr unsigned kCciTimeoutMs = 100U;

enum class CciResult : uint8_t {
    kOk = 0,
    kNack,
    kError,
    kTimeout,
    kResetTimeout,
    kQueueBusy,
    kTooLong,
    kNotReady,
    kBadRead,
};

struct CciIo {
    void *ctx = nullptr;
    uint32_t (*rd)(void *ctx, uint32_t off) = nullptr;
    void (*wr)(void *ctx, uint32_t off, uint32_t value) = nullptr;
    void (*udelay)(void *ctx, unsigned us) = nullptr;
};

class CciMaster {
public:
    explicit CciMaster(const CciIo &io, unsigned master = kRearCciMaster)
        : io_(io), master_(master) {}

    uint32_t version = 0U;
    uint32_t lastStatus = 0U;
    unsigned transfers = 0U;
    unsigned failures = 0U;
    unsigned resets = 0U;
    bool ready = false;

    // init() resets the complete block. The caller must already own CCI0
    // and have its clocks on. Never discard pending work from either master.
    bool coldIdle() const
    {
        if (!io_.rd) return false;
        const uint32_t hw = io_.rd(io_.ctx, kCciHwVersion);
        if (!hw || hw == UINT32_MAX || io_.rd(io_.ctx, kCciIrqMask) ||
            io_.rd(io_.ctx, kCciIrqStatus)) return false;
        for (unsigned m = 0; m < 2; ++m) {
            if (io_.rd(io_.ctx, cciReadLevel(m))) return false;
            for (unsigned q = 0; q < 2; ++q)
                if (io_.rd(io_.ctx, cciCurCount(m, q))) return false;
        }
        return true;
    }

    CciResult init(const CciTiming &t, uint8_t stretch = 0U)
    {
        ready = false;
        if (!io_.rd || !io_.wr || !io_.udelay || master_ > 1U) return CciResult::kError;
        version = io_.rd(io_.ctx, kCciHwVersion);
        if (!version || version == UINT32_MAX) return fail(CciResult::kNotReady);
        const unsigned m = master_;
        io_.wr(io_.ctx, kCciIrqMask,
               cciRdDone(m) | cciQReport(m, 0U) | cciQReport(m, 1U) |
                   kCciRstDone | cciHaltAck(m) | cciErrors(m));
        clearIrq(0xFFFFFFFFU);
        io_.wr(io_.ctx, kCciResetCmd, kCciResetAll);
        if (!waitBits(kCciRstDone)) return fail(CciResult::kResetTimeout);
        clearIrq(lastStatus);

        io_.wr(io_.ctx, cciSclCtl(m),  (uint32_t(t.thigh)  << 16) | t.tlow);
        io_.wr(io_.ctx, cciSdaCtl0(m), (uint32_t(t.tsuSto) << 16) | t.tsuSta);
        io_.wr(io_.ctx, cciSdaCtl1(m), (uint32_t(t.thdDat) << 16) | t.thdSta);
        io_.wr(io_.ctx, cciSdaCtl2(m), uint32_t(t.tbuf));
        io_.wr(io_.ctx, cciMiscCtl(m),
               (uint32_t(stretch) << 8) | (uint32_t(t.trdhld) << 4) | uint32_t(t.tsp));
        ready = true;
        return CciResult::kOk;
    }

    // Writes count (1..kCci2MaxWriteLen) bytes to 7-bit addr7 over queue 0.
    CciResult write(uint8_t addr7, const uint8_t *bytes, unsigned count)
    {
        if (!ready) return CciResult::kNotReady;
        if (!bytes || count == 0U || count > kCci2MaxWriteLen || addr7 > 0x7FU) {
            return CciResult::kTooLong;
        }
        ++transfers;
        const unsigned m = master_, q = 0U;
        if (io_.rd(io_.ctx, cciCurCount(m, q)) != 0U) return fail(CciResult::kQueueBusy);

        uint32_t words[5]{};
        const uint32_t nWords = cciEncodeWrite(addr7, bytes, count, words);
        if (nWords == 0U) return fail(CciResult::kTooLong);
        for (uint32_t i = 0U; i < nWords; ++i) {
            io_.wr(io_.ctx, cciLoad(m, q), words[i]);
        }
        return run(q, cciQReport(m, q), nWords);
    }

    // Reads count (1..kCci2MaxReadLen) bytes from a 1- or 2-byte big-endian register address.
    CciResult readReg(uint8_t addr7, uint16_t reg, unsigned regBytes,
                      uint8_t *out, unsigned count)
    {
        if (!out || count == 0U || count > kCci2MaxReadLen ||
            (regBytes != 1U && regBytes != 2U) || (regBytes == 1U && reg > 0xFFU) || addr7 > 0x7FU) {
            return CciResult::kTooLong;
        }
        const uint8_t addrBuf[2] = {
            uint8_t(regBytes == 2U ? (reg >> 8) : reg),
            uint8_t(reg & 0xFFU),
        };
        CciResult r = write(addr7, addrBuf, regBytes);
        if (r != CciResult::kOk) return r;

        ++transfers;
        const unsigned m = master_, q = 1U;
        if (io_.rd(io_.ctx, cciCurCount(m, q)) != 0U) return fail(CciResult::kQueueBusy);

        uint32_t rwords[2]{};
        const uint32_t nWords = cciEncodeRead(addr7, count, rwords);
        if (nWords != 2U) return fail(CciResult::kTooLong);
        io_.wr(io_.ctx, cciLoad(m, q), rwords[0]);
        io_.wr(io_.ctx, cciLoad(m, q), rwords[1]);

        r = run(q, cciRdDone(m), nWords);
        if (r != CciResult::kOk) return r;

        const unsigned words = io_.rd(io_.ctx, cciReadLevel(m));
        const unsigned want = count / 4U + 1U;
        if (words != want) {
            for (unsigned i = 0U; i < words && i < 8U; ++i) {
                (void)io_.rd(io_.ctx, cciReadData(m));
            }
            return fail(CciResult::kBadRead);
        }

        unsigned at = 0U;
        bool skipFirst = true;
        for (unsigned w = 0U; w < words; ++w) {
            const uint32_t v = io_.rd(io_.ctx, cciReadData(m));
            for (unsigned b = 0U; b < 4U && at < count; ++b) {
                if (skipFirst) {
                    skipFirst = false; // First FIFO byte is the slave address echo.
                    continue;
                }
                out[at++] = uint8_t(v >> (8U * b));
            }
        }
        return CciResult::kOk;
    }

    void quiesce(uint32_t restoreMask)
    {
        if (!io_.rd || !io_.wr) return;
        io_.wr(io_.ctx, kCciIrqMask, restoreMask);
        clearIrq(io_.rd(io_.ctx, kCciIrqStatus));
        ready = false;
    }

private:
    void clearIrq(uint32_t bits)
    {
        io_.wr(io_.ctx, kCciIrqClear, bits);
        io_.wr(io_.ctx, kCciIrqGlobalClear, 1U);
    }

    bool waitBits(uint32_t bits)
    {
        const uint32_t errs = cciErrors(master_);
        for (unsigned waited = 0U;; waited += 10U) {
            lastStatus = io_.rd(io_.ctx, kCciIrqStatus);
            if (lastStatus & (bits | errs)) {
                return (lastStatus & bits) != 0U && (lastStatus & errs) == 0U;
            }
            if (waited >= kCciTimeoutMs * 1000U) return false;
            io_.udelay(io_.ctx, 10U);
        }
    }

    CciResult run(unsigned q, uint32_t doneBit, uint32_t expected)
    {
        const unsigned m = master_;
        if (io_.rd(io_.ctx, cciCurCount(m, q)) != expected) {
            ready = false;
            return fail(CciResult::kQueueBusy);
        }
        io_.wr(io_.ctx, cciExecCount(m, q), expected);
        io_.wr(io_.ctx, kCciQueueStart, 1U << (2U * m + q));
        const bool done = waitBits(doneBit);
        const uint32_t status = lastStatus;
        clearIrq(status);
        if (done) return CciResult::kOk;

        const CciResult why =
            (status & (cciNack(m, 0U) | cciNack(m, 1U))) ? CciResult::kNack :
            (status & cciErrors(m))                      ? CciResult::kError :
                                                           CciResult::kTimeout;
        recover();
        lastStatus = status;
        return fail(why);
    }

    void recover()
    {
        ++resets;
        const unsigned m = master_;
        io_.wr(io_.ctx, kCciHaltReq, 1U << m);
        if (!waitBits(cciHaltAck(m))) {
            ready = false;
            return;
        }
        clearIrq(lastStatus);
        io_.wr(io_.ctx, kCciResetCmd, m ? kCciResetM1 : kCciResetM0);
        if (!waitBits(kCciRstDone)) ready = false;
        clearIrq(lastStatus);
    }

    CciResult fail(CciResult r)
    {
        ++failures;
        return r;
    }

    CciIo io_{};
    unsigned master_ = kRearCciMaster;
};

} // namespace muyu_cam
