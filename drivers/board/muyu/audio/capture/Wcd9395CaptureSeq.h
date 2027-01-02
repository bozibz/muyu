// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room WCD9395 dual-mic capture register sequencer and state machine.
//
// Derived solely from Xiaomi Pad 7 Pro (muyu, SM8635 + WCD9395) hardware
// specifications in boards/muyu/board.toml [audio.capture] and verified WCD9395
// SoundWire silicon register definitions:
//   - Slave ID: manufacturer 0x0217, part 0x010e, TX UID 3 / RX UID 4
//   - Dual AMIC paths: AMIC1 -> ADC1 (MICBIAS1 -> DEC0), AMIC5 -> ADC4 (MICBIAS4 -> DEC1)
//   - Analog core (0x3000 page): ANA_BIAS 0x3001, PGA gain 0x300e..0x3011,
//     HPF init bits (0x300f[6:5] for ADC1/2, 0x3011[6:5] for ADC3/4),
//     MICBIAS1..4 0x3022/0x3023/0x3025/0x3026, MICBIAS bias test 0x306b/0x306c (+3*i),
//     analog bias trim 0x308f / 0x31df / 0x31e1
//   - AMIC input mux (0x3100 page): 0x3127 (ADC1[2:0], ADC2[5:3]),
//     0x3128 (ADC3[2:0], ADC4[5:3]; skips AMIC2 in encoding)
//   - Digital core (0x3400 page): CHIP_ID1 0x3402, SWR_TX_CLK_RATE 0x3405 (0x00 active),
//     CDC_RST_CTL 0x3406 (active-low 0x03 release), CDC_ANA_CLK_CTL 0x3408 (0x18),
//     CDC_DIG_CLK_CTL 0x3409 (0xf0), CDC_TX_ANA_MODE 0x3410/0x3411 (nibble 1 = normal),
//     TX bias clock 0x3417 (bit 0), CDC_REQ_CTL 0x3457 (bits[1:0] = 2), EFUSE 0x34b0
//
// Freestanding C++20 header (zero IOKit/kernel dependencies; host-testable).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyucapture {

namespace wcd9395_reg {

// Analog page (0x3000)
constexpr uint16_t kAnaBias = 0x3001u;
constexpr uint8_t kAnaBiasEn = 0x80u;          // Bit 7: master analog bias enable
constexpr uint8_t kAnaBiasPrechargeEn = 0x40u; // Bit 6: precharge for pop-free bias bring-up
constexpr uint8_t kAnaBiasMask = kAnaBiasEn | kAnaBiasPrechargeEn;

constexpr uint16_t kAnaTxCh1 = 0x300eu;
constexpr uint16_t kAnaTxCh2 = 0x300fu;
constexpr uint16_t kAnaTxCh3 = 0x3010u;
constexpr uint16_t kAnaTxCh4 = 0x3011u;
constexpr uint8_t kAnaTxChHpfOdd = 0x40u;  // Bit 6 on 0x300f (ADC1) / 0x3011 (ADC3)
constexpr uint8_t kAnaTxChHpfEven = 0x20u; // Bit 5 on 0x300f (ADC2) / 0x3011 (ADC4)
constexpr uint8_t kAnaTxChGainMask = 0x1fu;

constexpr uint16_t kAnaMicb1 = 0x3022u;
constexpr uint16_t kAnaMicb2 = 0x3023u;
constexpr uint16_t kAnaMicb3 = 0x3025u;
constexpr uint16_t kAnaMicb4 = 0x3026u;
constexpr uint8_t kMicbModeMask = 0xc0u;     // Bits 7:6
constexpr uint8_t kMicbModeDisable = 0x00u;  // 00: off
constexpr uint8_t kMicbModeEnable = 0x40u;   // 01: enabled
constexpr uint8_t kMicbModePullUp = 0x80u;   // 10: pull-up
constexpr uint8_t kMicbModePullDown = 0xc0u; // 11: pull-down
constexpr uint8_t kMicbVoutMask = 0x3fu;     // Bits 5:0: (mv - 1000) / 50

// MICBIAS internal test/bias controls (4 rails, stride 3) and analog bias trim
constexpr uint16_t kMicbTest1Base = 0x306bu; // 0x306b, 0x306e, 0x3071, 0x3074 (bits[7:5] = 0xe0)
constexpr uint16_t kMicbTest2Base = 0x306cu; // 0x306c, 0x306f, 0x3072, 0x3075 (bits[2:0] = 0x01)
constexpr uint8_t kMicbTest1Mask = 0xe0u;
constexpr uint8_t kMicbTest2Mask = 0x07u;
constexpr uint8_t kMicbTest2Enable = 0x01u;
constexpr uint16_t kAnaTxBiasTest = 0x308fu; // Bit 0 cleared for normal TX analog bias
constexpr uint16_t kAnaEarStatus = 0x30efu;

// Analog microphone input mux & bias trim page (0x3100)
constexpr uint16_t kTxAmicMux12 = 0x3127u; // ADC1 in bits[2:0], ADC2 in bits[5:3]
constexpr uint16_t kTxAmicMux34 = 0x3128u; // ADC3 in bits[2:0], ADC4 in bits[5:3]
constexpr uint16_t kAnaTxBiasCtl2 = 0x31dfu; // Bits[4:0] = 0x08
constexpr uint16_t kAnaTxBiasCtl1 = 0x31e1u; // Full byte = 0x14
constexpr uint8_t kAnaTxBiasCtl1Val = 0x14u;
constexpr uint8_t kAnaTxBiasCtl2Mask = 0x1fu;
constexpr uint8_t kAnaTxBiasCtl2Val = 0x08u;

// Digital SoundWire/CDC core page (0x3400)
constexpr uint16_t kDigChipId1 = 0x3402u;
constexpr uint16_t kDigSwrTxClkRate = 0x3405u;
constexpr uint8_t kSwrTxClkRateActive = 0x00u; // Active SoundWire TX clock rate divider
constexpr uint16_t kDigCdcRstCtl = 0x3406u;
constexpr uint8_t kDigCdcRstRelease = 0x03u; // Active-low RX(bit0)+TX(bit1) reset release

constexpr uint16_t kDigCdcAnaClkCtl = 0x3408u;
constexpr uint8_t kAnaTxClkEn = 0x08u;     // Bit 3
constexpr uint8_t kAnaTxDiv2ClkEn = 0x10u; // Bit 4
constexpr uint8_t kAnaTxClkMask = kAnaTxClkEn | kAnaTxDiv2ClkEn; // 0x18

constexpr uint16_t kDigCdcDigClkCtl = 0x3409u;
constexpr uint8_t kDigTxClkAllMask = 0xf0u; // TXD0..TXD3 occupy bits 4..7
constexpr unsigned kDigTxClkShift = 4u;

constexpr uint16_t kDigCdcTxAnaMode01 = 0x3410u; // ADC1[3:0], ADC2[7:4]
constexpr uint16_t kDigCdcTxAnaMode23 = 0x3411u; // ADC3[3:0], ADC4[7:4]
constexpr uint8_t kTxAnaModeOff = 0x00u;
constexpr uint8_t kTxAnaModeNormal = 0x01u; // Active normal ADC conversion mode

constexpr uint16_t kDigCdcTxBiasClk = 0x3417u; // Bit 0: TX bias clock enable
constexpr uint8_t kDigCdcTxBiasClkEn = 0x01u;

constexpr uint16_t kDigCdcReqCtl = 0x3457u;
constexpr uint8_t kDigCdcReqMask = 0x03u;
constexpr uint8_t kDigCdcReqEnable = 0x02u;

constexpr uint16_t kDigEfuseVariant = 0x34b0u;

// Analog settle delays (ms)
constexpr unsigned kBiasPrechargeMs = 10u;
constexpr unsigned kMicbiasSettleMs = 5u;
constexpr unsigned kMicbiasOffMs = 1u;

// MICBIAS voltage limits (50 mV step, 6-bit VOUT field)
constexpr unsigned kMicbiasMinMv = 1000u;
constexpr unsigned kMicbiasMaxMv = 2850u;
constexpr unsigned kMicbiasStepMv = 50u;

constexpr uint8_t kMaxAdcGain = 31u;
constexpr uint8_t kMaxDecimatorGain = 84u;

constexpr uint16_t anaTxChReg(unsigned adc)
{
    return (adc >= 1u && adc <= 4u) ? uint16_t(kAnaTxCh1 + (adc - 1u)) : 0u;
}

constexpr uint16_t anaTxChHpfReg(unsigned adc)
{
    if (adc == 1u || adc == 2u) return kAnaTxCh2; // 0x300f holds HPF init for ADC1(bit6) & ADC2(bit5)
    if (adc == 3u || adc == 4u) return kAnaTxCh4; // 0x3011 holds HPF init for ADC3(bit6) & ADC4(bit5)
    return 0u;
}

constexpr uint8_t anaTxChHpfBit(unsigned adc)
{
    if (adc == 1u || adc == 3u) return kAnaTxChHpfOdd;
    if (adc == 2u || adc == 4u) return kAnaTxChHpfEven;
    return 0u;
}

constexpr uint16_t txAmicMuxReg(unsigned adc)
{
    if (adc == 1u || adc == 2u) return kTxAmicMux12;
    if (adc == 3u || adc == 4u) return kTxAmicMux34;
    return 0u;
}

constexpr unsigned txAmicMuxShift(unsigned adc)
{
    return (adc == 2u || adc == 4u) ? 3u : 0u;
}

// Hardware 3-bit AMIC selector code for ADC1..4. ADC3/4 skip AMIC2 in their mux table.
constexpr uint8_t amicMuxCode(unsigned adc, unsigned amic)
{
    if (adc == 1u || adc == 2u) {
        return (amic >= 1u && amic <= 5u) ? uint8_t(amic) : 0u;
    }
    if (adc == 3u || adc == 4u) {
        if (amic == 1u) return 1u;
        if (amic >= 3u && amic <= 5u) return uint8_t(amic - 1u);
    }
    return 0u;
}

constexpr uint16_t txAnaModeReg(unsigned adc)
{
    if (adc == 1u || adc == 2u) return kDigCdcTxAnaMode01;
    if (adc == 3u || adc == 4u) return kDigCdcTxAnaMode23;
    return 0u;
}

constexpr unsigned txAnaModeShift(unsigned adc)
{
    return (adc == 2u || adc == 4u) ? 4u : 0u;
}

constexpr uint16_t anaMicbReg(unsigned bias)
{
    switch (bias) {
        case 1u: return kAnaMicb1;
        case 2u: return kAnaMicb2;
        case 3u: return kAnaMicb3;
        case 4u: return kAnaMicb4;
        default: return 0u;
    }
}

constexpr uint8_t micbiasVoutCode(unsigned mv)
{
    const unsigned clamped = mv < kMicbiasMinMv ? kMicbiasMinMv : (mv > kMicbiasMaxMv ? kMicbiasMaxMv : mv);
    return uint8_t(((clamped - kMicbiasMinMv) / kMicbiasStepMv) & kMicbVoutMask);
}

constexpr uint8_t clampAdcGain(unsigned gain)
{
    return gain > kMaxAdcGain ? kMaxAdcGain : uint8_t(gain);
}

constexpr uint8_t clampDecimatorGain(unsigned gain)
{
    return gain > kMaxDecimatorGain ? kMaxDecimatorGain : uint8_t(gain);
}

constexpr uint8_t digTxClkBit(unsigned adc)
{
    return (adc >= 1u && adc <= 4u) ? uint8_t(1u << (kDigTxClkShift + (adc - 1u))) : 0u;
}

} // namespace wcd9395_reg

struct CapturePathSpec {
    unsigned amic = 0;
    unsigned adc = 0;
    unsigned bias = 0;
    unsigned dec = 0;
};

struct Wcd9395ProbeInfo {
    uint8_t chipId1 = 0;
    uint8_t earStatus = 0;
    uint8_t efuse = 0;
    uint8_t txClkRate = 0;

    uint8_t variant() const { return uint8_t((efuse >> 1) & 0x0fu); }
};

enum class Wcd9395Error : int {
    Ok = 0,
    BusIo = -5,          // -EIO: SoundWire register read/write failure
    ProbeFailed = -6,    // -ENXIO: codec ID/status read or invalid silicon response
    Disabled = -19,      // -ENODEV: muyu-audio-capture-hw=0 escape hatch
    InvalidConfig = -22, // -EINVAL: invalid board path or null I/O callbacks
    PortFailed = -71,    // -EPROTO: SoundWire TX DP1 stream/bank-switch failure
    VerifyFailed = -74,  // -EBADMSG: register readback mismatch
    DecimatorFailed = -75, // LPASS decimator enable/readback failure
};

struct Wcd9395Io {
    void *ctx = nullptr;
    bool (*read)(void *ctx, uint16_t reg, uint8_t &val) = nullptr;
    bool (*write)(void *ctx, uint16_t reg, uint8_t val) = nullptr;
    bool (*streamPort)(void *ctx, bool enable) = nullptr;
    bool (*enableDecimators)(void *ctx, uint8_t decGain) = nullptr;
    void (*disableDecimators)(void *ctx) = nullptr;
    void (*delayMs)(void *ctx, unsigned ms) = nullptr;
    bool (*parkUnused)(void *ctx, const CapturePathSpec *paths, size_t count) = nullptr;
};

struct Wcd9395CaptureController {
    static constexpr unsigned kMaxPaths = 4u;

    bool hwEnabled = true;      // muyu-audio-capture-hw boot-arg gate (default 1)
    bool probed = false;
    bool biasEnabled = false;   // 0x3001 ANA_BIAS active
    bool codecPrepared = false; // analog bias trim, MICBIAS VOUT baseline, reset released
    bool txClocksOn = false;    // 0x3409/0x3408/0x3417/0x3457 TX clocks active
    uint8_t activeBiasMask = 0; // bit (bias-1) for active MICBIAS1..4
    uint8_t activeMuxMask = 0;  // bit (adc-1) for configured AMIC muxes
    uint8_t activeAdcMask = 0;  // bit (adc-1) for active ADC1..4 mode & PGA gain
    bool portStreaming = false; // SoundWire DP1 stream enabled
    bool decimatorsOn = false;  // LPASS TX decimators active
    bool online = false;

    uint32_t starts = 0;
    uint32_t stops = 0;
    uint32_t rollbacks = 0;
    uint32_t dspReconnects = 0;
    Wcd9395ProbeInfo probeInfo = {};
    const char *lastPhase = "idle";
    uint16_t lastReg = 0;
    uint8_t lastFailedActual = 0;
    uint8_t lastFailedExpected = 0;

    bool anyActive() const
    {
        return online || decimatorsOn || portStreaming || activeAdcMask != 0u || activeMuxMask != 0u ||
               activeBiasMask != 0u || txClocksOn || biasEnabled;
    }

    void setEnabled(bool enabled) { hwEnabled = enabled; }
    bool isEnabled() const { return hwEnabled; }

    // Invoked on ADSP SSR / DspSession::Back so the next bring-up runs full cold init.
    void onDspReconnect()
    {
        probed = false;
        biasEnabled = false;
        codecPrepared = false;
        txClocksOn = false;
        activeBiasMask = 0u;
        activeMuxMask = 0u;
        activeAdcMask = 0u;
        portStreaming = false;
        decimatorsOn = false;
        online = false;
        probeInfo = {};
        ++dspReconnects;
        lastPhase = "dsp-reconnect-reset";
        lastReg = 0u;
    }

    Wcd9395Error powerUp(const Wcd9395Io &io, const CapturePathSpec *paths, size_t pathCount,
                         unsigned micbiasMv, unsigned adcGain, unsigned decGain = 24u)
    {
        if (!hwEnabled) {
            lastPhase = "disabled by muyu-audio-capture-hw=0";
            return Wcd9395Error::Disabled;
        }
        if (online) {
            lastPhase = "WCD9395 dual-mic capture active";
            return Wcd9395Error::Ok;
        }
        if (!validateConfig(io, paths, pathCount)) {
            lastPhase = "invalid WCD9395 capture config";
            return Wcd9395Error::InvalidConfig;
        }

        // Stage 1: Probe silicon identity & SoundWire TX clock rate.
        Wcd9395Error err = probeCodec(io);
        if (err != Wcd9395Error::Ok) return err;

        // Stage 2: Analog bias (10 ms pop-free precharge -> steady), bias trims, MICBIAS VOUT baseline.
        err = prepareAnalogAndBiasBaseline(io, micbiasMv);
        if (err != Wcd9395Error::Ok) return failAndRollback(io, err);

        // Stage 3: TX digital/analog/bias clocks, CDC request control, and MICBIAS pull-current enables.
        err = enableTxClocks(io);
        if (err != Wcd9395Error::Ok) return failAndRollback(io, err);

        if (io.parkUnused && !io.parkUnused(io.ctx, paths, pathCount)) {
            lastPhase = "WCD unused input disable or verification failed";
            return failAndRollback(io, Wcd9395Error::BusIo);
        }

        // Stage 4: Per-path MICBIAS enable, AMIC mux select, HPF init pulse, ADC normal mode, PGA gain,
        //          MICBIAS POST_PMU settle, and active SoundWire TX clock rate (0x3405 = 0x00).
        err = enableCapturePaths(io, paths, pathCount, micbiasMv, wcd9395_reg::clampAdcGain(adcGain));
        if (err != Wcd9395Error::Ok) return failAndRollback(io, err);

        // Stage 5: SoundWire TX slave DP1 port mapping & bank switch.
        if (io.streamPort) {
            // Bank selection may have latched before a timeout or a failed
            // readback. Roll back to an empty bank on every attempted enable.
            portStreaming = true;
            if (!io.streamPort(io.ctx, true)) {
                lastPhase = "SoundWire capture port enable failed";
                return failAndRollback(io, Wcd9395Error::PortFailed);
            }
        }

        // Stage 6: Optional LPASS TX decimator mux/gain/pop-free unmute.
        if (io.enableDecimators) {
            decimatorsOn = true;
            if (!io.enableDecimators(io.ctx, wcd9395_reg::clampDecimatorGain(decGain))) {
                lastPhase = "LPASS decimator readback failed";
                return failAndRollback(io, Wcd9395Error::DecimatorFailed);
            }
        }

        online = true;
        ++starts;
        lastPhase = "ADC1/ADC4 and DEC0/DEC1 active";
        return Wcd9395Error::Ok;
    }

    // Reverse-order teardown: decimators -> SoundWire DP1 -> ADCs/mux -> MICBIAS ->
    // TX clocks -> analog bias. Idempotent on double-off and best-effort across bus errors.
    Wcd9395Error powerDown(const Wcd9395Io &io)
    {
        if (!anyActive()) {
            lastPhase = "idle";
            return Wcd9395Error::Ok;
        }
        const Wcd9395Error err = teardownActive(io, false);
        if (err == Wcd9395Error::Ok) lastPhase = "idle";
        return err;
    }

    // Update analog PGA gain (bits [4:0]) on currently active ADC channels without disturbing HPF bits.
    Wcd9395Error updateAdcGain(const Wcd9395Io &io, const CapturePathSpec *paths, size_t pathCount,
                               unsigned adcGain)
    {
        if (!online || !io.read || !io.write || !paths || !pathCount) return Wcd9395Error::Ok;
        const uint8_t gain = wcd9395_reg::clampAdcGain(adcGain);
        for (size_t i = 0; i < pathCount; ++i) {
            const unsigned adc = paths[i].adc;
            if (adc < 1u || adc > 4u) continue;
            if (!(activeAdcMask & uint8_t(1u << (adc - 1u)))) continue;
            if (!updateReg(io, wcd9395_reg::anaTxChReg(adc), wcd9395_reg::kAnaTxChGainMask, gain)) {
                lastPhase = "WCD ADC gain update failed";
                return Wcd9395Error::BusIo;
            }
        }
        return Wcd9395Error::Ok;
    }

private:
    static bool validateConfig(const Wcd9395Io &io, const CapturePathSpec *paths, size_t pathCount)
    {
        if (!io.read || !io.write || !io.delayMs || !paths || pathCount == 0u || pathCount > kMaxPaths) {
            return false;
        }
        uint8_t seenAdc = 0u;
        for (size_t i = 0; i < pathCount; ++i) {
            const CapturePathSpec &p = paths[i];
            if (p.amic < 1u || p.amic > 5u || p.adc < 1u || p.adc > 4u || p.bias < 1u || p.bias > 4u ||
                p.dec >= 8u || wcd9395_reg::amicMuxCode(p.adc, p.amic) == 0u) {
                return false;
            }
            const uint8_t bit = uint8_t(1u << (p.adc - 1u));
            if (seenAdc & bit) return false;
            seenAdc |= bit;
        }
        return true;
    }

    bool readReg(const Wcd9395Io &io, uint16_t reg, uint8_t &val)
    {
        lastReg = reg;
        return io.read && io.read(io.ctx, reg, val);
    }

    bool writeReg(const Wcd9395Io &io, uint16_t reg, uint8_t val)
    {
        lastReg = reg;
        return io.write && io.write(io.ctx, reg, val);
    }

    bool updateReg(const Wcd9395Io &io, uint16_t reg, uint8_t mask, uint8_t value)
    {
        uint8_t cur = 0u;
        if (!readReg(io, reg, cur)) return false;
        const uint8_t next = uint8_t((cur & ~mask) | (value & mask));
        return cur == next || writeReg(io, reg, next);
    }

    bool verifyReg(const Wcd9395Io &io, uint16_t reg, uint8_t mask, uint8_t expected)
    {
        uint8_t actual = 0u;
        if (!readReg(io, reg, actual)) return false;
        if ((actual & mask) != (expected & mask)) {
            lastFailedActual = actual;
            lastFailedExpected = uint8_t(expected & mask);
            return false;
        }
        return true;
    }

    Wcd9395Error probeCodec(const Wcd9395Io &io)
    {
        Wcd9395ProbeInfo info{};
        if (!readReg(io, wcd9395_reg::kDigChipId1, info.chipId1) ||
            !readReg(io, wcd9395_reg::kAnaEarStatus, info.earStatus) ||
            !readReg(io, wcd9395_reg::kDigEfuseVariant, info.efuse) ||
            !readReg(io, wcd9395_reg::kDigSwrTxClkRate, info.txClkRate)) {
            lastPhase = "WCD chip identification failed";
            return Wcd9395Error::ProbeFailed;
        }
        if (info.chipId1 == 0xffu) {
            lastPhase = "WCD chip ID invalid (0xff bus float)";
            return Wcd9395Error::ProbeFailed;
        }
        probeInfo = info;
        probed = true;
        return Wcd9395Error::Ok;
    }

    Wcd9395Error prepareAnalogAndBiasBaseline(const Wcd9395Io &io, unsigned micbiasMv)
    {
        // Release active-low RX+TX digital core reset before touching codec controls.
        if (!writeReg(io, wcd9395_reg::kDigCdcRstCtl, wcd9395_reg::kDigCdcRstRelease)) {
            lastPhase = "WCD digital core reset release failed";
            return Wcd9395Error::BusIo;
        }

        uint8_t bias = 0u;
        if (!readReg(io, wcd9395_reg::kAnaBias, bias)) {
            lastPhase = "WCD analog bias read failed";
            return Wcd9395Error::BusIo;
        }
        if (!codecPrepared || !(bias & wcd9395_reg::kAnaBiasEn)) {
            const uint8_t precharge =
                uint8_t((bias & ~wcd9395_reg::kAnaBiasMask) | wcd9395_reg::kAnaBiasEn |
                        wcd9395_reg::kAnaBiasPrechargeEn);
            if (!writeReg(io, wcd9395_reg::kAnaBias, precharge)) {
                lastPhase = "WCD analog bias precharge write failed";
                return Wcd9395Error::BusIo;
            }
            biasEnabled = true;
            io.delayMs(io.ctx, wcd9395_reg::kBiasPrechargeMs);

            const uint8_t steady =
                uint8_t((bias & ~wcd9395_reg::kAnaBiasMask) | wcd9395_reg::kAnaBiasEn);
            if (!writeReg(io, wcd9395_reg::kAnaBias, steady)) {
                lastPhase = "WCD analog bias steady write failed";
                return Wcd9395Error::BusIo;
            }
            if (!verifyReg(io, wcd9395_reg::kAnaBias, wcd9395_reg::kAnaBiasMask,
                           wcd9395_reg::kAnaBiasEn)) {
                lastPhase = "WCD analog bias verify failed";
                return Wcd9395Error::VerifyFailed;
            }

            if (!updateReg(io, wcd9395_reg::kAnaTxBiasCtl1, 0xffu, wcd9395_reg::kAnaTxBiasCtl1Val) ||
                !updateReg(io, wcd9395_reg::kAnaTxBiasCtl2, wcd9395_reg::kAnaTxBiasCtl2Mask,
                           wcd9395_reg::kAnaTxBiasCtl2Val) ||
                !updateReg(io, wcd9395_reg::kAnaTxBiasTest, 0x01u, 0x00u)) {
                lastPhase = "WCD analog bias trim failed";
                return Wcd9395Error::BusIo;
            }

            const uint8_t vout = wcd9395_reg::micbiasVoutCode(micbiasMv);
            for (unsigned i = 0u; i < 4u; ++i) {
                const uint16_t test1 = uint16_t(wcd9395_reg::kMicbTest1Base + 3u * i);
                const uint16_t micb = wcd9395_reg::anaMicbReg(i + 1u);
                if (!updateReg(io, test1, wcd9395_reg::kMicbTest1Mask, wcd9395_reg::kMicbTest1Mask) ||
                    !updateReg(io, micb, wcd9395_reg::kMicbVoutMask, vout)) {
                    lastPhase = "WCD MICBIAS baseline init failed";
                    return Wcd9395Error::BusIo;
                }
            }
            codecPrepared = true;
        } else {
            biasEnabled = true;
        }
        return Wcd9395Error::Ok;
    }

    Wcd9395Error enableTxClocks(const Wcd9395Io &io)
    {
        if (!updateReg(io, wcd9395_reg::kDigCdcDigClkCtl, wcd9395_reg::kDigTxClkAllMask,
                       wcd9395_reg::kDigTxClkAllMask) ||
            !updateReg(io, wcd9395_reg::kDigCdcAnaClkCtl, wcd9395_reg::kAnaTxClkMask,
                       wcd9395_reg::kAnaTxClkMask) ||
            !updateReg(io, wcd9395_reg::kDigCdcTxBiasClk, wcd9395_reg::kDigCdcTxBiasClkEn,
                       wcd9395_reg::kDigCdcTxBiasClkEn) ||
            !updateReg(io, wcd9395_reg::kDigCdcReqCtl, wcd9395_reg::kDigCdcReqMask,
                       wcd9395_reg::kDigCdcReqEnable)) {
            lastPhase = "WCD TX clock enable failed";
            return Wcd9395Error::BusIo;
        }
        txClocksOn = true;
        for (unsigned i = 0u; i < 4u; ++i) {
            const uint16_t test2 = uint16_t(wcd9395_reg::kMicbTest2Base + 3u * i);
            if (!updateReg(io, test2, wcd9395_reg::kMicbTest2Mask, wcd9395_reg::kMicbTest2Enable)) {
                lastPhase = "WCD MICBIAS pull-current enable failed";
                return Wcd9395Error::BusIo;
            }
        }
        return Wcd9395Error::Ok;
    }

    Wcd9395Error enableCapturePaths(const Wcd9395Io &io, const CapturePathSpec *paths,
                                    size_t pathCount, unsigned micbiasMv, uint8_t gain)
    {
        const uint8_t vout = wcd9395_reg::micbiasVoutCode(micbiasMv);
        for (size_t i = 0; i < pathCount; ++i) {
            const CapturePathSpec &p = paths[i];
            const uint16_t micbReg = wcd9395_reg::anaMicbReg(p.bias);
            const uint16_t muxReg = wcd9395_reg::txAmicMuxReg(p.adc);
            const unsigned muxShift = wcd9395_reg::txAmicMuxShift(p.adc);
            const uint8_t muxMask = uint8_t(0x07u << muxShift);
            const uint8_t muxVal = uint8_t(wcd9395_reg::amicMuxCode(p.adc, p.amic) << muxShift);
            const uint16_t modeReg = wcd9395_reg::txAnaModeReg(p.adc);
            const unsigned modeShift = wcd9395_reg::txAnaModeShift(p.adc);
            const uint8_t modeMask = uint8_t(0x0fu << modeShift);
            const uint8_t modeVal = uint8_t(wcd9395_reg::kTxAnaModeNormal << modeShift);
            const uint16_t hpfReg = wcd9395_reg::anaTxChHpfReg(p.adc);
            const uint8_t hpfBit = wcd9395_reg::anaTxChHpfBit(p.adc);
            const uint16_t gainReg = wcd9395_reg::anaTxChReg(p.adc);
            const uint8_t digClkBit = wcd9395_reg::digTxClkBit(p.adc);
            const uint8_t adcBit = uint8_t(1u << (p.adc - 1u));
            const uint8_t biasBit = uint8_t(1u << (p.bias - 1u));

            // 1. Enable MICBIAS rail mode (0x40 | vout).
            if (!updateReg(io, micbReg, wcd9395_reg::kMicbModeMask | wcd9395_reg::kMicbVoutMask,
                           uint8_t(wcd9395_reg::kMicbModeEnable | vout))) {
                lastPhase = "WCD MICBIAS enable failed";
                return Wcd9395Error::BusIo;
            }
            activeBiasMask |= biasBit;

            // 2. Connect AMIC pin to ADC front-end via 3-bit input mux (0x3127 / 0x3128).
            if (!updateReg(io, muxReg, muxMask, muxVal)) {
                lastPhase = "WCD AMIC mux write failed";
                return Wcd9395Error::BusIo;
            }
            activeMuxMask |= adcBit;

            // 3. Assert HPF fast-settle init, switch ADC into Normal mode (1), confirm digital clock,
            //    release HPF init, and apply PGA gain (bits [4:0]).
            if (!updateReg(io, hpfReg, hpfBit, hpfBit)) {
                lastPhase = "WCD ADC HPF assert failed";
                return Wcd9395Error::BusIo;
            }
            activeAdcMask |= adcBit;
            if (!updateReg(io, modeReg, modeMask, modeVal)) {
                lastPhase = "WCD ADC normal mode write failed";
                return Wcd9395Error::BusIo;
            }

            if (!updateReg(io, wcd9395_reg::kDigCdcDigClkCtl, digClkBit, digClkBit) ||
                !updateReg(io, hpfReg, hpfBit, 0x00u) ||
                !updateReg(io, gainReg, wcd9395_reg::kAnaTxChGainMask, gain)) {
                lastPhase = "WCD ADC gain/clock setup failed";
                return Wcd9395Error::BusIo;
            }

            // 4. Verify AMIC mux, ADC normal mode, and MICBIAS output voltage/mode readbacks.
            if (!verifyReg(io, muxReg, muxMask, muxVal)) {
                lastPhase = "WCD AMIC mux verify failed";
                return Wcd9395Error::VerifyFailed;
            }
            if (!verifyReg(io, modeReg, modeMask, modeVal)) {
                lastPhase = "WCD ADC mode verify failed";
                return Wcd9395Error::VerifyFailed;
            }
            if (!verifyReg(io, gainReg, wcd9395_reg::kAnaTxChGainMask, gain) ||
                !verifyReg(io, wcd9395_reg::kDigCdcDigClkCtl, digClkBit, digClkBit)) {
                lastPhase = "WCD ADC gain or clock verify failed";
                return Wcd9395Error::VerifyFailed;
            }
            if (!verifyReg(io, micbReg, 0xffu, uint8_t(wcd9395_reg::kMicbModeEnable | vout))) {
                lastPhase = "WCD MICBIAS verify failed";
                return Wcd9395Error::VerifyFailed;
            }
        }

        // MICBIAS POST_PMU settling time, followed by active SoundWire TX clock rate (0x3405 = 0x00).
        io.delayMs(io.ctx, wcd9395_reg::kMicbiasSettleMs);
        if (!updateReg(io, wcd9395_reg::kDigSwrTxClkRate, 0xffu, wcd9395_reg::kSwrTxClkRateActive)) {
            lastPhase = "WCD SoundWire TX clock rate write failed";
            return Wcd9395Error::BusIo;
        }
        if (!verifyReg(io, wcd9395_reg::kDigSwrTxClkRate, 0xffu, wcd9395_reg::kSwrTxClkRateActive)) {
            lastPhase = "WCD SoundWire TX clock rate verify failed";
            return Wcd9395Error::VerifyFailed;
        }
        probeInfo.txClkRate = wcd9395_reg::kSwrTxClkRateActive;
        return Wcd9395Error::Ok;
    }

    Wcd9395Error failAndRollback(const Wcd9395Io &io, Wcd9395Error cause)
    {
        const char *const failedPhase = lastPhase;
        const uint16_t failedReg = lastReg;
        const uint8_t failedActual = lastFailedActual;
        const uint8_t failedExpected = lastFailedExpected;
        ++rollbacks;
        (void)teardownActive(io, true);
        lastPhase = failedPhase;
        lastReg = failedReg;
        lastFailedActual = failedActual;
        lastFailedExpected = failedExpected;
        return cause;
    }

    Wcd9395Error teardownActive(const Wcd9395Io &io, bool isRollback)
    {
        Wcd9395Error firstErr = Wcd9395Error::Ok;
        auto noteErr = [&](Wcd9395Error e, const char *phase) {
            if (firstErr == Wcd9395Error::Ok) {
                firstErr = e;
                if (!isRollback) lastPhase = phase;
            }
        };

        // 1. Mute & disable LPASS TX decimators first to prevent pop on teardown.
        if (decimatorsOn) {
            decimatorsOn = false;
            if (io.disableDecimators) io.disableDecimators(io.ctx);
        }

        // 2. Release SoundWire TX data port & switch bank to empty mask.
        if (portStreaming) {
            portStreaming = false;
            if (io.streamPort && !io.streamPort(io.ctx, false)) {
                noteErr(Wcd9395Error::PortFailed, "SoundWire port disable failed");
            }
        }

        // 3. Power down active ADC modes and PGA gains in reverse order (ADC4 -> ADC1).
        if (activeAdcMask) {
            for (unsigned adc = 4u; adc >= 1u; --adc) {
                if (!(activeAdcMask & uint8_t(1u << (adc - 1u)))) continue;
                const uint8_t modeMask = uint8_t(0x0fu << wcd9395_reg::txAnaModeShift(adc));
                if (!updateReg(io, wcd9395_reg::txAnaModeReg(adc), modeMask, wcd9395_reg::kTxAnaModeOff)) {
                    noteErr(Wcd9395Error::BusIo, "WCD ADC mode disable failed");
                }
                if (!updateReg(io, wcd9395_reg::anaTxChHpfReg(adc), wcd9395_reg::anaTxChHpfBit(adc), 0x00u)) {
                    noteErr(Wcd9395Error::BusIo, "WCD ADC HPF clear failed");
                }
                if (!updateReg(io, wcd9395_reg::anaTxChReg(adc), wcd9395_reg::kAnaTxChGainMask, 0x00u)) {
                    noteErr(Wcd9395Error::BusIo, "WCD ADC gain clear failed");
                }
            }
            activeAdcMask = 0u;
        }

        // 4. Disconnect AMIC input muxes in reverse order (ADC4 -> ADC1).
        if (activeMuxMask) {
            for (unsigned adc = 4u; adc >= 1u; --adc) {
                if (!(activeMuxMask & uint8_t(1u << (adc - 1u)))) continue;
                const uint8_t muxMask = uint8_t(0x07u << wcd9395_reg::txAmicMuxShift(adc));
                if (!updateReg(io, wcd9395_reg::txAmicMuxReg(adc), muxMask, 0x00u)) {
                    noteErr(Wcd9395Error::BusIo, "WCD AMIC mux clear failed");
                }
            }
            activeMuxMask = 0u;
        }

        // 5. Power down active MICBIAS outputs in reverse order (MICBIAS4 -> MICBIAS1).
        if (activeBiasMask) {
            for (unsigned bias = 4u; bias >= 1u; --bias) {
                if (!(activeBiasMask & uint8_t(1u << (bias - 1u)))) continue;
                if (!updateReg(io, wcd9395_reg::anaMicbReg(bias), wcd9395_reg::kMicbModeMask,
                               wcd9395_reg::kMicbModeDisable)) {
                    noteErr(Wcd9395Error::BusIo, "WCD MICBIAS disable failed");
                }
            }
            activeBiasMask = 0u;
            if (io.delayMs) io.delayMs(io.ctx, wcd9395_reg::kMicbiasOffMs);
        }

        // 6. Gate digital TX clocks, analog TX clocks, and TX bias clock.
        if (txClocksOn) {
            if (!updateReg(io, wcd9395_reg::kDigCdcDigClkCtl, wcd9395_reg::kDigTxClkAllMask, 0x00u)) {
                noteErr(Wcd9395Error::BusIo, "WCD TX digital clock disable failed");
            }
            if (!updateReg(io, wcd9395_reg::kDigCdcAnaClkCtl, wcd9395_reg::kAnaTxClkMask, 0x00u)) {
                noteErr(Wcd9395Error::BusIo, "WCD TX analog clock disable failed");
            }
            if (!updateReg(io, wcd9395_reg::kDigCdcTxBiasClk, wcd9395_reg::kDigCdcTxBiasClkEn, 0x00u)) {
                noteErr(Wcd9395Error::BusIo, "WCD TX bias clock disable failed");
            }
            if (!verifyReg(io, wcd9395_reg::kDigCdcAnaClkCtl, wcd9395_reg::kAnaTxClkMask, 0x00u)) {
                noteErr(Wcd9395Error::VerifyFailed, "WCD TX analog clock disable verify failed");
            }
            txClocksOn = false;
        }

        // 7. Power down master analog bias.
        if (biasEnabled) {
            if (!updateReg(io, wcd9395_reg::kAnaBias, wcd9395_reg::kAnaBiasMask, 0x00u)) {
                noteErr(Wcd9395Error::BusIo, "WCD analog bias disable failed");
            }
            biasEnabled = false;
            codecPrepared = false;
        }

        if (online) {
            online = false;
            if (!isRollback) ++stops;
        }
        return firstErr;
    }
};

} // namespace muyucapture
