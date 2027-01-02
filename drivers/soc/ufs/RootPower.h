// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/RootPower.h
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// UniXNU-piano: the UFS side of the piano power contract (package/include/Sm8750PowerContract.h,
//). Included after RootQueue.h and RootCommands.h; shared with the host harness (tests/), whose port
// supplies the MMIO, the clock, the locks, IOSleep, hostPowerMicros, hostPowerLog and hostPowerPanic.
//
//   native-ufs-suspend=1  a system sleep (setPowerState off): hold the queue, drain it, SYNCHRONIZE CACHE when a window takes
//                         writes, auto-hibernate off, the link into Hibern8; a wake (on): Hibern8 exit, a NOP OUT, auto-hibernate
//                         as before, the queue released. Any failure before the link is down aborts NativeUfs's part: everything is
//                         put back as it was (link active, queue released) and the system sleeps with UFS up, today's behaviour. A
//                         wake that cannot bring the link back is logged at every attempt, retried, and ends in a panic (the root
//                         disk is gone; every acknowledged write is on the medium: FUA, and the sync before the link went down).
//   native-ufs-ahit=MS    runtime auto-hibernate: the controller puts the link into Hibern8 after MS ms without a command and
//                         brings it back by itself at the next doorbell. Without it AHIT stays 0 (hostWakeLink's bring-up value).
//
// Facts (UFSHCI as JEDEC JESD223 describes it; Linux ufshcd.c / ufs-qcom.c read as the specification only, nothing copied):
//   AHIT 0x18: bits 9:0 the idle timer, bits 12:10 its scale (0 1 us, 1 10 us, 2 100 us, 3 1 ms, 4 10 ms, 5 100 ms); 0 disables
//   auto-hibernate. CAP 0x00 bit 23 (AUTOH8): the controller has it. The controller enters Hibern8 only with no transfer, task or
//   UIC command outstanding, and leaves it for a doorbell; with AHIT 0 a link in Hibern8 stays there until DME_HIBERNATE_EXIT.
//   UIC 0x17 DME_HIBERNATE_ENTER / 0x18 DME_HIBERNATE_EXIT: UCCS (IS bit 10) with UCMDARG2[7:0] = 0, then UHES (IS bit 6) / UHXS
//   (bit 5), and HCS.UPMCRS (bits 10:8) = 1 PWR_LOCAL (what ufshcd_uic_pwr_ctrl requires of both); entered with the doorbells clear.
//   MPHY TX_FSM_STATE (attribute 0x41, TX lane 0) = 1: the lane is in HIBERN8 (ufs-qcom's check of a hibernated link).
// NativeUfs holds no clock, GDSC, regulator, RPMh or interconnect vote: UEFI's UFS driver left the controller, the PHY and their
// clocks on, and nothing here writes GCC, TCSR, the PHY or the PMIC (GccUfs.h). In Hibern8 they stay as UEFI left them
// ( lists them).

enum class UfsPower : uint32_t { On = 0, Suspended = 1, Failed = 2 };
// Why the last suspend was aborted (2026-11-12): native-ufs-suspend-cancel=1 asks the kernel (k27 0064,
// piano-sleep-cancel=1) to cancel the whole system sleep for the kinds a sleep must not happen in: a power child's veto (the Data
// store not synced: data not yet safe), I/O still in flight, the cache not synced, a link that could not go into Hibern8 (or whose
// state could not be read). A precondition (the transport not up, quarantined, a panic) is no reason: the disk is no worse asleep.
enum class UfsAbort : uint8_t { None = 0, Precondition, Veto, InFlight, Sync, Link };
static inline bool ufsCancelWanted (UfsAbort kind)
{
  return kind == UfsAbort::Veto || kind == UfsAbort::InFlight || kind == UfsAbort::Sync || kind == UfsAbort::Link;
}
static inline const char *ufsAbortName (UfsAbort kind)
{
  return kind == UfsAbort::Veto ? "the Data store is not synced" : kind == UfsAbort::InFlight ? "I/O in flight" :
         kind == UfsAbort::Sync ? "the cache is not synced" : kind == UfsAbort::Link ? "the link cannot enter Hibern8" :
         kind == UfsAbort::Precondition ? "the transport is not usable" : "none";
}
struct UfsPowerStatus {
  UfsPower state = UfsPower::On;
  UfsAbort abortKind = UfsAbort::None;   // the last suspend's abort (None after a suspend that went down)
  uint32_t suspends = 0, aborts = 0, resumes = 0, retries = 0, vetoes = 0;
  uint32_t ahitRuntime = 0;          // AHIT while the system runs: 0 (auto-hibernate off, today's) or native-ufs-ahit's
  uint32_t ahitSaved = 0;            // AHIT as the last suspend found it (restored by the wake)
  uint32_t txBefore = 0xffffffff, txAfter = 0xffffffff;
  bool entered = false;              // the last suspend sent DME_HIBERNATE_ENTER (false: auto-hibernate had the link there)
  const char *lastStep = "", *lastWhy = "";
  uint64_t drainUs = 0, syncUs = 0, enterUs = 0, exitUs = 0, held = 0;
  uint32_t clocksGated = 0;
  uint32_t hceSaved = 0, utrlbaSaved = 0, utrlbauSaved = 0, utrlrsrSaved = 0;
  bool gdscCollapsed = false;        // last suspend collapsed dual GDSCs / TCSR clkref (CX collapse vulnerable)
  bool hcRetainedLast = true;        // last resume saw HC sentinel intact (HCE.E=1 and saved regs match)
  bool irqDisabled = false;          // GIC SPI masked for suspend/resume (polled NOP/relink while true)
  uint32_t coldRebuilds = 0;         // full controller + PHY cold rebuilds executed (spm_lvl=5 equivalent)
  uint32_t hcLosses = 0;             // resumes where HC sentinel changed (skipped DME_HIBERNATE_EXIT)
  uint32_t exitFallbacks = 0;        // resumes where Hibern8 exit/NOP failed and escalated to cold rebuild
  uint32_t lastIeExpected = 0;       // expected UFSHCI IE (0x24) on last resume IRQ verify
  uint32_t lastIeReadback = 0;       // actual UFSHCI IE (0x24) readback on last resume IRQ verify
  uint32_t irqVerifyFailures = 0;    // resumes where IE readback, SPI enable, or IRQ-mode NOP failed
  uint32_t irqPolledFallbacks = 0;   // resumes that fell back from IRQ mode to polled mode
  uint32_t spuriousBlockedIrqs = 0;  // SPI deliveries masked in hostInterrupt() while clocks/MMIO blocked
};
static UfsPowerStatus gPower;
static bool gPanicClockBlocked;
static int32_t gPowerIrqActive = 0;

// Hard MMIO guard shared by hostInterrupt() and host/test callers: false whenever clocks are gated/collapsing
// or the sleep clock-block flag is armed.
static inline bool hostPowerCanTouchMmio (void)
{
  return hostPowerClocksUp () && !__atomic_load_n (&gPanicClockBlocked, __ATOMIC_SEQ_CST);
}
static inline bool hostPowerInterruptEnter (void)
{
  if (!hostPowerCanTouchMmio ()) return false;
  __atomic_fetch_add (&gPowerIrqActive, 1, __ATOMIC_SEQ_CST);
  if (!hostPowerCanTouchMmio ()) {
    __atomic_fetch_sub (&gPowerIrqActive, 1, __ATOMIC_SEQ_CST);
    return false;
  }
  return true;
}
static inline void hostPowerInterruptLeave (void)
{
  __atomic_fetch_sub (&gPowerIrqActive, 1, __ATOMIC_SEQ_CST);
}
static inline bool hostPowerIrqActiveZero (void)
{
  return __atomic_load_n (&gPowerIrqActive, __ATOMIC_SEQ_CST) == 0;
}
static inline bool hostPowerIrqMasked (void)
{
  return __atomic_load_n (&gPower.irqDisabled, __ATOMIC_ACQUIRE);
}
// A power child's refusal (NativeRamBlock: its store did not sync): the next suspend leaves the link up and logs it.
static const char *gPowerVeto = nullptr;

static constexpr uint32_t kDrainMs = 1000;           // commands admitted before the hold: they finish, or the suspend is aborted
static constexpr unsigned kResumeAttempts = 5;
static constexpr uint32_t kResumeBackoffMs[kResumeAttempts] = { 0, 10, 50, 200, 1000 };   // before each attempt
static constexpr uint32_t kTxLane0Fsm = 0x00410000U, kTxHibern8 = 1;

// ---- Auto-hibernate timer -----------------------------------------------------------------------------------------
// AHIT for MS milliseconds without a command: the finest scale that holds it (1 ms steps up to 1023 ms, 10 ms up to 10230, 100 ms
// up to 102300), rounded up so the link never sleeps earlier than asked. 0 (refused) outside [kAhitMinMs, kAhitMaxMs].
// Linux drivers/ufs/core/ufshcd.c: default auto-hibernate idle timer 150 ms (AHIT = 0xc96).
static constexpr uint32_t kAhitDefaultMs = 150;
static constexpr uint32_t kAhitMinMs = 10, kAhitMaxMs = 100000;
static constexpr uint32_t ufsAhitEncode (uint32_t ms)
{
  return ms < kAhitMinMs || ms > kAhitMaxMs ? 0U :
         ms <= 1023 ? (3U << 10) | ms :
         ms <= 10230 ? (4U << 10) | ((ms + 9) / 10) :
         (5U << 10) | ((ms + 99) / 100);
}
// The idle time an AHIT value stands for, in microseconds (0 for 0 or a reserved scale).
static constexpr uint64_t ufsAhitMicros (uint32_t ahit)
{
  return ((ahit >> 10) & 7) > 5 ? 0 :
         uint64_t (ahit & 0x3ff) * (((ahit >> 10) & 7) == 0 ? 1 : ((ahit >> 10) & 7) == 1 ? 10 : ((ahit >> 10) & 7) == 2 ? 100 :
                                    ((ahit >> 10) & 7) == 3 ? 1000 : ((ahit >> 10) & 7) == 4 ? 10000 : 100000);
}
static_assert (ufsAhitEncode (9) == 0 && ufsAhitEncode (10) == 0xc0a && ufsAhitEncode (1023) == 0xfff, "1 ms scale");
static_assert (ufsAhitEncode (1024) == 0x1067 && ufsAhitEncode (10230) == 0x13ff, "10 ms scale, rounded up");
static_assert (ufsAhitEncode (10231) == 0x1467 && ufsAhitEncode (100000) == 0x17e8 && ufsAhitEncode (100001) == 0, "100 ms scale");
static_assert (ufsAhitEncode (kAhitDefaultMs) == 0xc96U, "Linux ufshcd.c 150 ms default");
static_assert (ufsAhitMicros (ufsAhitEncode (150)) == 150000 && ufsAhitMicros (ufsAhitEncode (1500)) == 1500000, "round trip");

// At the end of the bring-up: enable a runtime Auto-Hibern8 timer (explicit native-ufs-ahit=MS or gated
// native-ufs-ah8=1 -> kAhitDefaultMs 150 ms). The controller must have auto-hibernate and take the value
// back; anything else leaves AHIT 0 and says why. When monitorErrors is true, enables UHES/UHXS error monitoring.
static void hostAutoHibernateStart (uint32_t ms, bool monitorErrors = false)
{
  if (!ms) return;
  const uint32_t cap = read32 (gHost.hc, 0x00), ahit = ufsAhitEncode (ms);
  if (!(cap & (1U << 23))) {
    hostPowerLog ("auto-hibernate: %u ms refused: the controller has no auto-hibernate (CAP %08x bit 23 clear); AHIT stays 0",
                  ms, cap);
    return;
  }
  if (!ahit) {
    hostPowerLog ("auto-hibernate: %u ms refused: outside %u..%u ms; AHIT stays 0", ms, kAhitMinMs, kAhitMaxMs);
    return;
  }
  if (monitorErrors) hostWrite (0x20, kUfsHibern8Status); // Clear stale UHES/UHXS before enabling AH8 error monitoring.
  hostWrite (0x18, ahit);
  const uint32_t back = read32 (gHost.hc, 0x18);
  if (back != ahit) {
    hostWrite (0x18, 0);
    hostPowerLog ("auto-hibernate: %u ms refused: AHIT %08x read back %08x; AHIT 0 again", ms, ahit, back);
    return;
  }
  gPower.ahitRuntime = ahit;
  if (monitorErrors) hostAutoHibern8Notify (true);
  hostPowerLog ("auto-hibernate: on (%u ms, uh8-err=%u): AHIT %08x, the controller takes the link into Hibern8 after %llu ms "
                "without a command and back at the next one", ms, monitorErrors ? 1U : 0U, ahit,
                (unsigned long long) (ufsAhitMicros (ahit) / 1000));
}

// ---- The queue hold -----------------------------------------------------------------------------------------------
static void hostHoldSet (bool on)
{
  IOLockLock (gSlotLock);
  gHostHeld = on;
  if (on) gPower.held = gHoldWaits;
  else IOLockWakeup (gSlotLock, &gHostHeld, false);
  IOLockUnlock (gSlotLock);
}

// Under the hold: wait until every command admitted before it has given its slot back (no slot taken, nobody queued for one, no
// doorbell bit of ours outstanding). Bounded; *waitedMs the time it took.
static bool hostDrain (uint32_t timeoutMs, uint32_t *waitedMs)
{
  for (uint32_t ms = 0;; ++ms) {
    IOLockLock (gSlotLock);
    const bool idle = gSlotPool.isIdle () && !gSlotWaitHead && !hostOutstandingMask ();
    IOLockUnlock (gSlotLock);
    if (idle) { *waitedMs = ms; return true; }
    if (ms >= timeoutMs) { *waitedMs = ms; return false; }
    IOSleep (1);
  }
}

// TX lane 0's FSM state through DME_GET; false (and *why) when the UIC command fails.
static bool hostTxState (uint32_t *tx, const char **why)
{
  *tx = 0xffffffff;
  if (!hostLinkCommand (0x01, kTxLane0Fsm, why)) return false;
  *tx = read32 (gHost.hc, 0x9c);
  return true;
}

// The link back for the queue: UIC state/exit commands run under gHost.lock, then the lock is released
// before NOP OUT so a fault inside hostNop() can enter hostRecoverRun() without self-deadlocking on gHost.lock.
static bool hostLinkUp (const char **step, const char **why)
{
  uint32_t tx = 0;
  gPower.txBefore = gPower.txAfter = 0xffffffff;
  IOLockLock (gHost.lock);
  *step = "link state";
  if (!hostTxState (&tx, why)) { IOLockUnlock (gHost.lock); return false; }
  gPower.txBefore = tx;
  if (tx == kTxHibern8) {
    *step = "Hibern8 exit";
    if (!hostLinkCommand (0x18, 0, why)) { IOLockUnlock (gHost.lock); return false; }
    *step = "link state after the exit";
    if (!hostTxState (&tx, why)) { IOLockUnlock (gHost.lock); return false; }
    gPower.txAfter = tx;
    if (tx == kTxHibern8) { *why = "TX lane 0 still in HIBERN8"; IOLockUnlock (gHost.lock); return false; }
  }
  gPower.txAfter = tx;
  IOLockUnlock (gHost.lock);
  *step = "NOP OUT";
  if (hostNop () != kIOReturnSuccess) {
    *why = hostAsyncRecovering () ? "no answer (recovery in progress)" :
           (gHost.poisoned || hostAsyncPoisoned ()) ? "no answer (the transport is quarantined)" : "rejected";
    return false;
  }
  return true;
}

static void hostRestoreAhit (unsigned number, const char *what)
{
  if (!gPower.ahitSaved) return;
  if (hostAh8MonitorEnabled ()) hostWrite (0x20, kUfsHibern8Status);
  hostWrite (0x18, gPower.ahitSaved);
  const uint32_t back = read32 (gHost.hc, 0x18);
  if (back != gPower.ahitSaved) {
    hostWrite (0x18, 0);
    hostAutoHibern8Notify (false);
    hostPowerLog ("%s %u: AHIT %08x did not read back (%08x): auto-hibernate stays off", what, number, gPower.ahitSaved, back);
  } else if (hostAh8MonitorEnabled ()) {
    hostAutoHibern8Notify (true);
  }
}

// Bring the link back on resume or suspend-undo.
// SM8550/SM8635 UFS PHY does NOT retain state across true VDD_CX collapse: if HC sentinel registers
// changed (!hcRetained), skip DME_HIBERNATE_EXIT and go straight to full controller + PHY cold rebuild
// (spm_lvl=5 equivalent). If HC sentinel looks retained, attempt DME_HIBERNATE_EXIT + NOP ONCE; on any
// failure escalate immediately to full controller + PHY cold rebuild instead of retrying 5 times and
// panicking (even when native-ufs-recover=0). Then restore running AHIT.
static bool hostLinkRestore (unsigned number, const char *what, bool hcRetained = true, bool gdscCollapsed = false)
{
  struct LinkPort {
    unsigned number;
    const char *what;
    bool linkUp () {
      const char *step = "", *why = "";
      const uint64_t t0 = mach_absolute_time ();
      const bool up = hostLinkUp (&step, &why);
      if (up) { gPower.exitUs = hostPowerMicros (mach_absolute_time () - t0); return true; }
      gPower.lastStep = step;
      gPower.lastWhy = why;
      hostPowerLog ("%s %u: link exit FAILED at %s: %s (IS %08x HCS %08x, TX lane 0 %x -> %x); escalating to cold rebuild",
                    what, number, step, why, read32 (gHost.hc, 0x20), read32 (gHost.hc, 0x30), gPower.txBefore, gPower.txAfter);
      return false;
    }
    bool coldRebuild (bool coldPhy, unsigned *attempts) {
      ++gPower.coldRebuilds;
      const uint64_t t0 = mach_absolute_time ();
      const bool ok = hostColdRebuild (what, coldPhy, attempts);
      if (ok) gPower.exitUs = hostPowerMicros (mach_absolute_time () - t0);
      else {
        gPower.lastStep = "cold rebuild";
        gPower.lastWhy = "controller+PHY cold rebuild failed after bounded retries";
      }
      return ok;
    }
  } port { number, what };
  ufs_reset::ResumeOutcome outcome;
  const bool phyResetPending = hostPowerPhyResetPending ();
  const bool tryWarm = hcRetained && !phyResetPending;
  const bool needColdPhy = gdscCollapsed || phyResetPending;
  const bool ok = ufs_reset::resumeLink (port, tryWarm, needColdPhy, &outcome);
  if (outcome.path == ufs_reset::ResumePath::ColdAfterHcLoss) ++gPower.hcLosses;
  else if (outcome.path == ufs_reset::ResumePath::ColdAfterExitFail) ++gPower.exitFallbacks;
  if (!ok) {
    hostPowerLog ("%s %u: FAILED after %s (hcRetained=%u gdscCollapsed=%u phyResetPending=%u coldPhy=%u coldAttempts=%u)",
                  what, number, outcome.attemptedLinkUp ? "Hibern8 exit + cold rebuild" : "direct cold rebuild",
                  hcRetained ? 1U : 0U, gdscCollapsed ? 1U : 0U, phyResetPending ? 1U : 0U,
                  outcome.coldPhy ? 1U : 0U, outcome.coldAttempts);
    return false;
  }
  if (outcome.attemptedColdRebuild) {
    if (outcome.coldPhy) hostPowerClearPhyReset ();
    hostPowerLog ("%s %u: recovered via full controller+PHY cold rebuild (path=%u hcRetained=%u gdscCollapsed=%u phyResetPending=%u attempts=%u)",
                  what, number, static_cast<unsigned> (outcome.path), hcRetained ? 1U : 0U,
                  gdscCollapsed ? 1U : 0U, phyResetPending ? 1U : 0U, outcome.coldAttempts);
  }
  hostRestoreAhit (number, what);
  return true;
}

static void hostLinkLost (unsigned number, const char *what)
{
  gPower.state = UfsPower::Failed;
  const bool hcReadable = hostPowerClocksUp ();
  static char text[360];
  snprintf (text, sizeof (text), "the UFS link did not come back (%s %u): %s: %s; IS %08x HCS %08x doorbell %08x; "
            "hcRetained=%u gdscCollapsed=%u coldRebuilds=%u; %u commands waited for it. Every write acknowledged before the sleep is on the medium.",
            what, number, gPower.lastStep, gPower.lastWhy,
            hcReadable ? read32 (gHost.hc, 0x20) : 0, hcReadable ? read32 (gHost.hc, 0x30) : 0,
            hcReadable ? read32 (gHost.hc, 0x58) : 0, gPower.hcRetainedLast ? 1U : 0U,
            gPower.gdscCollapsed ? 1U : 0U, gPower.coldRebuilds, unsigned (gHoldWaits - gPower.held));
  hostPowerPanic (text);
}

// ---- System sleep (setPowerState off / on) ---------------------------------------------------------------------------
// true: the link is in Hibern8 with the queue held. false: NativeUfs's part is aborted and undone (queue released, AHIT and the link
// as before), or (state Failed) the undo itself could not bring the link back, which panics in the kernel.
static bool hostSuspend (void)
{
  if (gPower.state == UfsPower::Suspended) return true;
  if (gPower.state != UfsPower::On) return false;
  const unsigned number = ++gPower.suspends;
  const uint64_t t0 = mach_absolute_time ();
  const char *step = "preconditions", *why = nullptr;
  bool linkTouched = false;
  uint32_t drained = 0, tx = 0xffffffff;
  UfsAbort kind = UfsAbort::Precondition;
  gPower.abortKind = UfsAbort::None;
  gPower.entered = false;
  gPower.txBefore = gPower.txAfter = 0xffffffff;
  if (const char *veto = __atomic_exchange_n (&gPowerVeto, static_cast<const char *> (nullptr), __ATOMIC_ACQ_REL)) {
    ++gPower.vetoes;
    why = veto;
    kind = UfsAbort::Veto;
  } else if (!gHost.ready || gHost.poisoned || hostAsyncPoisoned () || gHostPanic) {
    why = (gHost.poisoned || hostAsyncPoisoned ()) ? "the transport is quarantined (an earlier command failed)" : gHostPanic ? "a panic is in progress"
                                                                                          : "the transport is not up";
  }
  if (why) goto aborted;
  step = "queue hold";
  hostHoldSet (true);
  step = "drain";
  kind = UfsAbort::InFlight;
  if (!hostDrain (kDrainMs, &drained)) { why = "commands still running after 1000 ms"; goto release; }
  gPower.drainUs = drained * 1000ULL;
  if (read32 (gHost.hc, 0x58) || read32 (gHost.hc, 0x78)) { why = "a doorbell is set with the queue drained"; goto release; }
  kind = UfsAbort::Link;
  if (read32 (gHost.hc, 0x20) & hostFatalStatusMask ()) { why = "the controller reports a fatal error"; goto release; }
  // Flush the device write cache before entering Hibern8 when a writable store is open.
  if (storeMode () == 2 && gStoreRegionBlocks) {
    const uint64_t s0 = mach_absolute_time ();
    step = "cache sync";
    kind = UfsAbort::Sync;
    if (hostSyncOn (ufsSlot (0)) != kIOReturnSuccess) { why = "SYNCHRONIZE CACHE failed"; goto release; }
    gPower.syncUs = hostPowerMicros (mach_absolute_time () - s0);
  }
  hostCpuQosQuiesce ();
  hostAsyncDisarmTimeout ();
  hostAsyncWaitTimeoutQuiesced ();
  IOLockLock (gHost.lock);   // one UIC command at a time (native_ufs_dme_get)
  kind = UfsAbort::Link;
  step = "auto-hibernate off";
  gPower.ahitSaved = read32 (gHost.hc, 0x18);
  if (gPower.ahitSaved) {
    hostWrite (0x18, 0);
    if (read32 (gHost.hc, 0x18)) { why = "AHIT did not read back 0"; IOLockUnlock (gHost.lock); goto restoreAhit; }
    hostAutoHibern8Notify (false);
  }
  step = "link state";
  // A DME_GET that fails changes nothing on the link: AHIT back, the queue released.
  if (!hostTxState (&tx, &why)) { IOLockUnlock (gHost.lock); goto restoreAhit; }
  gPower.txBefore = tx;
  if (tx != kTxHibern8) {
    const uint64_t e0 = mach_absolute_time ();
    step = "Hibern8 enter";
    linkTouched = true;
    gPower.entered = true;
    if (!hostLinkCommand (0x17, 0, &why)) { IOLockUnlock (gHost.lock); goto relink; }
    step = "link state after the enter";
    if (!hostTxState (&tx, &why)) { IOLockUnlock (gHost.lock); goto relink; }
    if (tx != kTxHibern8) { why = "TX lane 0 is not in HIBERN8 after the enter"; IOLockUnlock (gHost.lock); goto relink; }
    gPower.enterUs = hostPowerMicros (mach_absolute_time () - e0);
  } else {
    gPower.enterUs = 0;
  }
  gPower.txAfter = tx;
  IOLockUnlock (gHost.lock);
  gPower.hceSaved = read32 (gHost.hc, 0x34); gPower.utrlbaSaved = read32 (gHost.hc, 0x50);
  gPower.utrlbauSaved = read32 (gHost.hc, 0x54); gPower.utrlrsrSaved = read32 (gHost.hc, 0x60);
  step = "clock gate";
  // Mask controller IE FIRST (while clocks are still up and before disabling GIC SPI), then
  // disable the GIC SPI and drain any in-flight ISR, and ONLY THEN arm gPanicClockBlocked and
  // gate GCC clocks. This eliminates the level-triggered SPI storm window during suspend/wake.
  __atomic_store_n (&gPower.irqDisabled, true, __ATOMIC_RELEASE);
  hostPowerMaskIrqController ();
  if (!hostPowerSetIrqEnabled (false)) {
    why = "failed to disable UFS IRQ before clock gate";
    linkTouched = true;
    goto relink;
  }
  // Re-assert IE=0 and clear any non-fatal IS latched by an ISR that drained during hostPowerSetIrqEnabled(false).
  hostPowerMaskIrqController ();
  __atomic_store_n (&gPanicClockBlocked, true, __ATOMIC_SEQ_CST);
  if (!hostPowerGateClocks (&why, &gPower.clocksGated)) {
    if (!hostPowerClocksUp ()) { gPower.lastStep = step; gPower.lastWhy = why; hostLinkLost (number, "suspend clock rollback"); return false; }
    __atomic_store_n (&gPanicClockBlocked, false, __ATOMIC_SEQ_CST);
    gPower.clocksGated = 0;
    linkTouched = true;
    goto relink;
  }
  gPower.gdscCollapsed = hostPowerGdscCollapsed ();
  gPower.state = UfsPower::Suspended;
  hostPowerLog ("suspend %u: queue held and drained in %u ms, auto-hibernate %s, link %s (TX lane 0 %x -> %x) in %llu us; "
                "%llu us in all", number, drained,
                gPower.ahitSaved ? "off for the sleep" : "was off",
                gPower.entered ? "into Hibern8" : "already in Hibern8 (auto-hibernate)", gPower.txBefore, gPower.txAfter,
                (unsigned long long) gPower.enterUs, (unsigned long long) hostPowerMicros (mach_absolute_time () - t0));
  return true;

relink:
  // The link may be in Hibern8 (or between): bring it back as a wake does before the queue is released.
  // If gPower.irqDisabled is true, hostLinkRestore()/hostNop() runs polled with clocks already confirmed up.
  gPower.lastStep = step;
  gPower.lastWhy = why;
  hostPowerLog ("suspend %u: %s FAILED: %s (IS %08x HCS %08x TX %x): bringing the link back", number, step, why,
                read32 (gHost.hc, 0x20), read32 (gHost.hc, 0x30), tx);
  if (!hostLinkRestore (number, "suspend undo", !hostPowerGdscCollapsed (), hostPowerGdscCollapsed ())) {
    hostLinkLost (number, "suspend undo");
    return false;
  }
  goto release;
restoreAhit:
  if (gPower.ahitSaved) {
    if (hostAh8MonitorEnabled ()) hostWrite (0x20, kUfsHibern8Status);
    hostWrite (0x18, gPower.ahitSaved);
    if (read32 (gHost.hc, 0x18) == gPower.ahitSaved) {
      if (hostAh8MonitorEnabled ()) hostAutoHibern8Notify (true);
    } else {
      hostWrite (0x18, 0);
      hostAutoHibern8Notify (false);
    }
  }
release:
  if (__atomic_load_n (&gPower.irqDisabled, __ATOMIC_ACQUIRE)) {
    uint32_t ieExpected = 0, ieReadback = 0;
    const bool ieOk = hostPowerEnableIrqController (&ieExpected, &ieReadback);
    gPower.lastIeExpected = ieExpected;
    gPower.lastIeReadback = ieReadback;
    __atomic_store_n (&gPanicClockBlocked, false, __ATOMIC_SEQ_CST);
    if (ieOk && hostPowerSetIrqEnabled (true)) {
      __atomic_store_n (&gPower.irqDisabled, false, __ATOMIC_RELEASE);
    } else if (hostPowerIrqModeActive ()) {
      ++gPower.irqVerifyFailures;
      ++gPower.irqPolledFallbacks;
      hostPowerLog ("suspend %u rollback: IRQ re-enable FAILED (ieOk=%u IE expected=%08x readback=%08x); falling back to polled mode",
                    number, ieOk ? 1U : 0U, ieExpected, ieReadback);
      hostPowerFallbackToPolled ("suspend rollback IRQ re-enable failed");
      __atomic_store_n (&gPower.irqDisabled, false, __ATOMIC_RELEASE);
    } else {
      __atomic_store_n (&gPower.irqDisabled, false, __ATOMIC_RELEASE);
    }
  }
  hostCpuQosResume ();
  hostHoldSet (false);
aborted:
  if (__atomic_load_n (&gPower.irqDisabled, __ATOMIC_ACQUIRE)) {
    uint32_t ieExpected = 0, ieReadback = 0;
    const bool ieOk = hostPowerClocksUp () && hostPowerEnableIrqController (&ieExpected, &ieReadback);
    __atomic_store_n (&gPanicClockBlocked, false, __ATOMIC_SEQ_CST);
    if (ieOk && hostPowerSetIrqEnabled (true)) __atomic_store_n (&gPower.irqDisabled, false, __ATOMIC_RELEASE);
  }
  ++gPower.aborts;
  gPower.abortKind = kind;
  gPower.lastStep = step;
  gPower.lastWhy = why;
  char link[64];
  if (linkTouched) snprintf (link, sizeof (link), "up again (TX lane 0 %x -> %x, NOP OUT answered)", gPower.txBefore, gPower.txAfter);
  else snprintf (link, sizeof (link), "untouched");
  hostPowerLog ("suspend %u ABORTED at %s: %s (IS %08x HCS %08x doorbells %x/%x): queue released, link %s; this sleep goes on with "
                "UFS up", number, step, why, gHost.hc ? read32 (gHost.hc, 0x20) : 0, gHost.hc ? read32 (gHost.hc, 0x30) : 0,
                gHost.hc ? read32 (gHost.hc, 0x58) : 0, gHost.hc ? read32 (gHost.hc, 0x78) : 0, link);
  return false;
}

// The wake: nothing to do unless the suspend left the link in Hibern8; else restore clocks/GDSCs first (before any HC MMIO),
// then bring the link back (attempts logged) and release the queue.
static bool hostResume (void)
{
  if (gPower.state != UfsPower::Suspended) return gPower.state == UfsPower::On;
  const unsigned number = gPower.suspends;
  const uint64_t t0 = mach_absolute_time ();
  const char *clockWhy = "";
  bool clocksBack = false;
  for (unsigned attempt = 0; attempt < kResumeAttempts && !clocksBack; ++attempt) {
    if (kResumeBackoffMs[attempt]) IOSleep (kResumeBackoffMs[attempt]);
    clocksBack = hostPowerRestoreClocks (&clockWhy);
  }
  if (!clocksBack) {
    gPower.lastStep = "clock restore"; gPower.lastWhy = clockWhy;
    hostLinkLost (number, "resume");
    return false;
  }
  gPower.clocksGated = 0;
  // Ensure controller IE is masked (0) before any link exit / polled NOP / cold rebuild so
  // no level-triggered SPI can assert while gPanicClockBlocked and gPower.irqDisabled are active.
  hostPowerMaskIrqController ();
  const uint32_t hce = read32 (gHost.hc, 0x34), utrlba = read32 (gHost.hc, 0x50),
                 utrlbau = read32 (gHost.hc, 0x54), utrlrsr = read32 (gHost.hc, 0x60);
  const bool retained = (hce & 1U) != 0 && hce == gPower.hceSaved && utrlba == gPower.utrlbaSaved &&
                        utrlbau == gPower.utrlbauSaved && utrlrsr == gPower.utrlrsrSaved;
  gPower.hcRetainedLast = retained;
  const bool phyReset = hostPowerPhyResetPending ();
  hostPowerLog ("resume %u: HC sentinel %s (gdscCollapsed=%u phyResetPending=%u HCE %08x->%08x UTRLBA %08x/%08x->%08x/%08x UTRLRSR %08x->%08x)%s", number,
                retained ? "retained" : "CHANGED", gPower.gdscCollapsed ? 1U : 0U, phyReset ? 1U : 0U,
                gPower.hceSaved, hce, gPower.utrlbauSaved, gPower.utrlbaSaved,
                utrlbau, utrlba, gPower.utrlrsrSaved, utrlrsr,
                (retained && !phyReset) ? "" : "; skipping DME_HIBERNATE_EXIT -> full controller+PHY cold rebuild");
  hostPowerSetResumeOwner (true);
  const bool linkRestored = hostLinkRestore (number, "resume", retained, gPower.gdscCollapsed);
  hostPowerSetResumeOwner (false);
  if (!linkRestored) {
    hostLinkLost (number, "resume");
    return false;
  }
  const bool wasGdscCollapsed = gPower.gdscCollapsed;
  if (__atomic_load_n (&gPower.irqDisabled, __ATOMIC_ACQUIRE)) {
    // Disarm any stale watchdog deadline, then unconditionally re-enable UFSHCI IE (0x24)
    // (clearing stale non-fatal IS bits and UTRIACR, verifying zero fatal IS and IE readback)
    // BEFORE clearing gPanicClockBlocked and unmasking GIC SPI.
    hostAsyncDisarmTimeout ();
    uint32_t ieExpected = 0, ieReadback = 0;
    const bool ieOk = hostPowerEnableIrqController (&ieExpected, &ieReadback);
    gPower.lastIeExpected = ieExpected;
    gPower.lastIeReadback = ieReadback;
    __atomic_store_n (&gPanicClockBlocked, false, __ATOMIC_SEQ_CST);
    const bool spiOk = ieOk && hostPowerSetIrqEnabled (true);
    bool irqNopOk = false;
    IOReturn irqNopRes = kIOReturnError;
    if (hostPowerIrqModeActive ()) {
      if (spiOk) {
        __atomic_store_n (&gPower.irqDisabled, false, __ATOMIC_RELEASE);
        irqNopRes = hostNop ();
        irqNopOk = (irqNopRes == kIOReturnSuccess);
        hostPowerLog ("resume %u: IRQ verify %s (IE expected=%08x readback=%08x, irq-NOP=%#x IS=%08x DB=%08x)",
                      number, irqNopOk ? "OK" : "FAILED", ieExpected, ieReadback, unsigned (irqNopRes),
                      read32 (gHost.hc, 0x20), read32 (gHost.hc, 0x58));
      } else {
        hostPowerLog ("resume %u: IRQ enable FAILED (ieOk=%u spiOk=%u IE expected=%08x readback=%08x IS=%08x)",
                      number, ieOk ? 1U : 0U, spiOk ? 1U : 0U, ieExpected, ieReadback, read32 (gHost.hc, 0x20));
      }
      if (!spiOk || !irqNopOk) {
        ++gPower.irqVerifyFailures;
        __atomic_store_n (&gPower.irqDisabled, true, __ATOMIC_RELEASE);
        hostPowerMaskIrqController ();
        (void) hostPowerSetIrqEnabled (false);
        hostPowerMaskIrqController ();
        const uint32_t db = read32 (gHost.hc, 0x58);
        const uint32_t is = read32 (gHost.hc, 0x20);
        const bool controllerHealthy = ieOk && db == 0 && !(is & hostFatalStatusMask ());
        if (!controllerHealthy) {
          hostPowerLog ("resume %u: IRQ verify fault (ieOk=%u DB=%08x IS=%08x); escalating to cold rebuild",
                        number, ieOk ? 1U : 0U, db, is);
          hostPowerClearProbeQuarantine ();
          unsigned coldAttempts = 0;
          ++gPower.coldRebuilds;
          ++gPower.exitFallbacks;
          const bool coldPhy = wasGdscCollapsed || hostPowerPhyResetPending ();
          if (!hostColdRebuild ("resume IRQ verify", coldPhy, &coldAttempts)) {
            gPower.lastStep = "resume IRQ cold rebuild";
            gPower.lastWhy = "cold rebuild after IRQ verify failure failed";
            hostLinkLost (number, "resume");
            return false;
          }
          if (coldPhy) hostPowerClearPhyReset ();
          hostRestoreAhit (number, "resume");
          hostAsyncDisarmTimeout ();
          ieExpected = ieReadback = 0;
          const bool ieRetryOk = hostPowerEnableIrqController (&ieExpected, &ieReadback);
          gPower.lastIeExpected = ieExpected;
          gPower.lastIeReadback = ieReadback;
          const bool spiRetryOk = ieRetryOk && hostPowerSetIrqEnabled (true);
          if (spiRetryOk) {
            __atomic_store_n (&gPower.irqDisabled, false, __ATOMIC_RELEASE);
            irqNopRes = hostNop ();
            irqNopOk = (irqNopRes == kIOReturnSuccess);
            hostPowerLog ("resume %u: post-rebuild IRQ verify %s (IE expected=%08x readback=%08x, irq-NOP=%#x)",
                          number, irqNopOk ? "OK" : "FAILED", ieExpected, ieReadback, unsigned (irqNopRes));
          } else {
            hostPowerLog ("resume %u: post-rebuild IRQ enable FAILED (ieOk=%u spiOk=%u IE expected=%08x readback=%08x)",
                          number, ieRetryOk ? 1U : 0U, spiRetryOk ? 1U : 0U, ieExpected, ieReadback);
          }
          if (!spiRetryOk || !irqNopOk) {
            __atomic_store_n (&gPower.irqDisabled, true, __ATOMIC_RELEASE);
            hostPowerMaskIrqController ();
            (void) hostPowerSetIrqEnabled (false);
            hostPowerMaskIrqController ();
          }
        }
        if (!irqNopOk) {
          ++gPower.irqPolledFallbacks;
          hostPowerFallbackToPolled ("resume IRQ delivery failed");
          __atomic_store_n (&gPower.irqDisabled, false, __ATOMIC_RELEASE);
          if (read32 (gHost.hc, 0x58) != 0 || hostNop () != kIOReturnSuccess) {
            unsigned coldAttempts = 0;
            ++gPower.coldRebuilds;
            ++gPower.exitFallbacks;
            const bool coldPhy = wasGdscCollapsed || hostPowerPhyResetPending ();
            if (!hostColdRebuild ("resume polled fallback", coldPhy, &coldAttempts) ||
                hostNop () != kIOReturnSuccess) {
              gPower.lastStep = "resume polled fallback NOP";
              gPower.lastWhy = "polled NOP failed after IRQ fallback";
              hostLinkLost (number, "resume");
              return false;
            }
            if (coldPhy) hostPowerClearPhyReset ();
            hostRestoreAhit (number, "resume");
          }
          hostPowerLog ("resume %u: IRQ fallback to polled mode verified (polled NOP OUT answered)", number);
        }
      }
    } else {
      __atomic_store_n (&gPower.irqDisabled, false, __ATOMIC_RELEASE);
    }
  } else {
    __atomic_store_n (&gPanicClockBlocked, false, __ATOMIC_SEQ_CST);
  }
  hostRestoreWriteBooster ();
  gPower.gdscCollapsed = false;
  ++gPower.resumes;
  gPower.state = UfsPower::On;
  hostCpuQosResume ();
  hostHoldSet (false);
  hostPowerLog ("resume %u: link out of Hibern8 (TX lane 0 %x -> %x), NOP OUT answered, IE %08x/%08x, auto-hibernate %s, queue released (%llu "
                "commands had waited, %u blocked IRQs) in %llu us", number, gPower.txBefore, gPower.txAfter,
                gPower.lastIeExpected, gPower.lastIeReadback, gPower.ahitSaved ? "on again" : "off",
                (unsigned long long) (gHoldWaits - gPower.held), gPower.spuriousBlockedIrqs,
                (unsigned long long) hostPowerMicros (mach_absolute_time () - t0));
  return true;
}
