// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only host model. The stock alternatives describe mixer controls;
// they are not hardware programming sequences or selectable driver modes.
#pragma once
#ifdef KERNEL
#error "MicRouteMuyu is an offline comparison model only"
#endif

#include <initializer_list>
#include "MuyuMicBoard.h"
#include "Wcd9395CaptureSeq.h"
#include "output/ErhaiAudioFrontend.h"
#include "output/AudioTiming.h"
#include "reach/AudioSequence.h"

namespace muyucapture::audit {
namespace board = muyu::micboard;

enum class Macro { tx, va };
struct Lane {
    unsigned amic, adc, bias, dec;
    unsigned din, channelBit, selector; // physical master DIN, channel mask, enum (ZERO is 0)
};
struct Layout {
    Macro macro;
    unsigned count;
    Lane lanes[4];
};

constexpr unsigned bit(unsigned index) { return index < 32 ? 1u << index : 0; }

// SoundWire::stream and dataBank use the first mapped DIN and set one
// bit per ADC. CaptureHardware::enableDecimators selects p.adc at +0x100.
// The independent XML/ELF checker cross-checks this description.
constexpr Layout current()
{
    constexpr unsigned n = sizeof(board::paths) / sizeof(board::paths[0]);
    static_assert(n > 0 && n <= 4 && n == board::channels);
    Layout layout{Macro::tx, n, {}};
    for (unsigned i = 0; i < n; ++i) {
        const auto &p = board::paths[i];
        layout.lanes[i] = {p.amic, p.adc, p.bias, p.dec, board::tx_port_mapping[0],
                           bit(p.adc - 1), p.adc};
    }
    return layout;
}

// Rows follow the stock mixer path declaration order. Neither DEC order
// nor HAL left/right order can be inferred from this ordering.
constexpr Layout handset{Macro::tx, 2, {{1,1,1,2,3,1,5}, {5,3,4,5,4,1,9}}};
constexpr Layout voiceAssist{Macro::va, 2, {{1,1,1,0,3,1,5}, {5,4,4,1,4,2,10}}};
constexpr Layout voip{Macro::tx, 3, {{5,4,4,2,4,2,10}, {1,1,1,3,3,1,5}, {3,2,3,4,3,2,6}}};
constexpr Layout dualAdc{Macro::tx, 4, {{5,1,4,0,3,1,5}, {5,2,4,1,3,2,6},
                                      {1,3,1,5,4,1,9}, {1,4,1,3,4,2,10}}};

struct Summary {
    uint32_t microphones = 0, adcs = 0, decimators = 0;
    uint32_t ports[3]{}; // DIN 2..4
    bool valid = false;
};

constexpr Summary inspect(const Layout &r)
{
    Summary out{};
    if (!r.count || r.count > 4) return {};
    for (unsigned i = 0; i < r.count; ++i) {
        const auto &p = r.lanes[i];
        if (p.amic < 1 || p.amic > 5 || p.adc < 1 || p.adc > 4 || p.dec >= 8 ||
            p.din < 2 || p.din > 4 || !p.selector || p.selector > 12 ||
            !wcd9395_reg::amicMuxCode(p.adc, p.amic)) return {};
        // FDT qcom,audio-routing pairs AMIC1/2/3/4/5 with bias 1/2/3/3/4.
        if (p.bias != (p.amic <= 3 ? p.amic : p.amic - 1)) return {};
        const auto smic = p.selector - 1;
        if (p.din != 2 + smic / 4 || p.channelBit != bit(smic % 4)) return {};
        if ((out.adcs & bit(p.adc-1)) || (out.decimators & bit(p.dec)) ||
            (out.ports[p.din-2] & p.channelBit)) return {};
        out.microphones |= bit(p.amic-1); // repeated analog sources are legal in dual-ADC mode
        out.adcs |= bit(p.adc-1);
        out.decimators |= bit(p.dec);
        out.ports[p.din-2] |= p.channelBit;
    }
    out.valid = true;
    return out;
}

// A matched channel count alone cannot demonstrate matching microphones,
// ADC assignments, digital order, macro or transfer format.
inline bool matchesCurrent(const Layout &r, const ArMicPlan &plan)
{
    const auto info = inspect(r);
    const auto expected = current();
    if (!info.valid || r.macro != Macro::tx || r.count != expected.count ||
        r.count != erhai_frontend::inputChannels || plan.channel_mask != info.decimators) return false;
    for (const auto f : {plan.device, plan.stream}) {
        if (f.rate != PIANO_AUDIO_RATE || f.bits != 16 || f.channels != r.count) return false;
    }
    for (unsigned i = 0; i < r.count; ++i) {
        const auto &a = r.lanes[i], &b = expected.lanes[i];
        if (a.amic != b.amic || a.adc != b.adc || a.bias != b.bias || a.dec != b.dec ||
            a.din != b.din || a.channelBit != b.channelBit || a.selector != b.selector) return false;
    }
    return true;
}
} // namespace muyucapture::audit
