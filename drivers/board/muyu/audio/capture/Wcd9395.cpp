// SPDX-License-Identifier: GPL-2.0-only
// Capture path programming for WCD9395 over SoundWire slave register pages.
#include "Wcd9395.h"
#include "MuyuMicBoard.h"

namespace muyucapture {
namespace {

static_assert(muyu::micboard::micbias_mv >= 1000u && muyu::micboard::micbias_mv <= 4150u, "WCD9395 micbias out of range");
static_assert(muyu::micboard::adc_gain <= 31u, "WCD9395 ADC gain out of range");
constexpr bool validCapturePaths()
{
    for (auto p : muyu::micboard::paths) {
        if (p.adc < 1u || p.adc > 4u || p.bias < 1u || p.bias > 4u || p.amic >= 6u) return false;
        if (p.adc >= 3u && p.amic == 2u) return false;
    }
    return true;
}
static_assert(validCapturePaths(), "Invalid WCD9395 capture path index");

constexpr unsigned kAnaBias = 0x3001, kAnaClock = 0x3408, kDigitalClock = 0x3409, kTxBiasClock = 0x3417;
constexpr unsigned kReq = 0x3457, kSwrRate = 0x3405;
constexpr unsigned kBiasControl[] = {0x3022, 0x3023, 0x3025, 0x3026};
constexpr unsigned kGainRegister[] = {0x300e, 0x300f, 0x3010, 0x3011};

struct Channel {
    unsigned mux, muxShift, mode, modeShift, init, initBit;
    // ADC3/ADC4 mux encoding omits AMIC2.
    uint8_t select[6];
};

constexpr Channel kChannels[] = {
    {0x3127, 0, 0x3410, 0, 0x300f, 6, {0, 1, 2, 3, 4, 5}},
    {0x3127, 3, 0x3410, 4, 0x300f, 5, {0, 1, 2, 3, 4, 5}},
    {0x3128, 0, 0x3411, 0, 0x3011, 6, {0, 1, 0, 2, 3, 4}},
    {0x3128, 3, 0x3411, 4, 0x3011, 5, {0, 1, 0, 2, 3, 4}},
};

} // namespace

bool prepareWcd(SoundWire &bus)
{
    if (!bus.update(kAnaBias, 0xc0u, 0xc0u)) return false;
    IOSleep(10); // WCD9395 analog bias precharge
    if (!bus.update(kAnaBias, 0x40u, 0u) || !bus.update(0x31e1u, 0xffu, 0x14u) ||
        !bus.update(0x31dfu, 0x1fu, 8u) || !bus.update(0x308fu, 1u, 0u))
        return false;
    const unsigned micbiasCode = (muyu::micboard::micbias_mv - 1000u) / 50u;
    for (unsigned i = 0; i < 4u; ++i) {
        const unsigned test1 = 0x306bu + 3u * i;
        if (!bus.update(test1, 0xe0u, 0xe0u) || !bus.update(kBiasControl[i], 0x3fu, micbiasCode)) return false;
    }
    return true;
}

bool setWcdCapture(SoundWire &bus, bool enable, unsigned adcGain)
{
    bool ok = true;
    if (enable) {
        if (!bus.update(kDigitalClock, 0xf0u, 0xf0u) || !bus.update(kAnaClock, 0x18u, 0x18u) ||
            !bus.update(kTxBiasClock, 1u, 1u) || !bus.update(kReq, 3u, 2u))
            return false;
        for (unsigned i = 0; i < 4u; ++i) {
            if (!bus.update(0x306cu + 3u * i, 7u, 1u)) return false;
        }
    }
    const unsigned gain = adcGain <= 31u ? adcGain : muyu::micboard::adc_gain;
    const unsigned micbiasCode = (muyu::micboard::micbias_mv - 1000u) / 50u;
    for (auto path : muyu::micboard::paths) {
        const unsigned n = path.adc - 1u;
        const Channel &c = kChannels[n];
        const unsigned muxMask = 7u << c.muxShift, modeMask = 15u << c.modeShift;
        const unsigned clock = 1u << (n + 4u);
        if (enable) {
            if (!bus.update(kBiasControl[path.bias - 1u], 0xc0u, 0x40u) ||
                !bus.update(c.mux, muxMask, unsigned(c.select[path.amic]) << c.muxShift) ||
                !bus.update(c.init, 1u << c.initBit, 1u << c.initBit) ||
                !bus.update(c.mode, modeMask, 1u << c.modeShift) ||
                !bus.update(kDigitalClock, clock, clock) ||
                !bus.update(c.init, 1u << c.initBit, 0u) ||
                !bus.update(kGainRegister[n], 31u, gain))
                return false;
            if (!bus.verify(c.mux, muxMask, unsigned(c.select[path.amic]) << c.muxShift) ||
                !bus.verify(c.mode, modeMask, 1u << c.modeShift) ||
                !bus.verify(kBiasControl[path.bias - 1u], 0xffu, 0x40u | micbiasCode))
                return false;
        } else {
            ok = bus.update(c.mode, modeMask, 0u) && ok;
            ok = bus.update(c.mux, muxMask, 0u) && ok;
            ok = bus.update(kBiasControl[path.bias - 1u], 0xc0u, 0u) && ok;
        }
    }
    if (enable) {
        IODelay(1000); // MICBIAS POST_PMU settling time
        return bus.update(kSwrRate, 0xffu, 0u) && bus.verify(kSwrRate, 0xffu, 0u);
    }
    ok = bus.update(kDigitalClock, 0xf0u, 0u) && ok;
    ok = bus.update(kAnaClock, 0x18u, 0u) && ok;
    ok = bus.update(kTxBiasClock, 1u, 0u) && ok;
    return bus.verify(kAnaClock, 0x18u, 0u) && ok;
}

} // namespace muyucapture
