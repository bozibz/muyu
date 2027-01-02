// SPDX-License-Identifier: BSD-2-Clause-Patent
// Cliffs CAM_CC leaf clocks for the rear ID transaction. No PLL, reset,
// rail, pin or domain writes. All offsets are relative to kCamCcPa.
#pragma once
#include "MuyuCameraCore.h"

namespace muyu_cam {

enum class RearParent : uint8_t { Pll0Even, Pll2 };
struct RearClockPlan {
    RearParent parent;
    uint32_t parentHz, cmd, branch;
    uint8_t selector, hid, m, n;
    constexpr uint32_t hz() const
    {
        return uint32_t(uint64_t(parentHz) * 2 * (n ? m : 1) / ((hid + 1) * (n ? n : 1)));
    }
    constexpr uint32_t cfg() const
    {
        // Both RCG2 instances have HW_CLK_CTRL_MODE in camcc-cliffs.ko.
        return (1u << 20) | (n ? 2u << 12 : 0u) | (uint32_t(selector) << 8) | hid;
    }
};

// Board module frequency tables, src -> parent_map selector, M/N width 8.
inline constexpr RearClockPlan kCci0Leaf{RearParent::Pll0Even, 600000000, 0x131cc, 0x131e4, 2, 31, 0, 0};
inline constexpr RearClockPlan kMclk0Leaf{RearParent::Pll2, 960000000, 0x15000, 0x15018, 5, 1, 1, 50};
// vdd_corner entries for PLL0 at 1.2 GHz and PLL2 at 960 MHz. The two
// leaf sources themselves need 0x38. Preserve the higher O81 display floor.
inline constexpr uint32_t kRearMxcMinVlvl = 0xc0;
inline constexpr uint32_t kRearMxMinVlvl = 0x80;
inline constexpr uint32_t kRearMmcxFloorVlvl = kDefaultMmcxFloorVlvl;
static_assert(kCci0Leaf.hz() == kRearCciSourceHz && kMclk0Leaf.hz() == kRearSensorRoute.mclkHz);
static_assert(kCci0Leaf.branch < kCamCcSize && kMclk0Leaf.branch < kCamCcSize);
static_assert(kRearCciBranchClk == 31 && kRearCciSourceClk == 32 && kRearSensorRoute.mclkCamccClkId == 105);

struct RearClockGrant {
    // The board owner holds exclusive access, GCC camera AHB, NoC and
    // the two locked parents until release. These are measured parent
    // output rates and *confirmed* rail levels, never requested setpoints.
    bool exclusive = false;
    uint32_t pll0EvenHz = 0, pll2Hz = 0;
    uint32_t mxc = 0, mx = 0, mmcx = 0;
};

class RearCamcc {
public:
    using Grant = bool (*)(void *, RearClockGrant &);
    RearCamcc(const GdscOps &io, Grant grant) : io_(io), grant_(grant) {}
    RearCamcc(const RearCamcc &) = delete;
    RearCamcc &operator=(const RearCamcc &) = delete;

    bool retained() const { return cci_.owned || mclk_.owned; }
    bool valid() const { return grant_ && io_.rd32 && io_.wr32 && io_.udelay; }
    bool busLive() const
    {
        return cci_.running && mclk_.running && ready() && live(kCci0Leaf) && live(kMclk0Leaf);
    }
    bool enableCci() { return !retained() && start(kCci0Leaf, cci_); }
    bool setMclk(uint32_t hz)
    {
        if (!hz) return stop(kMclk0Leaf, mclk_);
        return hz == kMclk0Leaf.hz() && cci_.running && !mclk_.owned && start(kMclk0Leaf, mclk_);
    }
    bool releaseCci() { return !mclk_.owned && stop(kCci0Leaf, cci_); }

private:
    static constexpr uint32_t kUpdate = 1, kForce = 2, kOff = 1u << 31;
    static constexpr uint32_t kCfgMask = 0x10371f, kEnable = 1, kReset = 4;
    struct Saved {
        uint32_t cfg = 0, m = 0, n = 0, d = 0;
        bool owned = false, running = false;
    };

    uint32_t read(uint32_t off) const { return io_.rd32(io_.ctx, off); }
    bool live(const RearClockPlan &p) const
    {
        return (read(p.branch) & (kEnable | kReset | kOff)) == kEnable &&
               !(read(p.cmd) & (kUpdate | kForce | kOff)) && (read(p.cmd + 4) & kCfgMask) == p.cfg();
    }
    bool ready() const
    {
        RearClockGrant g{};
        if (!valid() || !grant_(io_.ctx, g) || !g.exclusive ||
            g.pll0EvenHz != kCci0Leaf.parentHz || g.pll2Hz != kMclk0Leaf.parentHz ||
            g.mxc < kRearMxcMinVlvl || g.mx < kRearMxMinVlvl || g.mmcx < kRearMmcxFloorVlvl ||
            g.mxc > 0x1a0 || g.mx > 0x1a0 || g.mmcx > 0x1a0) return false;
        const uint32_t power = read(kGdscTitanTopOff);
        const uint32_t ack = read(kGdscTitanTopOff + kGdscCfgOff);
        return (power & (kGdscrPowerOnBit | kGdscrHwControlBit | kGdscrSwCollapseBit)) == kGdscrPowerOnBit &&
               (ack & (kGdscCfgPwrUpAck | kGdscCfgPwrDownAck)) == kGdscCfgPwrUpAck;
    }
    bool poll(uint32_t off, uint32_t mask, uint32_t want) const
    {
        for (unsigned us = 0;; ++us) {
            const uint32_t value = read(off);
            if (value == UINT32_MAX) return false;
            if ((value & mask) == want) return true;
            if (us == 500) return false;
            io_.udelay(io_.ctx, 1);
        }
    }
    bool setField(uint32_t off, uint32_t mask, uint32_t bits) const
    {
        const uint32_t old = read(off);
        if (old == UINT32_MAX) return false;
        const uint32_t next = (old & ~mask) | (bits & mask);
        if (old != next) io_.wr32(io_.ctx, off, next);
        const uint32_t seen = read(off);
        return seen != UINT32_MAX && (seen & mask) == (next & mask);
    }
    bool configure(const RearClockPlan &p, const Saved &s, bool restore) const
    {
        // clk_rcg2 uses M, ~(N-M), ~D. For 1/50 the clamped D is N.
        if (p.n && (!setField(p.cmd + 8, 0xff, restore ? s.m : p.m) ||
                    !setField(p.cmd + 12, 0xff, restore ? s.n : ~(p.n - p.m)) ||
                    !setField(p.cmd + 16, 0xff, restore ? s.d : ~p.n))) return false;
        if (!setField(p.cmd + 4, kCfgMask, restore ? s.cfg : p.cfg())) return false;
        const uint32_t cmd = read(p.cmd);
        if (cmd & (kForce | kUpdate)) return false;
        io_.wr32(io_.ctx, p.cmd, cmd | kUpdate);
        return poll(p.cmd, kUpdate | kForce, 0);
    }
    bool start(const RearClockPlan &p, Saved &s)
    {
        if (!ready()) return false;
        // No takeover of a running, forced, resetting or transitioning leaf.
        if ((read(p.branch) & (kEnable | kReset | kOff)) != kOff ||
            (read(p.cmd) & (kUpdate | kForce | kOff)) != kOff) return false;
        s.cfg = read(p.cmd + 4);
        if (s.cfg == UINT32_MAX) return false;
        if (p.n) {
            s.m = read(p.cmd + 8);
            s.n = read(p.cmd + 12);
            s.d = read(p.cmd + 16);
            if (s.m == UINT32_MAX || s.n == UINT32_MAX || s.d == UINT32_MAX) return false;
        }
        s.owned = true; // includes partially applied writes
        if (!configure(p, s, false) || !setField(p.branch, kEnable, kEnable) ||
            !poll(p.branch, kEnable | kReset | kOff, kEnable) ||
            !poll(p.cmd, kUpdate | kForce | kOff, 0)) return false;
        s.running = true;
        return true;
    }
    bool stop(const RearClockPlan &p, Saved &s)
    {
        if (!s.owned) return true;
        if (!ready() || (read(p.branch) & kReset) || !setField(p.branch, kEnable, 0)) return false;
        s.running = false;
        if (!poll(p.branch, kEnable | kReset | kOff, kOff) ||
            !poll(p.cmd, kUpdate | kForce | kOff, kOff) || !configure(p, s, true)) return false;
        s = {};
        return true;
    }
    GdscOps io_;
    Grant grant_;
    Saved cci_{}, mclk_{};
};

} // namespace muyu_cam
