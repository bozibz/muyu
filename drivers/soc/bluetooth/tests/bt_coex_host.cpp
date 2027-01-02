// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for BtCoex.h (ported from QcaBluetooth@7489751 tests/coex_test.c).
#include "BtCoex.h"
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace sm8750bt;

static unsigned gChecks = 0;
static unsigned gFailures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    ++gChecks;                                                               \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
      ++gFailures;                                                           \
    }                                                                        \
  } while (0)

static uint16_t rd16(const uint8_t *p)
{
  return uint16_t(p[0] | (uint16_t(p[1]) << 8));
}

static void testLegacy200b()
{
  // Active: interval=48 (30 ms), window=48 (30 ms, 100%) -> window=16 (10 ms), interval=80 (50 ms, 20%).
  uint8_t active[10] = {0x0b, 0x20, 0x07, 0x01, 0x30, 0x00, 0x30, 0x00, 0x01, 0x00};
  CHECK(!coexClampLeScanCmd(active, sizeof(active), false));
  CHECK(coexClampLeScanCmd(active, sizeof(active), true));
  CHECK(rd16(active + 4) == 80u);
  CHECK(rd16(active + 6) == 16u);
  CHECK(!coexClampLeScanCmd(active, sizeof(active), true));

  // Passive: interval=64 (40 ms), window=32 (20 ms, 50%) -> window=16, interval=160 (100 ms, 10%).
  uint8_t passive[10] = {0x0b, 0x20, 0x07, 0x00, 0x40, 0x00, 0x20, 0x00, 0x00, 0x00};
  CHECK(coexClampLeScanCmd(passive, sizeof(passive), true));
  CHECK(rd16(passive + 4) == 160u);
  CHECK(rd16(passive + 6) == 16u);

  // Tiny nonzero window=1 is raised to HCI minimum 4 (2.5 ms).
  uint8_t tiny[10] = {0x0b, 0x20, 0x07, 0x01, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00};
  CHECK(coexClampLeScanCmd(tiny, sizeof(tiny), true));
  CHECK(rd16(tiny + 6) == 4u);
  CHECK(rd16(tiny + 4) == 20u);

  // Malformed length ignored safely.
  uint8_t bad[9] = {0x0b, 0x20, 0x06, 0x01, 0x30, 0x00, 0x30, 0x00, 0x01};
  CHECK(!coexClampLeScanCmd(bad, sizeof(bad), true));
}

static void testExtended2041()
{
  // Both 1M active and Coded passive PHYs.
  uint8_t ext[16] = {
      0x41, 0x20, 13,
      0x01, 0x00, 0x05,              // own=random, filter=0, phys=1M|Coded
      0x01, 0x20, 0x00, 0x20, 0x00,  // 1M: active, interval=32, window=32
      0x00, 0x50, 0x00, 0x30, 0x00,  // Coded: passive, interval=80, window=48
  };
  CHECK(coexClampLeScanCmd(ext, sizeof(ext), true));
  CHECK(rd16(ext + 7) == 80u && rd16(ext + 9) == 16u);
  CHECK(rd16(ext + 12) == 160u && rd16(ext + 14) == 16u);

  // Already compliant passive scan untouched.
  uint8_t ok[11] = {0x41, 0x20, 8, 0x01, 0x00, 0x01, 0x00, 200, 0, 10, 0};
  CHECK(!coexClampLeScanCmd(ok, sizeof(ok), true));

  // Unknown PHY bit ignored safely.
  uint8_t rfu[11] = {0x41, 0x20, 8, 0x01, 0x00, 0x02, 0x01, 0x10, 0x00, 0x10, 0x00};
  CHECK(!coexClampLeScanCmd(rfu, sizeof(rfu), true));
}

static void testStateCacheRestoreAndSwallow()
{
  BtCoexState s;
  s.setWifiCoex(true);

  const uint8_t orig[12] = {
      0x01, 0x41, 0x20, 0x08,        // H4 cmd 0x2041 plen=8
      0x01, 0x00, 0x01,              // 1M PHY
      0x01, 0x30, 0x00, 0x30, 0x00,  // active, interval=48, window=48
  };
  uint8_t tx[12];
  std::memcpy(tx, orig, sizeof(orig));
  CHECK(s.filterHostTx(tx, sizeof(tx)));
  CHECK(rd16(tx + 8) == 80u && rd16(tx + 10) == 16u);
  CHECK(s.clamps == 1u && s.restores == 0u);

  // Clear coex -> emits exact unclamped original command.
  s.setWifiCoex(false);
  uint8_t pending[kCoexSavedCmdMax] = {};
  CHECK(s.buildPendingUpdate(pending, sizeof(pending)) == sizeof(orig));
  CHECK(std::memcmp(pending, orig, sizeof(orig)) == 0);
  CHECK(s.restores == 1u);

  // First Command Complete for 0x2041 is swallowed; second passes through.
  const uint8_t ccEv[6] = {0x0e, 0x04, 0x01, 0x41, 0x20, 0x00};
  CHECK(s.shouldSwallowEvent(ccEv, sizeof(ccEv)));
  CHECK(!s.shouldSwallowEvent(ccEv, sizeof(ccEv)));

  // Re-enable coex -> re-applies clamped 0x2041.
  s.setWifiCoex(true);
  CHECK(s.buildPendingUpdate(pending, sizeof(pending)) == sizeof(orig));
  CHECK(rd16(pending + 8) == 80u && rd16(pending + 10) == 16u);
  CHECK(s.clamps == 2u);
  // Command Status (0x0f) also matches and clears swallow state.
  const uint8_t csEv[6] = {0x0f, 0x04, 0x00, 0x01, 0x41, 0x20};
  CHECK(s.shouldSwallowEvent(csEv, sizeof(csEv)));

  // Non-command ACL frame passes untouched.
  uint8_t acl[9] = {0x02, 0x01, 0x20, 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef};
  CHECK(!s.filterHostTx(acl, sizeof(acl)));
}

static void testThreeStepCoexFsm()
{
  // 1. Active Legacy LE scan (0x200B + 0x200C enable=1, dup=1):
  //    setWifiCoex(true) MUST run 3-step COEX_FSM:
  //      Step 1: Disable scan (0x200C enable=0) -> swallow CC(0x200C)
  //      Step 2: Clamped params (0x200B int=80, win=16) -> swallow CC(0x200B)
  //      Step 3: Resume saved enable (0x200C enable=1, dup=1) -> swallow CC(0x200C)
  {
    BtCoexState s;
    uint8_t params[11] = {0x01, 0x0b, 0x20, 0x07, 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00};
    uint8_t enable[6] = {0x01, 0x0c, 0x20, 0x02, 0x01, 0x01};
    CHECK(!s.filterHostTx(params, sizeof(params)));
    CHECK(!s.filterHostTx(enable, sizeof(enable)));
    CHECK(s.scanActive && !s.scanIsExt && s.haveLegacyEnable);

    s.setWifiCoex(true);
    CHECK(s.fsm == kCoexFsmSendDisable && s.updatePending);

    uint8_t out[kCoexSavedCmdMax] = {};
    // Step 1: disable legacy scan
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u);
    CHECK(out[0] == 0x01u && out[1] == 0x0cu && out[2] == 0x20u && out[3] == 0x02u && out[4] == 0x00u && out[5] == 0x00u);
    CHECK(s.fsm == kCoexFsmWaitDisableCc && s.swallowOpcode == kHciOpLeSetScanEnable && !s.updatePending);
    // While waiting on CC, buildPendingUpdate returns 0.
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 0u);
    const uint8_t ccDis[6] = {0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00};
    CHECK(s.shouldSwallowEvent(ccDis, sizeof(ccDis)));
    CHECK(s.fsm == kCoexFsmSendParams && s.updatePending && s.swallowOpcode == 0u);

    // Step 2: clamped 0x200B
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 11u);
    CHECK(out[1] == 0x0bu && out[2] == 0x20u && rd16(out + 5) == 80u && rd16(out + 7) == 16u);
    CHECK(s.fsm == kCoexFsmWaitParamsCc && s.swallowOpcode == kHciOpLeSetScanParams && s.clamps == 1u);
    const uint8_t ccPar[6] = {0x0e, 0x04, 0x01, 0x0b, 0x20, 0x00};
    CHECK(s.shouldSwallowEvent(ccPar, sizeof(ccPar)));
    CHECK(s.fsm == kCoexFsmSendEnable && s.updatePending);

    // Step 3: resume exact saved 0x200C (enable=1, filter_dup=1)
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u);
    CHECK(std::memcmp(out, enable, sizeof(enable)) == 0);
    CHECK(s.fsm == kCoexFsmWaitEnableCc && s.swallowOpcode == kHciOpLeSetScanEnable);
    const uint8_t ccEn[6] = {0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00};
    CHECK(s.shouldSwallowEvent(ccEn, sizeof(ccEn)));
    CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && s.swallowOpcode == 0u && s.reconfigs == 1u);

    // Toggle coex OFF while scan still active -> runs 3-step FSM restoring original unclamped (48, 48).
    s.setWifiCoex(false);
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u && out[4] == 0x00u);
    CHECK(s.shouldSwallowEvent(ccDis, sizeof(ccDis)));
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 11u && rd16(out + 5) == 0x30u && rd16(out + 7) == 0x30u);
    CHECK(s.restores == 1u);
    CHECK(s.shouldSwallowEvent(ccPar, sizeof(ccPar)));
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u && std::memcmp(out, enable, sizeof(enable)) == 0);
    CHECK(s.shouldSwallowEvent(ccEn, sizeof(ccEn)));
    CHECK(s.fsm == kCoexFsmIdle && s.reconfigs == 2u);
  }

  // 2. Active Extended LE scan (0x2041 + 0x2042) + mid-FSM re-toggle + disable-CC error abort.
  {
    BtCoexState s;
    uint8_t extParams[12] = {0x01, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x01, 0x30, 0x00, 0x30, 0x00};
    uint8_t extEnable[10] = {0x01, 0x42, 0x20, 0x06, 0x01, 0x01, 0x10, 0x00, 0x20, 0x00};
    CHECK(!s.filterHostTx(extParams, sizeof(extParams)));
    CHECK(!s.filterHostTx(extEnable, sizeof(extEnable)));
    CHECK(s.scanActive && s.scanIsExt && s.haveExtEnable);

    s.setWifiCoex(true);
    uint8_t out[kCoexSavedCmdMax] = {};
    // Step 1: disable extended scan (0x2042, 10 bytes)
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 10u);
    CHECK(out[1] == 0x42u && out[2] == 0x20u && out[4] == 0x00u);
    // Toggle coex back OFF mid-FSM: sets reconfigWanted without corrupting current FSM.
    s.setWifiCoex(false);
    CHECK(s.reconfigWanted && s.fsm == kCoexFsmWaitDisableCc);

    // Complete current cycle -> automatically queues follow-up cycle for reconfigWanted.
    const uint8_t ccExtEn[6] = {0x0e, 0x04, 0x01, 0x42, 0x20, 0x00};
    const uint8_t ccExtPar[6] = {0x0e, 0x04, 0x01, 0x41, 0x20, 0x00};
    CHECK(s.shouldSwallowEvent(ccExtEn, sizeof(ccExtEn)));
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 12u);
    CHECK(s.shouldSwallowEvent(ccExtPar, sizeof(ccExtPar)));
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 10u && std::memcmp(out, extEnable, sizeof(extEnable)) == 0);
    CHECK(s.shouldSwallowEvent(ccExtEn, sizeof(ccExtEn)));
    CHECK(s.fsm == kCoexFsmSendDisable && s.updatePending && !s.reconfigWanted);

    // Disable CC error (status 0x0C) aborts FSM cleanly without stranding swallowOpcode.
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 10u);
    const uint8_t ccErr[6] = {0x0e, 0x04, 0x01, 0x42, 0x20, 0x0c};
    CHECK(s.shouldSwallowEvent(ccErr, sizeof(ccErr)));
    CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && s.swallowOpcode == 0u);
  }
}

static void testMidFsmHostDisableAndTxErrorRecovery()
{
  // 1. Host sends enable=0 (both legacy 0x200C and ext 0x2042) during EVERY mid-FSM state:
  //    WaitDisableCc, SendParams, WaitParamsCc, and SendEnable.
  //    Step 3 MUST NEVER emit enable=1 behind the host's back.
  enum CancelStage { kAtWaitDisableCc, kAtSendParams, kAtWaitParamsCc, kAtSendEnable };
  for (bool ext : {false, true}) {
    for (CancelStage stage : {kAtWaitDisableCc, kAtSendParams, kAtWaitParamsCc, kAtSendEnable}) {
      BtCoexState s;
      uint8_t params[12] = {};
      size_t paramsLen = 0;
      uint8_t enOn[10] = {};
      uint8_t enOff[10] = {};
      size_t enLen = 0;
      uint8_t ccEn[6] = {0x0e, 0x04, 0x01, 0x00, 0x20, 0x00};
      uint8_t ccPar[6] = {0x0e, 0x04, 0x01, 0x00, 0x20, 0x00};
      if (!ext) {
        const uint8_t p[11] = {0x01, 0x0b, 0x20, 0x07, 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00};
        const uint8_t on[6] = {0x01, 0x0c, 0x20, 0x02, 0x01, 0x01};
        const uint8_t off[6] = {0x01, 0x0c, 0x20, 0x02, 0x00, 0x00};
        std::memcpy(params, p, sizeof(p)); paramsLen = sizeof(p);
        std::memcpy(enOn, on, sizeof(on)); std::memcpy(enOff, off, sizeof(off)); enLen = sizeof(on);
        ccEn[3] = 0x0cu; ccPar[3] = 0x0bu;
      } else {
        const uint8_t p[12] = {0x01, 0x41, 0x20, 0x08, 0x01, 0x00, 0x01, 0x01, 0x30, 0x00, 0x30, 0x00};
        const uint8_t on[10] = {0x01, 0x42, 0x20, 0x06, 0x01, 0x01, 0x10, 0x00, 0x20, 0x00};
        const uint8_t off[10] = {0x01, 0x42, 0x20, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        std::memcpy(params, p, sizeof(p)); paramsLen = sizeof(p);
        std::memcpy(enOn, on, sizeof(on)); std::memcpy(enOff, off, sizeof(off)); enLen = sizeof(on);
        ccEn[3] = 0x42u; ccPar[3] = 0x41u;
      }
      CHECK(!s.filterHostTx(params, paramsLen));
      CHECK(!s.filterHostTx(enOn, enLen));
      s.setWifiCoex(true);

      uint8_t out[kCoexSavedCmdMax] = {};
      // Step 1: disable emitted -> WaitDisableCc
      CHECK(s.buildPendingUpdate(out, sizeof(out)) == enLen && out[4] == 0x00u);
      CHECK(s.fsm == kCoexFsmWaitDisableCc);
      if (stage == kAtWaitDisableCc) {
        CHECK(!s.filterHostTx(enOff, enLen));
        CHECK(!s.scanActive && !s.resumeScanAfterParams);
      }
      CHECK(s.shouldSwallowEvent(ccEn, sizeof(ccEn)));
      CHECK(s.fsm == kCoexFsmSendParams && s.updatePending);
      if (stage == kAtSendParams) {
        CHECK(!s.filterHostTx(enOff, enLen));
        CHECK(!s.scanActive && !s.resumeScanAfterParams);
      }

      // Step 2: clamped params emitted
      CHECK(s.buildPendingUpdate(out, sizeof(out)) == paramsLen);
      if (stage == kAtWaitDisableCc || stage == kAtSendParams) {
        CHECK(s.fsm == kCoexFsmIdle);
      } else {
        CHECK(s.fsm == kCoexFsmWaitParamsCc);
      }
      if (stage == kAtWaitParamsCc) {
        CHECK(!s.filterHostTx(enOff, enLen));
        CHECK(!s.scanActive && !s.resumeScanAfterParams);
      }
      CHECK(s.shouldSwallowEvent(ccPar, sizeof(ccPar)));

      if (stage == kAtSendEnable) {
        CHECK(s.fsm == kCoexFsmSendEnable && s.updatePending);
        CHECK(!s.filterHostTx(enOff, enLen));
      }

      // In ALL 4 cases, FSM is Idle with no pending Step 3 enable=1.
      CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && s.swallowOpcode == 0u);
      CHECK(s.buildPendingUpdate(out, sizeof(out)) == 0u);
    }
  }

  // Defense-in-depth: buildPendingUpdate at kCoexFsmSendEnable with !scanActive refuses to emit enable=1.
  {
    BtCoexState s;
    s.fsm = kCoexFsmSendEnable;
    s.updatePending = true;
    s.scanActive = false;
    uint8_t out[kCoexSavedCmdMax] = {};
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 0u);
    CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && s.swallowOpcode == 0u);
  }

  // 2. UART TX failure recovery: Sm8750Bluetooth.cpp clears swallowOpcode=0u externally mid-wait.
  //    Verify COEX_FSM self-heals from every kCoexFsmWait*Cc state and subsequent setWifiCoex() works.
  for (CoexFsmState waitState : {kCoexFsmWaitDisableCc, kCoexFsmWaitParamsCc, kCoexFsmWaitEnableCc}) {
    BtCoexState s;
    uint8_t params[11] = {0x01, 0x0b, 0x20, 0x07, 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00};
    uint8_t enable[6] = {0x01, 0x0c, 0x20, 0x02, 0x01, 0x01};
    CHECK(!s.filterHostTx(params, sizeof(params)));
    CHECK(!s.filterHostTx(enable, sizeof(enable)));
    s.setWifiCoex(true);

    uint8_t out[kCoexSavedCmdMax] = {};
    const uint8_t ccEn[6] = {0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00};
    const uint8_t ccPar[6] = {0x0e, 0x04, 0x01, 0x0b, 0x20, 0x00};
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u);
    if (waitState != kCoexFsmWaitDisableCc) {
      CHECK(s.shouldSwallowEvent(ccEn, sizeof(ccEn)));
      CHECK(s.buildPendingUpdate(out, sizeof(out)) == 11u);
    }
    if (waitState == kCoexFsmWaitEnableCc) {
      CHECK(s.shouldSwallowEvent(ccPar, sizeof(ccPar)));
      CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u);
    }
    CHECK(s.fsm == waitState && s.swallowOpcode != 0u);

    // Simulate Sm8750Bluetooth.cpp:1530 portSend failure clearing swallowOpcode directly.
    s.swallowOpcode = 0u;

    // Next tick calls setWifiCoex(true) with unchanged state: must self-heal to Idle without spinning.
    s.setWifiCoex(true);
    CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && !s.resumeScanAfterParams);
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 0u);

    // Subsequent coex toggle MUST NOT be wedged and cleanly starts a fresh 3-step FSM.
    s.setWifiCoex(false);
    CHECK(s.fsm == kCoexFsmSendDisable && s.updatePending);
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u && out[4] == 0x00u);
    CHECK(s.shouldSwallowEvent(ccEn, sizeof(ccEn)));
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 11u && rd16(out + 5) == 0x30u);
    CHECK(s.shouldSwallowEvent(ccPar, sizeof(ccPar)));
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u && std::memcmp(out, enable, sizeof(enable)) == 0);
    CHECK(s.shouldSwallowEvent(ccEn, sizeof(ccEn)));
    CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && s.swallowOpcode == 0u);
  }

  // 3. Self-heal via buildPendingUpdate() and filterHostTx() when swallowOpcode cleared mid-wait.
  {
    BtCoexState s;
    uint8_t params[11] = {0x01, 0x0b, 0x20, 0x07, 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00};
    uint8_t enable[6] = {0x01, 0x0c, 0x20, 0x02, 0x01, 0x01};
    uint8_t acl[9] = {0x02, 0x01, 0x20, 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef};
    uint8_t out[kCoexSavedCmdMax] = {};
    CHECK(!s.filterHostTx(params, sizeof(params)));
    CHECK(!s.filterHostTx(enable, sizeof(enable)));
    s.setWifiCoex(true);
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u);
    s.swallowOpcode = 0u;
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 0u);
    CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && !s.resumeScanAfterParams);

    s.setWifiCoex(false);
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u);
    s.swallowOpcode = 0u;
    CHECK(!s.filterHostTx(acl, sizeof(acl)));
    CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && !s.resumeScanAfterParams);
  }

  // 4. Host enable=0 + coex toggle during WaitParamsCc finishes at Idle and arms 1-step SendParams (never SendEnable).
  {
    BtCoexState s;
    uint8_t params[11] = {0x01, 0x0b, 0x20, 0x07, 0x01, 0x30, 0x00, 0x30, 0x00, 0x00, 0x00};
    uint8_t enOn[6] = {0x01, 0x0c, 0x20, 0x02, 0x01, 0x01};
    uint8_t enOff[6] = {0x01, 0x0c, 0x20, 0x02, 0x00, 0x00};
    const uint8_t ccEn[6] = {0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00};
    const uint8_t ccPar[6] = {0x0e, 0x04, 0x01, 0x0b, 0x20, 0x00};
    uint8_t out[kCoexSavedCmdMax] = {};
    CHECK(!s.filterHostTx(params, sizeof(params)));
    CHECK(!s.filterHostTx(enOn, sizeof(enOn)));
    s.setWifiCoex(true);
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 6u);
    CHECK(s.shouldSwallowEvent(ccEn, sizeof(ccEn)));
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 11u);
    CHECK(s.fsm == kCoexFsmWaitParamsCc);
    // Host stops scanning, then Wi-Fi coex drops while still waiting for params CC.
    CHECK(!s.filterHostTx(enOff, sizeof(enOff)));
    s.setWifiCoex(false);
    CHECK(s.reconfigWanted && !s.scanActive && !s.resumeScanAfterParams);
    CHECK(s.shouldSwallowEvent(ccPar, sizeof(ccPar)));
    // Must advance to 1-step SendParams (restore unclamped), NEVER SendEnable!
    CHECK(s.fsm == kCoexFsmSendParams && s.updatePending && !s.reconfigWanted);
    CHECK(s.buildPendingUpdate(out, sizeof(out)) == 11u && rd16(out + 5) == 0x30u);
    CHECK(s.fsm == kCoexFsmIdle);
    CHECK(s.shouldSwallowEvent(ccPar, sizeof(ccPar)));
    CHECK(s.fsm == kCoexFsmIdle && !s.updatePending && s.swallowOpcode == 0u);
  }
}

int main()
{
  testLegacy200b();
  testExtended2041();
  testStateCacheRestoreAndSwallow();
  testThreeStepCoexFsm();
  testMidFsmHostDisableAndTxErrorRecovery();
  if (gFailures) {
    std::fprintf(stderr, "FAIL: bt_coex_host (%u/%u failed)\n", gFailures, gChecks);
    return 1;
  }
  std::printf("PASS: bt_coex_host (%u checks)\n", gChecks);
  return 0;
}
