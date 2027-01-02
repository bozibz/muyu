# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the real slice worker's panelWake against the SM8635 register model.
Optionally pass the build's native-kexts-16k/include directory for ErhaiDpuBoard.h.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

tests = Path(__file__).resolve().parent
source = (tests.parent / "DpuSlices.cpp").read_text()
entry = source[source.index("bool restoreIdleBeforeCold()"):
               source.index("// The DRAM first")]
dispatch = source[source.index("__attribute__((noinline)) IOReturn transition("):
                  source.index("__attribute__((noinline)) void serve()")]
worker = entry + source[source.index("__attribute__((noinline)) bool panelWake()"):
                source.index("__attribute__((noinline)) void panelStart()")] + dispatch
# Exercise the live entrypoint as well. A test calling transition() directly
# cannot see platform callbacks consumed by an earlier scanout-only branch.
router = source[source.rindex("bool dpuSlicesPlatformFunction("):]
router = router[:router.index("\nvoid dpuSlicesSleepStatus(")]
first_unrelated = router.index('  if (name->isEqualTo("PianoDpuCabc"))')
panel = router.index('  if (suspend || resume || name->isEqualTo("PianoDpuPanel"))')
declarations = router.find('  const bool suspend =', first_unrelated)
router = router[:first_unrelated] + '  (void)p2; (void)p3;\n' + router[declarations if declarations >= 0 else panel:]
harness = r"""
#define main original_cold_tests
#include "dpu_cold_o81_host.cpp"
#undef main
#include "../DpuIdleBandwidth.h"
#include "../DpuIdleWorker.h"
#include "../DpuSleep.h"
#include "../DpuSleepScanout.h"
namespace {
using namespace pianodpu::slices;
struct {
  bool ready, lastMmcxBusy, vddioOn, mmcxDropped, drv2SleepDropped, dispRscDropped;
  const char *lastError;
} gColdRt{};
bool busy, quiesced;
struct ScopedPanelPowerGate { ~ScopedPanelPowerGate() {} };
bool gSleepScanoutStopped;
unsigned gHz = 120;
pianodpu::sleep_scanout::State gSleepState{};
pianodpu::sleep_scanout::PanelWakeRecoveryResult recoverSleepScanoutWake() { return {}; }
bool mm0Ok = true, busOk = true, gRefreshBroken;
unsigned restoreAttempts, switchAttempts;
struct Model : MockIo {
  bool voteModeBandwidth(const Mode &target, unsigned peak, bool blanked) {
    CHECK(target.hz == 120u && peak == 120u && blanked && busOk);
    return mm0Ok;
  }
  uint64_t pollDeadline(uint32_t d) { return us + d; }
  void pollWait(uint64_t end, bool) { if (us < end) us = end; }
  bool wr(uint64_t pa, uint32_t value, int = -1) { return MockIo::wr(pa, value); }
  bool dispRscMmcxVote(bool on) {
    if (on && busy) {
      gColdRt.lastMmcxBusy = gColdRt.mmcxDropped = true;
      return false;
    }
    return MockIo::dispRscMmcxVote(on);
  }
} gColdIo;
Model &gIo = gColdIo;
ColdConfig gColdCfg{};
Snapshot snap, *gColdSnap = &snap;
bool gPanelBroken, gAsleep, gEnginesStopped, gScanoutActive, gColdActiveSleep;
bool gAwaitingFrames, gColdLastBusy;
unsigned gFrameStalls, gLateWakes, gColdWakes, unpauses, preflights;
char gColdDiagBuf[1024], gColdFailReasonBuf[256], gColdMismatchBuf[512], gColdDsiProbeBuf[192];
int gLastCabcMode = -1, gColdBackend;
struct { bool pcc, nightShift; unsigned panel; } gA{};
dpusleep::Gate gSleepGate;
bool gColdRequested = true, drain = true, internal = true;
unsigned gSystemDepth = 2, gRestoredSleeps, gSleeps, gColdSleeps;
char gPanelFailure[160];
cold::ColdFallbackTracker gColdFallback;
bool flipPanelBegin() { return drain; }
bool flipDisplayRateVote(unsigned hz) {
  CHECK(drain && gSleepGate.blanked && gSleepGate.systemOff && !quiesced && gScanoutActive);
  CHECK(hz == 120u && gHz == 60u);
  ++restoreAttempts;
  return busOk;
}
bool internalOnly() { return internal; }
using IOReturn = int;
constexpr int kIOReturnSuccess = 0, kIOReturnBusy = 1, kIOReturnIOError = 2;
namespace coldio { const char *mmcxContentionReason(decltype(gColdRt)&, bool*) { return nullptr; } }
struct ScopedFlipLock { ~ScopedFlipLock() {} };
LivePath gPath{};
panel::Options gPanelOptions{};
panel::Fetch gPanelFetch{};
namespace coldio { void mmcxVote(decltype(gColdRt)&, int, bool) {} }
void piano_s2idle_set_display_quiesced(bool q) { quiesced = q; }
void flipPanelEnd(bool paused, bool woke=false) { if (!paused && woke) ++unpauses; }
unsigned flipPendingUnderruns(bool) { return 0; }
bool voteFails;
BeforeScanoutResult beforeScanout(const char*, bool = false) {
  ++preflights;
  BeforeScanoutResult r{};
  r.addr = 0x30058;
  r.settled = !voteFails;
  return r;
}
void coldFailFallback(const char*, bool) {}
void setColdFailReason(const char*) {}
void publish() {}
bool reread(const char*) { return true; }
void pccUpdate(bool, const char*, bool) {}
void note(const char*, ...) {}
struct OSSymbol {
  const char *value;
  bool isEqualTo(const char *other) const { return strcmp(value, other) == 0; }
};
constexpr int kIOReturnUnsupported = 3, kIOReturnNotReady = 4, kIOReturnTimeout = 5;
constexpr int THREAD_UNINT = 0, THREAD_AWAKENED = 1, kMillisecondScale = 1000000;
int lockWord, *gLock = &lockWord;
int piano_dpu_slices_stage = 6, scanStops, scanResumes;
struct {
  bool wake, panelWaiting, panelDone;
  int panelCalls, panelWant;
  idlerefresh::Worker idle;
  IOReturn panelResult;
} gS{};
void sleepScanoutPreSleep() { if (!gA.panel) ++scanStops; }
void sleepScanoutPostResume() { if (!gA.panel) ++scanResumes; }
void IOLockLock(int *) {}
void IOLockUnlock(int *) {}
idlerefresh::Bandwidth gIdleBandwidth;
enum class SwitchOwner { Manual, Idle, Suspend };
bool doSwitch(unsigned hz, const char *reason, SwitchOwner owner) {
  ++switchAttempts;
  CHECK(busOk && mm0Ok && !gIdleBandwidth.restorePending && gS.idle.ownsDrop());
  CHECK(hz == 120u && !strcmp(reason, "idle-suspend") && owner == SwitchOwner::Suspend);
  gS.idle.applied(hz, 2000, 90000);
  gHz = hz;
  return true;
}
// WORKER
void IOLockSleep(int *, void *, int) { CHECK(false); gS.panelDone = true; }
int IOLockSleepDeadline(int *, void *, uint64_t, int) { CHECK(false); return 0; }
void clock_interval_to_deadline(unsigned, int, uint64_t *out) { *out = 1; }
void IOLockWakeup(int *, void *p, bool) {
  if (p != &gS) return;
  CHECK(gS.panelWaiting && !gS.panelDone && gS.wake);
  gS.panelResult = transition(dpusleep::Request(gS.panelWant));
  gS.panelWant = -1;
  gS.panelDone = true;
  gS.wake = false;
}
// ROUTER
int viaPlatform(const char *name, bool show = false) {
  OSSymbol symbol{name};
  IOReturn result = -1;
  CHECK(dpuSlicesPlatformFunction(&symbol, show ? &lockWord : nullptr, nullptr, nullptr, &result));
  return result;
}
void prepare() {
  gColdIo = Model{};
  snap = {};
  gColdRt = {};
  seedSm8635State(gColdIo, gColdCfg);
  const char *why = nullptr;
  CHECK(capture(gColdIo, gColdCfg, kMdssDepth, snap, &why));
  CHECK(powerOff(gColdIo, gColdCfg, snap).ok);
  gAsleep = gColdActiveSleep = gEnginesStopped = quiesced = true;
  gPanelBroken = gAwaitingFrames = gScanoutActive = busy = false;
  unpauses = preflights = gLateWakes = gFrameStalls = gColdWakes = 0;
}
}
int main() {
  using dpusleep::Request;
  gA.panel = 0;
  CHECK(!viaPlatform("IOPlatformSleepAction") && scanStops == 1);
  CHECK(!viaPlatform("IOPlatformWakeAction") && scanResumes == 1);
  CHECK(gS.panelCalls == 0);
  gA.panel = cold::kPanelSleepCold;
  // A suspend arriving before a certified blank must not power off the panel.
  CHECK(!viaPlatform("IOPlatformSleepAction") && gSleepGate.systemOff && !gAsleep);
  CHECK(!viaPlatform("IOPlatformWakeAction") && !gSleepGate.systemOff);
  CHECK(gS.panelCalls == 2 && scanStops == 1 && scanResumes == 1);
  gColdRt.ready = gScanoutActive = true;
  seedSm8635State(gColdIo, gColdCfg);
  const auto initial = gColdIo.writeSeq;
  CHECK(!transition(Request::blank) && gSleepGate.blanked && !gAsleep);
  CHECK(!transition(Request::show) && !gSleepGate.blanked);
  CHECK(!transition(Request::blank));
  internal = false;
  CHECK(!transition(Request::suspend) && !gAsleep);
  CHECK(!transition(Request::resume));
  internal = true;
  drain = false;
  CHECK(!transition(Request::suspend) && !gAsleep);
  CHECK(!transition(Request::resume));
  CHECK(initial == gColdIo.writeSeq);
  CHECK(!restoreAttempts);
  drain = true;
  const idlerefresh::Limits limits{60u, true, true, false, 1000u, 200u};
  gS.idle.start(limits, 1, 60, 0);
  gHz = 60;
  CHECK(restoreIdleBeforeCold() && !restoreAttempts && gHz == 60); // pinned
  auto idleDrop = [&] {
    gS.idle.start(limits, 1, 120, 0);
    CHECK(gS.idle.begin(1000).targetHz == 60);
    gS.idle.applied(60, 1100, 100000);
    gHz = 60;
  };
  idleDrop();
  CHECK(!restoreIdleBeforeCold() && !restoreAttempts); // only blank, not suspended
  gIdleBandwidth.restorePending = true;
  for (int i = 0; i < 2; ++i) {
    busOk = i != 0;
    mm0Ok = i != 1;
    CHECK(!transition(Request::suspend) && !gAsleep && !quiesced && gScanoutActive);
    CHECK(!switchAttempts && gHz == 60 && initial == gColdIo.writeSeq);
    CHECK(gIdleBandwidth.restorePending && gIdleBandwidth.disabled);
    CHECK(!transition(Request::resume));
  }
  CHECK(restoreAttempts == 2 && gIdleBandwidth.failures == 2);
  busOk = mm0Ok = true;
  gColdIo.forceVbifHaltTimeout = true;
  CHECK(!transition(Request::suspend) && !gPanelBroken && !gAsleep && gScanoutActive);
  CHECK(!quiesced && gRestoredSleeps == 1 && !gColdIo.ctlSwResetCount);
  CHECK(!gIdleBandwidth.restorePending && switchAttempts == 1 && gHz == 120);
  CHECK(!transition(Request::resume));
  CHECK(!transition(Request::show));
  gColdIo = Model{};
  seedSm8635State(gColdIo, gColdCfg);
  idleDrop(); // same restore even with idle bandwidth scaling disabled
  CHECK(!viaPlatform("PianoDpuPanel"));
  CHECK(!viaPlatform("IOPlatformSleepAction") && gColdActiveSleep && quiesced);
  CHECK(restoreAttempts == 4 && switchAttempts == 2 && snap.rateHz == 120);
  const auto paused = gColdIo.writeSeq;
  CHECK(viaPlatform("PianoDpuPanel", true) == kIOReturnBusy);
  CHECK(!viaPlatform("IOPlatformWakeAction") && gAsleep && paused == gColdIo.writeSeq);
  CHECK(!viaPlatform("PianoDpuPanel", true) && !gAsleep && !quiesced && gScanoutActive);
  CHECK(gS.panelCalls == 7 && !gS.panelWaiting && scanStops == 1 && scanResumes == 1);
  CHECK(gColdSleeps == 1 && gColdWakes == 1);
  for (unsigned n = 0; n < 1024; ++n) {
    prepare();
    gColdIo.forceStallIntfMask = 1 + n % 3;
    CHECK(!panelWake());
    CHECK(gAwaitingFrames && !gPanelBroken && gAsleep && !quiesced);
    const auto writes = gColdIo.writeSeq;
    const auto cmds = gColdIo.dcsLog.size();
    for (unsigned i = 0; i < n % 6; ++i) {
      CHECK(!panelWake());
      CHECK(gColdIo.writeSeq == writes && !unpauses && !gScanoutActive);
    }
    gColdIo.forceStallIntfMask = 0;
    gColdIo.mockFrame[0] = UINT32_MAX;
    CHECK(panelWake());
    CHECK(!gAwaitingFrames && !gAsleep && gScanoutActive && gLateWakes == 1);
    CHECK(panelWake() && gColdWakes == 1 && unpauses == 1 && preflights == 1);
    CHECK(gColdIo.dcsLog.size() == cmds && gFrameStalls == 1 + n % 6);
  }
  prepare();
  voteFails = true;
  const auto beforeVote = gColdIo.writeSeq;
  CHECK(!panelWake() && quiesced && gColdActiveSleep && beforeVote == gColdIo.writeSeq);
  voteFails = false;
  CHECK(panelWake() && !quiesced && unpauses == 1);
  prepare();
  busy = true;
  CHECK(!panelWake() && gColdLastBusy && quiesced && !gPanelBroken);
  busy = false;
  CHECK(panelWake() && !quiesced && unpauses == 1);
  prepare();
  gColdIo.forceGdscUpTimeout = true;
  CHECK(!panelWake() && gPanelBroken && !unpauses);
  const auto writes = gColdIo.writeSeq;
  CHECK(!panelWake() && gColdIo.writeSeq == writes && !gScanoutActive);
  if (gFailures) return 1;
  puts("panelWake: 1024 delayed wakes, duplicate ON, MMCX busy and GDSC timeout passed");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    include = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(tmp)
    if len(sys.argv) == 1:
        repo = tests.parents[4]
        sys.path.insert(0, str(repo / "tools/build-support"))
        import dpu_board
        dpu_board.write_header(repo, include)
    src = Path(tmp) / "worker.cpp"
    src.write_text(harness.replace("// WORKER", worker).replace("// ROUTER", router))
    exe = Path(tmp) / "worker"
    subprocess.run(["clang++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", tests, "-I", include, src, "-o", exe], check=True)
    subprocess.run([exe], check=True)
