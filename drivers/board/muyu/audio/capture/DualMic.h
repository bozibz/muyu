// SPDX-License-Identifier: BSD-2-Clause-Patent
// Muyu connects two analogue inputs to non-adjacent DP1 slots. LPASS packs
// those slots into adjacent DEC0/DEC1 PCM channels. Never use one mask for both.
#pragma once
#include "MuyuMicBoard.h"
#include "Wcd9395CaptureSeq.h"

namespace muyucapture {
namespace dualmic {
namespace board = muyu::micboard;

constexpr unsigned kBoth = 3u;
constexpr unsigned kCount = sizeof(board::paths) / sizeof(*board::paths);
constexpr unsigned kSupplies = sizeof(board::supply_names) / sizeof(*board::supply_names);
static_assert(kCount == 2u && board::channels == kCount, "AudioReach / CoreAudio require two slots");
static_assert(kSupplies > 0u && kSupplies < 32u);
static_assert(board::paths[0].dec == 0 && board::paths[1].dec == 1, "PCM order must match DEC0/DEC1");
static_assert(board::paths[0].amic != board::paths[1].amic && board::paths[0].bias != board::paths[1].bias &&
              board::paths[0].adc != board::paths[1].adc, "dual-mic isolation requires independent analogue paths");

constexpr unsigned adcMask(unsigned channels)
{
    unsigned mask = 0;
    for (const auto &p : board::paths)
        if (channels & (1u << p.dec)) mask |= 1u << (p.adc - 1u);
    return mask;
}

constexpr unsigned kSlotMask = adcMask(kBoth);
static_assert(kSlotMask == 0x09u && board::tx_port_mapping[0] == 2u, "WCD9395 DP1 must feed DIN2 slots 0/3");

static_assert(board::paths[0].amic == 1 && board::paths[1].amic == 5, "check isolation labels against board wiring");

// Do not infer a silent reference channel from the requested mask. Confirm that
// the unused analogue input is physically disconnected before accepting data.
template <class Bus>
bool unusedPathsOff(unsigned channels, Bus &bus)
{
    using namespace wcd9395_reg;
    for (const auto &p : board::paths) {
        if (channels & (1u << p.dec)) continue;
        if (!bus.verify(txAmicMuxReg(p.adc), 7u << txAmicMuxShift(p.adc), 0u) ||
            !bus.verify(txAnaModeReg(p.adc), 15u << txAnaModeShift(p.adc), 0u) ||
            !bus.verify(anaMicbReg(p.bias), kMicbModeMask, kMicbModeDisable)) return false;
    }
    return true;
}

// A reset between diagnostic opens need not leave the unused crossbar and
// bias fields at zero. Program only the unselected board path before enabling
// the selected ADC. Keep DP1, both CDC clocks and DEC0/1 unchanged.
template <class Bus>
bool parkUnused(unsigned channels, Bus &bus)
{
    using namespace wcd9395_reg;
    if (channels == kBoth) return true;
    if (channels != 1u && channels != 2u) return false;
    for (const auto &p : board::paths) {
        if (channels & (1u << p.dec)) continue;
        if (!bus.update(txAnaModeReg(p.adc), 15u << txAnaModeShift(p.adc), kTxAnaModeOff) ||
            !bus.update(txAmicMuxReg(p.adc), 7u << txAmicMuxShift(p.adc), 0u) ||
            !bus.update(anaMicbReg(p.bias), kMicbModeMask, kMicbModeDisable)) return false;
    }
    return unusedPathsOff(channels, bus);
}

// A failed disable does not release ownership. Retry only the outstanding
// votes, in reverse order. These AP votes survive a DSP transport reconnect.
struct Supplies {
    unsigned held = 0;

    template <class Disable>
    int release(Disable disable)
    {
        int first = 0;
        for (unsigned i = kSupplies; i > 0; --i) {
            const unsigned bit = 1u << (i - 1u);
            if (!(held & bit)) continue;
            const int rc = disable(board::supply_names[i - 1u]);
            if (!rc) held &= ~bit;
            else if (!first) first = rc;
        }
        return first;
    }

    template <class Enable, class Disable>
    int acquire(Enable enable, Disable disable)
    {
        if (held) {
            const int rc = release(disable);
            if (rc) return rc;
        }
        for (unsigned i = 0; i < kSupplies; ++i) {
            const int rc = enable(board::supply_names[i], board::supply_mv[i]);
            if (rc) {
                (void)release(disable);
                return rc;
            }
            held |= 1u << i;
        }
        return 0;
    }
};
} // namespace dualmic
} // namespace muyucapture
