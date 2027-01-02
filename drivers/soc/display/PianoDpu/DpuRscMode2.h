// SPDX-License-Identifier: BSD-2-Clause-Patent
// muyu OS4.0.4.0, SDE rev 5 / RSC 3.2.0, single cold-suspend owner.
// Register evidence and locally extracted program described in docs/muyu-sleep-wake.md.
#pragma once
#include "DpuRscProbe.h"

namespace pianodpu {
namespace rscmode2 {

constexpr uint32_t kDown = 1u << 12;
constexpr uint32_t kBusy = 0x404, kPc = 0x408, kModes = 0xc20;
constexpr uint32_t kCtrl = 0, kOverride = 4, kPower = 0x24, kCtrl2 = 0x40;
constexpr uint64_t kGdsc = kDispCc + kCcMdssGdsc;
constexpr uint32_t kTickNs = 52, kFrameNs = 1000000000u / 60u;
constexpr uint32_t kWake = (kFrameNs - kFrameNs * 2u / 100u - (kFrameNs / 505u) * 35u) / kTickNs;
constexpr uint32_t kSlot = (650000u + 100u) / kTickNs;
struct Setting { uint32_t off, value; };

// SOFT_WAKEUP_TIME_HI returns the upper 24 bits of a 56-bit time on this
// controller. Preserve the stock write value. Reject all other readbacks.
constexpr uint32_t readback(Setting s) { return s.off == 0xc08 ? 0x00ffffffu : s.value; }

// No stores to PDC, TCS, IRQ status or the sequencer's status registers.
constexpr Setting kSettings[] = {
    {0x4bc, 0x34}, {0x4c0, 0x3c}, {0xc14, 0},
    {0xc30, 0}, {0xc4c, 0xc}, {0xc68, 0x18},
    {0xc04, ~0u}, {0xc08, ~0u}, {0xc0c, 0xefffffff},
    {0x1000, 0}, {0x1004, kSlot}, {0x1008, 1000000000u / kTickNs}, {0x100c, ~0u},
    {0x1080, 0}, {0x1100, 1}, {0x110c, 1}, {0x1180, 2}, {0x118c, 2},
    {0xc18, 0}, {0xc00, 1}, {0xc1c, 0x01000010},
    {0xc34, 0xc0000001}, {0xc38, 1}, {0xc40, 20},
    {0xc50, 0xc0000001}, {0xc54, 2}, {0xc5c, 20},
    {0xc6c, 0xc0000001}, {0xc70, 0}, {0xc78, 20},
};
constexpr Setting kWrapperSettings[] = {{8, kWake}, {0xc, kSlot}, {kOverride, 0x100}, {0x44, 64}};
constexpr Setting kTimers[] = {
    {0x1fe0, ~0u}, {0x1ff0, ~0u}, {0x1040, 1}, {0x1044, 1},
    {0x2020, ~0u}, {0x2024, ~0u}, {0x3020, ~0u}, {0x3024, ~0u},
    {0x202c, 1}, {0x302c, 1},
};

inline bool drvAllowed(uint32_t off)
{
  if (off == kModes) return true;
  if (!(off & 3u) && off - rscprobe::kProgramStart < 4u * rscprobe::kProgramWords) return true;
  for (auto s : kSettings) if (off == s.off) return true;
  return false;
}
inline bool wrapAllowed(uint32_t off)
{
  if (off == kCtrl || off == kCtrl2) return true;
  for (auto s : kWrapperSettings) if (off == s.off) return true;
  for (auto s : kTimers) if (off == s.off) return true;
  return false;
}

struct Session {
  bool armed = false, triggered = false, entered = false, configured = false;
  unsigned entries = 0, exits = 0, errors = 0;
  uint32_t pc = 0, busy = 0, mode = 0, down = 0, up = 0;
  uint32_t gdsc = 0, cfg = 0, control = 0, override2 = 0;
  uint32_t mismatch = 0, actual = 0, expected = 0, rejected = 0;
  const char *reason = "ready";

  bool fail(const char *why)
  {
    ++errors;
    reason = why;
    return false;
  }

  bool check(uint32_t off, uint32_t value, uint32_t want)
  {
    if (value == want) return true;
    mismatch = off;
    actual = value;
    expected = want;
    return false;
  }

  template <class Io> bool clocks(Io &io)
  {
    const uint32_t gcc = io.rd(kGcc + kGccDispAhb);
    if (!branchOn(gcc) && !branchHwGated(gcc)) return false;
    const uint32_t branches[] = {rscprobe::kAhb, rscprobe::kVsync};
    for (auto off : branches) {
      const uint32_t clk = io.rd(kDispCc + off);
      if (!(clk & kCbcrEnable) || (!branchOn(clk) && !branchHwGated(clk))) return false;
    }
    return true;
  }

  template <class Io> bool accessible(Io &io)
  {
    return clocks(io) && io.drv(0) == 0x30200 && io.drv(0xc) == 0x80000002;
  }

  template <class Io> bool idle(Io &io)
  {
    if (!clocks(io) || io.wrap(kPower) != 0 || !accessible(io)) return false;
    const uint32_t cfg = io.rd(kDispCc + cold::kCcMdssGdscCfg);
    if ((cfg & (cold::kGdscCfgDown | cold::kGdscCfgUp)) != cold::kGdscCfgUp ||
        (io.rd(kGdsc) & (cold::kGdscHwCtrl | cold::kGdscCollapse))) return false;
    if (io.drv(kBusy) || io.drv(kModes) != 1 || io.drv(0xc14) ||
        io.drv(0x20) != 0x4520 || io.drv(0x24) != 0x4510 ||
        io.drv(0x28) != 0x4514 || io.drv(0x2c) != 1) return false;
    // Refuse to borrow a display RSC used for bandwidth or voltage commands.
    if (io.drv(0x1c20) || io.drv(0x1c2c) || io.drv(0x1d70) || io.drv(0x1d7c)) return false;
    return io.wrap(kPower) == 0 && io.wrap(kCtrl) == 0 && io.wrap(kOverride) == 0x120 &&
           io.wrap(kCtrl2) == 0xc && io.wrap(0x1040) == 0 && io.wrap(0x1044) == 0;
  }

  template <class Io> bool wait(Io &io, bool asleep)
  {
    uint32_t &v = asleep ? down : up;
    for (unsigned n = 0; n < 500u; ++n) {
      v = io.wrap(kPower);
      if (v == ~0u) return false;
      if (bool(v & kDown) == asleep && (asleep || (accessible(io) && io.drv(kBusy) == 0))) return true;
      io.delayUs(50);
    }
    return false;
  }

  template <class Io> bool enter(Io &io, const uint32_t (&words)[rscprobe::kProgramWords])
  {
    if (armed || errors || !idle(io)) return fail("precondition");
    bool blank = true, match = configured;
    for (unsigned i = 0; i < rscprobe::kProgramWords; ++i) {
      const auto value = io.drv(rscprobe::kProgramStart + 4u * i);
      blank &= value == 0;
      match &= value == words[i];
    }
    if (!blank && !match) return fail("foreign-program");
    if (blank && (io.drv(0x4bc) || io.drv(0x4c0) || io.drv(0xc4c) || io.drv(0xc68)))
      return fail("foreign-solver");
    if (match) {
      for (auto s : kSettings)
        if (!check(s.off, io.drv(s.off), readback(s))) return fail("solver-changed");
    }
    if (io.drv(kBusy)) return fail("busy");
    armed = true;
    // The display wrapper alone owns these two local timer frames.
    for (auto s : kTimers) if (!io.putWrap(s.off, s.value)) return fail("timer");
    for (auto s : kWrapperSettings) {
      if (!io.putWrap(s.off, s.value)) return fail("wrapper-write");
      const uint32_t got = io.wrap(s.off);
      // The boot value is 0x120. OS4 writes bit 8 and its clock-state
      // read/modify/write leaves bit 5 alone. On muyu bit 5 stayed high.
      if (s.off == kOverride && got == (s.value | 0x20u)) continue;
      if (!check(0x10000 + s.off, got, s.value)) return fail("wrapper");
    }
    if (blank) {
      if (io.drv(kBusy) || io.drv(kModes) != 1) return fail("lost-idle");
      for (unsigned i = 0; i < rscprobe::kProgramWords; ++i) {
        const uint32_t off = rscprobe::kProgramStart + 4u * i;
        if (!io.putDrv(off, words[i]) || !check(off, io.drv(off), words[i])) return fail("program");
      }
      static_assert(sizeof kSettings / sizeof kSettings[0] <= 32, "solver diagnostics");
      for (auto s : kSettings)
        if (!io.putDrv(s.off, s.value)) return fail("solver-write");
      for (unsigned i = 0; i < sizeof kSettings / sizeof kSettings[0]; ++i) {
        const auto s = kSettings[i];
        if (!check(s.off, io.drv(s.off), readback(s))) rejected |= 1u << i;
      }
      if (rejected) return fail("solver");
      configured = true;
    }
    // On rev >= 3 the stock client converts VID (3) to CLK (1) before
    // requesting IDLE. The CLK setup masks the lower three CTRL2 bits,
    // disables the override and restores bit 8 without clearing bit 5.
    const uint32_t initial = io.wrap(kOverride);
    if ((initial & ~0x20u) != 0x100 || io.wrap(kCtrl2) != 0xc ||
        !io.putWrap(kCtrl2, 8) || !check(0x10040, io.wrap(kCtrl2), 8) ||
        !io.putWrap(kOverride, initial & ~0x101u)) return fail("clock-config");
    const uint32_t clean = io.wrap(kOverride);
    if ((clean & ~0x20u) != 0 || !io.putWrap(kOverride, clean | 0x100u) ||
        !check(0x10004, io.wrap(kOverride), initial)) return fail("clock-override");
    const uint32_t g = io.rd(kGdsc);
    if ((g & 3u) || io.drv(kBusy) || io.wrap(kPower) != 0 ||
        !io.setGdsc(g | cold::kGdscHwCtrl)) return fail("handoff");
    io.delayUs(1);
    if ((io.rd(kGdsc) & 3u) != cold::kGdscHwCtrl ||
        !io.putDrv(kModes, 7) || io.drv(kModes) != 7) return fail("hw-control");
    triggered = true;
    // The video interfaces have stopped. Generate one busy-to-idle edge.
    if (!io.putWrap(0x2024, ~0u) || !io.putWrap(0x2020, ~0u) ||
        !io.putWrap(kCtrl, 9) || !io.putWrap(kCtrl2, 0) ||
        !io.putWrap(kOverride, 3) || !io.putWrap(kOverride, 0x201)) return fail("trigger");
    const bool ok = wait(io, true);
    gdsc = io.rd(kGdsc);
    cfg = io.rd(kDispCc + cold::kCcMdssGdscCfg);
    if (!ok && down != ~0u && !(io.wrap(kPower) & kDown) && accessible(io)) {
      pc = io.drv(kPc);
      busy = io.drv(kBusy);
      mode = io.drv(0xc2c);
      control = io.wrap(kOverride);
      override2 = io.wrap(kCtrl2);
    }
    if (!ok || !io.putWrap(kOverride, 0x101)) return fail("entry-timeout");
    entered = true;
    ++entries;
    reason = "down";
    return true;
  }

  // Called with MMCX restored and before any accesses to gated MDSS blocks.
  template <class Io> bool exit(Io &io)
  {
    if (!armed) return true;
    if (!clocks(io)) return fail("exit-clocks");
    if (triggered) {
      const uint32_t ov = io.wrap(kOverride);
      if (ov == ~0u || !io.putWrap(kOverride, ov & ~0x101u) ||
          !io.putWrap(0x3020, 0) || !io.putWrap(0x3024, 0) || !io.putWrap(kCtrl, 1) ||
          !wait(io, false)) return fail("exit-timeout");
      if (!io.putDrv(kModes, 3) || !io.putWrap(kOverride, 0) ||
          !io.putWrap(kOverride, 0x101)) return fail("exit-solver");
    }
    // Revert to the boot wrapper's inactive state. Never erase an executing
    // sequence. The next transaction checks the retained image in full.
    if ((io.wrap(kPower) & kDown) || !accessible(io) || io.drv(kBusy) ||
        !io.putDrv(kModes, 1) || !io.putWrap(kCtrl, 0) ||
        !io.putWrap(kCtrl2, 0xc) || !io.putWrap(kOverride, 0x120) ||
        !io.putWrap(0x202c, 0) || !io.putWrap(0x302c, 0) ||
        !io.putWrap(0x1040, 0) || !io.putWrap(0x1044, 0) ||
        io.drv(kModes) != 1 || (io.wrap(kPower) & kDown)) return fail("exit-restore");
    if (entered) ++exits;
    armed = triggered = entered = false;
    if (!errors) reason = "up";
    return true;
  }
};

}  // namespace rscmode2
}  // namespace pianodpu
