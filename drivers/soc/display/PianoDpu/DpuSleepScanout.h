// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8635 (muyu) DPU scanout sleep/wake state machine for s2idle (IOPlatformSleepAction / IOPlatformWakeAction).
// Ported cleanly from onepluspad-2pro-macos (drivers/soc/display/dpu/SleepScanout.h) and
// Snapdragon8Elite-Hackintosh (drivers/PianoDpu/DpuSlices.cpp) onto SM8635 cliffs hardware offsets
// verified in DpuHw.h, preserving DpuIrqGate.h Dekker __ATOMIC_SEQ_CST MDSS SPI 83 suppression,
// external DP safety (INTF0), and NativeGopDisplay::setPowerState (panelSleep/panelWake) idempotency.
//
// Portable (no kernel headers): host-tested in drivers/soc/display/PianoDpu/tests/dpu_sleep_scanout_host.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "DpuHw.h"
#include "DpuSurvey.h"

namespace pianodpu {
namespace sleep_scanout {

// Software priority in IOPlatformExpert sleep/wake action dispatch:
// strictly below GPU's 100000u so DPU sleeps AFTER GPU quiesces and wakes BEFORE GPU resumes.
constexpr uint32_t kPlatformActionPriority = 50000u;

// SM8635 cliffs MMIO pages derived directly from DpuHw.h / DpuSurvey.h so offsets can never drift.
constexpr uint64_t kGccDispPage = (kGcc + kGccDispAhb) & ~0xfffull;
constexpr uint32_t kGccDispPageSize = 0x1000u;
constexpr uint32_t kGccDispAhbOff = uint32_t((kGcc + kGccDispAhb) - kGccDispPage);  // 0x004

constexpr uint64_t kDispccPage = (kDispCc + kCcMdp) & ~0xfffull;                    // 0x0af08000
constexpr uint32_t kDispccPageSize = 0x2000u;                                       // covers 0x8000..0x9fff
constexpr uint32_t kDispccMdpOff = uint32_t((kDispCc + kCcMdp) - kDispccPage);      // 0x00c (SM8635 cliffs)
constexpr uint32_t kDispccAhbOff = uint32_t((kDispCc + kCcAhb) - kDispccPage);      // 0x0a4 (SM8635 cliffs)
constexpr uint32_t kDispccGdscOff = uint32_t((kDispCc + kCcMdssGdsc) - kDispccPage);// 0x1000

// Map INTF0 (DP) + INTF1 (DSI0) + INTF2 (DSI1) in one contiguous 3-page window (0x0ae35000 len 0x3000):
//   +0x0000: INTF0 (external DisplayPort)
//   +0x1000: INTF1 (internal CSOT O81 DSI0 master)
//   +0x2000: INTF2 (internal CSOT O81 DSI1 slave)
constexpr uint64_t kIntfWindowPage = (kMdp + kIntfBase) & ~0xfffull;                // 0x0ae35000
constexpr uint32_t kIntfWindowSize = 0x3000u;
constexpr uint32_t kIntf0BaseOff = 0x0000u;
constexpr uint32_t kIntf1BaseOff = kIntfStride;                                     // 0x1000
constexpr uint32_t kIntf2BaseOff = 2u * kIntfStride;                                // 0x2000
constexpr uint32_t kIntfTe = kIntfEn;                                               // 0x000
constexpr uint32_t kIntfCountEnOff = kIntfCountEn;                                  // 0x0a8
constexpr uint32_t kIntfFramesOff = kIntfFrameCount;                                // 0x0ac
constexpr uint32_t kIntfStatusOff = kIntfStatus;                                    // 0x26c

// Confirmation windows (> 1 frame at 90/120 Hz) matching Linux dpu_encoder_phys_vid.c enable_timing(0/1).
constexpr uint32_t kPollMaxMs = 40u;
constexpr uint32_t kConfirmWindowUs = 12000u;

// Symmetric IOPlatformSleepAction / IOPlatformWakeAction scanout quiesce is ONLY allowed when
// piano-dpu-panel=0 (unmanaged panel). When panelMode != 0 (e.g. piano-dpu-panel=1|2),
// NativeGopDisplay::setPanelPower -> panelSleep()/panelWake() owns full cold/light sleep/wake,
// so a competing IOPlatformWakeAction cold-on path inside IOPlatformActionsPostResume must NEVER run.
constexpr bool shouldArmSleepScanout(uint32_t bootArgEnabled, unsigned panelMode)
{
  return bootArgEnabled != 0u && panelMode == 0u;
}

struct DisplayPolicy {
  bool internalKnown = false;
  bool internalOff = false;
  bool externalActive = false;
  bool panelAlreadyStopped = false;  // true when NativeGopDisplay::setPowerState -> panelSleep() already ran
  bool panelManaged = false;         // true when piano-dpu-panel != 0 (panelSleep/panelWake owns sleep/wake)
};

enum class PolicyAction : uint8_t {
  KeepRunning = 0,
  AlreadyStopped = 1,
  StopEngines = 2,
};

// Idempotent pre-sleep policy:
//   - If panelSleep() already put the internal panel to sleep (gAsleep / gEnginesStopped / gColdActiveSleep),
//     return AlreadyStopped so IOPlatformSleepAction never touches collapsed MMIO or double-calls flipPanelBegin(),
//     and IOPlatformWakeAction never double-wakes or clobbers panel/backlight state.
//   - If piano-dpu-panel != 0 (panelManaged), panelSleep()/panelWake() owns sleep/wake exclusively; return
//     KeepRunning so IOPlatformSleepAction never races panelSleep() or hijacks cold sleep/wake.
//   - If external DP is actively scanning out (INTF0 running), return KeepRunning so MDSS/MMCX stay alive.
//   - If internal display power is unknown or still lit, return KeepRunning.
//   - Otherwise (internal display confirmed off, panel unmanaged and not yet stopped, no external DP), StopEngines.
constexpr PolicyAction evaluatePolicy(const DisplayPolicy &p)
{
  if (p.panelAlreadyStopped) return PolicyAction::AlreadyStopped;
  if (p.panelManaged) return PolicyAction::KeepRunning;
  if (p.externalActive) return PolicyAction::KeepRunning;
  if (!p.internalKnown || !p.internalOff) return PolicyAction::KeepRunning;
  return PolicyAction::StopEngines;
}

constexpr bool branchUsable(uint32_t cbcr)
{
  return cbcr != 0xffffffffu && (!(cbcr & 0x80000000u) || (cbcr & 3u) == 3u);
}

constexpr bool gdscPowered(uint32_t gdscr)
{
  return gdscr != 0xffffffffu && (gdscr & 0x80000000u) != 0;
}

struct GateRegs {
  uint32_t gccDispAhb = 0xffffffffu;
  uint32_t mdssGdsc = 0xffffffffu;
  uint32_t mdssAhb = 0xffffffffu;
  uint32_t mdssMdp = 0xffffffffu;
};

inline bool clockGateOpen(const GateRegs &g, const char **why)
{
  if (!branchUsable(g.gccDispAhb)) return why && (*why = "gcc-disp-ahb"), false;
  if (!gdscPowered(g.mdssGdsc)) return why && (*why = "mdss-gdsc"), false;
  if (!branchUsable(g.mdssAhb) || !branchUsable(g.mdssMdp)) return why && (*why = "mdss-clocks"), false;
  if (why) *why = "open";
  return true;
}

// Staged clock-gate probe: MUST check GCC_DISP_AHB first and return false immediately (zero DISP_CC
// reads!) whenever GCC_DISP_AHB is off/unusable, preventing unclocked DISP_CC bus hangs/SErrors
// when MMCX is collapsed. Also short-circuits before reading AHB/MDP CBCRs if MDSS GDSC is off.
template <class RdGcc, class RdDispcc>
inline bool probeClockGateOpen(RdGcc rdGcc, RdDispcc rdDispcc, const char **why)
{
  GateRegs g{};
  g.gccDispAhb = rdGcc();
  if (!branchUsable(g.gccDispAhb)) {
    if (why) *why = "gcc-disp-ahb";
    return false;
  }
  g.mdssGdsc = rdDispcc(kDispccGdscOff);
  if (!gdscPowered(g.mdssGdsc)) {
    if (why) *why = "mdss-gdsc";
    return false;
  }
  g.mdssAhb = rdDispcc(kDispccAhbOff);
  g.mdssMdp = rdDispcc(kDispccMdpOff);
  return clockGateOpen(g, why);
}

// Non-destructive hardware check for active external DisplayPort scanout on INTF0.
// Caller MUST verify clockGateOpen() before invoking rd on INTF0.
template <class Rd>
inline bool externalIntf0Active(Rd rd, bool gateOpen)
{
  if (!gateOpen) return false;
  const uint32_t te = rd(kIntf0BaseOff + kIntfTe);
  const uint32_t st = rd(kIntf0BaseOff + kIntfStatusOff);
  if (te == 0xffffffffu || st == 0xffffffffu) return false;
  return (te & 1u) != 0u || (st & 1u) != 0u;
}

// Check external DP activity ONLY when the panel is unmanaged and not already stopped (zero GCC/DISP_CC/INTF
// MMIO reads when panelSleep(), panelManaged, or prior s2idle stop already owns/collapsed display clocks).
template <class ClockOpenFn, class RdIntfFn>
inline bool checkExternalActiveIfNeeded(const DisplayPolicy &pol, bool hasIntf,
                                        ClockOpenFn clockOpen, RdIntfFn rdIntf)
{
  if (pol.panelAlreadyStopped || pol.panelManaged || !hasIntf) return false;
  const char *why = "closed";
  const bool open = clockOpen(&why);
  return externalIntf0Active(rdIntf, open);
}

// Lock-agnostic serialization gate between panelSleep()/panelWake() (piano-dpu-slices worker)
// and sleepScanoutPreSleep()/sleepScanoutPostResume() (IOPlatformExpert thread).
// Kernel code drives this with IOLock + IOLockSleep/IOLockWakeup (never holding the lock across
// blocking sleep/MMIO); host tests drive the exact same state machine under std::thread.
struct PowerGateState {
  bool busy = false;
  uint32_t contentions = 0;
};

template <class LockFn, class UnlockFn, class WaitFn>
inline void enterPowerGate(PowerGateState &g, LockFn lock, UnlockFn unlock, WaitFn wait)
{
  lock();
  while (g.busy) {
    ++g.contentions;
    wait();
  }
  g.busy = true;
  unlock();
}

template <class LockFn, class UnlockFn, class WakeFn>
inline void leavePowerGate(PowerGateState &g, LockFn lock, UnlockFn unlock, WakeFn wake)
{
  lock();
  g.busy = false;
  wake();
  unlock();
}

struct IntfSample {
  uint32_t te[2] = {}, st[2] = {}, cen[2] = {}, f[2] = {};
};

constexpr bool engineStill(const IntfSample &a, const IntfSample &b, int i)
{
  return !(b.st[i] & 1u) && (!(a.cen[i] & 1u) || a.f[i] == b.f[i]);
}

constexpr bool engineMoving(const IntfSample &a, const IntfSample &b, int i)
{
  return (b.st[i] & 1u) && (!(a.cen[i] & 1u) || a.f[i] != b.f[i]);
}

struct State {
  uint32_t stoppedMask = 0;  // bit 0 = INTF1, bit 1 = INTF2
  bool stopped = false;      // true iff sleepScanoutPreSleep() stopped scanout and owns postResume()
  bool coldOff = false;      // true iff sleepScanoutPreSleep() also powered off via cold::powerOffWithRollback
  unsigned seq = 0;
};

struct Outcome {
  bool ok = false;
  uint32_t wroteMask = 0;
  IntfSample before{}, after{};
  const char *why = "ok";
};

// Reads INTF1 (index 0, at kIntf1BaseOff) and INTF2 (index 1, at kIntf2BaseOff) from the INTF0..2 window.
template <class Rd>
inline IntfSample sampleDsiIntfs(Rd rd)
{
  IntfSample s;
  for (int i = 0; i < 2; ++i) {
    const uint32_t b = kIntf1BaseOff + kIntfStride * uint32_t(i);
    s.te[i] = rd(b + kIntfTe);
    s.st[i] = rd(b + kIntfStatusOff);
    s.cen[i] = rd(b + kIntfCountEnOff);
    s.f[i] = rd(b + kIntfFramesOff);
  }
  return s;
}

template <class Rd, class Wr, class DelayUs>
inline Outcome stop(Rd rd, Wr wr, DelayUs delayUs, bool gateOpen, const char *gateWhy, State &st)
{
  Outcome out;
  ++st.seq;
  st.stoppedMask = 0;
  st.stopped = false;
  st.coldOff = false;
  if (!gateOpen) {
    out.why = gateWhy ? gateWhy : "clock-gate";
    return out;
  }
  const IntfSample a = sampleDsiIntfs(rd);
  out.before = a;
  if (a.st[0] == 0xffffffffu || a.st[1] == 0xffffffffu) {
    out.why = "bus-reads-ones";
    return out;
  }
  const uint32_t mask = (a.te[0] & 1u) | ((a.te[1] & 1u) << 1);
  for (int i = 0; i < 2; ++i)
    if (mask & (1u << i)) wr(kIntf1BaseOff + kIntfStride * uint32_t(i) + kIntfTe, 0u);
  out.wroteMask = mask;
  for (uint32_t ms = 0; mask && ms < kPollMaxMs; ++ms) {
    delayUs(1000u);
    const IntfSample s = sampleDsiIntfs(rd);
    if (!(s.st[0] & 1u) && !(s.st[1] & 1u)) break;
  }
  const IntfSample b = sampleDsiIntfs(rd);
  delayUs(kConfirmWindowUs);
  const IntfSample c = sampleDsiIntfs(rd);
  out.after = c;
  if (!engineStill(b, c, 0) || !engineStill(b, c, 1)) {
    for (int i = 0; i < 2; ++i)
      if (mask & (1u << i)) wr(kIntf1BaseOff + kIntfStride * uint32_t(i) + kIntfTe, a.te[i]);
    out.why = "still-running";
    return out;
  }
  st.stoppedMask = mask;
  st.stopped = true;
  out.ok = true;
  out.why = mask ? "stopped" : "already-stopped";
  return out;
}

template <class Rd, class Wr, class DelayUs>
inline Outcome start(Rd rd, Wr wr, DelayUs delayUs, State &st)
{
  Outcome out;
  const uint32_t mask = st.stoppedMask;
  out.wroteMask = mask;
  st.stoppedMask = 0;
  st.stopped = false;
  st.coldOff = false;
  if (!mask) {
    out.ok = true;
    out.why = "nothing-to-start";
    return out;
  }
  for (int i = 0; i < 2; ++i)
    if (mask & (1u << i)) wr(kIntf1BaseOff + kIntfStride * uint32_t(i) + kIntfTe, 1u);
  for (uint32_t ms = 0; ms < kPollMaxMs; ++ms) {
    delayUs(1000u);
    const IntfSample s = sampleDsiIntfs(rd);
    if ((!(mask & 1u) || (s.st[0] & 1u)) && (!(mask & 2u) || (s.st[1] & 1u))) break;
  }
  const IntfSample a = sampleDsiIntfs(rd);
  delayUs(kConfirmWindowUs);
  const IntfSample b = sampleDsiIntfs(rd);
  out.before = a;
  out.after = b;
  out.ok = (!(mask & 1u) || engineMoving(a, b, 0)) && (!(mask & 2u) || engineMoving(a, b, 1));
  out.why = out.ok ? "running" : "not-running";
  return out;
}

struct PreSleepResult {
  DisplayPolicy policy{};
  PolicyAction action = PolicyAction::KeepRunning;
  bool flipPaused = false;
  bool stopped = false;
  bool coldOff = false;
  bool externalLateRace = false;
  Outcome intfOut{};
};

struct PostResumeResult {
  bool wasStopped = false;
  bool powered = false;
  bool rebuilt = false;
  bool flipResumed = false;
  Outcome intfOut{};
};

// Portable orchestration of sleepScanoutPreSleep() / sleepScanoutPostResume() so both DpuSlices.cpp
// and host tests execute the exact same state transitions, ordering, and SPI 83 suppression pairing.
// Ops contract:
//   DisplayPolicy readPolicy()
//   bool clockOpen(const char **why)
//   bool hasIntf()
//   bool externalHeldAfterPause(bool gateOpen)
//   uint32_t rdIntf(uint32_t off)
//   void wrIntf(uint32_t off, uint32_t v)
//   void delayUs(uint32_t us)
//   void flipPanelBegin()
//   void flipPanelEnd(bool paused, bool woke)
//   void setQuiesced(bool q)
//   bool coldOff(unsigned seq)
//   bool coldOn(unsigned seq, bool *rebuilt)
//   void beforeScanout()
//   void interruptsOn()
template <class Ops>
inline PreSleepResult runPreSleep(Ops &ops, State &st)
{
  PreSleepResult res{};
  if (st.stopped) {
    // Already stopped (e.g. a previous post-resume coldOn()/clockOpen() failed and preserved
    // quiesced=true, st.stopped=true): do NOT touch unclocked MMIO or unwind flipPanelBegin().
    res.policy.panelAlreadyStopped = true;
    res.policy.internalKnown = true;
    res.policy.internalOff = true;
    res.action = PolicyAction::AlreadyStopped;
    res.stopped = true;
    res.coldOff = st.coldOff;
    return res;
  }
  const DisplayPolicy pol = ops.readPolicy();
  res.policy = pol;
  res.action = evaluatePolicy(pol);
  if (res.action != PolicyAction::StopEngines) {
    return res;
  }
  if (!ops.hasIntf()) return res;

  const char *why = "closed";
  const bool open = ops.clockOpen(&why);
  ops.flipPanelBegin();  // acquires flip lock, parks cursor, suppresses MDSS SPI 83 via DpuIrqGate Dekker barrier
  res.flipPaused = true;

  if (ops.externalHeldAfterPause(open)) {
    ops.flipPanelEnd(false, false);
    res.flipPaused = false;
    res.externalLateRace = true;
    res.action = PolicyAction::KeepRunning;
    return res;
  }

  res.intfOut = stop([&](uint32_t o) { return ops.rdIntf(o); },
                     [&](uint32_t o, uint32_t v) { ops.wrIntf(o, v); },
                     [&](uint32_t us) { ops.delayUs(us); }, open, why, st);
  if (!res.intfOut.ok) {
    ops.flipPanelEnd(false, false);
    res.flipPaused = false;
    return res;
  }
  res.stopped = true;
  ops.setQuiesced(true);
  if (ops.coldOff(st.seq)) {
    st.coldOff = true;
    res.coldOff = true;
  }
  return res;
}

template <class Ops>
inline PostResumeResult runPostResume(Ops &ops, State &st)
{
  PostResumeResult res{};
  if (!st.stopped) return res;  // idempotent NO-OP when panelSleep() handled sleep or scanout was kept running
  res.wasStopped = true;

  const bool wasColdOff = st.coldOff;
  ops.beforeScanout();
  bool rebuilt = false;
  bool powered = true;
  if (wasColdOff) {
    powered = ops.coldOn(st.seq, &rebuilt);
  }
  const char *why = "closed";
  if (powered) {
    powered = ops.clockOpen(&why);
  }
  res.powered = powered;
  res.rebuilt = rebuilt;

  if (!powered) {
    // Keep quiesced=true, st.stopped=true (with st.stoppedMask/st.coldOff intact so scanout stays
    // false and a later resume can retry), and keep SPI 83 suppressed + flips paused while unpowered.
    ops.flipPanelEnd(true, false);
    return res;
  }
  ops.setQuiesced(false);
  if (ops.hasIntf()) {
    res.intfOut = start([&](uint32_t o) { return ops.rdIntf(o); },
                        [&](uint32_t o, uint32_t v) { ops.wrIntf(o, v); },
                        [&](uint32_t us) { ops.delayUs(us); }, st);
    if (rebuilt) ops.interruptsOn();
  } else {
    st.stoppedMask = 0;
    st.stopped = false;
    st.coldOff = false;
  }
  ops.flipPanelEnd(false, true);
  res.flipResumed = true;
  return res;
}

enum class PanelWakeDecision : uint8_t {
  NotAsleep = 0,            // !asleep && !sleepScanoutStopped -> nothing to wake
  NormalPanelWake = 1,      // asleep -> normal cold/light panelWake()
  RecoverSleepScanout = 2,  // !asleep && sleepScanoutStopped -> defense-in-depth recovery
};

constexpr PanelWakeDecision classifyPanelWake(bool asleep, bool sleepScanoutStopped)
{
  if (asleep) return PanelWakeDecision::NormalPanelWake;
  if (sleepScanoutStopped) return PanelWakeDecision::RecoverSleepScanout;
  return PanelWakeDecision::NotAsleep;
}

struct PanelWakeRecoveryResult {
  bool attempted = false;
  bool recovered = false;
  bool staleFlagOnly = false;
  PostResumeResult resume{};
};

// Defense-in-depth recovery called from panelWake() if sleepScanoutStopped was somehow left set
// while !gAsleep (e.g. a failed earlier IOPlatformWakeAction). Resumes clocks/coldOn/INTF1+2 and
// unpauses flips via runPostResume(), or clears a stale flag when st.stopped is already false.
template <class Ops>
inline PanelWakeRecoveryResult recoverSleepScanoutInPanelWake(Ops &ops, State &st, bool &sleepScanoutStopped)
{
  PanelWakeRecoveryResult out{};
  if (!sleepScanoutStopped) return out;
  out.attempted = true;
  if (!st.stopped) {
    sleepScanoutStopped = false;
    out.staleFlagOnly = true;
    out.recovered = true;
    return out;
  }
  out.resume = runPostResume(ops, st);
  sleepScanoutStopped = st.stopped;
  const bool intfOk = !ops.hasIntf() || out.resume.intfOut.ok;
  out.recovered = !st.stopped && out.resume.powered && out.resume.flipResumed && intfOk;
  return out;
}

}  // namespace sleep_scanout
}  // namespace pianodpu
