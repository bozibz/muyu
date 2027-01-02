// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for drivers/soc/ufs/UfsReset.h (resetAndRestore, snapshot, linkRestore).
#include <cassert>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "UfsReset.h"

namespace {

struct FakeResetPort {
  std::map<unsigned, uint32_t> regs;
  std::map<uint16_t, uint32_t> localAttrs;
  std::map<uint16_t, uint32_t> peerAttrs;
  std::vector<uint32_t> uicLog;
  int failHceStopRemaining = 0;
  int failLinkStartupRemaining = 0;
  int failStartQueueRemaining = 0;
  int failNopRemaining = 0;
  uint32_t fDeviceInitPolls = 2;
  uint32_t bCurrentPowerMode = 0x11;
  int turFailuresBeforeGood = 1;
  int failPhyReinitRemaining = 0;
  unsigned phyReinitCalls = 0;
  bool phyReinitSawHceAndVendor = false;
  bool requirePhyBeforeLinkStartup = false;
  bool phyReady = true;
  unsigned failedCalls = 0;
  bool ssuSent = false;
  bool sawAdaptInitial = false;
  bool sawAdaptNo = false;
  uint32_t lastFailedStepIs = 0;
  std::string lastFailedStep;

  void seedDefault (uint32_t gear = 5)
  {
    regs[0x30] = 0x0f;  // DP + UTRLRDY + UTMRLRDY + UCRDY
    regs[0x34] = 1;
    for (unsigned i = 0; i < ufs_reset::kVendors; ++i) regs[ufs_reset::kVendor[i]] = 0x100 + i;
    for (unsigned i = 0; i < ufs_reset::kLocals; ++i) localAttrs[ufs_reset::kLocal[i].id] = 0x20 + i;
    localAttrs[ufs_reset::kAttrTxGear] = gear;
    localAttrs[ufs_reset::kAttrRxGear] = gear;
    localAttrs[ufs_reset::kAttrPwrMode] = 0x11;
    for (unsigned i = 0; i < ufs_reset::kPeers; ++i) peerAttrs[ufs_reset::kPeer[i]] = 0x40 + i;
  }

  uint32_t read32 (unsigned off) { return regs[off]; }
  void write32 (unsigned off, uint32_t v)
  {
    regs[off] = v;
    if (off == 0x34 && v == 0 && failHceStopRemaining <= 0) {
      // Simulate controller reset clearing vendor registers.
      for (unsigned i = 0; i < ufs_reset::kVendors; ++i) regs[ufs_reset::kVendor[i]] = 0;
    }
  }
  void delayUs (unsigned) {}
  void sleepMs (unsigned) {}
  bool waitRegister (unsigned off, uint32_t mask, uint32_t val, unsigned)
  {
    if (off == 0x34 && val == 0 && failHceStopRemaining > 0) {
      --failHceStopRemaining;
      return false;
    }
    return (regs[off] & mask) == val;
  }
  bool uic (uint32_t cmd, uint32_t arg1, uint32_t arg3, uint32_t *val, uint32_t follow, const char **why)
  {
    uicLog.push_back (cmd);
    const uint16_t attr = static_cast<uint16_t> (arg1 >> 16);
    if (cmd == 0x01) { if (val) *val = localAttrs[attr]; return true; }
    if (cmd == 0x03) { if (val) *val = peerAttrs[attr]; return true; }
    if (cmd == 0x02) {
      if (attr == ufs_reset::kAttrAdapt) {
        if (arg3 == 1) sawAdaptInitial = true;
        if (arg3 == 3) sawAdaptNo = true;
      }
      if (attr == ufs_reset::kAttrPwrMode) assert (follow == ufs_reset::kIsUpms);
      localAttrs[attr] = arg3;
      return true;
    }
    if (cmd == 0x04) { peerAttrs[attr] = arg3; return true; }
    if (cmd == 0x16) {
      if (requirePhyBeforeLinkStartup && !phyReady) {
        *why = "PHY lost CX state (link startup failed)";
        return false;
      }
      if (failLinkStartupRemaining > 0) {
        --failLinkStartupRemaining;
        *why = "link startup failed";
        return false;
      }
      regs[0x30] |= 1;  // DP
      return true;
    }
    *why = "unexpected uic";
    return false;
  }
  bool startQueue (const char **why)
  {
    if (failStartQueueRemaining > 0) { --failStartQueueRemaining; *why = "queue"; return false; }
    return true;
  }
  bool nop (uint32_t)
  {
    if (failNopRemaining > 0) { --failNopRemaining; return false; }
    return true;
  }
  bool query (uint8_t opcode, uint8_t idn, uint32_t *val)
  {
    if (opcode == 0x06 && idn == 0x01) return true;
    if (opcode == 0x05 && idn == 0x01) {
      *val = fDeviceInitPolls ? (fDeviceInitPolls-- > 1 ? 1U : 0U) : 0U;
      return true;
    }
    if (opcode == 0x03 && idn == 0x02) { *val = bCurrentPowerMode; return true; }
    return false;
  }
  int scsi (uint8_t lun, const uint8_t *cdb, unsigned len, uint32_t *status)
  {
    *status = 0;
    if (lun == 0xd0 && len == 6 && cdb[0] == 0x1b) { ssuSent = true; bCurrentPowerMode = 0x11; return 0; }
    if (lun == 0 && len == 6 && cdb[0] == 0x00) {
      if (turFailuresBeforeGood > 0) { --turFailuresBeforeGood; *status = 2; return 1; }
      return 0;
    }
    return -1;
  }
  void failed (unsigned, const char *step, const char *) { ++failedCalls; lastFailedStep = step; }
  bool phyReinit (const char **why)
  {
    ++phyReinitCalls;
    phyReinitSawHceAndVendor = (regs[0x34] == 1) && (regs[ufs_reset::kVendor[0]] == 0x100);
    if (failPhyReinitRemaining > 0) {
      --failPhyReinitRemaining;
      *why = "PHY PLL lock timeout";
      return false;
    }
    phyReady = true;
    return true;
  }
};

void testHappyPathAndVendorRestore ()
{
  FakeResetPort port;
  port.seedDefault (5);  // HS-G5 -> expects PA_INITIAL_ADAPT (1)
  port.bCurrentPowerMode = 0x22;  // forces START STOP UNIT wake
  const ufs_reset::Snapshot snap = ufs_reset::take (port);
  assert (snap.taken);
  assert (snap.localOk == ((1U << ufs_reset::kLocals) - 1U));
  assert (snap.peerOk == ((1U << ufs_reset::kPeers) - 1U));

  const char *step = "", *why = "";
  bool stopped = false;
  unsigned attempts = 0;
  assert (ufs_reset::resetAndRestore (port, snap, &step, &why, &stopped, &attempts));
  assert (stopped && attempts == 1 && port.failedCalls == 0);
  assert (port.sawAdaptInitial && !port.sawAdaptNo);
  assert (port.ssuSent);
  for (unsigned i = 0; i < ufs_reset::kVendors; ++i) {
    assert (port.regs[ufs_reset::kVendor[i]] == snap.vendor[i]);
  }
}

void testLowGearUsesNoAdapt ()
{
  FakeResetPort port;
  port.seedDefault (3);  // HS-G3 -> expects PA_NO_ADAPT (3)
  const ufs_reset::Snapshot snap = ufs_reset::take (port);
  const char *step = "", *why = "";
  bool stopped = false;
  unsigned attempts = 0;
  assert (ufs_reset::resetAndRestore (port, snap, &step, &why, &stopped, &attempts));
  assert (port.sawAdaptNo && !port.sawAdaptInitial);
}

void testNoSnapshotFailsWithoutStopping ()
{
  FakeResetPort port;
  port.seedDefault ();
  ufs_reset::Snapshot empty;
  const char *step = "", *why = "";
  bool stopped = true;
  unsigned attempts = 0;
  assert (!ufs_reset::resetAndRestore (port, empty, &step, &why, &stopped, &attempts));
  assert (!stopped && attempts == ufs_reset::kHostResets);
}

void testRetrySucceedsAndExhaustionTracksStopped ()
{
  {
    FakeResetPort port;
    port.seedDefault ();
    const ufs_reset::Snapshot snap = ufs_reset::take (port);
    port.failStartQueueRemaining = 2;
    port.failLinkStartupRemaining = 1;
    port.failNopRemaining = 3;
    const char *step = "", *why = "";
    bool stopped = false;
    unsigned attempts = 0;
    assert (ufs_reset::resetAndRestore (port, snap, &step, &why, &stopped, &attempts));
    assert (stopped && attempts == 3 && port.failedCalls == 2);
  }
  {
    FakeResetPort port;
    port.seedDefault ();
    const ufs_reset::Snapshot snap = ufs_reset::take (port);
    port.failHceStopRemaining = ufs_reset::kHostResets;
    const char *step = "", *why = "";
    bool stopped = false;
    unsigned attempts = 0;
    assert (!ufs_reset::resetAndRestore (port, snap, &step, &why, &stopped, &attempts));
    assert (!stopped && attempts == ufs_reset::kHostResets && port.failedCalls == ufs_reset::kHostResets);
  }
}

void testLinkRestoreFallback ()
{
  struct FakeLink {
    bool up;
    unsigned recovers = 0;
    bool recoverOk = true;
    bool linkUp () { return up; }
    bool recover () { ++recovers; return recoverOk; }
  };
  FakeLink a { true };
  assert (ufs_reset::linkRestore (a) && a.recovers == 0);
  FakeLink b { false, 0, true };
  assert (ufs_reset::linkRestore (b) && b.recovers == 1);
  FakeLink c { false, 0, false };
  assert (!ufs_reset::linkRestore (c) && c.recovers == 1);
}

void testColdPhyReinitOrderAndRetries ()
{
  // Successful cold PHY reinit runs after HCE=1 and vendor register restore, before link startup.
  FakeResetPort port;
  port.seedDefault (5);
  const ufs_reset::Snapshot snap = ufs_reset::take (port);
  port.requirePhyBeforeLinkStartup = true;
  port.phyReady = false;
  port.failPhyReinitRemaining = 1;  // transient failure on attempt 1 -> succeeds on attempt 2
  const char *step = "", *why = "";
  bool stopped = false;
  unsigned attempts = 0;
  auto phyHook = [&port] (const char **w) { return port.phyReinit (w); };
  assert (ufs_reset::resetAndRestoreWithPhy (port, snap, true, phyHook, &step, &why, &stopped, &attempts));
  assert (stopped && attempts == 2 && port.phyReinitCalls == 2);
  assert (port.phyReinitSawHceAndVendor && port.phyReady);

  // Bounded failure when PHY reinit keeps failing.
  FakeResetPort dead;
  dead.seedDefault (5);
  const ufs_reset::Snapshot deadSnap = ufs_reset::take (dead);
  dead.failPhyReinitRemaining = ufs_reset::kHostResets + 5;
  auto deadPhy = [&dead] (const char **w) { return dead.phyReinit (w); };
  assert (!ufs_reset::resetAndRestoreWithPhy (dead, deadSnap, true, deadPhy, &step, &why, &stopped, &attempts));
  assert (attempts == ufs_reset::kHostResets && dead.phyReinitCalls == ufs_reset::kHostResets);
  assert (std::string (step) == "PHY cold reinit");
}

void testResumeLinkCxCollapsePaths ()
{
  struct ScriptedResumePort {
    bool linkUpResult = false;
    bool coldResult = true;
    unsigned linkUpCalls = 0;
    unsigned coldCalls = 0;
    bool lastColdPhy = false;
    unsigned fakeAttempts = 1;
    bool linkUp () { ++linkUpCalls; return linkUpResult; }
    bool coldRebuild (bool coldPhy, unsigned *attempts)
    {
      ++coldCalls;
      lastColdPhy = coldPhy;
      if (attempts) *attempts = fakeAttempts;
      return coldResult;
    }
  };

  // 1. Warm wake: HC retained + Hibern8 exit succeeds on single attempt; no cold rebuild.
  {
    ScriptedResumePort p { true, false };
    ufs_reset::ResumeOutcome out;
    assert (ufs_reset::resumeLink (p, true, false, &out));
    assert (out.path == ufs_reset::ResumePath::LinkUp && out.recovered);
    assert (out.attemptedLinkUp && !out.attemptedColdRebuild);
    assert (p.linkUpCalls == 1 && p.coldCalls == 0);
  }
  // 2. True CX collapse (HC sentinel lost): skips DME_HIBERNATE_EXIT, goes straight to cold rebuild with coldPhy=true.
  {
    ScriptedResumePort p { false, true };
    ufs_reset::ResumeOutcome out;
    assert (ufs_reset::resumeLink (p, false, true, &out));
    assert (out.path == ufs_reset::ResumePath::ColdAfterHcLoss && out.recovered);
    assert (!out.attemptedLinkUp && out.attemptedColdRebuild && out.coldPhy);
    assert (p.linkUpCalls == 0 && p.coldCalls == 1 && p.lastColdPhy);
  }
  // 3. HC retained, DME_HIBERNATE_EXIT failed (PHY lost power): tries linkUp ONCE (not 5x), escalates to cold rebuild.
  {
    ScriptedResumePort p { false, true };
    ufs_reset::ResumeOutcome out;
    assert (ufs_reset::resumeLink (p, true, true, &out));
    assert (out.path == ufs_reset::ResumePath::ColdAfterExitFail && out.recovered);
    assert (out.attemptedLinkUp && out.attemptedColdRebuild && out.coldPhy);
    assert (p.linkUpCalls == 1 && p.coldCalls == 1 && p.lastColdPhy);
  }
  // 4. Bounded failure: both Hibern8 exit and cold rebuild fail -> returns false cleanly (no hang / infinite retry).
  {
    ScriptedResumePort p { false, false, 0, 0, false, ufs_reset::kHostResets };
    ufs_reset::ResumeOutcome out;
    assert (!ufs_reset::resumeLink (p, true, false, &out));
    assert (out.path == ufs_reset::ResumePath::Failed && !out.recovered);
    assert (out.attemptedLinkUp && out.attemptedColdRebuild && out.coldPhy);
    assert (out.coldAttempts == ufs_reset::kHostResets);
    assert (p.linkUpCalls == 1 && p.coldCalls == 1);
  }
  // 5. End-to-end: Hibern8 exit fail -> resetAndRestoreWithPhy -> PHY reinit -> full recovery.
  {
    FakeResetPort hw;
    hw.seedDefault (5);
    const ufs_reset::Snapshot snap = ufs_reset::take (hw);
    // Simulate CX collapse wiping vendor registers and PHY state.
    for (unsigned i = 0; i < ufs_reset::kVendors; ++i) hw.regs[ufs_reset::kVendor[i]] = 0;
    hw.regs[0x34] = 0;
    hw.requirePhyBeforeLinkStartup = true;
    hw.phyReady = false;
    struct EndToEndPort {
      FakeResetPort &hw;
      const ufs_reset::Snapshot &snap;
      bool linkUp () { return false; }  // DME_HIBERNATE_EXIT failed
      bool coldRebuild (bool coldPhy, unsigned *attempts)
      {
        const char *step = "", *why = "";
        bool stopped = false;
        auto phy = [this] (const char **w) { return hw.phyReinit (w); };
        return ufs_reset::resetAndRestoreWithPhy (hw, snap, coldPhy, phy, &step, &why, &stopped, attempts);
      }
    } e2e { hw, snap };
    ufs_reset::ResumeOutcome out;
    assert (ufs_reset::resumeLink (e2e, false, true, &out));
    assert (out.path == ufs_reset::ResumePath::ColdAfterHcLoss && out.recovered && out.coldAttempts == 1);
    assert (hw.phyReinitCalls == 1 && hw.phyReady && hw.regs[0x34] == 1);
    for (unsigned i = 0; i < ufs_reset::kVendors; ++i) assert (hw.regs[ufs_reset::kVendor[i]] == snap.vendor[i]);
  }
  // 6. End-to-end bounded failure when PHY truly lost power and no PHY reinit is available.
  {
    FakeResetPort hw;
    hw.seedDefault (5);
    const ufs_reset::Snapshot snap = ufs_reset::take (hw);
    hw.requirePhyBeforeLinkStartup = true;
    hw.phyReady = false;
    struct NoPhyPort {
      FakeResetPort &hw;
      const ufs_reset::Snapshot &snap;
      bool linkUp () { return false; }
      bool coldRebuild (bool coldPhy, unsigned *attempts)
      {
        const char *step = "", *why = "";
        bool stopped = false;
        auto noopPhy = [] (const char **) { return true; };
        return ufs_reset::resetAndRestoreWithPhy (hw, snap, coldPhy, noopPhy, &step, &why, &stopped, attempts);
      }
    } nophy { hw, snap };
    ufs_reset::ResumeOutcome out;
    assert (!ufs_reset::resumeLink (nophy, true, true, &out));
    assert (out.path == ufs_reset::ResumePath::Failed && out.coldAttempts == ufs_reset::kHostResets);
  }
}

}  // namespace

int main ()
{
  testHappyPathAndVendorRestore ();
  testLowGearUsesNoAdapt ();
  testNoSnapshotFailsWithoutStopping ();
  testRetrySucceedsAndExhaustionTracksStopped ();
  testLinkRestoreFallback ();
  testColdPhyReinitOrderAndRetries ();
  testResumeLinkCxCollapsePaths ();
  return 0;
}
