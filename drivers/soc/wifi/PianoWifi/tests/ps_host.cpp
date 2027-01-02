// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Host unit tests for WifiPs.h (802.11 STA powersave state machine, WMI encoding, TX exit-PS).
#include "WifiPs.h"
#include <cstdio>
#include <cstring>

using namespace pianowifi;

static unsigned failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static uint32_t read32(const uint8_t *p)
{
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

static void checkParamCmd(StaPsAction action, uint32_t vdevId, uint32_t idleMs, uint32_t expParam, uint32_t expValue)
{
  uint8_t buf[128]{};
  WmiWriter w;
  const uint32_t n = staPsBuildAction(action, w, buf, sizeof buf, vdevId, idleMs);
  CHECK(n > 4);
  CHECK((read32(buf) & kWmiCmdIdMask) == kWmiCmdStaPowersaveParam);
  uint32_t size = 0;
  const uint8_t *tlv = wmiFind(buf + 4, n - 4, kWmiTagStaPowersaveParamCmd, &size);
  CHECK(tlv && size == 12);
  CHECK(wmiGet(tlv, 0) == vdevId);
  CHECK(wmiGet(tlv, 1) == expParam);
  CHECK(wmiGet(tlv, 2) == expValue);
}

static void checkVdevParamCmd(StaPsAction action, uint32_t vdevId, uint32_t expParam, uint32_t expValue)
{
  uint8_t buf[128]{};
  WmiWriter w;
  const uint32_t n = staPsBuildAction(action, w, buf, sizeof buf, vdevId, kStaPsIdleDefaultMs);
  CHECK(n > 4);
  CHECK((read32(buf) & kWmiCmdIdMask) == kWmiCmdVdevSetParam);
  uint32_t size = 0;
  const uint8_t *tlv = wmiFind(buf + 4, n - 4, kWmiTagVdevSetParamCmd, &size);
  CHECK(tlv && size == 12);
  CHECK(wmiGet(tlv, 0) == vdevId);
  CHECK(wmiGet(tlv, 1) == expParam);
  CHECK(wmiGet(tlv, 2) == expValue);
}

static void checkModeCmd(StaPsAction action, uint32_t vdevId, uint32_t expMode)
{
  uint8_t buf[128]{};
  WmiWriter w;
  const uint32_t n = staPsBuildAction(action, w, buf, sizeof buf, vdevId, kStaPsIdleDefaultMs);
  CHECK(n > 4);
  CHECK((read32(buf) & kWmiCmdIdMask) == kWmiCmdStaPowersaveMode);
  uint32_t size = 0;
  const uint8_t *tlv = wmiFind(buf + 4, n - 4, kWmiTagStaPowersaveModeCmd, &size);
  CHECK(tlv && size == 8);
  CHECK(wmiGet(tlv, 0) == vdevId);
  CHECK(wmiGet(tlv, 1) == expMode);
}

static void testSanitizeIdle()
{
  CHECK(staPsSanitizeIdleMs(0) == kStaPsIdleDefaultMs);
  CHECK(staPsSanitizeIdleMs(1) == 1);
  CHECK(staPsSanitizeIdleMs(200) == 200);
  CHECK(staPsSanitizeIdleMs(kStaPsIdleMaxMs) == kStaPsIdleMaxMs);
  CHECK(staPsSanitizeIdleMs(kStaPsIdleMaxMs + 1) == kStaPsIdleDefaultMs);
}

static void testEnableDisableSequence()
{
  StaPsState ps;
  StaPsConfig cfg;
  cfg.wanted = false;
  cfg.idleMs = 250;

  // Default off: no WMI commands sent.
  CHECK(ps.nextAction(1, cfg, 100) == StaPsAction::None);
  CHECK(ps.applied == 0 && ps.changes == 0);

  // Turn on: DTIM_POLICY=STICK (0x47, 3) -> inactivity -> rx wake policy -> tx wake threshold -> mode ON.
  cfg.wanted = true;
  StaPsAction a = ps.nextAction(1, cfg, 200);
  CHECK(a == StaPsAction::SendDtimPolicy);
  checkVdevParamCmd(a, 0, kWmiVdevParamDtimPolicy, kWmiDtimPolicyStick);
  // Busy transport must not advance step.
  CHECK(!ps.completeAction(a, cfg, 0));
  CHECK(ps.step == 0 && ps.appliedIdleMs == 0);
  CHECK(!ps.completeAction(a, cfg, 1));
  CHECK(ps.step == 1);

  a = ps.nextAction(1, cfg, 202);
  CHECK(a == StaPsAction::SendInactivityParam);
  checkParamCmd(a, 0, 250, kWmiStaPsParamInactivityTime, 250);
  CHECK(!ps.completeAction(a, cfg, 0));
  CHECK(ps.step == 1 && ps.appliedIdleMs == 0);
  CHECK(!ps.completeAction(a, cfg, 1));
  CHECK(ps.step == 2 && ps.appliedIdleMs == 250);

  a = ps.nextAction(1, cfg, 205);
  CHECK(a == StaPsAction::SendRxWakePolicy);
  checkParamCmd(a, 0, 250, kWmiStaPsParamRxWakePolicy, kWmiStaPsRxWakePolicyWake);
  CHECK(!ps.completeAction(a, cfg, 1));

  a = ps.nextAction(1, cfg, 210);
  CHECK(a == StaPsAction::SendTxWakeThreshold);
  checkParamCmd(a, 0, 250, kWmiStaPsParamTxWakeThreshold, kWmiStaPsTxWakeThresholdAlways);
  CHECK(!ps.completeAction(a, cfg, 1));
  CHECK(ps.paramsReady);

  a = ps.nextAction(1, cfg, 215);
  CHECK(a == StaPsAction::SendModeOn);
  checkModeCmd(a, 0, kWmiStaPsOn);
  CHECK(ps.completeAction(a, cfg, 1));
  CHECK(ps.applied == 1 && ps.step == 0 && ps.changes == 1);
  CHECK(ps.nextAction(1, cfg, 220) == StaPsAction::None);

  // Dynamic idle timeout change while ON sends only INACTIVITY_TIME.
  cfg.idleMs = 500;
  a = ps.nextAction(1, cfg, 300);
  CHECK(a == StaPsAction::SendInactivityParam);
  checkParamCmd(a, 0, 500, kWmiStaPsParamInactivityTime, 500);
  CHECK(!ps.completeAction(a, cfg, 1));
  CHECK(ps.applied == 1 && ps.appliedIdleMs == 500 && ps.step == 0);
  CHECK(ps.nextAction(1, cfg, 305) == StaPsAction::None);

  // Turn off: sends WMI_STA_POWERSAVE_MODE(0).
  cfg.wanted = false;
  a = ps.nextAction(1, cfg, 400);
  CHECK(a == StaPsAction::SendModeOff);
  checkModeCmd(a, 0, kWmiStaPsOff);
  CHECK(ps.completeAction(a, cfg, 1));
  CHECK(ps.applied == 0 && ps.changes == 2);
  CHECK(ps.nextAction(1, cfg, 405) == StaPsAction::None);
}

static void testCancelMidEnableNoSpuriousOff()
{
  StaPsState ps;
  StaPsConfig cfg;
  cfg.wanted = true;
  cfg.idleMs = 200;

  StaPsAction a = ps.nextAction(1, cfg, 10);
  CHECK(a == StaPsAction::SendDtimPolicy);
  ps.completeAction(a, cfg, 1);
  CHECK(ps.step == 1 && ps.applied == 0);
  a = ps.nextAction(1, cfg, 11);
  CHECK(a == StaPsAction::SendInactivityParam);
  ps.completeAction(a, cfg, 1);
  CHECK(ps.step == 2 && ps.applied == 0);

  // Cancel before mode ON is sent: must reset step and emit NO redundant mode OFF.
  cfg.wanted = false;
  CHECK(ps.nextAction(1, cfg, 12) == StaPsAction::None);
  CHECK(ps.step == 0 && ps.applied == 0 && ps.changes == 0);
}

static void testTxExitPsAndIdleReentry()
{
  StaPsState ps;
  StaPsConfig cfg;
  cfg.wanted = true;
  cfg.idleMs = 200;
  cfg.txExitPs = true;

  // Bring PS ON first (DTIM policy + 3 PS params + mode ON).
  for (int i = 0; i < 5; ++i) {
    const StaPsAction a = ps.nextAction(2, cfg, uint64_t(100 + i));
    CHECK(a != StaPsAction::None);
    ps.completeAction(a, cfg, 1);
  }
  CHECK(ps.applied == 1 && ps.paramsReady && ps.changes == 1 && ps.txExits == 0 && ps.txReentries == 0);

  // TX burst triggers immediate exit-PS.
  ps.noteTx(1000);
  StaPsAction a = ps.nextAction(2, cfg, 1001);
  CHECK(a == StaPsAction::SendModeOff);
  checkModeCmd(a, 0, kWmiStaPsOff);
  CHECK(ps.completeAction(a, cfg, 1));
  CHECK(ps.applied == 0 && ps.txAwake && ps.txExits == 1 && ps.changes == 2);

  // Further TX keeps radio awake while within idleMs.
  CHECK(ps.nextAction(2, cfg, 1199) == StaPsAction::None);
  ps.noteTx(1150);
  CHECK(ps.nextAction(2, cfg, 1349) == StaPsAction::None);

  // Once idleMs elapses after the last TX, re-enter PS directly via SendModeOn.
  a = ps.nextAction(2, cfg, 1350);
  CHECK(a == StaPsAction::SendModeOn);
  CHECK(ps.completeAction(a, cfg, 1));
  CHECK(ps.applied == 1 && !ps.txAwake && ps.txReentries == 1 && ps.changes == 3);

  // Backwards clock guard stays conservative (awake) when txExitPs is active.
  ps.noteTx(2000);
  a = ps.nextAction(2, cfg, 1999);
  CHECK(a == StaPsAction::SendModeOff);
  ps.completeAction(a, cfg, 1);
  CHECK(ps.applied == 0 && ps.txAwake && ps.txExits == 2);
}

static void testPauseFailureAndGenerationReset()
{
  StaPsState ps;
  StaPsConfig cfg;
  cfg.wanted = true;
  cfg.idleMs = 200;

  // Send failure suppresses retry until config or generation changes.
  StaPsAction a = ps.nextAction(3, cfg, 100);
  CHECK(a == StaPsAction::SendDtimPolicy);
  CHECK(!ps.completeAction(a, cfg, -1));
  CHECK(ps.failed && ps.nextAction(3, cfg, 105) == StaPsAction::None);

  // Changing idleMs clears suppression and retries cleanly.
  cfg.idleMs = 300;
  a = ps.nextAction(3, cfg, 110);
  CHECK(a == StaPsAction::SendDtimPolicy);
  CHECK(!ps.failed);
  for (int i = 0; i < 5; ++i) {
    a = ps.nextAction(3, cfg, uint64_t(110 + i));
    ps.completeAction(a, cfg, 1);
  }
  CHECK(ps.applied == 1);

  // External pause (e.g. concurrent radio mode) forces PS off.
  cfg.paused = true;
  a = ps.nextAction(3, cfg, 200);
  CHECK(a == StaPsAction::SendModeOff);
  ps.completeAction(a, cfg, 1);
  CHECK(ps.applied == 0);

  // Unpause re-enables; new association generation resets all state.
  cfg.paused = false;
  a = ps.nextAction(3, cfg, 210);
  CHECK(a == StaPsAction::SendModeOn);
  ps.completeAction(a, cfg, 1);
  CHECK(ps.applied == 1 && ps.paramsReady);

  a = ps.nextAction(4, cfg, 300);
  CHECK(a == StaPsAction::SendDtimPolicy);
  CHECK(ps.generation == 4 && ps.applied == 0 && !ps.paramsReady && !ps.txAwake);

  // Ensure SendModeOff during concurrent disable does not miscount txExits.
  ps.applied = 1;
  cfg.txExitPs = true;
  cfg.wanted = false;
  const uint32_t exitsBefore = ps.txExits;
  CHECK(ps.completeAction(StaPsAction::SendModeOff, cfg, 1));
  CHECK(ps.txExits == exitsBefore && !ps.txAwake);
}

static void testNotWantIntermediateStateAndReason()
{
  StaPsState ps;
  StaPsConfig cfg;
  cfg.wanted = true;
  cfg.idleMs = 200;

  // Enter intermediate step 2, then complete next param while !want: must NOT leave step stranded > 0.
  StaPsAction a = ps.nextAction(5, cfg, 10);
  CHECK(a == StaPsAction::SendDtimPolicy);
  ps.completeAction(a, cfg, 1);
  a = ps.nextAction(5, cfg, 11);
  CHECK(a == StaPsAction::SendInactivityParam);
  ps.completeAction(a, cfg, 1);
  CHECK(ps.step == 2 && ps.applied == 0);

  cfg.wanted = false;
  ps.completeAction(StaPsAction::SendRxWakePolicy, cfg, 1);
  CHECK(ps.step == 0 && !ps.txAwake && ps.applied == 0);

  ps.step = 1;
  ps.completeAction(StaPsAction::SendTxWakeThreshold, cfg, 1);
  CHECK(ps.paramsReady && ps.step == 0 && !ps.txAwake);

  // SendModeOn racing with !want sets applied=1 so next turn cleanly emits SendModeOff.
  CHECK(ps.completeAction(StaPsAction::SendModeOn, cfg, 1));
  CHECK(ps.applied == 1 && ps.step == 0);
  CHECK(ps.nextAction(5, cfg, 20) == StaPsAction::SendModeOff);
  CHECK(ps.completeAction(StaPsAction::SendModeOff, cfg, 1));
  CHECK(ps.applied == 0);

  // Transition reason classification must not misreport paused or manual re-enable.
  cfg.wanted = true;
  cfg.txExitPs = true;
  cfg.paused = true;
  CHECK(std::strcmp(staPsTransitionReason(StaPsAction::SendModeOff, cfg, false), "machdep.piano_wifi_ps") == 0);
  cfg.paused = false;
  CHECK(std::strcmp(staPsTransitionReason(StaPsAction::SendModeOff, cfg, false), "TX exit-PS") == 0);
  CHECK(std::strcmp(staPsTransitionReason(StaPsAction::SendModeOn, cfg, false), "machdep.piano_wifi_ps") == 0);
  CHECK(std::strcmp(staPsTransitionReason(StaPsAction::SendModeOn, cfg, true), "idle re-entry") == 0);
}

int main()
{
  testSanitizeIdle();
  testEnableDisableSequence();
  testCancelMidEnableNoSpuriousOff();
  testTxExitPsAndIdleReentry();
  testPauseFailureAndGenerationReset();
  testNotWantIntermediateStateAndReason();
  std::printf("ps_host: %s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
