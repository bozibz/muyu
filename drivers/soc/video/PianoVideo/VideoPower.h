// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoVideo V1 (piano-video=2): the video core powered on and off in SM8635 cliffs (Iris 3.0 2-pipe) order, at the lowest
// operating point (PLL0 576 MHz, mvs0 / 3 = 192 MHz, MXC svs). Portable (host tests in tests/bringup_host.cpp against a register
// model that refuses an access to a block whose rail, GDSC or clock is off, and that can make every wait fail).
//
// The specification: msm_video.ko (__power_on_iris33 / __power_off_iris33_hardware / __power_off_iris33_controller for cliffs
// vpu_ver=2), videocc-pineapple.ko (qcom,cliffs-videocc), gcc-cliffs.ko, clk-qcom.ko (Lucid EVO PLL).
//
// On (each step only what is not on yet; a step that fails powers everything down again before it returns):
//   10 rails: MXC svs, MMCX max(low_svs, the display floor) (VideoRpmh.h)     11 bus: BCM MM1 on
//   12 GCC: gcc_video_ahb_clk on if not already on
//   13 VIDEO_CC as its probe leaves it (once per boot): PLL0's cliffs configuration (576 MHz) when not running, AHB/XO/sleep
//      critical branches, both GDSCs' wait values (HW control and SW override off)
//   14 controller GDSC MVS0C: out of collapse, CFG POWER_UP_COMPLETE (2 ms), RETAIN_FF; GCC AXI0 + MVS0C ARES pulse
//   15 controller clocks: PLL0 (calibration if PCAL_NOT_DONE, RESET_N, RUN, LOCK_DET (1.5 ms), outputs); mvs0_clk_src on
//      PLL0 / 1 (cfg_src 1, forced root, CFG, UPDATE (0.5 ms)); mvs0 divider must give 192 MHz; MVS0C (halt 0.2 ms)
//   16 codec GDSC MVS0, as 14                                                     17 codec clocks: GCC AXI0, MVS0
//   18 WRAPPER_CORE_CLOCK_CONFIG (mask 0x11 -> 0) and SM8635 cliffs preset registers (0x10830..0x10838, 0xa013c, 0x13518/08/240).
// Off (msm_video.ko cliffs order):
//   20 take MVS0 out of hardware mode. For a powered Iris33 codec: clock config, request stop,
//      two VPP pipes idle, MVP NoC LPI, internal idle, then AHB bridge reset and MVS0 collapse.
//   21 controller: X2RPMH masked, CPU NoC LPI (2 ms), debug bridge LPI, TZ AXI/FIFO reset, GCC AXI0 + MVS0 + MVS0C ARES,
//      AON wrapper + VIDEO_CC XO ARES handshake while MVS0C is on; then MVS0C off, RCG parked on XO, PLL0 standby, MVS0C collapsed
//   22 both GDSCs read back collapsed                                              23 MM1 off, then the rails
#pragma once
#include <stdint.h>
#include "VideoRpmh.h"
#include "VideoSurvey.h"

namespace pianovideo {

struct PowerState {
  bool ccConfigured = false;     // VIDEO_CC's probe-time set-up done (kept across cycles, as Linux does it once)
  bool gccAhbOn = false;         // we turned gcc_video_ahb_clk on (and leave it on)
  bool railsUp = false, busOn = false;
  bool ctrlGdsc = false, pll = false, rcg = false, ctrlClk = false;
  bool codecGdsc = false, axi0 = false, codecClk = false, hwMode = false;
  bool retiringCodec = false;   // keep the Iris33 drain mandatory on retry
  bool codecFenced = false;      // bridge is quiesced, clocks and routes still owned
  bool on = false;               // everything of 10-18 done
  unsigned currentOpp = 0;       // active OPP index (0..5)
  int failedStep = 0, error = kOk;
  uint32_t failedValue = 0;      // the register value the failed wait last read
  // Off-side events (Linux goes on past them; they are reported).
  uint32_t offWarnings = 0;
  const char *lastWarning = nullptr;
};

template <class O>
class Power {
 public:
  Power(O &ops, const rpmh::Resources &res, rpmh::Votes &votes, PowerState &st) : ops(ops), res(res), votes(votes), st(st) {}
  O &ops;
  const rpmh::Resources &res;
  rpmh::Votes &votes;
  PowerState &st;
  int stopAt = 0;   // piano-video-stop: power everything down after this step
  bool traceOff = false;   // V3 only: raw observations, no change to the V2 power contract
  unsigned targetOpp = 0;  // index into kOppTable (0 = 192 MHz .. 5 = 533 MHz)

  bool controllerReadable() const { return st.ctrlGdsc && st.ctrlClk; }
  // VIDEO_CC can be read (its rails voted, its probe-time set-up done: GCC's video AHB is on from step 12).
  bool ccReadable() const { return st.ccConfigured && st.railsUp; }
  // A GDSC out of collapse by software request, whoever made it so.
  bool requestedOn(uint32_t gdscr) { return ccReadable() && !(ops.rd(kVideoCc + gdscr) & kGdscCollapse); }
  bool codecProvisioned() const { return controllerReadable() && st.codecGdsc && st.axi0 && st.codecClk; }
  // A passive failure snapshot must never wake or race a hardware-owned pipe.
  bool codecReadable() const { return !st.hwMode && ownedCodecLive(); }

  // Power::on() unwinds immediately on an error. Capture the registers while the rails and
  // clocks are still readable; the bring-up layer adds SMMU/firmware details for later stages.
  void failureRaw(int stepNo, int rc)
  {
    ops.hw.note("failure raw: stage %d rc %d", stepNo, rc);
    if (ccReadable())
      ops.hw.note("failure raw: gcc ahb %08x axi0 %08x axi1 %08x; videocc mvs0c-gdsc %08x mvs0-gdsc %08x mvs0c %08x mvs0 %08x",
                  ops.rd(kGcc + kGccVideoAhb), ops.rd(kGcc + kGccVideoAxi0), ops.rd(kGcc + kGccVideoAxi1),
                  ops.rd(kVideoCc + kCcMvs0cGdsc), ops.rd(kVideoCc + kCcMvs0Gdsc), ops.rd(kVideoCc + kCcMvs0cClk),
                  ops.rd(kVideoCc + kCcMvs0Clk));
    if (controllerReadable())
      ops.hw.note("failure raw: iris ctrl-status %08x core-power %08x core-clock %08x cpu-lpi %08x",
                  ops.rd(kIris + kCtrlStatus), ops.rd(kIris + kCorePowerStatus), ops.rd(kIris + kCoreClockConfig),
                  ops.rd(kIris + kCpuNocLpiStatus));
    if (codecReadable())
      ops.hw.note("failure raw: iris codec-power %08x tz-cpu %08x idle0 %08x idle1 %08x",
                  ops.rd(kIris + kCorePowerStatus), ops.rd(kIris + kTzCpuStatus), ops.rd(kIris + kVcodecIdleStatus),
                  ops.rd(kIris + kVcodecIdleStatus + 4));
  }

  // ----------------------------------------------------------------------------------------------------------------- on
  int on()
  {
    int rc = onSteps();
    if (rc) {
      failureRaw(st.failedStep, rc);
      ops.hw.note("power: %s at step %d (last value %08x): powering everything down", errorName(rc), st.failedStep, st.failedValue);
      off();
      st.error = rc;
      return rc;
    }
    __atomic_store_n(&st.currentOpp, targetOpp < 6 ? targetOpp : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&st.on, true, __ATOMIC_RELEASE);
    st.error = kOk;
    return kOk;
  }

  // Dynamic SM8635 cliffs OPP transition (192..533 MHz): raise rails before freq up, park RCG on XO during PLL0 reprogram,
  // verify lock/L/ALPHA, switch RCG back to PLL0, lower rails only after freq down (always respecting display MMCX floor).
  int setOpp(unsigned newOpp)
  {
    const unsigned want = newOpp < 6u ? newOpp : 5u;
    if (!st.on) {
      targetOpp = want;
      return kOk;
    }
    if (want == st.currentOpp) {
      targetOpp = want;
      return kOk;
    }
    const Opp &cur = kOppTable[st.currentOpp < 6u ? st.currentOpp : 0u];
    const Opp &nxt = kOppTable[want];
    const bool raisingRails = (nxt.mxcVlvl > cur.mxcVlvl) || (nxt.mmcxVlvl > cur.mmcxVlvl);
    const bool loweringRails = (nxt.mxcVlvl < cur.mxcVlvl) || (nxt.mmcxVlvl < cur.mmcxVlvl);
    bool railsRaised = false;
    const uint64_t p = kVideoCc + kCcPll0;
    auto rollbackRails = [&]() {
      if (railsRaised) {
        (void)rpmh::railsUp(ops, res, votes, cur.mxcVlvl, cur.mmcxVlvl);
        railsRaised = false;
      }
    };
    auto rollbackPll = [&]() {
      pllDisable();
      ops.wr(p + kPllL, cur.pllL | kPllCalL, "pll0 L_VAL (OPP rollback)");
      ops.wr(p + kPllAlpha, cur.pllAlpha, "pll0 ALPHA_VAL (OPP rollback)");
      if (pllEnable(nullptr))
        (void)rcgSet(kMvs0CfgLowest, "mvs0_clk_src CFG: PLL0 / 1 (rollback)", nullptr);
    };
    if (raisingRails) {
      if (rpmh::railsUp(ops, res, votes, nxt.mxcVlvl, nxt.mmcxVlvl)) return kErrRpmh;
      railsRaised = true;
    }
    uint32_t last = 0;
    if (!rcgSet(kRcgCfgXo, "mvs0_clk_src CFG: XO (OPP transition)", &last)) {
      rollbackRails();
      return kErrRcg;
    }
    pllDisable();
    ops.wr(p + kPllL, nxt.pllL | kPllCalL, "pll0 L_VAL (dynamic OPP), CAL_L 0x44");
    ops.wr(p + kPllAlpha, nxt.pllAlpha, "pll0 ALPHA_VAL (dynamic OPP)");
    bool locked = pllEnable(&last);
    if (locked) {
      const uint32_t l = ops.rd(p + kPllL) & 0xffffu, alpha = ops.rd(p + kPllAlpha) & 0xffffu;
      locked = (l == nxt.pllL && alpha == nxt.pllAlpha);
    }
    if (!locked) {
      // Restore previous PLL and rail votes on failure before returning error.
      rollbackPll();
      rollbackRails();
      return kErrPll;
    }
    if (!rcgSet(kMvs0CfgLowest, "mvs0_clk_src CFG: PLL0 / 1 (dynamic OPP)", &last)) {
      rollbackPll();
      rollbackRails();
      return kErrRcg;
    }
    // The new PLL is running. A failed downvote can mean the lower
    // voltage already took effect and only TCS cleanup failed. Keep the
    // confirmed lower clock. The next upscale must reassert any invalid
    // votes before touching PLL0, even if it requests the old OPP.
    const bool unconfirmed = loweringRails && rpmh::railsUp(ops, res, votes, nxt.mxcVlvl, nxt.mmcxVlvl);
    const unsigned prev = st.currentOpp;
    targetOpp = want;
    __atomic_store_n(&st.currentOpp, want, __ATOMIC_RELAXED);
    if (unconfirmed) {
      ops.hw.note("power: rail reduction unconfirmed, keeping OPP %u (%u MHz)", want, nxt.mhz);
      return kErrRpmh;
    }
    ops.hw.note("power: dynamic OPP %u (%u MHz) -> %u (%u MHz)", prev, cur.mhz, want, nxt.mhz);
    return kOk;
  }

  // ---------------------------------------------------------------------------------------------------------------- off
  // Preserve parents and votes until each dependent has confirmed its transition.
  bool videoAhbOn()
  {
    const uint32_t gate = ops.rd(kGcc + kGccVideoAhb);
    return gate != ~0u && branchOn(gate);
  }

  int off()
  {
    __atomic_store_n(&st.on, false, __ATOMIC_RELEASE);
    __atomic_store_n(&st.currentOpp, 0u, __ATOMIC_RELAXED);
    step(kStepCodecOff, "codec power-off (Linux iris_vpu35_power_off_hw)");
    if (ccReadable() && !videoAhbOn()) return kErrOffCheck;
    const int codecRc = codecOff();
    if (codecRc) return codecRc;  // Keep parent, clocks, and votes for a retry.
    step(kStepCtrlOff, "controller power-off (Linux iris_vpu35_vpu4x_power_off_controller)");
    if (const int rc = controllerOff()) return rc;
    int rc = kOk;
    if (ccReadable()) {
      step(kStepOffCheck, "both GDSCs collapsed");
      if (!videoAhbOn()) return kErrOffCheck;
      const uint32_t c = ops.rd(kVideoCc + kCcMvs0cGdsc), d = ops.rd(kVideoCc + kCcMvs0Gdsc);
      if (traceOff) ops.hw.note("V3 power-off GDSCs mvs0c %08x mvs0 %08x collapsed %u", c, d, unsigned(!gdscOn(c) && !gdscOn(d)));
      if (gdscOn(c) || gdscOn(d)) {
        ops.hw.note("power: a GDSC is still on after the power-off: mvs0c %08x mvs0 %08x", c, d);
        rc = kErrOffCheck;
      }
    }
    step(kStepVotesOff, "MM1 off, then the rails");
    if (rc != kOk) {
      ops.hw.note("power: keeping MM1 and rails voted because GDSC collapse check failed (rc %d)", rc);
      return rc;
    }
    if (st.busOn) {
      if (rpmh::bus(ops, res, votes, false) == kOk) st.busOn = false;
      else rc = kErrRpmh;
    }
    if (st.busOn) {
      ops.hw.note("power: keeping MXC/MMCX rails voted because MM1 off failed");
      return rc ? rc : kErrRpmh;
    }
    if (st.railsUp) {
      if (rpmh::railsDown(ops, res, votes) == kOk) st.railsUp = false;
      else rc = rc ? rc : kErrRpmh;
    }
    return rc;
  }

  // ------------------------------------------------------------------------------------------------------------- pieces
  void step(int n, const char *what) { ops.hw.stage(n, what); }
  int fail(int stepNo, int error, uint32_t value)
  {
    st.failedStep = stepNo;
    st.failedValue = value;
    return error;
  }
  void warn(const char *what)
  {
    ++st.offWarnings;
    st.lastWarning = what;
    ops.hw.note("power-off: warning: %s", what);
  }
  bool stopHere(int n) const { return stopAt && stopAt == n; }

  // clk_branch_wait's kinds: BRANCH_HALT_SKIP, BRANCH_HALT, BRANCH_HALT_VOTED; hwcg: the branch has hardware clock gating at bit 1
  // of its CBCR (then, with that bit set, its halt is not checked).
  enum Halt : uint8_t { kHaltSkip, kHalt, kHaltVoted };
  // A branch on: CLK_ENABLE, then (halt checked) CLK_OFF clear or the NoC FSM on, within 200 us.
  bool branchEnable(uint64_t pa, Halt halt, bool hwcg, const char *what, uint32_t *last)
  {
    const uint32_t before = ops.rd(pa);
    ops.hw.note("power: branch %s raw before %08x", what, before);
    ops.set(pa, kCbcrEnable, what);
    const uint32_t after = ops.rd(pa);
    if (halt == kHaltSkip || (hwcg && (after & kCbcrHwcg))) {
      if (last) *last = after;
      ops.hw.note("power: branch %s raw after %08x (halt check skipped)", what, after);
      return true;
    }
    const bool ok = ops.pollFor(pa, [](uint32_t v) { return !(v & kCbcrOff) || ((v >> kCbcrNocFsmShift) & 7u) == kCbcrNocFsmOn; },
                                kBranchHaltUs, 1, last);
    ops.hw.note("power: branch %s raw after %08x (%s)", what, last ? *last : ops.rd(pa), ok ? "running" : "halt timeout");
    return ok;
  }
  // A branch off: CLK_ENABLE cleared; a halt-checked branch must show CLK_OFF within 200 us, a voted one gets 10 us.
  void branchDisable(uint64_t pa, Halt halt, bool hwcg, const char *what)
  {
    ops.clear(pa, kCbcrEnable, what);
    if (halt == kHaltSkip || (hwcg && (ops.rd(pa) & kCbcrHwcg))) return;
    if (halt == kHaltVoted) {
      ops.hw.delayUs(kBranchVotedOffUs);
      return;
    }
    if (!ops.poll(pa, kCbcrOff, kCbcrOff, kBranchHaltUs, 1)) warn(what);
  }
  bool gdscEnable(uint32_t off, const char *name, uint32_t *last)
  {
    const uint32_t before = ops.rd(kVideoCc + off);
    ops.hw.note("power: GDSC %s raw before %08x", name, before);
    ops.clear(kVideoCc + off, kGdscCollapse, name);
    const bool ok = ops.poll(kVideoCc + off + kGdscCfg, kGdscPowerUpComplete, kGdscPowerUpComplete, kGdscPollUs, 1, last);
    const uint32_t after = ops.rd(kVideoCc + off);
    ops.hw.note("power: GDSC %s raw after %08x cfg %08x (%s)", name, after, last ? *last : ops.rd(kVideoCc + off + kGdscCfg),
                ok ? "power-up complete" : "power-up timeout");
    if (!ok) return false;
    ops.hw.delayUs(1);
    ops.set(kVideoCc + off, kGdscRetainFf, name);
    return true;
  }
  bool gdscDisable(uint32_t off, const char *name)
  {
    const uint64_t reg = kVideoCc + off;
    const uint32_t before = ops.rd(reg);
    if (before & kGdscHwControl) return false; // Also rejects an unreadable all-ones word.
    if (!(before & kGdscCollapse)) ops.wr(reg, before | kGdscCollapse, name);
    // PWR_ON can fall before CFG acknowledges collapse. Do not touch
    // the parent resets or clocks while the child transition is pending.
    const bool down = ops.poll(reg + kGdscCfg, kGdscPowerUpComplete | kGdscPowerDownComplete,
                               kGdscPowerDownComplete, kGdscPollUs, 1);
    const uint32_t after = ops.rd(reg);
    if (down && (after & (kGdscPwrOn | kGdscHwControl | kGdscCollapse)) == kGdscCollapse) return true;
    warn(name);
    return false;
  }
  void reset(uint64_t pa, const char *what)
  {
    ops.set(pa, kCbcrAres, what);
    ops.hw.delayUs(1);
    ops.clear(pa, kCbcrAres, what);
  }

  bool pllRunning()
  {
    return (ops.rd(kVideoCc + kCcPll0 + kPllOpmode) & kPllRun) && (ops.rd(kVideoCc + kCcPll0) & kPllOutctrl);
  }
  // alpha_pll_lucid_evo_enable
  bool pllEnable(uint32_t *last)
  {
    const uint64_t p = kVideoCc + kCcPll0;
    if (ops.rd(p + kPllUserCtl) & kPllEnableVoteRun)   // FSM mode: the vote is the hardware's; wait for the lock
      return ops.poll(p, kPllLockDet, kPllLockDet, kPllLockUs, 1, last);
    if (pllRunning()) return true;
    ops.set(p, kPllResetN, "pll0 MODE: RESET_N");
    ops.wr(p + kPllOpmode, kPllRun, "pll0 OPMODE: run");
    if (!ops.poll(p, kPllLockDet, kPllLockDet, kPllLockUs, 1, last)) return false;
    ops.set(p + kPllUserCtl, kPllOutMask, "pll0 USER_CTL: outputs on");
    ops.set(p, kPllOutctrl, "pll0 MODE: OUTCTRL");
    return true;
  }
  // _alpha_pll_lucid_evo_disable (no reset)
  void pllDisable()
  {
    const uint64_t p = kVideoCc + kCcPll0;
    if (ops.rd(p + kPllUserCtl) & kPllEnableVoteRun) return;
    ops.clear(p, kPllOutctrl, "pll0 MODE: OUTCTRL off");
    ops.clear(p + kPllUserCtl, kPllOutMask, "pll0 USER_CTL: outputs off");
    ops.wr(p + kPllOpmode, kPllStandby, "pll0 OPMODE: standby");
  }
  // clk_rcg2_shared_enable with the 576 MHz entry / clk_rcg2_shared_disable (parked on XO).
  bool rcgSet(uint32_t cfg, const char *what, uint32_t *last)
  {
    const uint64_t r = kVideoCc + kCcMvs0Rcg;
    ops.set(r, kRcgRootEn, "mvs0_clk_src CMD: ROOT_EN (forced on)");
    bool ok = ops.poll(r, kRcgRootOff, 0, kRcgUpdateUs, 1, last);
    if (ok) {
      const uint32_t old = ops.rd(r + 4);
      ops.wr(r + 4, cfg == kRcgCfgXo ? kRcgCfgXo : (old & ~kRcgCfgMask) | cfg, what);
      ops.set(r, kRcgUpdate, "mvs0_clk_src CMD: UPDATE");
      ok = ops.poll(r, kRcgUpdate, 0, kRcgUpdateUs, 1, last);
    }
    ops.clear(r, kRcgRootEn, "mvs0_clk_src CMD: ROOT_EN released");
    return ok;
  }

  int onSteps()
  {
    uint32_t last = 0;
    const Opp &opp = kOppTable[targetOpp < 6 ? targetOpp : 0];
    // 10, 11: the votes
    step(kStepRails, "rails: MXC, MMCX at target OPP and display floor (RPMh, DRV-2 lock)");
    if (!st.railsUp) {
      if (rpmh::railsUp(ops, res, votes, opp.mxcVlvl, opp.mmcxVlvl)) return fail(kStepRails, kErrRpmh, votes.last.status);
      st.railsUp = true;
    }
    if (stopHere(kStepRails)) return fail(kStepRails, kErrStopped, 0);
    step(kStepBus, "bus: BCM MM1 on");
    if (!st.busOn) {
      if (rpmh::bus(ops, res, votes, true)) return fail(kStepBus, kErrRpmh, votes.last.status);
      st.busOn = true;
    }
    if (stopHere(kStepBus)) return fail(kStepBus, kErrStopped, 0);
    // 12: GCC's video AHB
    step(kStepGcc, "GCC video AHB branch");
    {
      const uint32_t v = ops.rd(kGcc + kGccVideoAhb);
      if (!(branchOn(v) && (v & kCbcrEnable))) {
        if (!branchEnable(kGcc + kGccVideoAhb, kHaltSkip, false, "gcc_video_ahb_clk: on", &last))
          return fail(kStepGcc, kErrGcc, last);
        st.gccAhbOn = true;
      }
    }
    if (stopHere(kStepGcc)) return fail(kStepGcc, kErrStopped, 0);
    // 13: VIDEO_CC as its probe leaves it
    step(kStepCcInit, "VIDEO_CC set-up (PLL0 configuration, critical branches, GDSC wait values)");
    if (!st.ccConfigured) {
      const uint64_t p = kVideoCc + kCcPll0;
      if (!pllRunning()) {
        ops.wr(p + kPllL, opp.pllL | kPllCalL, "pll0 L_VAL (target OPP), CAL_L 0x44");
        ops.wr(p + kPllAlpha, opp.pllAlpha, "pll0 ALPHA_VAL (target OPP)");
        ops.wr(p + kPllConfigCtl, kPll0ConfigCtl, "pll0 CONFIG_CTL");
        ops.wr(p + kPllConfigCtlU, kPll0ConfigCtlU, "pll0 CONFIG_CTL_U");
        ops.wr(p + kPllConfigCtlU1, kPll0ConfigCtlU1, "pll0 CONFIG_CTL_U1");
        ops.wr(p + kPllUserCtlU, kPll0UserCtlU, "pll0 USER_CTL_U");
        ops.clear(p, kPllOutctrl, "pll0 MODE: OUTCTRL off");
        ops.wr(p + kPllOpmode, kPllStandby, "pll0 OPMODE: standby");
        ops.set(p, kPllResetN, "pll0 MODE: RESET_N");
      } else {
        ops.hw.note("power: PLL0 already runs (L %#x): its configuration is left as found", ops.rd(p + kPllL) & 0xffffu);
      }
      const uint32_t critical[] = {kCcAhbClk, kCcXoClk, kCcSleepClk};
      for (uint32_t o : critical) ops.set(kVideoCc + o, kCbcrEnable, "critical branch: CLK_EN (Linux probe)");
      const uint32_t gdscs[] = {kCcMvs0cGdsc, kCcMvs0Gdsc};
      for (uint32_t g : gdscs) {
        ops.update(kVideoCc + g, kGdscHwControl | kGdscSwOverride | kGdscWaitMask, kGdscWaits, "GDSC: wait values, HW control off");
        if (gdscOn(ops.rd(kVideoCc + g))) ops.set(kVideoCc + g, kGdscRetainFf, "GDSC (found on): RETAIN_FF");
        if (!(ops.rd(kVideoCc + g) & kGdscCollapse))
          ops.hw.note("power: the %s GDSC was found requested on (SW_COLLAPSE clear): the power-off collapses it",
                      g == kCcMvs0cGdsc ? "controller" : "codec");
      }
      st.ccConfigured = true;
    }
    if (stopHere(kStepCcInit)) return fail(kStepCcInit, kErrStopped, 0);
    // 14: the controller's GDSC
    step(kStepCtrlGdsc, "controller GDSC MVS0C on");
    if (!st.ctrlGdsc) {
      st.ctrlGdsc = true;   // from the first write on: the off path collapses it again
      if (!gdscEnable(kCcMvs0cGdsc, "mvs0c GDSC: out of collapse", &last)) return fail(kStepCtrlGdsc, kErrGdsc, last);
      ops.set(kGcc + kGccVideoAxi0, kCbcrAres, "gcc_video_axi0 ARES (power-on)");
      ops.set(kVideoCc + kCcMvs0cClk, kCbcrAres, "video_cc_mvs0c ARES (power-on)");
      ops.hw.delayUs(1000);
      ops.clear(kGcc + kGccVideoAxi0, kCbcrAres, "gcc_video_axi0 ARES (power-on)");
      ops.clear(kVideoCc + kCcMvs0cClk, kCbcrAres, "video_cc_mvs0c ARES (power-on)");
    }
    if (stopHere(kStepCtrlGdsc)) return fail(kStepCtrlGdsc, kErrStopped, 0);
    // 15: controller clocks (PLL0 576 MHz, mvs0_clk_src, MVS0C)
    step(kStepCtrlClocks, "controller clocks: PLL0 576 MHz, mvs0_clk_src, MVS0C");
    if (!st.pll) {
      st.pll = true;
      const uint64_t p = kVideoCc + kCcPll0;
      if (!pllRunning()) {
        ops.wr(p + kPllL, opp.pllL | kPllCalL, "pll0 L_VAL (target OPP), CAL_L 0x44");
        ops.wr(p + kPllAlpha, opp.pllAlpha, "pll0 ALPHA_VAL (target OPP)");
      }
      if (ops.rd(p) & kPllPcalNotDone) {
        if (!pllEnable(&last)) return fail(kStepCtrlClocks, kErrPll, last);
        pllDisable();
      }
      if (!pllEnable(&last)) return fail(kStepCtrlClocks, kErrPll, last);
      const uint32_t l = ops.rd(p + kPllL) & 0xffffu, alpha = ops.rd(p + kPllAlpha) & 0xffffu;
      if (l != opp.pllL || alpha != opp.pllAlpha) {
        ops.hw.note("power: PLL0 runs at L %#x alpha %#x (%llu MHz), not cliffs' %u MHz configuration: refused", l, alpha,
                    (unsigned long long)(pllHz(l, alpha) / 1000000), opp.mhz * 3u);
        return fail(kStepCtrlClocks, kErrPll, l);
      }
    }
    if (!st.rcg) {
      st.rcg = true;
      if (!rcgSet(kMvs0CfgLowest, "mvs0_clk_src CFG: PLL0 / 1", &last)) return fail(kStepCtrlClocks, kErrRcg, last);
    }
    const uint32_t div = ops.rd(kVideoCc + kCcMvs0Div) & 0xfu;
    if (div != kMvs0DivForLowest) {
      ops.hw.note("power: mvs0 divider %u: the core would run at %u MHz, not the %u MHz the rails are voted for", div + 1,
                  (opp.mhz * 3u) / (div + 1), opp.mhz);
      return fail(kStepCtrlClocks, kErrDivider, div);
    }
    if (!st.ctrlClk) {
      if (!branchEnable(kVideoCc + kCcMvs0cClk, kHalt, false, "video_cc_mvs0c_clk: on", &last)) {
        ops.clear(kVideoCc + kCcMvs0cClk, kCbcrEnable, "video_cc_mvs0c_clk: off (branch halt timeout)");
        return fail(kStepCtrlClocks, kErrBranch, last);
      }
      st.ctrlClk = true;
    }
    if (stopHere(kStepCtrlClocks)) return fail(kStepCtrlClocks, kErrStopped, 0);
    // 16: the codec's GDSC
    step(kStepCodecGdsc, "codec GDSC MVS0 on");
    if (!st.codecGdsc) {
      st.codecGdsc = true;
      if (!gdscEnable(kCcMvs0Gdsc, "mvs0 GDSC: out of collapse", &last)) return fail(kStepCodecGdsc, kErrGdsc, last);
    }
    if (stopHere(kStepCodecGdsc)) return fail(kStepCodecGdsc, kErrStopped, 0);
    // 17: codec clocks (GCC AXI0, MVS0 at 192 MHz)
    step(kStepCodecClocks, "codec clocks: GCC AXI0, MVS0 (192 MHz)");
    if (!st.axi0) {
      branchEnable(kGcc + kGccVideoAxi0, kHaltSkip, true, "gcc_video_axi0_clk: on", &last);
      st.axi0 = true;
    }
    if (!st.codecClk) {
      if (!branchEnable(kVideoCc + kCcMvs0Clk, kHaltVoted, true, "video_cc_mvs0_clk: on", &last)) {
        ops.clear(kVideoCc + kCcMvs0Clk, kCbcrEnable, "video_cc_mvs0_clk: off (branch halt timeout)");
        return fail(kStepCodecClocks, kErrBranch, last);
      }
      st.codecClk = true;
    }
    if (stopHere(kStepCodecClocks)) return fail(kStepCodecClocks, kErrStopped, 0);
    // 18: SM8635 cliffs preset registers (__power_on_iris33, vpu_ver == 2)
    step(kStepPreset, "WRAPPER_CORE_CLOCK_CONFIG = 0 and cliffs preset registers");
    ops.update(kIris + kCoreClockConfig, kCoreClockConfigMask, 0u, "WRAPPER_CORE_CLOCK_CONFIG: run (mask 0x11)");
    ops.wr(kIris + kVcodecSse0, 0x33332222u, "VCODEC_SSE_0: cliffs preset");
    ops.wr(kIris + kVcodecSse1, 0x44444444u, "VCODEC_SSE_1: cliffs preset");
    ops.wr(kIris + kVcodecSse2, 0x00001022u, "VCODEC_SSE_2: cliffs preset");
    ops.wr(kIris + kCpuCsDmaMode, 0x00000099u, "CPU_CS_DMA_MODE: cliffs preset");
    ops.wr(kIris + kVcodecCgc0, 1u, "VCODEC_CGC_0 (0x13518): 1");
    ops.wr(kIris + kVcodecCgc1, 3u, "VCODEC_CGC_1 (0x13508): 3");
    ops.wr(kIris + kVcodecCgc2, 1u, "VCODEC_CGC_2 (0x13240): 1");
    if (stopHere(kStepPreset)) return fail(kStepPreset, kErrStopped, 0);
    return kOk;
  }

  // The requested rail/clock flags stay true through autonomous collapse.
  // Confirm both the physical power acknowledgement and software control
  // before relying on that state across PAS or a translation invalidation.
  // Only VIDEO_CC and the parent wrapper are read here.
  bool ownedCodecLive() const
  {
    if (!ccReadable() || !codecProvisioned()) return false;
    const uint64_t gdsc = kVideoCc + kCcMvs0Gdsc;
    const uint32_t g = ops.rd(gdsc);
    if (!gdscOn(g) || (g & (kGdscHwControl | kGdscCollapse))) return false;
    const uint32_t c = ops.rd(gdsc + kGdscCfg);
    if (!(c & kGdscPowerUpComplete) || (c & kGdscPowerDownComplete)) return false;
    const uint32_t wrapper = ops.rd(kIris + kCorePowerStatus);
    return wrapper != ~0u && (wrapper & kCorePowered);
  }

  // The wrapper is on MVS0C. Its live bit alone cannot protect a later
  // VPP read while firmware can still drop MVS0 between the two accesses.
  // As in cliffs __power_off_iris33_hardware, acquire the power domain
  // before the first codec-domain word. A failed transfer is retryable.
  int acquireCodecForOff()
  {
    if (!st.hwMode) return kOk;
    if (!ccReadable() || !codecProvisioned()) return kErrGdsc;
    const uint64_t gdsc = kVideoCc + kCcMvs0Gdsc;
    const uint32_t prior = ops.rd(gdsc);
    if (prior == ~0u) {
      warn("MVS0 control unavailable: retaining hardware ownership");
      return kErrGdsc;
    }
    if (prior & kGdscHwControl) ops.wr(gdsc, prior & ~kGdscHwControl, "mvs0 GDSC: software mode");
    ops.hw.delayUs(1);
    const uint32_t cfg = ops.rd(gdsc);
    if ((cfg & (kGdscHwControl | kGdscCollapse)) ||
        !ops.pollFor(gdsc + kGdscCfg, [](uint32_t v) {
          return (v & (kGdscPowerUpComplete | kGdscPowerDownComplete)) == kGdscPowerUpComplete;
        }, kGdscPollUs, 1) || !ownedCodecLive()) {
      warn("MVS0 ownership unconfirmed: keeping clocks and parent on");
      return kErrGdsc;
    }
    st.hwMode = false;
    return kOk;
  }

  // A NoC acknowledgement does not fence the work inside the codec. Wait
  // for all four cliffs idle indications in a single sample. Never touch
  // the bridge while a pipe is busy or a mapping returns all ones.
  bool waitCodecIdle()
  {
    unsigned first = 0;
    for (unsigned pass = 0; pass < kVcodecOffSamples; ++pass) {
      unsigned busy = 0, i = 0;
      for (const auto &word : kVcodecOffStatus) {
        const uint32_t v = ops.rd(kIris + word.offset);
        if (v & word.busy) busy |= 1u << i;
        ++i;
      }
      if (!pass) first = busy;
      ops.hw.delayUs(kVcodecOffDelayUs);
      if (!busy || pass + 1 == kVcodecOffSamples)
        ops.hw.note("Iris33 drain: first %u last %u samples %u", first, busy, pass + 1);
      if (!busy) return true;
    }
    return false;
  }

  // Split logical retirement from physical collapse. The native owner
  // fences the pipes before PAS shutdown but keeps the clocks and fabric
  // through the last bank and global TLB acknowledgements.
  int fenceCodec()
  {
    if (st.codecFenced) return kOk;
    const bool wasHw = st.hwMode;
    // A retry after taking control may be separated from the original
    // attempt by an arbitrary interval. Check the physical grant again.
    if (st.retiringCodec && !wasHw && !ownedCodecLive()) return kErrGdsc;
    const uint32_t initial = codecProvisioned() ? ops.rd(kIris + kCorePowerStatus) : 0;
    if (const int rc = acquireCodecForOff()) return rc;
    if (wasHw && (initial & kCorePowered)) st.retiringCodec = true;
    const uint32_t status = wasHw ? ops.rd(kIris + kCorePowerStatus) : initial;
    if (wasHw) ops.hw.note("Iris33 ownership: initial %u after %u", unsigned((initial & kCorePowered) != 0),
                           unsigned((status & kCorePowered) != 0));
    if (initial == ~0u || status == ~0u || (st.retiringCodec && !(status & kCorePowered))) {
      warn("MVS0 status unreadable or lost while acquiring domain");
      return kErrGdsc;
    }
    // An initially collapsed codec has no live pipe to retire.
    if (initial & kCorePowered) {
      do {
        const uint32_t clocks = ops.rd(kIris + kCoreClockConfig);
        if (clocks == ~0u) {
          warn("MVS0 clock configuration unavailable");
          return kErrOffCheck;
        }
        if (clocks & kCoreClockConfigMask)
          ops.wr(kIris + kCoreClockConfig, clocks & ~kCoreClockConfigMask, "WRAPPER_CORE_CLOCK_CONFIG: run");
        if (st.retiringCodec) {
          const uint32_t reset = ops.rd(kIris + kVcodecOffReset1);
          if (reset == ~0u) {
            warn("Iris33 stop control unavailable");
            return kErrOffCheck;
          }
          ops.wr(kIris + kVcodecOffReset1, reset | 1u, "Iris33: request codec stop before VPP idle");
        }
        bool idle = true;
        for (unsigned i = 0; i < kVppPipes && idle; ++i)
          idle = ops.pollFor(kIris + kVcodecIdleStatus + 4 * i, [](uint32_t v) {
            return v != ~0u && (v & kVcodecIdle);
          }, kIdlePollUs, kIdleStepUs);
        if (!idle) {
          warn("a VPP pipe is not idle after 20 ms");
          if (st.retiringCodec) return kErrOffCheck;
          break;
        }
        uint32_t v = 0;
        bool done = false, busy = false;
        for (unsigned n = 0; n < kLpiRetries; ++n) {
          ops.wr(kIris + kAonNocLpiCtl, kLpiReq, "AON MVP NoC LPI: power-down request");
          ops.hw.delayUs(kLpiRetryUsCodec);
          v = ops.rd(kIris + kAonNocLpiStatus);
          done = v & kLpiDone;
          busy = v & (kLpiDeny | kLpiActive);
          if (done || !busy) break;
          ops.wr(kIris + kAonNocLpiCtl, 0, "AON MVP NoC LPI: request withdrawn");
          ops.hw.delayUs(kLpiRetryUsCodec);
        }
        if (!done && busy) warn("the MVP NoC low-power handshake was denied 1000 times");
        if (!ops.pollFor(kIris + kAonNocLpiStatus, [](uint32_t x) {
              return x != ~0u && (x & kLpiDone);
            }, kLpiPollUs, kLpiStepUs)) {
          warn("the MVP NoC low-power ack did not come");
          ops.wr(kIris + kAonNocLpiCtl, 0, "AON MVP NoC LPI: withdraw on failure");
          if (st.retiringCodec) return kErrOffCheck;
          break;
        }
        ops.wr(kIris + kAonNocLpiCtl, 0, "AON MVP NoC LPI: request withdrawn");
        if (st.retiringCodec && !waitCodecIdle()) {
          warn("Iris33 still busy: retaining bridge, clocks and supplies");
          return kErrOffCheck;
        }
        ops.wr(kIris + kAhbBridgeSyncReset, kBridgeSwReset | kBridgeHwResetDisable, "AHB bridge: sw reset");
        ops.wr(kIris + kAhbBridgeSyncReset, kBridgeHwResetDisable, "AHB bridge: hw reset disabled");
        ops.wr(kIris + kAhbBridgeSyncReset, 0, "AHB bridge: released");
      } while (false);
    }
    st.codecFenced = true;
    return kOk;
  }

  int codecOff()
  {
    if (const int rc = fenceCodec()) return rc;
    if (st.codecGdsc || requestedOn(kCcMvs0Gdsc)) {
      if (!gdscDisable(kCcMvs0Gdsc, "mvs0 GDSC: collapse")) return kErrOffCheck;
      st.codecGdsc = false;
    }
    st.codecFenced = false;
    st.retiringCodec = false;
    if (st.codecClk) {
      branchDisable(kVideoCc + kCcMvs0Clk, kHaltVoted, true, "video_cc_mvs0_clk: off");
      st.codecClk = false;
    }
    if (st.axi0) {
      branchDisable(kGcc + kGccVideoAxi0, kHaltSkip, true, "gcc_video_axi0_clk: off");
      st.axi0 = false;
    }
    return kOk;
  }

  // msm_video.ko (__power_off_iris33_controller)
  int controllerOff()
  {
    if (controllerReadable()) {
      do {
        ops.wr(kIris + kX2Rpmh, kX2RpmhMaskAll, "X2RPMH: both masked");
        ops.wr(kIris + kCpuNocLpiCtl, kLpiReq, "CPU NoC LPI: power-down request");
        if (!ops.poll(kIris + kCpuNocLpiStatus, kLpiDone, kLpiDone, kLpiPollUs, kLpiStepUs)) {
          warn("the CPU NoC low-power ack did not come");
          ops.wr(kIris + kCpuNocLpiCtl, 0, "CPU NoC LPI: request withdrawn after timeout (cycle-safe)");
          ops.hw.note("power-off: CPU NoC request readback %08x after timeout (cycle-safe)", ops.rd(kIris + kCpuNocLpiCtl));
          break;
        }
        ops.wr(kIris + kCpuNocLpiCtl, 0, "CPU NoC LPI: request withdrawn");
        ops.wr(kIris + kTzAxiClockConfig, 3u, "TZ AXI clock config: gate");
        ops.wr(kIris + kTzQns4pdxFifoReset, 1u, "TZ QNS4PDX FIFO reset: assert");
        ops.wr(kIris + kTzQns4pdxFifoReset, 0u, "TZ QNS4PDX FIFO reset: release");
        ops.wr(kIris + kTzAxiClockConfig, 0u, "TZ AXI clock config: release");
        ops.wr(kIris + kDebugBridgeLpiCtl, 0, "debug bridge LPI: none");
        ops.poll(kIris + kDebugBridgeLpiStatus, ~0u, 0, kLpiPollUs, kLpiStepUs);
      } while (false);
      if (traceOff)
        ops.hw.note("V3 power-off NoC cpu request %08x status %08x", ops.rd(kIris + kCpuNocLpiCtl),
                    ops.rd(kIris + kCpuNocLpiStatus));
      ops.set(kGcc + kGccVideoAxi0, kCbcrAres, "gcc_video_axi0 ARES (video_axi_reset)");
      ops.set(kVideoCc + kCcMvs0Clk, kCbcrAres, "video_cc_mvs0 ARES (video_mvs0_reset)");
      ops.set(kVideoCc + kCcMvs0cClk, kCbcrAres, "video_cc_mvs0c ARES (video_mvs0c_reset)");
      ops.hw.delayUs(450);
      ops.clear(kVideoCc + kCcMvs0Clk, kCbcrAres, "video_cc_mvs0 ARES (video_mvs0_reset)");
      ops.clear(kGcc + kGccVideoAxi0, kCbcrAres, "gcc_video_axi0 ARES (video_axi_reset)");
      ops.clear(kVideoCc + kCcMvs0cClk, kCbcrAres, "video_cc_mvs0c ARES (video_mvs0c_reset)");
      ops.set(kIris + kAonNocCoreClkCtl, 1u, "AON MVP NoC core clk ctl: 1");
      ops.set(kIris + kAonNocCoreSwReset, 1u, "AON MVP NoC core sw reset: 1");
      if (!ops.poll(kIris + kAonSpare, 1u, 0u, 50000, 1000)) warn("AON spare bit 0 did not clear");
      ops.wr(kIris + kAonSpare, 2u, "AON spare: 2");
      ops.set(kVideoCc + kCcXoClk, kCbcrAres, "video_cc_xo ARES (video_xo_reset)");
      ops.clear(kIris + kAonNocCoreSwReset, 1u, "AON MVP NoC core sw reset: 0");
      ops.hw.delayUs(90);
      ops.clear(kVideoCc + kCcXoClk, kCbcrAres, "video_cc_xo ARES (video_xo_reset)");
      ops.wr(kIris + kAonSpare, 0u, "AON spare: 0");
      ops.clear(kIris + kAonNocCoreClkCtl, 1u, "AON MVP NoC core clk ctl: 0");
    }
    if (st.ctrlClk) {
      branchDisable(kVideoCc + kCcMvs0cClk, kHalt, false, "video_cc_mvs0c_clk: off");
      st.ctrlClk = false;
    }
    if (st.rcg) {   // its last child went off: the shared RCG parks on XO
      if (!rcgSet(kRcgCfgXo, "mvs0_clk_src CFG: XO (parked)", nullptr) ||
          (ops.rd(kVideoCc + kCcMvs0Rcg + 4) & kRcgCfgMask) != kRcgCfgXo) {
        warn("mvs0_clk_src did not park on XO, retaining PLL0 and supplies");
        return kErrRcg;
      }
      st.rcg = false;
    }
    if (st.pll) {
      pllDisable();
      st.pll = false;
    }
    if (st.ctrlGdsc || requestedOn(kCcMvs0cGdsc)) {
      if (!gdscDisable(kCcMvs0cGdsc, "mvs0c GDSC: collapse")) return kErrOffCheck;
      st.ctrlGdsc = false;
    }
    return kOk;
  }

  // MVS0 to hardware control after the firmware boots and back (in codecOff).
  void hardwareMode()
  {
    ops.set(kVideoCc + kCcMvs0Gdsc, kGdscHwControl, "mvs0 GDSC: hardware mode");
    ops.hw.delayUs(1);
    st.hwMode = true;
  }
};

// V1's check of a powered core: both domains read, the codec powered, words that are not all ones,
// no firmware (CTRL_STATUS 0), PLL0 locked and the core clock at the target OPP.
inline const char *poweredVerdict(const Clocks &c, const Core &r, int expectOpp = 0)
{
  if (!c.controller || !r.controllerRead) return "the controller's gate is closed after the power-on";
  if (!c.codec || !r.codecRead) return "the codec's gate is closed after the power-on";
  if (!(r.powerStatus & kCorePowered)) return "CORE_POWER_STATUS does not report the codec powered";
  if (r.hwVersion == 0xffffffffu || r.powerStatus == 0xffffffffu || r.intrMask == 0xffffffffu)
    return "the core's words read all ones (a bus error?)";
  if (r.ctrlStatus) return "CTRL_STATUS is not 0 (a firmware runs?)";
  if (!pllLocked(c.pllMode) || oppIndex(mvs0Hz(c)) != expectOpp)
    return expectOpp == 0 ? "PLL0 is not locked or the core clock is not 192 MHz" : "PLL0 is not locked or the core clock is not at target OPP";
  return nullptr;
}

}  // namespace pianovideo
