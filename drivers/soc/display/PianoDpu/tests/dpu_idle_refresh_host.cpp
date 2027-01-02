// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for drivers/soc/display/PianoDpu/DpuIdleRefresh.h (S1 default-OFF idle refresh).

#include <stdint.h>
#include <stdio.h>

#include "../DpuFlip.h"
#include <initializer_list>
#include "../DpuIdleWorker.h"
#include "../DpuIdleBandwidth.h"
#include "../../../../common/power/MuyuBusArbiter.h"
#include "../DpuScale.h"
#include "../DpuSlices.h"

namespace {
int gFailures = 0;

void expect(bool cond, const char *msg, int line) {
  if (!cond) {
    fprintf(stderr, "FAIL line %d: %s\n", line, msg);
    ++gFailures;
  }
}
#define CHECK(c) expect((c), #c, __LINE__)

using namespace pianodpu::idlerefresh;

void testPanelModeTable() {
  CHECK((sizeof(kPanelModes) / sizeof(kPanelModes[0])) == 7u);
  CHECK(kConfirmedModeMask == (kMode144 | kMode120 | kMode90 | kMode60 | kMode50 | kMode48 | kMode30));
  CHECK(vtotalFor120Family(120u) == 2310u);
  CHECK(vtotalFor120Family(60u) == 4620u);
  CHECK(vtotalFor120Family(50u) == 5544u);
  CHECK(vtotalFor120Family(30u) == 9240u);
  CHECK(vtotalFor120Family(144u) == 0u);  // HFP mode, not VFP-only at htotal=572
  CHECK(vtotalFor120Family(90u) == 0u);
  CHECK(vtotalFor120Family(48u) == 0u);
  CHECK(modeBitForHz(75u) == 0u);
}

void testDefaultOff() {
  Config cfg;  // default constructed
  CHECK(!cfg.enabled);
  CHECK(!cfg.allow30Hz);
  CHECK(cfg.baseHz == 120u);
  CHECK(cfg.idleHz == 60u);
  CHECK(cfg.deepIdleHz == 30u);

  StateMachine sm(cfg);
  CHECK(sm.state() == State::Disabled);
  CHECK(sm.currentHz() == 120u);
  auto d = sm.decide(100000u);
  CHECK(d.action == Action::None);
  CHECK(d.targetHz == 120u);
  CHECK(d.state == State::Disabled);
  CHECK(d.nextEvalMs == 0u);
}

void testDrop120To60AndInstantWake() {
  Config cfg;
  cfg.enabled = true;
  cfg.idleTo60Ms = 1000u;
  cfg.dwellMs = 200u;
  StateMachine sm(cfg);
  sm.reset(1000u);

  // Before threshold
  auto d = sm.decide(1500u);
  CHECK(d.action == Action::None);
  CHECK(d.targetHz == 120u);
  CHECK(d.nextEvalMs == 2000u);

  // At threshold -> drop to 60 Hz
  d = sm.decide(2000u);
  CHECK(d.action == Action::SwitchNow);
  CHECK(d.targetHz == 60u);
  CHECK(d.state == State::Idle60);
  sm.onSwitchApplied(60u, 2000u);
  CHECK(sm.currentHz() == 60u);
  CHECK(sm.stats().dropsTo60 == 1u);

  // Blinking cursor swap stays at 60 Hz
  sm.onBlinkSwap();
  CHECK(sm.stats().blinkSwapsIgnored == 1u);
  d = sm.decide(5000u);
  CHECK(d.action == Action::None);
  CHECK(d.targetHz == 60u);

  // Instant wake on dirty frame even inside dwell window (2010 ms < 2000 + 200)
  d = sm.onDirtyFrame(2010u);
  CHECK(d.action == Action::SwitchNow);
  CHECK(d.targetHz == 120u);
  CHECK(d.reason == WakeReason::DirtyFrame);
  sm.onSwitchApplied(120u, 2010u);
  CHECK(sm.stats().wakesTo120 == 1u);
  CHECK(sm.stats().wakesFromDirty == 1u);

  // Drop again after 1000 ms, then wake from input
  d = sm.decide(3010u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 3010u);
  d = sm.onInputEvent(3020u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::Input);
  sm.onSwitchApplied(120u, 3020u);
  CHECK(sm.stats().wakesFromInput == 1u);

  // Drop again, then wake from cursor move
  d = sm.decide(4020u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 4020u);
  d = sm.onCursorMove(4025u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::Cursor);
  sm.onSwitchApplied(120u, 4025u);
  CHECK(sm.stats().wakesFromCursor == 1u);
}

void testOptional30HzAndPowerModeHints() {
  Config cfg;
  cfg.enabled = true;
  cfg.allow30Hz = true;
  cfg.supportedMask = kMode120 | kMode60 | kMode30;
  cfg.idleTo60Ms = 1000u;
  cfg.idleTo30Ms = 4000u;
  cfg.dwellMs = 200u;
  cfg.hold120InHighPower = true;
  StateMachine sm(cfg);
  sm.reset(0u);

  auto d = sm.decide(1000u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 1000u);

  d = sm.decide(2500u);
  CHECK(d.action == Action::None && d.targetHz == 60u && d.nextEvalMs == 4000u);

  d = sm.decide(4000u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 30u && d.state == State::DeepIdle30);
  sm.onSwitchApplied(30u, 4000u);
  CHECK(sm.stats().dropsTo30 == 1u);

  // Instant jump directly 30 -> 120 Hz on cursor move (bypassing 60 Hz & dwell)
  d = sm.onCursorMove(4010u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u);
  sm.onSwitchApplied(120u, 4010u);

  // Low Power Mode halves idleTo60Ms (1000 -> 500 ms)
  sm.onPowerModeChanged(PowerMode::Low, 4010u);
  d = sm.decide(4510u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 4510u);

  // High Power Mode with hold120InHighPower immediately restores 120 Hz
  d = sm.onPowerModeChanged(PowerMode::High, 4520u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::PowerMode);
  sm.onSwitchApplied(120u, 4520u);
  d = sm.decide(20000u);
  CHECK(d.action == Action::None && d.targetHz == 120u);
}

void testFaultLatchDisableAndSuppression() {
  Config cfg;
  cfg.enabled = true;
  cfg.idleTo60Ms = 1000u;
  StateMachine sm(cfg);
  sm.reset(0u);

  auto d = sm.decide(1000u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 1000u);

  // Suppressing forces immediate return to 120 Hz
  d = sm.setSuppressed(true, 1100u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::Suppressed);
  sm.onSwitchApplied(120u, 1100u);
  CHECK(sm.decide(5000u).action == Action::None);

  // Unsuppress and drop again, then disable -> clean return to 120 Hz
  sm.setSuppressed(false, 5000u);
  d = sm.decide(6000u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 6000u);
  d = sm.setEnabled(false, 6100u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::Disabled);
  sm.onSwitchApplied(120u, 6100u);

  // Re-enable, drop, then fault -> permanently latches Faulted and reverts to 120 Hz
  sm.setEnabled(true, 7000u);
  d = sm.decide(8000u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 8000u);
  d = sm.onSwitchFailed(8010u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::FaultRevert);
  sm.onSwitchApplied(120u, 8010u);
  CHECK(sm.faulted());
  CHECK(sm.setEnabled(true, 9000u).action == Action::None);
  CHECK(sm.decide(20000u).action == Action::None);
  CHECK(sm.stats().switchesFailed == 1u);
}

void testDwellWhenBypassDisabledAndCursorOptOut() {
  Config cfg;
  cfg.enabled = true;
  cfg.idleTo60Ms = 1000u;
  cfg.dwellMs = 200u;
  cfg.instantWakeBypassDwell = false;
  cfg.cursorWakesTo120 = false;
  StateMachine sm(cfg);
  sm.reset(0u);

  sm.decide(1000u);
  sm.onSwitchApplied(60u, 1000u);

  // Cursor does not wake when cursorWakesTo120=false
  CHECK(sm.onCursorMove(1500u).action == Action::None);

  // Input waits for dwellEnd when instantWakeBypassDwell=false
  auto d = sm.onInputEvent(1050u);
  CHECK(d.action == Action::None && d.nextEvalMs == 1200u);
  d = sm.decide(1200u);
  CHECK(d.action == Action::None);  // activity updated, still at 60 until explicit wake
  d = sm.onInputEvent(1200u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u);
}

void testSysctlModesVrrCoordinationAndOneFrameSnap() {
  // Sysctl mode parser accepts only 0 (off), 1 (120<->60), 2 (120<->60<->30).
  uint32_t parsed = 99u;
  CHECK(parseSysctlMode(0, &parsed) && parsed == kSysctlOff);
  CHECK(parseSysctlMode(1, &parsed) && parsed == kSysctl60);
  CHECK(parseSysctlMode(2, &parsed) && parsed == kSysctl30);
  CHECK(!parseSysctlMode(-1, &parsed) && !parseSysctlMode(3, &parsed) && !parseSysctlMode(42, &parsed));

  // Default sysctl 0 is a strict no-op (never drops below 120 Hz).
  StateMachine sm;
  sm.reset(0u);
  auto d = applySysctlMode(sm, kSysctlOff, 0u, false, 0u);
  CHECK(d.action == Action::None && sm.state() == State::Disabled && sm.currentHz() == 120u);
  CHECK(sm.decide(100000u).action == Action::None && sm.currentHz() == 120u);

  // Mode 1 (vrrMinHz=0 live A/B): drops 120 -> 60, never 30.
  d = applySysctlMode(sm, kSysctl60, 0u, false, 0u);
  CHECK(d.action == Action::None && sm.state() == State::Active120);
  d = sm.decide(1000u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 1000u);
  CHECK(sm.decide(10000u).action == Action::None && sm.currentHz() == 60u);

  // Mode 2 (vrrMinHz=0): drops further 60 -> 30 when idle, then 1-frame snap back to 120 on swap/touch/cursor.
  d = applySysctlMode(sm, kSysctl30, 0u, false, 1000u);
  CHECK(d.action == Action::None && d.nextEvalMs == 4000u);
  d = sm.decide(4000u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 30u);
  sm.onSwitchApplied(30u, 4000u);

  // 1-frame snap back to 120 Hz on swap (dirty frame) even immediately (1 ms after drop, bypassing dwell).
  d = sm.onDirtyFrame(4001u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::DirtyFrame);
  sm.onSwitchApplied(120u, 4001u);

  // Re-drop 120 -> 60 -> 30, then 1-frame snap back on touch (input).
  CHECK(sm.decide(5001u).targetHz == 60u);
  sm.onSwitchApplied(60u, 5001u);
  CHECK(sm.decide(8001u).targetHz == 30u);
  sm.onSwitchApplied(30u, 8001u);
  d = sm.onInputEvent(8002u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::Input);
  sm.onSwitchApplied(120u, 8002u);

  // Re-drop 120 -> 60 -> 30, then 1-frame snap back on cursor move.
  CHECK(sm.decide(9002u).targetHz == 60u);
  sm.onSwitchApplied(60u, 9002u);
  CHECK(sm.decide(12002u).targetHz == 30u);
  sm.onSwitchApplied(30u, 12002u);
  d = sm.onCursorMove(12003u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::Cursor);
  sm.onSwitchApplied(120u, 12003u);

  // Stepping sysctl 2 -> 1 while at 30 Hz raises back to 60 Hz; 1 -> 0 snaps back to 120 Hz.
  CHECK(sm.decide(13003u).targetHz == 60u);
  sm.onSwitchApplied(60u, 13003u);
  CHECK(sm.decide(16003u).targetHz == 30u);
  sm.onSwitchApplied(30u, 16003u);
  d = applySysctlMode(sm, kSysctl60, 0u, false, 16004u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 16004u);
  d = applySysctlMode(sm, kSysctlOff, 0u, false, 16005u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::Disabled);
  sm.onSwitchApplied(120u, 16005u);

  // Coordination with native-gop-display-vrr-min-hz:
  //   vrrMinHz=60 clamps mode 2 to 60 Hz floor (no 30 Hz drop).
  d = applySysctlMode(sm, kSysctl30, 60u, false, 20000u);
  CHECK(sm.decide(21000u).targetHz == 60u);
  sm.onSwitchApplied(60u, 21000u);
  CHECK(sm.decide(30000u).action == Action::None && sm.currentHz() == 60u);
  //   vrrMinHz=30 allows mode 2 to drop to 30 Hz.
  d = applySysctlMode(sm, kSysctl30, 30u, false, 21000u);
  CHECK(sm.decide(24000u).targetHz == 30u);
  sm.onSwitchApplied(30u, 24000u);
  //   vrrMinHz=90 suppresses even 60 Hz drop (snaps back to 120 Hz).
  d = applySysctlMode(sm, kSysctl30, 90u, false, 24001u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u);
  sm.onSwitchApplied(120u, 24001u);
  CHECK(sm.decide(40000u).action == Action::None && sm.currentHz() == 120u);

  // HFP 144 Hz mode suppresses idle refresh completely (never writes 120-family VFP, even when disabled/suppressed/woken).
  sm.onSwitchApplied(144u, 40000u);
  d = applySysctlMode(sm, kSysctl30, 0u, true, 40000u);
  CHECK(d.action == Action::None && sm.state() == State::Disabled && sm.currentHz() == 144u);
  CHECK(sm.decide(50000u).action == Action::None && sm.currentHz() == 144u);
  CHECK(sm.setEnabled(false, 50001u).action == Action::None);
  CHECK(sm.setSuppressed(true, 50002u).action == Action::None);
  CHECK(sm.onDirtyFrame(50003u).action == Action::None);
  CHECK(sm.onInputEvent(50004u).action == Action::None);
  CHECK(sm.onCursorMove(50005u).action == Action::None);
  CHECK(sm.onSwitchFailed(50006u).action == Action::None);
}

// SM8635 DPU 10.0.1 (CSOT O81, INTF1 0x0ae36000 / INTF2 0x0ae37000):
// INTF_FRAME_LINE_COUNT_EN (+0x0a8) can read back 0/0 while FRAME_COUNT (+0x0ac) and LINE_COUNT (+0x0b0) advance.
struct MockIntfIo {
  uint64_t us = 0;
  bool countEnReadsZero = true;
  bool intf1Moves = true;
  bool intf2Moves = true;
  uint32_t countEnWrites[2] = {};
  uint32_t countEnReg[2] = {};
  uint32_t vtotal = pianodpu::slices::kVtotal120;
  uint32_t lineNs = pianodpu::slices::kLineNs;

  uint32_t frameAt(bool moves) const { return moves ? uint32_t((us * 1000ull) / (uint64_t(vtotal) * lineNs)) : 0u; }
  uint32_t lineAt(bool moves) const { return moves ? uint32_t(((us * 1000ull) / lineNs) % vtotal) : 0u; }

  uint32_t rd(uint64_t pa) const
  {
    for (unsigned i = 0; i < 2u; ++i) {
      if (pa == pianodpu::slices::intfReg(i + 1u, pianodpu::kIntfCountEn))
        return countEnReadsZero ? 0u : countEnReg[i];
      if (pa == pianodpu::slices::intfReg(i + 1u, pianodpu::kIntfFrameCount))
        return frameAt(i == 0u ? intf1Moves : intf2Moves);
      if (pa == pianodpu::slices::intfReg(i + 1u, pianodpu::kIntfLineCount))
        return lineAt(i == 0u ? intf1Moves : intf2Moves);
    }
    return 0u;
  }
  bool wr(uint64_t pa, uint32_t v)
  {
    for (unsigned i = 0; i < 2u; ++i) {
      if (pa == pianodpu::slices::intfReg(i + 1u, pianodpu::kIntfCountEn)) {
        ++countEnWrites[i];
        countEnReg[i] = v;
        return true;
      }
    }
    return false;
  }
  void delayUs(uint32_t d) { us += d; }
  void sleepMs(uint32_t ms) { us += uint64_t(ms) * 1000u; }
  uint64_t nowUs() const { return us; }
  uintptr_t irqOff() { return 0; }
  void irqRestore(uintptr_t) {}
};

void testIntfCounterOffsetsAndZeroCountEnReadback()
{
  // Verify SM8635 DPU 10.0.1 INTF bases against muyu-live-fdt.dtb (mdss_dsi0/1 mdp_intf_base).
  CHECK(pianodpu::slices::intfReg(1u, 0u) == 0x0ae36000ULL);
  CHECK(pianodpu::slices::intfReg(2u, 0u) == 0x0ae37000ULL);
  CHECK(pianodpu::kIntfCountEn == 0x0a8u);
  CHECK(pianodpu::kIntfFrameCount == 0x0acu);
  CHECK(pianodpu::kIntfLineCount == 0x0b0u);

  auto makePath = []() {
    pianodpu::slices::LivePath p;
    p.ok = true;
    for (unsigned i = 0; i < 2u; ++i) {
      p.link[i].countEn = 0u;
      p.link[i].htotal = pianodpu::kBoardLinkHtotal120;
      p.link[i].vtotal = pianodpu::slices::kVtotal120;
    }
    return p;
  };

  // Case 1: COUNT_EN reads back 0/0, but INTF1/INTF2 advance in lockstep (winZ19-16k-r2 CSOT O81).
  {
    MockIntfIo io;
    auto p = makePath();
    const auto ci = pianodpu::slices::initCounters(io, p);
    CHECK(!ci.enabled);             // COUNT_EN readback is 0/0 (legacy countersOn() failed here!)
    CHECK(ci.moving);               // Live motion verified -> idle_refresh works!
    CHECK(ci.countEn[0] == 0u && ci.countEn[1] == 0u);
    CHECK(io.countEnWrites[0] == 1u && io.countEnWrites[1] == 1u);
    CHECK(ci.lineMoved[0] && ci.lineMoved[1]);
    CHECK(ci.frameDelta[0] >= 2 && ci.frameDelta[1] >= 2);
  }

  // Case 2: Both counters genuinely stuck at 0/0 -> fail closed!
  {
    MockIntfIo io;
    io.intf1Moves = false;
    io.intf2Moves = false;
    auto p = makePath();
    const auto ci = pianodpu::slices::initCounters(io, p);
    CHECK(!ci.enabled && !ci.moving);
  }

  // Case 3: Only INTF1 moves, INTF2 stuck -> fail closed (lockstep required)!
  {
    MockIntfIo io;
    io.intf2Moves = false;
    auto p = makePath();
    const auto ci = pianodpu::slices::initCounters(io, p);
    CHECK(!ci.moving);
  }

  // Case 4: winZ19-16k-r2 profile (vrr-min-hz=24, machdep.piano_dpu_idle_refresh=1) enables 120 <-> 60 only.
  {
    StateMachine sm;
    sm.reset(0u);
    auto d = applySysctlMode(sm, kSysctl60, 24u, false, 0u);
    CHECK(d.action == Action::None && sm.state() == State::Active120);
    d = sm.decide(1000u);
    CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
    sm.onSwitchApplied(60u, 1000u);
    CHECK(sm.decide(10000u).action == Action::None && sm.currentHz() == 60u);
  }
}

void testStretchedLatchSliceFloorAndHidpiTable()
{
  // Task 1 (erhai 317c6d55 / P0-2): stretched 30 Hz frames (33.334 ms) must never fall back to a
  // 12 ms or 11.3 ms slice floor, which caused false VSync miss timeouts in waitLatch().
  CHECK(pianodpu::kStillHz == 30u);
  CHECK(pianodpu::flip::kStillPeriodUs == 33334u);
  CHECK(pianodpu::flip::kStretchedVsyncSliceFloorUs == 36334u);
  CHECK(pianodpu::flip::kStretchedVsyncSliceFloorUs > 33334u);

  // Unstretched slices retain exact behavior for every CSOT O81 rate and the 0 fallback.
  CHECK(pianodpu::flip::vsyncSliceUs(0u, false) == 12000u);
  CHECK(pianodpu::flip::vsyncSliceUs(8334u, false) == 11334u);
  CHECK(pianodpu::flip::vsyncSliceUs(11112u, false) == 14112u);
  CHECK(pianodpu::flip::vsyncSliceUs(16667u, false) == 19667u);
  CHECK(pianodpu::flip::vsyncSliceUs(33334u, false) == 36334u);

  // Stretched slices enforce >= 36.334 ms floor even when INTF_VSYNC_PERIOD_F0 reports 0 or 120 Hz.
  for (const auto &m : kPanelModes) {
    const uint32_t periodUs = (1000000u + m.hz - 1u) / m.hz;
    const uint32_t unstretched = pianodpu::flip::vsyncSliceUs(periodUs, false);
    const uint32_t stretched = pianodpu::flip::vsyncSliceUs(periodUs, true);
    CHECK(unstretched > periodUs);
    CHECK(stretched >= pianodpu::flip::kStretchedVsyncSliceFloorUs);
    CHECK(stretched > 33334u);
  }
  CHECK(pianodpu::flip::vsyncSliceUs(0u, true) == pianodpu::flip::kStretchedVsyncSliceFloorUs);
  // Longer-than-30Hz period (e.g. 24 Hz = 41.667 ms) is not clamped down when stretched.
  CHECK(pianodpu::flip::vsyncSliceUs(41667u, true) == 44667u);

  // Task 2 (erhai fbd7265a): exact-eighths HiDPI table preserves CSOT O81 3200x2136 native panel
  // geometry, aligns render limits to 128 px, fits inside 64 MiB SMMU slots, and scales cleanly.
  CHECK(pianodpu::kPanelWidth == 3200u && pianodpu::kPanelHeight == 2136u);
  CHECK(pianodpu::kHidpiLogicalSizeCount == 5u);
  CHECK(pianodpu::kRenderMaxWidth == 3712u && pianodpu::kRenderMaxHeight == 2432u);
  CHECK(pianodpu::kSmmuSlotBytes == (64u << 20));

  bool sawNative = false;
  for (unsigned i = 0; i < pianodpu::kHidpiLogicalSizeCount; ++i) {
    const auto sz = pianodpu::kHidpiLogicalSizes[i];
    const uint32_t expectedNum = 9u - i;  // 9/8..5/8 of 1600x1068
    CHECK(sz.width == 200u * expectedNum);
    // Exact nearest-integer rounding of the panel's 3200:2136 aspect ratio (<= 0.5 pt).
    const int64_t lhs = int64_t(sz.width) * int64_t(pianodpu::kPanelHeight);
    const int64_t rhs = int64_t(sz.height) * int64_t(pianodpu::kPanelWidth);
    const int64_t diff = lhs >= rhs ? (lhs - rhs) : (rhs - lhs);
    CHECK(diff <= int64_t(pianodpu::kPanelWidth) / 2);
    if (expectedNum == 8u || expectedNum == 6u) CHECK(diff == 0);
    if (sz.width == 1600u && sz.height == 1068u) sawNative = true;
    const uint32_t bw = sz.width * 2u, bh = sz.height * 2u;
    CHECK(bw <= pianodpu::kRenderMaxWidth && bh <= pianodpu::kRenderMaxHeight);
    pianodpu::scale::Axis axL{}, axR{}, ay{};
    CHECK(pianodpu::scale::axis(bw, pianodpu::kPanelWidth, 0u, pianodpu::kPanelWidth / 2u, axL));
    CHECK(pianodpu::scale::axis(bw, pianodpu::kPanelWidth, pianodpu::kPanelWidth / 2u, pianodpu::kPanelWidth / 2u, axR));
    CHECK(pianodpu::scale::axis(bh, pianodpu::kPanelHeight, 0u, pianodpu::kPanelHeight, ay));
  }
  CHECK(sawNative);
}

void testDynIdleInterlock() {
  StateMachine sm;
  sm.reset(0u);
  // Dynamic refresh active WITHOUT piano-dpu-dyn-idle=1 interlocks DpuIdleRefresh OFF.
  auto d = applySysctlMode(sm, kSysctl60, 0u, false, 0u, /*dynRefreshActive=*/true, /*dynIdleAllowed=*/false);
  CHECK(sm.state() == State::Disabled && d.action == Action::None);
  CHECK(sm.decide(5000u).action == Action::None && sm.decide(5000u).targetHz == 120u);

  // With piano-dpu-dyn-idle=1, DpuIdleRefresh is permitted alongside dynamic refresh.
  d = applySysctlMode(sm, kSysctl60, 0u, false, 100u, /*dynRefreshActive=*/true, /*dynIdleAllowed=*/true);
  CHECK(sm.state() == State::Active120 && d.action == Action::None);
  d = sm.decide(1200u);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 60u);
  sm.onSwitchApplied(60u, 1200u);
  CHECK(sm.currentHz() == 60u);

  // Disabling dynIdle while lowered immediately reverts to baseHz (120 Hz).
  d = applySysctlMode(sm, kSysctl60, 0u, false, 1300u, /*dynRefreshActive=*/true, /*dynIdleAllowed=*/false);
  CHECK(d.action == Action::SwitchNow && d.targetHz == 120u && d.reason == WakeReason::Disabled);
  sm.onSwitchApplied(120u, 1300u);
  CHECK(sm.state() == State::Disabled && sm.currentHz() == 120u);
}

void testBandwidth()
{
  const uint64_t high = muyu_bus_calc_display_bw_kbps(3200, 2136, 4u, 120u, 100u);
  const uint64_t low = muyu_bus_calc_display_bw_kbps(3200, 2136, 4u, 60u, 100u);
  CHECK(high == 3280896u && low * 2u == high && scanPeak(high) == 4921344u);
  for (auto drop : {VoteResult::Unchanged, VoteResult::Partial, VoteResult::Applied}) {
    for (bool failRestore : {false, true}) {
      Bandwidth b{};
      unsigned drops = 0, restores = 0;
      auto vote = [&](unsigned hz) {
        if (hz == 60u) {
          ++drops;
          return drop;
        }
        CHECK(hz == 120u);
        ++restores;
        return failRestore ? VoteResult::Partial : VoteResult::Applied;
      };
      b.afterVerifiedDrop(120, vote);
      b.afterVerifiedDrop(30, vote);
      CHECK(!drops && !restores);
      b.afterVerifiedDrop(60, vote);
      CHECK(drops == 1 && restores == (drop == VoteResult::Partial ? 1u : 0u));
      CHECK(b.disabled == (drop != VoteResult::Applied));
      b.afterVerifiedDrop(60, vote);
      CHECK(drops == 1);
      CHECK(b.restore(vote) == (!failRestore || drop == VoteResult::Unchanged));
      if (b.restorePending) {
        CHECK(b.disabled && b.failures);
        failRestore = false;
        CHECK(b.restore(vote));
        CHECK(!b.restorePending);
        b.afterVerifiedDrop(60, vote);
        CHECK(drops == 1);
      }
    }
  }
}

void testWorker()
{
  const Limits trial{60u, true, true, false, 1000u, 200u};
  Worker w;
  for (uint32_t mode = 0; mode <= 2; ++mode)
    for (unsigned dyn = 0; dyn < 2; ++dyn)
      for (unsigned allow = 0; allow < 2; ++allow)
        for (unsigned floor : {0u, 30u, 60u, 90u})
          for (unsigned hz : {60u, 120u}) {
            const bool expected = mode && (!dyn || allow) && floor <= 60 && hz == 120u;
            w.start({floor, bool(dyn), bool(allow), false, 1000u, 200u}, mode, hz, 0);
            CHECK(w.enabled() == expected);
            w.show(hz, 1234);
            CHECK(w.enabled() == expected);
            CHECK((w.decide(2234).action == Action::SwitchNow) == expected);
            w.configure(mode, 2500);
            CHECK(w.enabled() == expected);
            if (!expected) CHECK(!w.decide(3000).nextEvalMs);
          }

  for (const auto reason : {WakeReason::DirtyFrame, WakeReason::Input, WakeReason::Cursor}) {
    for (unsigned when = 0; when < 3; ++when) {
      w.start(trial, 1, 120, 0);
      CHECK(w.decide(999).nextEvalMs == 1000);
      CHECK(w.decide(1000).targetHz == 60);
      if (when == 0) {
        CHECK(!w.event(reason, 1001));  // Counter preflight, still 120.
        CHECK(w.decide(1002).nextEvalMs == 2001);
        CHECK(w.begin(1003).action == Action::None);
        continue;
      }
      CHECK(w.begin(1001).targetHz == 60);
      if (when == 1) CHECK(w.event(reason, 1010));  // In flight.
      w.applied(60, 1080, 79000);
      CHECK(w.ownsDrop());
      if (when == 2) {
        CHECK(w.decide(1081).action == Action::None);
        CHECK(!w.decide(1081).nextEvalMs);
        CHECK(w.event(reason, 1082));  // Already idle.
      }
      CHECK(!w.event(reason, 1083));  // coalesced
      const Decision d = w.begin(1084);
      CHECK(d.action == Action::SwitchNow && d.targetHz == 120 && d.reason == reason);
      w.applied(120, 1150, 66000);
      CHECK(!w.ownsDrop());
      CHECK(w.lastUs() == 66000 && w.lastWake() == reason);
      CHECK(w.stats().dropsTo60 == 1 && w.stats().wakesTo120 == 1);
      CHECK(w.decide(1200).nextEvalMs == 2083);
    }
  }
  for (unsigned when = 0; when < 2; ++when) {
    w.start(trial, 1, 120, 0);
    CHECK(w.begin(1000).targetHz == 60);
    if (when == 0) w.configure(0, 1001);
    w.applied(60, 1060, 60000);
    if (when == 1) w.configure(0, 1061);
    CHECK(w.ownsTiming() && !w.enabled());
    const auto d = w.begin(1062);
    CHECK(d.reason == WakeReason::Disabled && d.targetHz == 120);
    w.applied(120, 1100, 38000);
    CHECK(!w.ownsTiming() && !w.decide(4000).nextEvalMs);
  }
  w.start(trial, 1, 120, 0);
  CHECK(w.begin(1000).targetHz == 60);
  w.applied(60, 1060, 60000);
  w.show(60, 8000);
  CHECK(w.decide(8000).targetHz == 120 && w.decide(8000).action == Action::SwitchNow);
  w.manual(60, 8001);  // Same hardware rate, now pinned.
  CHECK(w.pinned() && !w.ownsDrop() && !w.event(WakeReason::Input, 8100));
  w.configure(0, 8101);
  CHECK(w.decide(9101).action == Action::None && !w.decide(9101).nextEvalMs);
  for (unsigned hz : {30u, 60u, 90u, 144u}) {
    w.manual(hz, 10000);
    w.configure(1, 10001);
    w.show(hz, 10100);
    CHECK(!w.enabled() && w.decide(12000).action == Action::None && !w.decide(12000).nextEvalMs);
  }
  w.manual(120, 13000);
  CHECK(w.decide(13100).nextEvalMs == 14000);
  CHECK(w.begin(14000).targetHz == 60);
  w.failed(14012);
  CHECK(!w.ownsDrop());
  w.show(120, 14013);
  w.configure(1, 14014);
  CHECK(!w.enabled() && w.stats().switchesFailed == 1);
  CHECK(!w.decide(20000).nextEvalMs && w.decide(20000).action == Action::None);
  w.start({60u, false, false, true, 1000u, 200u}, 1, 120, 0);
  CHECK(!w.enabled());
  w.start({60u, true, true, false, 700u, 800u}, 1, 120, 0);
  CHECK(w.decide(700).nextEvalMs == 800u);
  CHECK(!w.event(WakeReason::Input, 700));
  CHECK(w.decide(800).nextEvalMs == 1400u);
  w.start(trial, 1, 120, 0);
  w.start({0u, true, true, false, 1000u, 200u, false, true}, 0, 60, 0);
  CHECK(!w.ownsTiming() && !w.pinned());
  w.configure(1, 1);
  CHECK(w.event(WakeReason::Input, 2) && w.decide(3).targetHz == 120);
  w.start({30u, true, true, false, 1000u, 200u, false}, 2, 120, 0);
  CHECK(w.begin(1000).targetHz == 60);
  w.applied(60, 1100, 100000);
  CHECK(w.decide(5000).action == Action::None && w.decide(5000).nextEvalMs == 0);
  w.start(trial, 1, 120, 0);
  const auto gen = w.generation();
  CHECK(w.begin(1000).targetHz == 60 && w.residency(1001) == 0);
  w.applied(60, 1100, 100000);
  CHECK(w.residency(1200) == 100 && w.residency(1099) == 0);
  CHECK(w.event(WakeReason::Input, 1500));
  CHECK(w.begin(1501).targetHz == 120);
  w.applied(120, 1570, 69000);
  CHECK(w.residency(2000) == 470);
  CHECK(w.begin(2500).targetHz == 60);
  w.applied(60, 2600, 100000);
  CHECK(w.residency(2750) == 620 && gen == w.generation());
  w.show(120, 3000);
  CHECK(w.residency(3100) == 0 && gen != w.generation());
}

}  // namespace

int main() {
  testWorker();
  testBandwidth();
  testPanelModeTable();
  testDefaultOff();
  testDrop120To60AndInstantWake();
  testOptional30HzAndPowerModeHints();
  testFaultLatchDisableAndSuppression();
  testDwellWhenBypassDisabledAndCursorOptOut();
  testSysctlModesVrrCoordinationAndOneFrameSnap();
  testIntfCounterOffsetsAndZeroCountEnReadback();
  testStretchedLatchSliceFloorAndHidpiTable();
  testDynIdleInterlock();
  if (gFailures) {
    fprintf(stderr, "FAILED: %d check(s)\n", gFailures);
    return 1;
  }
  printf("DpuIdleRefresh host unit tests: ALL PASSED\n");
  return 0;
}
