// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu's writing slices for SM8635 (muyu, CSOT O81 dual-DSI DSC):
// B1c dynamic VFP refresh (DpuRefresh.h) & porch-based mode switching (DpuModeSwitch.h, 60/120/144 Hz),
// B1d Night Light PCC matrix & gamma fitting (DpuPcc.h), B1e panel light sleep/wake (DpuPanel.h).
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "DpuCold.h"
#include "DpuColdIo.h"
#include "DpuRscProbe.h"
#ifndef MUYU_SDE_PROGRAM
#define MUYU_SDE_PROGRAM 0
#endif
#if MUYU_SDE_PROGRAM
#include <MuyuSdeRscProgram.h>
#include "DpuRscMode2.h"
#endif
#include "DpuFlipKernel.h"
#include "DpuIdleWorker.h"
#include "DpuIdleBandwidth.h"
#include "DpuModeSwitch.h"
#include "DpuPanel.h"
#include "DpuPcc.h"
#include "DpuNightShift.h"
#include "DpuRefresh.h"
#include "DpuSleepScanout.h"
#include "DpuSliceArgs.h"
#include "DpuSleep.h"

SYSCTL_DECL(_machdep);

using namespace pianodpu;
using namespace pianodpu::slices;

extern "C" {
extern volatile int32_t piano_dpu_stage;
volatile int32_t piano_dpu_slices_stage = 0;
// Exported by ARMPlatformStandIn (library dependency of PianoDpu.json).
extern volatile uint32_t sm8750_mm_votes_owner;
extern volatile uint32_t sm8750_mm_votes[32];
// Exported by XNU (owns sm8750_rpmh_drv2_owner internally; never touch DRV-2 TCS directly).
struct piano_rpmh_cmd {
  uint32_t addr;
  uint32_t data;
  uint32_t wait;
};
int piano_rpmh_write_batch(uint32_t state, const struct piano_rpmh_cmd *cmds, uint32_t count);
void piano_s2idle_set_display_quiesced(bool quiesced);
}

bool dpuSlicesWanted();
void dpuSlicesReadArgs();
void dpuSlicesStart(IOService *dpu);
void dpuSlicesRegisterIdleSysctl(IOService *dpu);
bool dpuSlicesPlatformFunction(const OSSymbol *name, void *p1, void *p2, void *p3, IOReturn *result);
void dpuSlicesSleepStatus(bool *started, bool *displayOff, bool *panelManaged, const char **panelState, bool *scanout);

namespace {

SliceArgs gA;
bool gArgsRead = false;

bool readBootNumber(const char *name, void *buf, uint32_t bytes)
{
  return PE_parse_boot_argn(name, buf, int(bytes));
}

bool readBootString(const char *name, char *buf, uint32_t bytes)
{
  return PE_parse_boot_arg_str(name, buf, int(bytes));
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[480];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoDpu: %s\n", line);
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}
uint64_t nowMs() { return nowUs() / 1000; }

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v)
{
  __asm__ volatile("str %w0, [%1]\n dsb sy" ::"r"(v), "r"(a) : "memory");
}

struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 40;
Page gPages[kMaxPages];
unsigned gPageCount = 0, gMapFailures = 0, gRefused = 0, gIrqOffMisses = 0;
uint64_t gLoads = 0, gStores = 0;
int gPanelCtl = -1;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (!ml_get_interrupts_enabled()) {
    ++gIrqOffMisses;
    return 0;
  }
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

// Clear MuyuThermal's manual blank state and wake its loop BEFORE voting MM0 on wake so
// wake clocks are not clamped by stale dark-park state.
bool notifyMuyuThermalAwake()
{
  OSDictionary *match = IOService::serviceMatching("MuyuThermal");
  IOService *thermal = match ? IOService::copyMatchingService(match) : nullptr;
  if (match) match->release();
  if (!thermal) return false;
  bool ok = false;
  if (!thermal->isInactive()) {
    if (const OSSymbol *sym = OSSymbol::withCStringNoCopy("muyu-thermal-blank")) {
      ok = thermal->callPlatformFunction(sym, false, nullptr, nullptr, nullptr, nullptr) == kIOReturnSuccess;
      sym->release();
    }
  }
  thermal->release();
  return ok;
}

coldio::Mm0Bcm gMm0Bcm{};
bool gMm0BcmProbed = false;

bool ensureMm0BcmCached()
{
  if (gMm0BcmProbed) return gMm0Bcm.valid;
  gMm0BcmProbed = true;
  uint8_t *db = static_cast<uint8_t *>(IOMallocData(coldio::kCmdDbBytes));
  IODeviceMemory *m = db ? IODeviceMemory::withRange(coldio::kCmdDb, coldio::kCmdDbBytes) : nullptr;
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (db && map) {
    const uintptr_t dbVa = uintptr_t(map->getVirtualAddress());
    for (uint32_t i = 0; i < coldio::kCmdDbBytes; i += 4u) {
      const uint32_t w = rd32(dbVa + i);
      memcpy(db + i, &w, 4u);
    }
    (void)coldio::probeMm0Bcm(db, coldio::kCmdDbBytes, &gMm0Bcm);
  }
  if (map) map->release();
  if (db) IOFreeData(db, coldio::kCmdDbBytes);
  return gMm0Bcm.valid;
}

int32_t directMuyuMm0Vote(uint64_t avgBps, uint64_t peakBps, uint32_t *wordOut, uint32_t *addrOut)
{
  if (wordOut) *wordOut = 0u;
  if (addrOut) *addrOut = 0u;
  if (!ensureMm0BcmCached()) return int32_t(kIOReturnNotReady);
  const uint32_t word = coldio::encodeMm0BcmVoteBps(gMm0Bcm, avgBps, peakBps);
  if (!word || word == slices::kMm0CommitOnlyWord) return int32_t(kIOReturnBadArgument);
  const piano_rpmh_cmd cmd = {gMm0Bcm.addr, word, 1u};
  const int kr = piano_rpmh_write_batch(coldio::kRpmhStateActive, &cmd, 1u);
  if (kr != 0) return int32_t(kIOReturnIOError);
  if (wordOut) *wordOut = word;
  if (addrOut) *addrOut = gMm0Bcm.addr;
  return 0;
}

// Issue a synchronous live-cmd-db MM0 BCM active vote via MuyuThermal's "muyu-mm0-vote"
// platform function (serialized through DRV-2 piano_rpmh_write_batch with wait=1).
// Does not touch DISPCC/MDSS registers so cold wake can call it before powering MDSS on.
// Waking uses a short floor independent of the published display state.
IOReturn callMuyuMm0Vote(uint64_t avgBps, uint64_t peakBps, uint32_t *wordOut, uint32_t *addrOut, bool scanout = false, bool blanked = false)
{
  if (wordOut) *wordOut = 0u;
  if (addrOut) *addrOut = 0u;
  OSDictionary *match = IOService::serviceMatching("MuyuThermal");
  IOService *thermal = match ? IOService::copyMatchingService(match) : nullptr;
  if (match) match->release();
  if (!thermal) return kIOReturnNotFound;
  IOReturn mm0Rc = kIOReturnNotReady;
  if (!thermal->isInactive()) {
    if (const OSSymbol *sym = OSSymbol::withCStringNoCopy(blanked ? "muyu-mm0-blanked" : scanout ? "muyu-mm0-scanout" : "muyu-mm0-vote")) {
      mm0Rc = thermal->callPlatformFunction(sym, false,
                                            reinterpret_cast<void *>(uintptr_t(avgBps)),
                                            reinterpret_cast<void *>(uintptr_t(peakBps)),
                                            wordOut, addrOut);
      sym->release();
    } else {
      mm0Rc = kIOReturnNoMemory;
    }
  }
  thermal->release();
  return mm0Rc;
}

struct KernelIo {
  uint32_t rd(uint64_t pa)
  {
    const uintptr_t va = pageVa(pa);
    if (!va) {
      ++gMapFailures;
      return 0xffffffffu;
    }
    ++gLoads;
    return rd32(va + uintptr_t(pa & 0xfff));
  }
  bool wr(uint64_t pa, uint32_t v, int panelCtl = -1)
  {
    if (!storeAllowed(pa, v, gA.modesEnabled(), panelCtl >= 0 ? panelCtl : gPanelCtl)) {
      if (++gRefused <= 8) note("REFUSED store %#llx = %08x (not a register of the slices)", (unsigned long long)pa, v);
      return false;
    }
    const uintptr_t va = pageVa(pa);
    if (!va) {
      ++gMapFailures;
      return false;
    }
    ++gStores;
    wr32(va + uintptr_t(pa & 0xfff), v);
    return true;
  }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  uint64_t nowUs() { return ::nowUs(); }
  uint64_t pollDeadline(uint32_t us) { return ::nowUs() + us; }
  void pollWait(uint64_t deadline, bool sleep)
  {
    const uint64_t now = ::nowUs();
    if (now >= deadline) return;
    const uint64_t rem = deadline - now;
    if (sleep && rem >= 1000) IOSleep(uint32_t(rem / 1000));
    else IODelay(uint32_t(rem > 1000 ? 1000 : rem));
  }
  uintptr_t irqOff() { return uintptr_t(ml_set_interrupts_enabled(FALSE)); }
  void irqRestore(uintptr_t s) { ml_set_interrupts_enabled(boolean_t(s)); }
  uint32_t modeUnderruns() { return (rd(kMdp + kTopIntrStatus) | flipPendingUnderruns(false)) & kUnderrunBits; }
  bool clearModeUnderruns()
  {
    (void)flipPendingUnderruns(true);
    if (rd(kMdp + kTopIntrStatus) & kUnderrunBits) return wr(kMdp + kTopIntrClear, kUnderrunBits);
    return true;
  }
  bool voteModeBandwidth(const Mode &mode, unsigned peakFloorHz = 0, bool blanked = false)
  {
    // Verify the live MDP clock gate, enforce the configured bandwidth cap, and issue a
    // live-cmd-db MM0 BCM active vote via MuyuThermal's "muyu-mm0-vote" platform function
    // (serialized through DRV-2 piano_rpmh_write_batch). Boot-arg muyu-mm0-vote=0 opts out.
    const uint64_t frameBytes = uint64_t(kPanelWidth) * kPanelHeight * 4;
    const uint64_t needBytesPerSec = frameBytes * mode.hz;
    const uint64_t peakBytesPerSec = idlerefresh::scanPeak(frameBytes * (mode.hz > peakFloorHz ? mode.hz : peakFloorHz));
    const uint32_t defaultCapMBps = uint32_t((frameBytes * modes::kHighModeHz + 999999) / 1000000);
    uint32_t capMBps = defaultCapMBps;
    readBootNumber("piano-dpu-bandwidth-mbps", &capMBps, sizeof capMBps);
    const uint32_t mdpCbcr = rd(kDispCc + kCcMdp);
    const uint32_t mdpRcgCfg = rd(kDispCc + kCcMdpRcg + 4u);
    const bool rcgOk = mdpRcgCfg != 0xffffffffu && (mdpRcgCfg & (7u << 8)) != 0u;
    const uint32_t baseMdpKHz = 575000u;   // conservative boot OPP ceiling reference for scaling log
    const uint32_t scaledFloorKHz = uint32_t((uint64_t(mode.hz) * baseMdpKHz) / modes::kHighModeHz);
    const bool gateOk = mode.hz <= modes::kHighModeHz && needBytesPerSec <= uint64_t(capMBps) * 1000000 &&
                        branchOn(mdpCbcr) && rcgOk;
    if (!gateOk) {
      note("mode: bw-check %u Hz need=%llu MB/s cap=%u MB/s mdp-cbcr=%08x rcg-cfg=%08x scaled-floor=%u kHz -> refused",
           mode.hz, (unsigned long long)((needBytesPerSec + 999999) / 1000000), capMBps, mdpCbcr, mdpRcgCfg,
           scaledFloorKHz);
      return false;
    }
    uint32_t mm0Enabled = 1u;
    readBootNumber("muyu-mm0-vote", &mm0Enabled, sizeof mm0Enabled);
    uint32_t mm0Word = 0u, mm0Addr = 0u;
    IOReturn mm0Rc = kIOReturnSuccess;
    if (mm0Enabled != 0u)
      mm0Rc = callMuyuMm0Vote(needBytesPerSec, peakBytesPerSec, &mm0Word, &mm0Addr, blanked, blanked);
    const bool mm0Ok = !mm0Enabled || (mm0Rc == kIOReturnSuccess &&
        (!peakFloorHz || (mm0Word && mm0Word != kMm0CommitOnlyWord)));
    if (mode.hz == modes::kHighModeHz || !mm0Ok) {
      note("mode: bw-vote %u Hz need=%llu MB/s peak=%llu MB/s cap=%u MB/s mdp-cbcr=%08x rcg-cfg=%08x scaled-floor=%u kHz mm0=%s(addr=%#x word=%#x rc=%#x) -> %s",
           mode.hz, (unsigned long long)((needBytesPerSec + 999999) / 1000000),
           (unsigned long long)((peakBytesPerSec + 999999) / 1000000), capMBps, mdpCbcr, mdpRcgCfg,
           scaledFloorKHz, mm0Enabled ? (mm0Ok ? "ok" : "fail") : "opt-out", mm0Addr, mm0Word,
           unsigned(mm0Rc), mm0Ok ? "ok" : "refused");
    }
    return mm0Ok;
  }
};
KernelIo gIo;

bool premap()
{
  const uint64_t at[] = {
      kGcc + kGccDispAhb, kDispCc + kCcMdssGdsc, kDispCc + kCcAhb, kDispCc + kCcNonGdscAhb,
      kDispCc + kCcMdp, kDispCc + kCcPclk0, kDispCc + kCcPclk1, kDispCc + kCcByte0,
      kDispCc + kCcByte1, kDispCc + kCcEsc0, kDispCc + kCcMdpRcg, kMdp,
      intfReg(1, 0), intfReg(2, 0), dsiReg(0, 0), dsiReg(1, 0),
  };
  for (uint64_t pa : at)
    if (!pageVa(pa)) return false;
  for (unsigned d = 0; d < kDsppCount; ++d)
    if (!pageVa(pccReg(d, 0))) return false;
  for (unsigned c = 0; c < kCtlCount; ++c)
    if (!pageVa(ctlReg(c, 0))) return false;
  return true;
}

IOService *gService = nullptr;
IOLock *gLock = nullptr;
volatile uint32_t gIdleRefreshLive = 0u;
struct sysctl_oid gIdleRefreshOid, gIdleStatsOid;
bool gIdleRefreshRegistered = false;
struct Shared {
  bool wake = false;
  bool started = false;
  refresh::Policy policy;
  idlerefresh::Worker idle;
  bool publishIdle = false;
  pcc::State color;
  pcc::NightShift night;
  bool replayColor = false;
  bool displayWake = false;
  bool colorDirty = false;
  uint32_t matrixCalls = 0, matrixRefused = 0, gammaCalls = 0, gammaFits = 0, swapCalls = 0, panelCalls = 0;
  uint64_t lastRaw[9] = {};
  uint32_t lastFunction = 0, lastArg = 0;
  const char *lastMatrixWhy = "";
  bool matrixLog = false, lastMatrixOk = false;
  const char *lastGammaWhy = "";
  uint32_t gammaWorstMilli = 0, gammaWords = 0;
  bool gammaLog = false;
  int panelWant = -1;
  int cabcWant = -1;
  bool cabcCtrl = true, cabcWaiting = false, cabcDone = false;
  IOReturn cabcResult = kIOReturnNotReady;
  unsigned modeWant = 0;
  uint64_t modeSeq = 0, modeDone = 0;
  bool modeWaiting = false, panelWaiting = false, panelDone = false;
  IOReturn panelResult = kIOReturnNotReady;
  IOReturn modeResult = kIOReturnSuccess;
  unsigned modeVerifiedHz = 0;
} gS;

LivePath gPath;
bool gAsleep = false, gEnginesStopped = false, gRefreshBroken = false, gPanelBroken = false, gPccBroken = false;
bool gScanoutActive = true;
unsigned gHz = 120;
int gLastCabcMode = -1;  // last CABC mode successfully committed via PianoDpuCabc (-1 = never set)
uint32_t gSwitches = 0, gSwitchFailures = 0, gSleeps = 0, gPccApplies = 0, gPccFailures = 0;
unsigned gPccEnabledMask = 0;   // DSPPs whose PCC the last successful apply left on
int gPccActiveState = -1;       // -1 = never logged, 0 = base/neutral (off), 1 = color matrix active (on)
pcc::Matrix gPccBase = pcc::identity(), gPccLast = pcc::identity();
bool gPccLastValid = false;
refresh::Options gRefreshOptions;
idlerefresh::Bandwidth gIdleBandwidth;
panel::Options gPanelOptions;
panel::Fetch gPanelFetch{};

// ------------------------------------------------------------------------------------------------- Level 2 cold runtime
struct ColdRegion {
  uint64_t pa;
  uint32_t size;
  IOMemoryMap *map;
  uintptr_t va;
};
ColdRegion gColdRegions[] = {
    {cold::pinCfg(cold::kO81ResetGpio), 0x1000u, nullptr, 0},
    {cold::pinCfg(cold::kO81VspGpio), 0x1000u, nullptr, 0},
    {cold::pinCfg(cold::kO81VsnGpio), 0x1000u, nullptr, 0},
    {(kGcc + kGccDispHfAxi) & ~0xfffull, 0x1000u, nullptr, 0},
    {kDispCc, cold::kCcBytes, nullptr, 0},
    {cold::kDispRsc, coldio::kDispRscMapBytes, nullptr, 0},
    {kMdss, 0x84000u, nullptr, 0},
    {kDsi[0], 0x4000u, nullptr, 0},
    {kVbif, 0x2000u, nullptr, 0},
};
cold::ColdConfig gColdCfg{};
#if MUYU_SDE_PROGRAM
IOMemoryMap *gSdeWrapper = nullptr;
rscmode2::Session gSdeSession{};
coldio::DispRscSnapshot gSdePre{};
#endif
coldio::Runtime gColdRt{};
cold::Snapshot *gColdSnap = nullptr;
bool gColdRequested = false;
dpusleep::Gate gSleepGate;
unsigned gSystemDepth = 2;
unsigned gRestoredSleeps = 0;
char gPanelFailure[160] = {};
bool gColdActiveSleep = false;
// Only the slice worker drives this phase. Keep flips paused and gAsleep
// asserted until both interfaces advance. Never replay DCS to recheck frames.
bool gAwaitingFrames = false;
uint32_t gFrameStalls = 0, gLateWakes = 0;
uint32_t gColdSleeps = 0, gColdWakes = 0, gColdFailures = 0;
cold::ColdFallbackTracker gColdFallback{};
uint32_t gColdMisses = 0, gColdRefused = 0;
char gColdFailReasonBuf[256] = {};
char gColdMismatchBuf[512] = {};
char gColdDsiProbeBuf[192] = {};
char gColdDiagBuf[1024] = {};
bool gColdLastBusy = false;

// Symmetric IOPlatformSleepAction / IOPlatformWakeAction scanout quiesce state (priority 50000).
IOService *gSleepSvc = nullptr;
bool gSleepOn = false;
IOMemoryMap *gSleepGcc = nullptr;
IOMemoryMap *gSleepDispcc = nullptr;
IOMemoryMap *gSleepIntf = nullptr;
sleep_scanout::State gSleepState{};
bool gSleepScanoutStopped = false;
bool gSleepExternalActive = false;
volatile uint32_t gSleepFlags = 0u;
IOLock *gPanelPowerLock = nullptr;
sleep_scanout::PowerGateState gPanelPowerGate{};

IOLock *ensurePanelPowerLock()
{
  if (IOLock *cur = __atomic_load_n(&gPanelPowerLock, __ATOMIC_ACQUIRE)) return cur;
  IOLock *lock = IOLockAlloc();
  if (!lock) return nullptr;
  IOLock *expected = nullptr;
  if (!__atomic_compare_exchange_n(&gPanelPowerLock, &expected, lock, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    IOLockFree(lock);
    return expected;
  }
  return lock;
}

// Serializes panelSleep()/panelWake()/coldInitRuntime() on piano-dpu-slices against
// sleepScanoutPreSleep()/sleepScanoutPostResume() on IOPlatformExpert without holding
// gPanelPowerLock or gLock across blocking IOSleep()/MMIO/RPMh transitions.
struct ScopedPanelPowerGate {
  IOLock *lock = nullptr;
  ScopedPanelPowerGate() : lock(ensurePanelPowerLock())
  {
    if (!lock) return;
    sleep_scanout::enterPowerGate(
        gPanelPowerGate,
        [this]() { IOLockLock(lock); },
        [this]() { IOLockUnlock(lock); },
        [this]() { IOLockSleep(lock, &gPanelPowerGate, THREAD_UNINT); });
  }
  ~ScopedPanelPowerGate()
  {
    if (!lock) return;
    sleep_scanout::leavePowerGate(
        gPanelPowerGate,
        [this]() { IOLockLock(lock); },
        [this]() { IOLockUnlock(lock); },
        [this]() { IOLockWakeup(lock, &gPanelPowerGate, false); });
  }
  ScopedPanelPowerGate(const ScopedPanelPowerGate &) = delete;
  ScopedPanelPowerGate &operator=(const ScopedPanelPowerGate &) = delete;
};

// Bit layout of gSleepFlags (lock-free snapshot for readDisplayPolicy() and dpuSlicesSleepStatus()):
//   bit 0: slices thread started
//   bit 1: panel managed (gA.panel != 0 && !gPanelBroken)
//   bit 2: gAsleep
//   bit 3: gEnginesStopped
//   bit 4: gPanelBroken
//   bit 5: display off (DisplayFollow reported piano-display-power=false)
//   bit 6: gSleepScanoutStopped
//   bit 7: gSleepExternalActive
//   bit 8: gColdActiveSleep
void updateSleepFlags();
sleep_scanout::PanelWakeRecoveryResult recoverSleepScanoutWake();

void setColdFailReason(const char *why)
{
  if (why == gColdFailReasonBuf) return;
  snprintf(gColdFailReasonBuf, sizeof gColdFailReasonBuf, "%s", (why && why[0]) ? why : "");
}

uintptr_t coldRegionVa(uint64_t pa, uint64_t base, uint32_t size, uintptr_t va)
{
  return (va && pa >= base && pa - base < size) ? va + uintptr_t(pa - base) : 0;
}

uintptr_t coldVa(uint64_t pa)
{
  for (const ColdRegion &r : gColdRegions) {
    if (const uintptr_t a = coldRegionVa(pa, r.pa, r.size, r.va)) return a;
  }
  return 0;
}

void coldUnmapAll()
{
#if MUYU_SDE_PROGRAM
  gColdCfg.rscMode2 = nullptr;
  if (gSdeWrapper) {
    gSdeWrapper->release();
    gSdeWrapper = nullptr;
  }
#endif
  for (ColdRegion &r : gColdRegions) {
    if (r.map) {
      r.map->release();
      r.map = nullptr;
      r.va = 0;
    }
  }
}

struct ColdBackend {
  uint32_t rscRd(uint32_t off)
  {
    const uintptr_t a = (off & 3u) ? 0 : coldVa(cold::kDispRsc + off);
    if (!a) {
      ++gColdMisses;
      return 0xffffffffu;
    }
    return rd32(a);
  }
  bool rscWr(uint32_t off, uint32_t v)
  {
    if ((off & 3u) || off >= coldio::kDispRscMapBytes) return false;
    const uintptr_t a = coldVa(cold::kDispRsc + off);
    if (!a) {
      ++gColdMisses;
      return false;
    }
    wr32(a, v);
    return true;
  }
  int rpmhWriteBatch(uint32_t state, const coldio::RpmhCmd *cmds, unsigned count)
  {
    if (!cmds || !count || count > 3u) return -22;
    piano_rpmh_cmd out[3];
    for (unsigned i = 0; i < count; ++i) out[i] = {cmds[i].addr, cmds[i].data, cmds[i].wait};
    return piano_rpmh_write_batch(state, out, count);
  }
  volatile uint32_t *mmWords() { return sm8750_mm_votes; }
  volatile uint32_t *mmLock() { return &sm8750_mm_votes_owner; }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
} gColdBackend;

struct ColdKernelIo {
  uint32_t rd(uint64_t pa)
  {
    const uintptr_t a = (pa & 3u) ? 0 : coldVa(pa);
    if (!a) {
      ++gColdMisses;
      return 0xffffffffu;
    }
    ++gLoads;
    return rd32(a);
  }
  bool wr(uint64_t pa, uint32_t v, int = -1)
  {
    if (!cold::storeAllowed(pa, gColdCfg)) {
      if (++gColdRefused <= 8) note("cold: REFUSED store %#llx = %08x", (unsigned long long)pa, v);
      return false;
    }
    const uintptr_t a = coldVa(pa);
    if (!a) {
      ++gColdMisses;
      return false;
    }
    ++gStores;
    wr32(a, v);
    return true;
  }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  uint64_t nowUs() { return ::nowUs(); }
  uint64_t pollDeadline(uint32_t us) { return ::nowUs() + us; }
  void pollWait(uint64_t deadline, bool sleep)
  {
    const uint64_t now = ::nowUs();
    if (now >= deadline) return;
    const uint64_t rem = deadline - now;
    if (sleep && rem >= 1000) IOSleep(uint32_t(rem / 1000));
    else IODelay(uint32_t(rem > 1000 ? 1000 : rem));
  }
  uintptr_t irqOff() { return uintptr_t(ml_set_interrupts_enabled(FALSE)); }
  void irqRestore(uintptr_t s) { ml_set_interrupts_enabled(boolean_t(s)); }
  bool vddio(bool on) { return coldio::vddioVote(gColdRt, gColdBackend, on); }
  bool dispRscMmcxVote(bool on)
  {
#if MUYU_SDE_PROGRAM
    if (!on && gSdeSession.entered) return coldio::mmcxVote(gColdRt, gColdBackend, false, &gSdePre);
#endif
    return coldio::mmcxVote(gColdRt, gColdBackend, on);
  }
} gColdIo;

#if MUYU_SDE_PROGRAM
struct SdeIo {
  uintptr_t wrapper;
  uint32_t rd(uint64_t addr) { return gColdIo.rd(addr); }
  uint32_t drv(uint32_t off) { return gColdBackend.rscRd(off); }
  uint32_t wrap(uint32_t off)
  {
    return (off & 3u) || off > rscprobe::kWrapperBytes - 4 ? ~0u : rd32(wrapper + off);
  }
  bool putDrv(uint32_t off, uint32_t value)
  {
    return rscmode2::drvAllowed(off) && gColdBackend.rscWr(off, value);
  }
  bool putWrap(uint32_t off, uint32_t value)
  {
    if (!rscmode2::wrapAllowed(off) || off > rscprobe::kWrapperBytes - 4) return false;
    wr32(wrapper + off, value);
    return true;
  }
  bool setGdsc(uint32_t value) { return gColdIo.wr(rscmode2::kGdsc, value); }
  void delayUs(uint32_t us) { IODelay(us); }
};

bool switchDisplayRsc(bool enter)
{
  if (!gSdeWrapper || !gColdRt.ready || !gColdRt.mmcxRegistered) return false;
  SdeIo io{uintptr_t(gSdeWrapper->getVirtualAddress())};
  if (!io.wrapper) return false;
  if (!enter) return gSdeSession.exit(io);
  gSdePre = {};
  if (!gSdeSession.idle(io) || !coldio::snapshotDispRsc(gColdBackend, gColdRt, &gSdePre, nullptr) ||
      !coldio::emptyMode2Slots(gSdePre)) return gSdeSession.fail("pre-snapshot");
  return gSdeSession.enter(io, kMuyuSdeRscProgram);
}
#endif

struct ScopedFlipLock {
  IOLock *lock = nullptr;
  ScopedFlipLock() : lock(flipTransactionLock())
  {
    if (lock) IOLockLock(lock);
  }
  ~ScopedFlipLock()
  {
    if (lock) IOLockUnlock(lock);
  }
};

void milliHz(uint64_t mhz, unsigned *whole, unsigned *frac)
{
  *whole = unsigned(mhz / 1000);
  *frac = unsigned(mhz % 1000);
}

void publish()
{
  updateSleepFlags();
  if (!gService) return;
  gService->setProperty("piano-dpu-refresh-hz", gHz, 32);
  gService->setProperty("piano-display-scanout", gScanoutActive ? kOSBooleanTrue : kOSBooleanFalse);
  if (gA.panel || gColdRequested) {
    gService->setProperty("piano-dpu-panel", gPanelBroken ? "broken" : gAwaitingFrames ? "awaiting-frames" : gAsleep ? "asleep" : "awake");
    gService->setProperty("muyu-display-phase", dpusleep::name(gSleepGate.phase(gPanelBroken, gAwaitingFrames, gColdActiveSleep, gAsleep)));
    gService->setProperty("muyu-display-restored", gRestoredSleeps, 32);
    gService->setProperty("muyu-display-failure", gPanelFailure);
    gService->setProperty("muyu-display-depth", gSystemDepth, 32);
#if MUYU_SDE_PROGRAM
    if (gColdCfg.rscMode2) {
      const auto &st = gSdeSession;
      char msg[384];
      snprintf(msg, sizeof msg,
          "%s enter=%u exit=%u armed=%u errors=%u down=0x%x up=0x%x seq-pc=0x%x busy=0x%x mode=0x%x reg=0x%x got=0x%x want=0x%x rejected=0x%x"
          " gdsc=0x%x cfg=0x%x ov=0x%x ctrl2=0x%x",
          st.reason, st.entries, st.exits, unsigned(st.armed), st.errors, st.down, st.up, st.pc, st.busy,
          st.mode, st.mismatch, st.actual, st.expected, st.rejected, st.gdsc, st.cfg, st.control, st.override2);
      gService->setProperty("muyu-display-rsc-mode2", msg);
    }
#endif
    gService->setProperty("muyu-display-mmcx-registered", gColdRt.mmcxRegistered ? kOSBooleanTrue : kOSBooleanFalse);
    gService->setProperty("piano-dpu-panel-level", gA.panel, 32);
    gService->setProperty("piano-dpu-cold-sleeps", gColdSleeps, 32);
    gService->setProperty("piano-dpu-frame-stalls", gFrameStalls, 32);
    gService->setProperty("piano-dpu-late-wakes", gLateWakes, 32);
    gService->setProperty("piano-dpu-cold-wakes", gColdWakes, 32);
    gService->setProperty("piano-dpu-cold-failures", gColdFailures, 32);
    gService->setProperty("piano-dpu-cold-fail-reason", gColdFailReasonBuf);
    gService->setProperty("piano-dpu-cold-mismatch", gColdMismatchBuf);
    gService->setProperty("piano-dpu-cold-dsi-probe", gColdDsiProbeBuf);
    gService->setProperty("piano-dpu-cold-diag", gColdDiagBuf);
  }
  if ((gA.pcc || gA.nightShift) && gPccLastValid) {
    char s[96];
    snprintf(s, sizeof s, "%d %d %d", pcc::milli(gPccLast.m[0][0]), pcc::milli(gPccLast.m[1][1]), pcc::milli(gPccLast.m[2][2]));
    gService->setProperty("piano-dpu-pcc", s);
  }
}

bool reread(const char *after)
{
  const LivePath p = readPath(gIo, gA.ahbVote == 1);
  if (!p.ok) {
    note("path after %s: %s", after, p.why);
    return false;
  }
  gPath = p;
  gHz = modes::rateForTotals(p.link[0].htotal, p.link[0].vtotal);
  gScanoutActive = p.ok;
  return true;
}

// Called only by the slices thread. The power gate stabilises the sleep state
// across preflight, stage, verification and (when necessary) rollback.
bool nightShiftDisplayOff();
bool refreshReady(bool gateHeld = false)
{
  // Avoid racing the platform sleep thread when choosing a sleep deadline.
  // Read its live fields only after acquiring the panel power gate.
  const bool stopped = gateHeld ? (gSleepScanoutStopped || !gScanoutActive) :
                       (__atomic_load_n(&gSleepFlags, __ATOMIC_ACQUIRE) & (1u << 6)) != 0u;
  return !nightShiftDisplayOff() && !stopped && !gAsleep && !gPanelBroken && !gSleepGate.blanked &&
         !gEnginesStopped && !gAwaitingFrames && gPath.ok && !gRefreshBroken &&
         (gHz == modes::kInheritedModeHz || gHz == modes::kBootModeHz);
}

// Keep the governor's display client and the synchronous MM0 mode floor
// consistent. Never assume UBWC savings. The 120 Hz peak covers both rates.
idlerefresh::VoteResult voteIdleBandwidth(unsigned hz)
{
  using idlerefresh::VoteResult;
  const Mode *target = modes::modeByHz(hz);
  if (!target) return VoteResult::Unchanged;
  const bool bus = flipDisplayRateVote(hz);
  if (!bus && hz == 60u) return VoteResult::Unchanged;
  return gIo.voteModeBandwidth(*target, 120u) && bus ? VoteResult::Applied : VoteResult::Partial;
}

void publishIdleStats()
{
  if (!gService) return;
  IOLockLock(gLock);
  const bool dirty = gS.publishIdle;
  gS.publishIdle = false;
  const auto stats = gS.idle.stats();
  const unsigned enabled = gS.idle.enabled() && !gRefreshBroken;
  const unsigned mode = gS.idle.mode();
  const unsigned reason = unsigned(gS.idle.lastWake());
  const unsigned lastUs = gS.idle.lastUs();
  IOLockUnlock(gLock);
  if (!dirty) return;
  gService->setProperty("piano-dpu-idle-mode", mode, 32);
  gService->setProperty("piano-dpu-idle-bw-reduced", gIdleBandwidth.restorePending && !gIdleBandwidth.disabled ? kOSBooleanTrue : kOSBooleanFalse);
  gService->setProperty("piano-dpu-idle-bw-failures", gIdleBandwidth.failures, 32);
  gService->setProperty("piano-dpu-idle-underruns", flipUnderrunEpoch(), 32);
  gService->setProperty("piano-dpu-idle-enabled", enabled, 32);
  gService->setProperty("piano-dpu-idle-drops", stats.dropsTo60 + stats.dropsTo30, 64);
  gService->setProperty("piano-dpu-idle-wakes", stats.wakesTo120, 64);
  gService->setProperty("piano-dpu-idle-failures", stats.switchesFailed, 64);
  gService->setProperty("piano-dpu-idle-wake-reason", reason, 32);
  gService->setProperty("piano-dpu-idle-switch-us", lastUs, 32);
}

enum class SwitchOwner { Manual, Idle, Suspend };

bool doSwitch(unsigned hz, const char *why, SwitchOwner owner = SwitchOwner::Manual)
{
  const bool idle = owner != SwitchOwner::Manual;
  const unsigned vt = refresh::vtotalForHz(hz);
  if (!vt) return false;
  refresh::Switch s;
  const uint64_t t0 = nowUs();
  if (idle) {
    if (hz == 120u && !gIdleBandwidth.restore(voteIdleBandwidth)) {
      // No unbounded retries and no high-rate transition with a low vote.
      IOLockLock(gLock);
      gS.idle.failed(nowMs());
      gS.publishIdle = true;
      IOLockUnlock(gLock);
      note("idle-refresh: full-rate bandwidth restore refused; holding verified rate");
      return false;
    }
    refresh::Options options = gRefreshOptions;
    // As in the manual mode path, measure several complete frame intervals.
    // Read-only sampling does not hold the flip lock.
    options.measureMs = hz == 120u ? 38u : hz == 60u ? 60u : 120u;
    bool staging = false;
    auto locked = [&](auto fn) {
      ScopedFlipLock guard;
      fn();
      if (staging) flipInvalidateCleanEpochs();
    };
    auto stillWanted = [&]() {
      IOLockLock(gLock);
      const uint64_t now = nowMs();
      const auto d = gS.idle.decide(now);
      if (owner == SwitchOwner::Suspend) {
        // The normal worker refuses all requests during blank. Only allow a
        // synchronous return to the base rate after the flipper has drained.
        staging = gSleepGate.blanked && gSleepGate.systemOff && gS.idle.ownsDrop() &&
                  gHz == 60u && hz == 120u && gScanoutActive && !gAsleep && !gPanelBroken &&
                  !gEnginesStopped && !gAwaitingFrames && gPath.ok && !gRefreshBroken;
      } else if (refreshReady(true) && gS.panelWant < 0 && !gS.modeWant &&
                 d.action == idlerefresh::Action::SwitchNow && d.targetHz == hz) {
        (void)gS.idle.begin(now);
        staging = true;
      }
      IOLockUnlock(gLock);
      return staging;
    };
    s = refresh::switchGuarded(gIo, gPath, vt, options, locked, stillWanted, flipUnderrunEpoch);
    if (s.cancelled) return false;
  } else {
    ScopedFlipLock guard;
    s = refresh::switchTo(gIo, gPath, vt, gRefreshOptions);
    if (s.stores) flipInvalidateCleanEpochs();
  }
  const uint32_t us = uint32_t(nowUs() - t0);
  const bool fresh = reread("a switch");
  if (s.ok && (!fresh || gHz != hz || gPath.link[0].vtotal != vt || gPath.link[1].vtotal != vt)) {
    s.ok = false;
    s.why = "live path did not confirm verified refresh";
  }
  unsigned w, f;
  milliHz(s.rate.milliHz, &w, &f);
  ++gSwitches;
  if (s.ok) {
    if (gSwitches <= 50 || gSwitches % 100 == 0)
      note("refresh: %u -> %u lines (%u Hz, %s): ok in %u us: latched in %d us, %u stores, line window %u of 3; measured %u.%03u Hz (frames "
           "%u/%u in %llu us, lockstep); periods %08x/%08x dsi totals %08x/%08x; switch %u",
           s.from, s.to, hz, why, us, s.latchUs, s.stores, s.tries - 1, w, f, s.rate.frames[0], s.rate.frames[1],
           (unsigned long long)s.rate.us, s.period[0], s.period[1], s.dsiTotal[0], s.dsiTotal[1], gSwitches);
  } else {
    ++gSwitchFailures;
    note("refresh: %u -> %u lines (%u Hz, %s): %s: %s%s; latched %d us, %u stores (%u refused), measured %u.%03u Hz (frames %u/%u), "
         "underrun %08x, periods %08x/%08x dsi totals %08x/%08x",
         s.from, s.to, hz, why, s.reverted ? "ANOMALY" : "refused", s.why,
         s.reverted ? (s.revertOk ? "; switched back, verified" : "; SWITCHED BACK BUT THAT FAILED TOO") : "",
         s.latchUs, s.stores, s.refused, w, f, s.rate.frames[0], s.rate.frames[1], s.underrun, s.period[0], s.period[1], s.dsiTotal[0],
         s.dsiTotal[1]);
    gRefreshBroken = true;
    IOLockLock(gLock);
    gS.policy.disable();
    gS.idle.failed(nowMs());
    gS.publishIdle = true;
    IOLockUnlock(gLock);
    note("refresh: off for this boot");
  }
  if (idle && s.ok) {
    IOLockLock(gLock);
    gS.idle.applied(gHz, nowMs(), us);
    const bool quiet = gS.idle.enabled() && gS.panelWant < 0 && !gS.modeWant &&
                       gS.idle.decide(nowMs()).action == idlerefresh::Action::None;
    gS.publishIdle = true;
    IOLockUnlock(gLock);
    if (quiet && gA.idleBandwidth && refreshReady(true))
      gIdleBandwidth.afterVerifiedDrop(gHz, voteIdleBandwidth);
  }
  publish();
  return s.ok;
}

void refreshStart()
{
  gRefreshOptions.db = refresh::Db(gA.refreshDb);
  const char *why = refresh::refuse(gPath);
  note("refresh: %s; now %u lines (%u Hz, htotal %u, progFetch %08x)",
       gA.refresh == kRefreshPlan ? "plan only (nothing written)" : gA.refresh == kRefreshAuto ? "auto" : gA.refresh == 60 ? "60 Hz" : "120 Hz",
       gPath.link[0].vtotal, gHz, gPath.link[0].htotal, gPath.link[0].progFetch);
  note("refresh: DSI timing shadow: %s (mode +%#x, flush +%#x); policy idle %u ms, burst %u in %u ms, dwell %u ms; %s",
       refresh::dbName(gRefreshOptions.db), refresh::dbWords(gRefreshOptions.db).mode,
       refresh::dbWords(gRefreshOptions.db).flush, gA.policy.idleMs, gA.policy.burstSwaps, gA.policy.burstWindowMs, gA.policy.dwellMs,
       why ? why : "the path takes a VFP switch");
  if (why) {
    gRefreshBroken = true;
    return;
  }
  if (gA.refresh == kRefreshPlan) {
    const refresh::Plan pl = refresh::plan(gPath, gHz == 60 ? kVtotal120 : kVtotal60, gRefreshOptions.db);
    refresh::describePlan(pl, gHz == 60 ? 120 : 60, note);
    gRefreshBroken = true;
    return;
  }
  if (gA.refreshTest) {
    unsigned ok = 0;
    const uint64_t t0 = nowUs();
    for (unsigned k = 0; k < gA.refreshTest && !gRefreshBroken; ++k) {
      if (doSwitch(60, "test")) ++ok;
      IOSleep(1000);
      if (!gRefreshBroken && doSwitch(120, "test")) ++ok;
      IOSleep(1000);
    }
    note("refresh: test: %u of %u switches ok in %llu s", ok, 2 * gA.refreshTest, (unsigned long long)((nowUs() - t0) / 1000000));
  }
  if (gRefreshBroken) return;
  if (gA.refresh == 60 && gHz != 60) doSwitch(60, "piano-dpu-refresh=60");
  else if (gA.refresh == 120 && gHz != 120) doSwitch(120, "piano-dpu-refresh=120");
  else if (gA.refresh == 60 || gA.refresh == 120) note("refresh: already %u Hz", gHz);
  IOLockLock(gLock);
  gS.policy.applied(gHz, nowMs());
  if (!gA.autoRefreshAllowed()) gS.policy.disable();
  IOLockUnlock(gLock);
  publish();
}

void logMatrix(const char *what, const pcc::Matrix &m)
{
  note("pcc: %s [%d %d %d | %d %d %d | %d %d %d] (thousandths)", what,
       pcc::milli(m.m[0][0]), pcc::milli(m.m[0][1]), pcc::milli(m.m[0][2]),
       pcc::milli(m.m[1][0]), pcc::milli(m.m[1][1]), pcc::milli(m.m[1][2]),
       pcc::milli(m.m[2][0]), pcc::milli(m.m[2][1]), pcc::milli(m.m[2][2]));
}

bool pccApply(const pcc::Matrix &m, const char *why)
{
  ScopedFlipLock guard;
  const pcc::Apply a = pcc::apply(gIo, gPath, m, gA.pccNegative != 0);
  ++gPccApplies;
  if (a.ok) {
    gPccLast = m;
    gPccLastValid = true;
  } else {
    ++gPccFailures;
  }
  unsigned enMask = 0, first = kDsppCount;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((a.dspps >> d) & 1u)) continue;
    if (first == kDsppCount) first = d;
    if (a.enable[d] & 1u) enMask |= 1u << d;
  }
  char readbackLine[96] = {};
  if (a.ok && first < kDsppCount) {
    const auto &p = a.readback[first];
    // Ascending offsets +0x10..+0x30, grouped by input R/G/B (erhai 119e52ff).
    snprintf(readbackLine, sizeof readbackLine, "%05x %05x %05x | %05x %05x %05x | %05x %05x %05x",
             p[0][0], p[1][0], p[2][0], p[0][1], p[1][1], p[2][1], p[0][2], p[1][2], p[2][2]);
    if (gService) gService->setProperty("piano-dpu-pcc-readback", readbackLine);
  }
  const int activeState = pcc::same(m, gPccBase) ? 0 : 1;
  const bool explicitReplay = why && (!strncmp(why, "re-applied", 10) ||
                                      !strcmp(why, "mode switch") ||
                                      !strcmp(why, "test diagonal"));
  // Fades step the PCC matrix hundreds of times over 5 s: only log failures,
  // explicit replays, or on/off state switches (erhai 119e52ff).
  if (!a.ok || explicitReplay || activeState != gPccActiveState || enMask != gPccEnabledMask) {
    if (a.ok && first < kDsppCount) {
      note("pcc: %s (%s) -> apply %u, dspps %x, en %x, %d us; DSPP%u %s",
           why, activeState ? "on" : "off", gPccApplies, a.dspps, enMask, a.latchUs, first, readbackLine);
    } else {
      note("pcc: %s -> dspp mask %x: %s; latched in %d us, %u stores (%u refused)",
           why, a.dspps, a.ok ? "ok" : a.why, a.latchUs, a.stores, a.refused);
    }
  }
  if (a.ok) {
    gPccActiveState = activeState;
    gPccEnabledMask = enMask;
  }
  if (gPccFailures >= 3 && !gPccBroken) {
    gPccBroken = true;
    note("pcc: off for this boot after %u failed writes", gPccFailures);
  }
  publish();
  return a.ok;
}

pcc::Matrix pccWanted(bool *approximate)
{
  IOLockLock(gLock);
  pcc::Matrix user = gS.color.pcc(gA.pccEncode != 0, approximate);
  if (gA.nightShift) user = gS.night.corrected(user);
  gS.colorDirty = false;
  IOLockUnlock(gLock);
  return pcc::multiply(gPccBase, user);
}

void pccStart()
{
  pcc::Matrix found[kDsppCount];
  bool enabled[kDsppCount] = {}, sameAll = true;
  int first = -1;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((gPath.dspps >> d) & 1u)) continue;
    enabled[d] = gIo.rd(pccReg(d, 0)) & 1u;
    if (!enabled[d] &&
        (gIo.rd(pccReg(d, 4)) || gIo.rd(pccReg(d, 8)) || gIo.rd(pccReg(d, 12)))) {
      gPccBroken = true;
      note("pcc: refusing to enable DSPP %u with stale offsets", d);
      return;
    }
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i) {
        const int32_t v = pccSignedQ15(gIo.rd(pccReg(d, kPccCoef[o][i])));
        found[d].m[o][i] = enabled[d] ? v * 2 : (o == i ? pcc::kOne : 0);
      }
    if (first < 0) first = int(d);
    else sameAll &= enabled[d] == enabled[first] && pcc::same(found[d], found[first]);
  }
  if (first < 0 || !sameAll) {
    gPccBroken = true;
    note("pcc: off (%s)", first < 0 ? "no DSPP on active LMs" : "halves disagree");
    return;
  }
  gPccBase = found[first];
  logMatrix("base", gPccBase);
  pccApply(gPccBase, pcc::isIdentity(gPccBase) ? "identity" : "found matrix");
  if (gA.pccTest) {
    const pcc::Matrix t = pcc::multiply(gPccBase, pcc::diagonal(pcc::fromMilli(gA.pccTestMilli[0]), pcc::fromMilli(gA.pccTestMilli[1]),
                                                                 pcc::fromMilli(gA.pccTestMilli[2])));
    pccApply(t, "test diagonal");
  }
}

// Lock-free display-power follower (ported from yzddmr6/onepluspad-2pro-macos f16db37):
// tracks NativeGopDisplay's "piano-display-power" property to gate PCC updates while dark
// and trigger an automatic Night Shift / PCC replay on display wake (panel=0 or panel=2).
struct DisplayFollow {
  static constexpr int32_t kUnknown = -1, kOff = 0, kOn = 1;
  volatile int32_t state = kUnknown;
  IONotifier *matchNotifier = nullptr;
  IONotifier *interestNotifier = nullptr;
  IOService *display = nullptr;

  bool dark() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) == kOff; }

  void handleProperty(IOService *svc)
  {
    if (!svc) return;
    OSObject *prop = svc->copyProperty("piano-display-power");
    OSBoolean *b = OSDynamicCast(OSBoolean, prop);
    if (b) {
      const int32_t next = b->getValue() ? kOn : kOff;
      const int32_t prev = __atomic_exchange_n(&state, next, __ATOMIC_ACQ_REL);
      updateSleepFlags();
      if (next == kOn && prev != kOn && (gA.pcc || gA.nightShift ||
          __atomic_load_n(&gIdleRefreshLive, __ATOMIC_ACQUIRE))) {
        if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
          IOLockLock(lock);
          gS.displayWake = gS.wake = true;
          IOLockWakeup(lock, &gS, false);
          IOLockUnlock(lock);
        }
      }
    }
    if (prop) prop->release();
  }

  static IOReturn onInterest(void *target, void *, UInt32 msgType, IOService *provider, void *msgArg, vm_size_t)
  {
    auto *self = static_cast<DisplayFollow *>(target);
    if (!self || msgType != kIOMessageServicePropertyChange) return kIOReturnSuccess;
    const char *key = static_cast<const char *>(msgArg);
    if (key && !strcmp(key, "piano-display-power")) self->handleProperty(provider);
    return kIOReturnSuccess;
  }

  static bool onMatch(void *target, void *, IOService *svc, IONotifier *)
  {
    auto *self = static_cast<DisplayFollow *>(target);
    if (!self || !svc || self->display) return true;
    IOService *expected = nullptr;
    if (!__atomic_compare_exchange_n(&self->display, &expected, svc, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      return true;
    svc->retain();
    self->interestNotifier = svc->registerInterest(gIOGeneralInterest, onInterest, self, nullptr);
    self->handleProperty(svc);
    return true;
  }

  bool start()
  {
    if (matchNotifier) return true;
    OSDictionary *matching = IOService::serviceMatching("NativeGopDisplay");
    if (!matching) return false;
    matchNotifier = IOService::addMatchingNotification(gIOMatchedNotification, matching, onMatch, this, nullptr, 0);
    matching->release();
    return matchNotifier != nullptr;
  }
};
DisplayFollow gDisplayFollow;
bool gDisplayFollowStarted = false, gDisplayFollowOk = false;

bool nightShiftDisplayOff() { return gDisplayFollow.dark(); }

bool startDisplayFollow()
{
  if (!gDisplayFollowStarted) {
    gDisplayFollowStarted = true;
    gDisplayFollowOk = gDisplayFollow.start();
  }
  return gDisplayFollowOk;
}

void updateSleepFlags()
{
  uint32_t f = 0u;
  if (gLock != nullptr && gS.started) f |= 1u << 0;
  if (gA.panel != 0u && !gPanelBroken) f |= 1u << 1;
  if (gAsleep) f |= 1u << 2;
  if (gEnginesStopped) f |= 1u << 3;
  if (gPanelBroken) f |= 1u << 4;
  if (gDisplayFollow.dark()) f |= 1u << 5;
  if (gSleepScanoutStopped) f |= 1u << 6;
  if (gSleepExternalActive) f |= 1u << 7;
  if (gColdActiveSleep) f |= 1u << 8;
  __atomic_store_n(&gSleepFlags, f, __ATOMIC_RELEASE);
}

void pccUpdate(bool force, const char *why, bool ignoreDisplayPower = false)
{
  if (gPccBroken || gAsleep || gSleepScanoutStopped || gPanelBroken || (!ignoreDisplayPower && nightShiftDisplayOff())) return;
  bool approximate = false;
  const pcc::Matrix m = pccWanted(&approximate);
  if (!force && gPccLastValid && pcc::same(m, gPccLast)) return;
  pccApply(m, why);
}

IOReturn doModeSwitch(unsigned hz, unsigned &verifiedHz)
{
  if (gIdleBandwidth.restorePending) {
    ScopedPanelPowerGate powerGate;
    if (!powerGate.lock || !refreshReady(true) || !gIdleBandwidth.restore(voteIdleBandwidth))
      return kIOReturnNotReady;
  }
  modes::Options opts;
  opts.db = refresh::Db(gA.refreshDb);
  opts.hwGatedAhb = gA.ahbVote == 1;
  opts.fixedHz = hz;
  const unsigned prevHz = gHz;
  // Raise the MM0 bandwidth floor synchronously before stepping up to a higher refresh rate
  // (e.g. 60 -> 90/120 Hz). 144 Hz enforces its own fail-closed vote inside modes::switchTiming().
  if (hz > prevHz && hz != modes::kHighModeHz) {
    if (const Mode *target = modes::modeByHz(hz))
      (void)gIo.voteModeBandwidth(*target);
  }
  modes::Result r;
  {
    ScopedFlipLock guard;
    r = modes::switchTo(
        gIo, hz, opts,
        []() { flipInvalidateCleanEpochs(); },
        []() {});
  }
  if (!reread("mode switch")) return kIOReturnOffline;
  if (gHz != modes::kHighModeHz && (hz == modes::kHighModeHz || hz > prevHz || !r.why)) {
    if (const Mode *cur = modes::modeByHz(gHz))
      (void)gIo.voteModeBandwidth(*cur);
  }
  if ((gA.pcc || gA.nightShift) && (!r.why || r.reverted)) pccUpdate(true, "mode switch");
  verifiedHz = gHz;
  if (!r.why) {
    unsigned w, f;
    milliHz(r.rate.milliHz, &w, &f);
    note("mode: %u -> %u Hz verified (%u.%03u Hz, lockstep, underruns %u)", r.from, gHz, w, f, r.underruns);
    publish();
    return kIOReturnSuccess;
  }
  modes::logFailure(r, hz, [](const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[384];
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    note("%s", buf);
  });
  publish();
  return r.reverted ? (r.restoreWhy ? kIOReturnOffline : kIOReturnAborted) : kIOReturnUnsupported;
}

bool coldFailFallback(const char *why, bool permanent)
{
  setColdFailReason((why && why[0]) ? why : "cold path failed");
  ++gColdFailures;
  if (permanent) {
    gColdFallback.degradedToLight = true;
    gA.panel = cold::kPanelSleepLight;
  }
  return false;
}

void probeDisplayRsc()
{
  uint32_t enable = 0;
  if (!gService || !gColdRt.ready || !gScanoutActive ||
      !readBootNumber("muyu-sde-rsc-probe", &enable, sizeof enable) || enable != 1) return;
  IODeviceMemory *mem = IODeviceMemory::withRange(rscprobe::kWrapper, rscprobe::kWrapperBytes);
  IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
  if (mem) mem->release();
  const uintptr_t va = map ? uintptr_t(map->getVirtualAddress()) : 0;
  rscprobe::Snapshot snap{};
  const char *status = rscprobe::capture([](uint64_t pa) { return gColdIo.rd(pa); },
      [va](uint32_t off) { return va ? rd32(va + off) : ~0u; }, snap);
  if (map) map->release();
  gService->setProperty("muyu-rsc-clocks", snap.clocks, sizeof snap.clocks);
  gService->setProperty("muyu-rsc-drv", snap.drv, sizeof snap.drv);
  gService->setProperty("muyu-rsc-sequence", snap.program, sizeof snap.program);
  gService->setProperty("muyu-rsc-wrapper", snap.wrapper, sizeof snap.wrapper);
  gService->setProperty("muyu-rsc-probe", status);
}

void prepareDisplayRsc()
{
  uint32_t enable = 0;
  if (!gService || !gColdRt.ready || !gScanoutActive || !gColdRt.mmcxRegistered ||
      !readBootNumber("muyu-sde-mode2", &enable, sizeof enable) || enable != 1) return;
#if MUYU_SDE_PROGRAM
  if (gSdeWrapper) return;
  IODeviceMemory *mem = IODeviceMemory::withRange(rscprobe::kWrapper, rscprobe::kWrapperBytes);
  IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (mem) mem->release();
  SdeIo io{map ? uintptr_t(map->getVirtualAddress()) : 0};
  if (!io.wrapper || !gSdeSession.idle(io)) {
    if (map) map->release();
    gService->setProperty("muyu-display-rsc-mode2", "unavailable");
    return;
  }
  gSdeWrapper = map;
  gColdCfg.rscMode2 = switchDisplayRsc;
#else
  gService->setProperty("muyu-display-rsc-mode2", "no-local-program");
#endif
}

bool mapColdRuntime()
{
  ScopedPanelPowerGate powerGate;
  gColdMismatchBuf[0] = '\0';
  gColdLastBusy = false;
  if (const char *why = cold::fullColdGateReason(gColdCfg)) {
    setColdFailReason(why);
    note("panel: level 2 (SM8635 full cold power-down) gated off (%s); falling back to level 1 (light panel sleep)", why);
    return false;
  }
  for (ColdRegion &r : gColdRegions) {
    IODeviceMemory *m = IODeviceMemory::withRange(r.pa, r.size);
    r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!r.map) {
      coldUnmapAll();
      setColdFailReason("cold MMIO region map failed");
      note("panel: level 2 map failed at %#llx (len %#x); falling back to level 1", (unsigned long long)r.pa, r.size);
      return false;
    }
    r.va = uintptr_t(r.map->getVirtualAddress());
  }
  if (!gColdSnap) gColdSnap = static_cast<cold::Snapshot *>(IOMallocZero(sizeof(cold::Snapshot)));
  if (!gColdSnap) {
    coldUnmapAll();
    setColdFailReason("cold snapshot alloc failed");
    note("panel: level 2 snapshot alloc failed; falling back to level 1");
    return false;
  }
  return true;
}

// Keep the boot scanout supplied even when cold suspend is disabled or
// one of its resources cannot be probed. Only cold mode maps DISP_RSC.
bool initPanelPower(bool allowCold)
{
  uint8_t *db = static_cast<uint8_t *>(IOMallocData(coldio::kCmdDbBytes));
  IODeviceMemory *m = db ? IODeviceMemory::withRange(coldio::kCmdDb, coldio::kCmdDbBytes) : nullptr;
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!db || !map) {
    if (map) map->release();
    if (db) IOFreeData(db, coldio::kCmdDbBytes);
    setColdFailReason("cmd-db map failed");
    note("panel: cmd-db map failed at %#llx; retaining boot display need", (unsigned long long)coldio::kCmdDb);
    return false;
  }
  const uintptr_t dbVa = uintptr_t(map->getVirtualAddress());
  for (uint32_t i = 0; i < coldio::kCmdDbBytes; i += 4u) {
    const uint32_t w = rd32(dbVa + i);
    memcpy(db + i, &w, 4u);
  }
  map->release();
  (void)coldio::probeMm0Bcm(db, coldio::kCmdDbBytes, &gMm0Bcm);
  gMm0BcmProbed = true;
  const bool ok = coldio::init(gColdRt, gColdBackend, db, coldio::kCmdDbBytes, allowCold, mapColdRuntime);
  IOFreeData(db, coldio::kCmdDbBytes);
  if (!ok) {
    coldUnmapAll();
    if (gColdRt.lastError && gColdRt.lastError[0]) setColdFailReason(gColdRt.lastError);
    note("panel: power probe failed (%s); MMCX registered=%u, cold suspend unavailable",
         gColdFailReasonBuf, unsigned(gColdRt.mmcxRegistered));
    return false;
  }
  if (!allowCold) {
    note("panel: scanout MMCX active (addr=%#x hlvl=%u), no cold probe", gColdRt.mmcxArc.addr, gColdRt.savedMmcxHlvl);
    return true;
  }
  gColdFailReasonBuf[0] = '\0';
  uint32_t noDeepStandby = 0;
  readBootNumber("piano-dpu-cold-nods", &noDeepStandby, sizeof noDeepStandby);
  gColdCfg.noDeepStandby = noDeepStandby == 1u;
  probeDisplayRsc();
  prepareDisplayRsc();
  note("panel: level 2 ready (ldob8=%#x %u mV, mmcx.lvl=%#x hlvl=%u, DISP_RSC=%#llx id=%08x cfg=%08x tcs=%u amc=%u nods=%u)",
       gColdRt.vddioAddr, coldio::kVddioMillivolts, gColdRt.mmcxArc.addr, gColdRt.savedMmcxHlvl,
       (unsigned long long)cold::kDispRsc, gColdRt.rscSnap.id, gColdRt.rscSnap.hdrConfig, gColdRt.rscSnap.numTcs,
       gColdRt.rscSnap.amcCount, unsigned(gColdCfg.noDeepStandby));
  return true;
}

// Cold restore must not start the display in an idle VFP and race a
// rate change against cursor re-staging. Keep manual selections intact.
// Called under the power gate, after flipPanelBegin and before INTF stop.
bool restoreIdleBeforeCold()
{
  IOLockLock(gLock);
  const bool lowered = gS.idle.ownsDrop();
  IOLockUnlock(gLock);
  if (!lowered) return true;
  if (gHz != 60u || !gSleepGate.blanked || !gSleepGate.systemOff || gRefreshBroken) return false;
  // Even with idle bandwidth scaling off, a previous blank may have held
  // only the 60 Hz floor. Keep the display dark while raising that floor.
  auto restore = [](unsigned hz) {
    const Mode *target = modes::modeByHz(hz);
    const bool bus = target && flipDisplayRateVote(hz);
    return bus && gIo.voteModeBandwidth(*target, 120u, true)
        ? idlerefresh::VoteResult::Applied : idlerefresh::VoteResult::Partial;
  };
  if (gIdleBandwidth.restorePending) {
    if (!gIdleBandwidth.restore(restore)) return false;
  } else if (restore(120u) != idlerefresh::VoteResult::Applied) {
    return false;
  }
  return doSwitch(120u, "idle-suspend", SwitchOwner::Suspend);
}

__attribute__((noinline)) bool panelSleep(bool allowCold = true)
{
  ScopedPanelPowerGate powerGate;
  if (gAsleep || gPanelBroken || gSleepScanoutStopped) {
    gColdLastBusy = false;
    return gAsleep && !gPanelBroken && !gAwaitingFrames;
  }
  gColdLastBusy = false;
  if (!flipPanelBegin()) {
    flipPanelEnd(false);
    note("panel: display IRQ did not drain, retaining scanout");
    return false;
  }
  bool tryCold = allowCold && (gA.panel == cold::kPanelSleepCold && gColdRt.ready && gColdSnap);
  if (tryCold) {
    // Pre-check shared MMCX contention BEFORE blanking the panel or tearing down DSI/PHY/GDSC.
    bool mmcxBusy = false;
    if (const char *busyWhy = coldio::mmcxContentionReason(gColdRt, &mmcxBusy)) {
      gColdLastBusy = mmcxBusy;
      gColdMismatchBuf[0] = '\0';
      note("panel: cold sleep skipped before blank (%s, busy=%u); falling back to level 1 light sleep",
           busyWhy, unsigned(mmcxBusy));
      coldFailFallback(busyWhy, !mmcxBusy);
      tryCold = false;
    }
  }
  if (tryCold) {
    if (!restoreIdleBeforeCold()) {
      flipPanelEnd(false);
      note("panel: idle rate restore refused before cold capture; retaining scanout");
      return false;
    }
    // Stop INTF1 (master) then INTF2 cleanly BEFORE cold::capture() / powerOffWithRollback() so DSI reset
    // never runs while timing engines are actively scanning pixels. Save pre-stop INTF_EN so wake restarts them.
    uint32_t savedIntfEn[2] = {};
    const char *stopWhy = nullptr;
    bool frameDrained = false;
    if (!cold::stopIntfsBeforeCold(gColdIo, savedIntfEn, &stopWhy, &frameDrained)) {
      if (!cold::restartIntfsAfterAbort(gColdIo, savedIntfEn)) {
        gPanelBroken = true;
        gScanoutActive = false;
      }
      flipPanelEnd(gPanelBroken);
      gColdMismatchBuf[0] = '\0';
      note("panel: cold INTF stop failed (%s); falling back to level 1", stopWhy ? stopWhy : "?");
      (void)gColdFallback.recordFailure(/*fatal=*/true, /*mmcxBusy=*/false);
      coldFailFallback(stopWhy ? stopWhy : "cold INTF stop failed", true);
      publish();
      return false;
    }
    const char *capWhy = nullptr;
    if (!cold::capture(gColdIo, gColdCfg, cold::kMdssDepth, *gColdSnap, &capWhy)) {
      if (!cold::restartIntfsAfterAbort(gColdIo, savedIntfEn)) {
        gPanelBroken = true;
        gScanoutActive = false;
      }
      flipPanelEnd(gPanelBroken);
      gColdMismatchBuf[0] = '\0';
      note("panel: cold capture failed (%s); falling back to level 1", capWhy ? capWhy : "?");
      (void)gColdFallback.recordFailure(/*fatal=*/true, /*mmcxBusy=*/false);
      coldFailFallback(capWhy ? capWhy : "cold capture failed", true);
      publish();
      return false;
    }
    // Preserve pre-stop INTF_EN and active refresh rate so cold wake restores both timing engines
    // and patches CSOT O81 page 0x10 0xb2/0xb3 rate-group registers for gHz (90/120/144 Hz).
    gColdSnap->intfEn[0] = savedIntfEn[0];
    gColdSnap->intfEn[1] = savedIntfEn[1];
    gColdSnap->rateHz = gHz ? gHz : 120u;
    gColdDiagBuf[0] = '\0';
    gColdRt.lastMmcxBusy = false;
    gColdRt.lastError = "";
    const cold::Report off = cold::powerOffWithRollback(gColdIo, gColdCfg, *gColdSnap);
    if (off.ok) {
      gColdFallback.recordSuccess();
      gAsleep = true;
      gColdActiveSleep = true;
      gEnginesStopped = true;
      gScanoutActive = false;
      ++gSleeps;
      ++gColdSleeps;
      piano_s2idle_set_display_quiesced(true);
      gColdFailReasonBuf[0] = '\0';
      gColdMismatchBuf[0] = '\0';
      note("panel: cold sleep ok (depth=%u, rscDropped=%u, dcs=%u, nods=%u, drained=%u, intfEn=%x/%x, stores=%u, refused=%u, %llu us)",
           off.reached, unsigned(off.rscVoteDropped), off.dcsSent, unsigned(gColdCfg.noDeepStandby),
           unsigned(frameDrained),
           savedIntfEn[0], savedIntfEn[1], off.stores, off.refused, (unsigned long long)off.us);
      publish();
      return true;
    }
    const bool needIntfRestart = !off.rollbackAttempted;
    bool restartOk = true;
    if (needIntfRestart) {
      restartOk = cold::restartIntfsAfterAbort(gColdIo, savedIntfEn);
      if (!restartOk) {
        note("panel: cold sleep abort/rollback failed to restart INTF1/2 (saved=%x/%x)", savedIntfEn[0], savedIntfEn[1]);
      }
    }
    const char *why = (gColdRt.lastMmcxBusy && gColdRt.lastError && gColdRt.lastError[0])
                          ? gColdRt.lastError
                          : (off.failed && off.failed[0]) ? off.failed : gColdRt.lastError;
    gColdMismatchBuf[0] = '\0';
    cold::formatRollbackDiag(off, gColdDiagBuf, sizeof gColdDiagBuf);
    if ((off.rollbackAttempted && !off.rollbackOk) || !restartOk) {
      note("panel: cold sleep FAILED at %s (%s; reached=%u, dcs=%02x:%s, drained=%u, rollback=%u/%u, mmcxBusy=%u, stores=%u, refused=%u, diag=[%s])",
           off.step, why ? why : "?", off.reached, off.lastDcs, off.dcsWhy, unsigned(frameDrained),
           unsigned(off.rollbackAttempted),
           unsigned(off.rollbackOk), unsigned(gColdRt.lastMmcxBusy), off.stores, off.refused, gColdDiagBuf);
      gPanelBroken = true;
      gScanoutActive = false;
      flipPanelEnd(true);
      (void)gColdFallback.recordFailure(/*fatal=*/true, /*mmcxBusy=*/false);
      coldFailFallback(!restartOk ? "cold INTF restart failed" : (why ? why : "cold sleep rollback failed"), true);
      publish();
      return false;
    }
    // A successful rollback leaves a running, blank display. No second
    // transaction on the same sleep and no permission to drop MMCX.
    const bool permanent = gColdFallback.recordFailure(false, gColdRt.lastMmcxBusy);
    gColdLastBusy = gColdRt.lastMmcxBusy;
    coldFailFallback(why ? why : "cold sleep failed", permanent);
    gScanoutActive = true;
    ++gRestoredSleeps;
    flipPanelEnd(false);
    publish();
    return false;
  }
  if (gSleepGate.lightDisabled) {
    flipPanelEnd(false);
    return false;
  }
  const panel::Result r = panel::panelOff(gIo, gPath, gPanelOptions);
  if (r.ok) {
    gAsleep = true;
    gColdActiveSleep = false;
    gColdLastBusy = false;
    gEnginesStopped = r.enginesStopped;
    gPanelFetch = r.fetch;
    gScanoutActive = !r.enginesStopped;
    ++gSleeps;
  } else if (r.safeAwake || r.restored) {
    if (r.restored) {
      ++gRestoredSleeps;
      gSleepGate.lightDisabled = true;
    }
    snprintf(gPanelFailure, sizeof gPanelFailure, "light sleep refused: %s", r.why ? r.why : "?");
    gScanoutActive = true;
    flipPanelEnd(false);
    note("panel: sleep skipped safely (%s); panel remains awake", r.why ? r.why : "?");
  } else {
    gPanelBroken = true;
    flipPanelEnd(true);
    gScanoutActive = false;
    snprintf(gPanelFailure, sizeof gPanelFailure, "light sleep failed: %s", r.why ? r.why : "?");
    note("panel: sleep failed (%s); off for this boot", r.why ? r.why : "?");
  }
  publish();
  return r.ok;
}

// The DRAM first, then what fetches from it (mirrors erhai DpuSlices.cpp:beforeScanout()).
// Called synchronously on BOTH cold-wake and light-wake paths BEFORE restarting INTF1/2.
// MM0 timing on physical hardware:
// 待对照 muyu 实时 FDT/厂商模块核实.
BeforeScanoutResult beforeScanout(const char *path, bool blanked = false)
{
  uint32_t mm0Enabled = 1u;
  readBootNumber("muyu-mm0-vote", &mm0Enabled, sizeof mm0Enabled);
  const BeforeScanoutResult bs = runBeforeScanout(
      gHz, mm0Enabled != 0u,
      []() -> bool { return notifyMuyuThermalAwake(); },
      [blanked](uint64_t avgBps, uint64_t peakBps, uint32_t *wordOut, uint32_t *addrOut) -> int32_t {
        return int32_t(callMuyuMm0Vote(avgBps, peakBps, wordOut, addrOut, true, blanked));
      },
      [](uint64_t avgBps, uint64_t peakBps, uint32_t *wordOut, uint32_t *addrOut) -> int32_t {
        return directMuyuMm0Vote(avgBps, peakBps, wordOut, addrOut);
      });
  if (bs.optedOut) {
    note("scanout(%s): MM0 vote opted out (muyu-mm0-vote=0)", path ? path : "wake");
  } else if (bs.status != 0) {
    note("scanout(%s): MM0 vote/settle failed for %u Hz (avg=%llu MB/s peak=%llu MB/s rc=%#x)",
         path ? path : "wake", bs.hz,
         (unsigned long long)((bs.avgBps + 999999ull) / 1000000ull),
         (unsigned long long)((bs.peakBps + 999999ull) / 1000000ull),
         unsigned(bs.status));
  } else if (bs.directFallback) {
    note("scanout(%s): MM0 settled via direct DRV-2 fallback for %u Hz (avg=%llu MB/s peak=%llu MB/s addr=%#x word=%#x awake=%u)",
         path ? path : "wake", bs.hz,
         (unsigned long long)((bs.avgBps + 999999ull) / 1000000ull),
         (unsigned long long)((bs.peakBps + 999999ull) / 1000000ull),
         bs.addr, bs.word, unsigned(bs.notifiedAwake));
  } else if (bs.deferredDark) {
    note("scanout(%s): MM0 floor stored for %u Hz (avg=%llu MB/s peak=%llu MB/s) but vote deferred while panelDark (addr=%#x word=%#x awake=%u)",
         path ? path : "wake", bs.hz,
         (unsigned long long)((bs.avgBps + 999999ull) / 1000000ull),
         (unsigned long long)((bs.peakBps + 999999ull) / 1000000ull),
         bs.addr, bs.word, unsigned(bs.notifiedAwake));
  } else {
    note("scanout(%s): MM0 settled for %u Hz (avg=%llu MB/s peak=%llu MB/s addr=%#x word=%#x awake=%u)",
         path ? path : "wake", bs.hz,
         (unsigned long long)((bs.avgBps + 999999ull) / 1000000ull),
         (unsigned long long)((bs.peakBps + 999999ull) / 1000000ull),
         bs.addr, bs.word, unsigned(bs.notifiedAwake));
  }
  return bs;
}

__attribute__((noinline)) bool panelWake()
{
  ScopedPanelPowerGate powerGate;
  const sleep_scanout::PanelWakeDecision wakeDec =
      sleep_scanout::classifyPanelWake(gAsleep, gSleepScanoutStopped);
  if (wakeDec == sleep_scanout::PanelWakeDecision::RecoverSleepScanout) {
    note("panel: panelWake recovering stuck gSleepScanoutStopped while !gAsleep (stopped=%u coldOff=%u mask=%#x)",
         unsigned(gSleepState.stopped), unsigned(gSleepState.coldOff), gSleepState.stoppedMask);
    const sleep_scanout::PanelWakeRecoveryResult rec = recoverSleepScanoutWake();
    if (rec.recovered) {
      gEnginesStopped = false;
      gScanoutActive = true;
      gColdLastBusy = false;
      reread("panel-wake-sleep-scanout-recover");
      if (gA.pcc || gA.nightShift) pccUpdate(true, "re-applied at sleep-scanout recovery", true);
      if (gLastCabcMode >= 0 && gPath.ok) {
        ScopedFlipLock guard;
        const bool sendCtrl = gLastCabcMode != 0;
        const panel::CabcResult cr =
            panel::sendCabc(gIo, gPath, uint8_t(gLastCabcMode), gPanelOptions, gAsleep, gEnginesStopped, sendCtrl);
        note("panel: sleep-scanout recovery cabc replay mode=%d ctrl=%u -> %s (%s)",
             gLastCabcMode, unsigned(sendCtrl), cr.ok ? "ok" : "refused", cr.why ? cr.why : "?");
      }
      note("panel: recovered stuck sleep-scanout in panelWake (staleOnly=%u rebuilt=%u wrote=%#x)",
           unsigned(rec.staleFlagOnly), unsigned(rec.resume.rebuilt), rec.resume.intfOut.wroteMask);
      publish();
      return true;
    }
    gScanoutActive = false;
    gColdLastBusy = gColdRt.lastMmcxBusy;
    note("panel: sleep-scanout recovery in panelWake failed (powered=%u intfOk=%u stillStopped=%u)",
         unsigned(rec.resume.powered), unsigned(rec.resume.intfOut.ok), unsigned(gSleepScanoutStopped));
    publish();
    return false;
  }
  if (gPanelBroken) return false;
  if (!gAsleep) return gScanoutActive && !gEnginesStopped;
  if (gColdActiveSleep || gAwaitingFrames) {
    if (!gColdSnap) return false;
    const bool recheck = gAwaitingFrames;
    static cold::Report on{};  // Single worker, retained across read-only rechecks.
    if (!recheck) {
      piano_s2idle_set_display_quiesced(false);
      gColdRt.lastMmcxBusy = false;
      gColdRt.lastError = "";
      const auto vote = beforeScanout("cold-wake");
      // A board without a resolved MM0 address retains firmware bandwidth.
      // A failed write to a known BCM can be retried before DCS starts.
      if (vote.addr && !vote.settled) {
        piano_s2idle_set_display_quiesced(true);
        gColdLastBusy = true;
        setColdFailReason("scanout MM0 vote not settled");
        publish();
        return false;
      }
      on = cold::powerOn(gColdIo, gColdCfg, *gColdSnap, gColdSnap->depth);
      cold::formatDsi01d4Probe(on, gColdDsiProbeBuf, sizeof gColdDsiProbeBuf);
      gColdActiveSleep = false;
      if (on.ok) cold::interruptsOn(gColdIo, *gColdSnap);
    }
    if (recheck || on.ok) {
      // Anti-fake-green hardware liveness check: wait 40 ms (covers 30 Hz VRR) and verify both INTF frame counters advance.
      const bool liveOk = cold::verifyLiveness(gColdIo, *gColdSnap, on, 40u);
      cold::formatDiagSummary(on, gColdDiagBuf, sizeof gColdDiagBuf);
      if (liveOk) {
        // Wait for at least 1 clean VBL (bounded, fail-safe) and clear any stale cold-wake
        // INTF1/INTF2 underflow status before unpausing flips so a wake transient is never
        // billed to the first desktop flip. Then atomically arm DpuFlip's post-wake grace window.
        const WakeSettleResult settle =
            settleAfterColdWake(gIo, []() { return flipPendingUnderruns(true); });
        const uint32_t mdpCbcr = gIo.rd(kDispCc + kCcMdp);
        gAsleep = false;
        gEnginesStopped = false;
        gScanoutActive = true;
        if (recheck) ++gLateWakes;
        gAwaitingFrames = false;
        ++gColdWakes;
        gColdFailReasonBuf[0] = '\0';
        gColdMismatchBuf[0] = '\0';
        gColdLastBusy = false;
        flipPanelEnd(false, /*woke=*/true);
        note("panel: cold wake ok (dcs=%u, stores=%u, refused=%u, %llu us, settle vbl=%u %u ms clr=%#x/%#x mdp=%08x, 0x1d4=[%s], diag=[%s])",
             on.dcsSent, on.stores, on.refused, (unsigned long long)on.us,
             unsigned(settle.vblSeen), settle.waitedMs, settle.clearedHw, settle.clearedSticky,
             mdpCbcr, gColdDsiProbeBuf, gColdDiagBuf);
        reread("cold-wake");
        if (gA.pcc || gA.nightShift) pccUpdate(true, "re-applied at cold wake", true);
        if (gLastCabcMode >= 0 && gPath.ok) {
          ScopedFlipLock guard;
          const bool sendCtrl = gLastCabcMode != 0;
          const panel::CabcResult cr =
              panel::sendCabc(gIo, gPath, uint8_t(gLastCabcMode), gPanelOptions, gAsleep, gEnginesStopped, sendCtrl);
          note("panel: cold-wake cabc replay mode=%d ctrl=%u -> %s (%s)",
               gLastCabcMode, unsigned(sendCtrl), cr.ok ? "ok" : "refused", cr.why ? cr.why : "?");
        }
        publish();
        return true;
      }
      gAwaitingFrames = true;
      ++gFrameStalls;
      gColdLastBusy = false;
      gScanoutActive = false;
      setColdFailReason("waiting for both INTF frame counters");
      note("panel: awaiting-frames retry=%u diag=[%s]", unsigned(recheck), gColdDiagBuf);
      publish();
      return false;
    }
    cold::formatDiagSummary(on, gColdDiagBuf, sizeof gColdDiagBuf);
    const char *why = (on.failed && on.failed[0]) ? on.failed : gColdRt.lastError;
    const size_t mmLen = cold::formatMismatchSummary(on, gColdMismatchBuf, sizeof gColdMismatchBuf);
    if (gColdDsiProbeBuf[0] && mmLen + 10u < sizeof gColdMismatchBuf) {
      snprintf(gColdMismatchBuf + mmLen, sizeof gColdMismatchBuf - mmLen, "%s0x1d4=[%s]",
               mmLen ? "; " : "", gColdDsiProbeBuf);
    }
    cold::formatFailReason(on, why ? why : "cold wake failed", gColdFailReasonBuf, sizeof gColdFailReasonBuf);
    note("panel: cold wake FAILED at %s (%s; dcs=%02x:%s, mismatch=%u diffs=%u count=%u [%s] pll=%u/%u phy=%u/%u dsi=%u/%u dpu=%u, stores=%u, refused=%u, diag=[%s])",
         on.step, gColdFailReasonBuf, on.lastDcs, on.dcsWhy, unsigned(on.snapshotMismatch), on.diffs, on.mismatchCount,
         gColdMismatchBuf, on.pllDiffer[0], on.pllDiffer[1], on.phyDiffer[0], on.phyDiffer[1], on.dsiDiffer[0], on.dsiDiffer[1], on.dpuDiffer, on.stores,
         on.refused, gColdDiagBuf);
    const bool lockBusyOnly = gColdRt.lastMmcxBusy && !gColdRt.vddioOn && gColdRt.mmcxDropped &&
                              strcmp(on.step, "DISP_RSC/MMCX vote on") == 0;
    if (lockBusyOnly) {
      // Failed strictly on shared MMCX lock contention before touching DISPCC/MDSS/PHY/O81;
      // keep display marked cold-asleep so a subsequent wake retry can succeed cleanly
      // (and do not spuriously re-invoke mmcxVote(true) right after it returned busy).
      gAsleep = true;
      gColdActiveSleep = true;
      gEnginesStopped = true;
      gScanoutActive = false;
      gColdLastBusy = true;
      piano_s2idle_set_display_quiesced(true);
      flipPanelEnd(true);
      coldFailFallback(gColdFailReasonBuf, false);
      publish();
      return false;
    }
    if (gColdRt.mmcxDropped || gColdRt.drv2SleepDropped || gColdRt.dispRscDropped) {
      (void)coldio::mmcxVote(gColdRt, gColdBackend, true);
    }
    // A partial restore does not guarantee safe access to MDSS registers.
    gPanelBroken = true;
    gColdLastBusy = false;
    // Never silently report awake on a failed cold wake.
    gAsleep = gEnginesStopped = true;
    gScanoutActive = false;
    flipPanelEnd(true);
    coldFailFallback(gColdFailReasonBuf, true);
    publish();
    return false;
  }
  const auto vote = beforeScanout("light-wake");
  if (vote.addr && !vote.settled) return false;
  const panel::Result r = panel::panelOn(gIo, gPath, gPanelOptions, gEnginesStopped, gPanelFetch);
  gPanelFetch = {};
  gAsleep = gEnginesStopped = !r.ok;
  gScanoutActive = r.ok;
  flipPanelEnd(!r.ok, /*woke=*/r.ok);
  if (!r.ok) {
    gPanelBroken = true;
    note("panel: wake failed (%s)", r.why ? r.why : "?");
  }
  if (r.ok) reread("wake");
  if (r.ok && (gA.pcc || gA.nightShift)) pccUpdate(true, "re-applied at wake", true);
  publish();
  return r.ok;
}

__attribute__((noinline)) void panelStart()
{
  gPanelOptions.lowPower = !gA.panelHs;
  gPanelOptions.engines = gA.panelEngines != 0;
  if (gA.panel == cold::kPanelSleepCold) {
    gColdRequested = true;
    readBootNumber("muyu-display-depth", &gSystemDepth, sizeof gSystemDepth);
    if (gSystemDepth > 2) gSystemDepth = 2;
  }
  const bool allowCold = gColdRequested && gSystemDepth == 2;
  const bool powered = initPanelPower(allowCold);
  if (gColdRequested && (!allowCold || !powered)) gA.panel = cold::kPanelSleepLight;
  publish();
  for (unsigned k = 0; k < gA.panelTest && !gPanelBroken; ++k) {
    if (!panelSleep(false)) break;
    IOSleep(5000);
    if (!panelWake()) break;
    IOSleep(5000);
  }
}

// Fail closed on a shared display domain. External GOP instances do not
// publish internal power messages, so their presence alone prevents collapse.
bool internalOnly()
{
  OSDictionary *match = IOService::serviceMatching("NativeGopDisplay");
  if (!match) return false;
  OSIterator *it = IOService::getMatchingServices(match);
  match->release();
  if (!it) return false;
  bool off = false, shared = false;
  while (IOService *d = OSDynamicCast(IOService, it->getNextObject())) {
    if (d->getProperty("piano-display-power-messages") != kOSBooleanTrue ||
        d->getProperty("piano-display-power") != kOSBooleanFalse) shared = true;
    else off = true;
  }
  it->release();
  return off && !shared;
}

__attribute__((noinline)) IOReturn transition(dpusleep::Request request)
{
  using namespace dpusleep;
  const Action action = gSleepGate.next(request, gColdRequested, gA.panel == cold::kPanelSleepCold,
                                         gAsleep, gPanelBroken);
  IOReturn result = kIOReturnSuccess;
  switch (action) {
    case Action::hold:
      if (gColdRequested && gSleepGate.blanked && !gAsleep && gScanoutActive &&
          (request == Request::blank || request == Request::resume)) {
        (void)beforeScanout("blanked-scanout", true);
      }
      break;
    case Action::fault: result = kIOReturnIOError; break;
    case Action::defer: result = kIOReturnBusy; break;
    case Action::wake:
      if (gColdRequested && gSleepGate.blanked && !gAsleep && gScanoutActive) {
        const auto vote = beforeScanout("unblank");
        if (vote.addr && !vote.settled) return kIOReturnBusy;
      }
      if (panelWake()) gSleepGate.blanked = false;
      else result = gColdLastBusy ? kIOReturnBusy : kIOReturnIOError;
      break;
    case Action::light:
    case Action::cold:
      if (gColdRequested && (!gSystemDepth || !internalOnly())) break;
      // A safe refusal leaves scanout running. GOP still owns the blank and
      // must come back through show before it may light the panel again.
      (void)panelSleep(action == Action::cold);
      if (gPanelBroken) result = kIOReturnIOError;
      break;
  }
  publish();
  return result;
}

__attribute__((noinline)) void serve()
{
  uint64_t nextAlive = nowMs() + 600000;
  for (;;) {
    IOLockLock(gLock);
    uint64_t due = nextAlive;
    const uint64_t now0 = nowMs();
    const bool idleOwner = gS.idle.ownsTiming();
    const bool legacy = !idleOwner && !gS.idle.pinned() && gA.autoRefreshAllowed();
    const auto id0 = gS.idle.decide(now0);
    const auto d0 = gS.policy.decide(now0);
    const bool ready = refreshReady();
    const bool idleNeedsWork = ready && idleOwner && id0.action == idlerefresh::Action::SwitchNow && id0.targetHz != gHz;
    const bool legacyNeedsWork = ready && legacy && d0.hz != gHz;
    const uint64_t policyDue = idleOwner ? id0.nextEvalMs : legacy ? d0.nextMs : 0u;
    if (ready && policyDue && policyDue < due) due = policyDue;
    if (!gS.wake && !idleNeedsWork && !legacyNeedsWork && !gS.modeWant && gS.cabcWant < 0) {
      const uint64_t now = nowMs();
      if (due > now) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(uint32_t(due - now), kMillisecondScale, &deadline);
        IOLockSleepDeadline(gLock, &gS, deadline, THREAD_UNINT);
      }
    }
    gS.wake = false;
    const int want = gS.panelWant;
    gS.panelWant = -1;
    const int cabcWant = gS.cabcWant;
    const bool cabcCtrl = gS.cabcCtrl;
    gS.cabcWant = -1;
    const unsigned modeWant = gS.modeWant;
    const uint64_t modeSeq = gS.modeSeq;
    const bool replay = gS.replayColor;
    const bool displayWake = gS.displayWake;
    gS.replayColor = false;
    gS.displayWake = false;
    gS.modeWant = 0;
    const bool colorDirty = gS.colorDirty;
    IOLockUnlock(gLock);

    if (want >= 0) {
      const auto request = dpusleep::Request(want);
      const IOReturn reply = transition(request);
      if (request == dpusleep::Request::show && reply == kIOReturnSuccess && gIdleBandwidth.restorePending) {
        ScopedPanelPowerGate powerGate;
        if (powerGate.lock && refreshReady(true)) (void)gIdleBandwidth.restore(voteIdleBandwidth);
      }
      IOLockLock(gLock);
      gS.panelResult = reply;
      gS.panelDone = true;
      if (request == dpusleep::Request::show && reply == kIOReturnSuccess) {
        gS.idle.show(gHz, nowMs());
        gS.publishIdle = true;
      }
      IOLockWakeup(gLock, &gS.panelDone, true);
      IOLockUnlock(gLock);
    }
    if (cabcWant >= 0) {
      panel::CabcResult cr;
      IOReturn cabcRes = kIOReturnNotReady;
      if (!gAsleep && !gSleepScanoutStopped && !gPanelBroken && !gSleepGate.blanked && !gEnginesStopped && gPath.ok) {
        ScopedFlipLock guard;
        cr = panel::sendCabc(gIo, gPath, uint8_t(cabcWant), gPanelOptions, gAsleep, gEnginesStopped, cabcCtrl);
        cabcRes = cr.ok ? kIOReturnSuccess : kIOReturnIOError;
        if (cr.ok) gLastCabcMode = cabcWant;
      } else {
        cr.why = "panel not active/awake";
      }
      note("cabc: mode=%d ctrl=%u -> %s (%s)", cabcWant, unsigned(cabcCtrl), cr.ok ? "ok" : "refused", cr.why ? cr.why : "?");
      IOLockLock(gLock);
      gS.cabcResult = cabcRes;
      gS.cabcDone = true;
      IOLockWakeup(gLock, &gS.cabcDone, true);
      IOLockUnlock(gLock);
    }
    if (modeWant) {
      unsigned verifiedHz = gHz;
      const IOReturn mr = (gAsleep || gSleepScanoutStopped || gPanelBroken || gSleepGate.blanked) ? kIOReturnOffline : doModeSwitch(modeWant, verifiedHz);
      IOLockLock(gLock);
      gS.modeResult = mr;
      gS.modeVerifiedHz = verifiedHz;
      gS.modeDone = modeSeq;
      // Auto refresh uses VFP only. Keep ProMotion active only when the user picked 120 Hz.
      if (!mr) {
        if (gHz != modes::kHighModeHz) gS.policy.applied(gHz, nowMs());
        gS.idle.manual(gHz, nowMs());
        gS.publishIdle = true;
      }
      IOLockWakeup(gLock, &gS.modeDone, true);
      IOLockUnlock(gLock);
    }
    if (displayWake && want < 0 && !modeWant && refreshReady()) {
      IOLockLock(gLock);
      if (gS.idle.ownsTiming()) gS.idle.show(gHz, nowMs());
      IOLockUnlock(gLock);
    }
    if ((replay || displayWake || colorDirty) && (gA.pcc || gA.nightShift))
      pccUpdate(replay || displayWake, displayWake ? "display wake" : "macOS matrices");
    if (want < 0 && !modeWant && refreshReady()) {
      // The snapshots used to choose a timeout are stale after waiting or processing work.
      IOLockLock(gLock);
      const uint64_t now = nowMs();
      const auto id = gS.idle.decide(now);
      const auto d = gS.policy.decide(now);
      const bool pending = gS.panelWant >= 0 || gS.modeWant;
      const bool runIdle = !pending && gS.idle.ownsTiming() &&
                           id.action == idlerefresh::Action::SwitchNow && id.targetHz != gHz;
      const bool runLegacy = !pending && !gS.idle.ownsTiming() && !gS.idle.pinned() && gA.autoRefreshAllowed() && d.hz != gHz;
      IOLockUnlock(gLock);
      if (runIdle) {
        ScopedPanelPowerGate powerGate;
        if (!powerGate.lock) {
          IOLockLock(gLock);
          gS.idle.failed(nowMs());
          gS.publishIdle = true;
          IOLockUnlock(gLock);
        } else if (refreshReady(true)) {
          const char *reason = id.reason == idlerefresh::WakeReason::DirtyFrame ? "idle-wake-swap"
                             : id.reason == idlerefresh::WakeReason::Input      ? "idle-wake-touch"
                             : id.reason == idlerefresh::WakeReason::Cursor     ? "idle-wake-cursor"
                             : id.reason == idlerefresh::WakeReason::Disabled   ? "idle-off"
                                                                                : "idle-drop";
          (void)doSwitch(id.targetHz, reason, SwitchOwner::Idle);
        }
      } else if (runLegacy && doSwitch(d.hz, d.hz == 60 ? "idle" : "swaps")) {
        IOLockLock(gLock);
        gS.policy.applied(gHz, nowMs());
        gS.idle.legacy(gHz, nowMs());
        IOLockUnlock(gLock);
      }
    }
    publishIdleStats();
    if (nowMs() >= nextAlive) {
      nextAlive = nowMs() + 600000;
      IOLockLock(gLock);
      const uint64_t swaps = gS.policy.swaps();
      IOLockUnlock(gLock);
      note("slices: alive: refresh %u Hz%s (%u switches, %u failed, %llu swaps); pcc %u applies; panel %s; %llu loads %llu stores %u refused",
           gHz, gRefreshBroken ? " (off)" : "", gSwitches, gSwitchFailures, (unsigned long long)swaps, gPccApplies,
           gAsleep ? "asleep" : "awake", (unsigned long long)gLoads, (unsigned long long)gStores, gRefused);
    }
  }
}

void worker(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-dpu-slices");
  __atomic_store_n(&piano_dpu_slices_stage, 1, __ATOMIC_RELEASE);
  const int32_t targetStage = (gA.level >= 2) ? 8 : 5;
  for (unsigned i = 0; i < 1200; ++i) {
    const int32_t st = __atomic_load_n(&piano_dpu_stage, __ATOMIC_ACQUIRE);
    if (st < 0 || st >= targetStage) break;
    IOSleep(100);
  }
  const int32_t stNow = __atomic_load_n(&piano_dpu_stage, __ATOMIC_ACQUIRE);
  if (stNow < 0 && stNow > -6) {
    __atomic_store_n(&piano_dpu_slices_stage, -1, __ATOMIC_RELEASE);
    note("slices: off: survey failed at stage %d", -stNow);
    return;
  }
  __atomic_store_n(&piano_dpu_slices_stage, 2, __ATOMIC_RELEASE);
  if (!premap()) {
    __atomic_store_n(&piano_dpu_slices_stage, -2, __ATOMIC_RELEASE);
    note("slices: off: register premap failed (%u mapped)", gPageCount);
    return;
  }
  const LivePath p = readPath(gIo, gA.ahbVote == 1);
  if (!p.ok) {
    __atomic_store_n(&piano_dpu_slices_stage, -2, __ATOMIC_RELEASE);
    note("slices: off: %s", p.why);
    return;
  }
  gPath = p;
  gPanelCtl = p.ctl;
  gScanoutActive = true;
  gHz = modes::rateForTotals(p.link[0].htotal, p.link[0].vtotal);
  gRefreshOptions.db = refresh::Db(gA.refreshDb);
  gPanelOptions.lowPower = !gA.panelHs;
  gPanelOptions.engines = gA.panelEngines != 0;

  if ((gA.refresh && gA.refresh != kRefreshPlan) || gA.idleRefresh || gA.panel) {
    const CounterInit ci = initCounters(gIo, gPath);
    if (!ci.moving) {
      note("slices: INTF counters not advancing (count-en %x/%x, frame delta %d/%d, lines %u/%u->%u/%u, moved %u/%u): refresh & panel disabled",
           ci.countEn[0], ci.countEn[1], ci.frameDelta[0], ci.frameDelta[1], ci.firstLine[0], ci.firstLine[1],
           ci.lastLine[0], ci.lastLine[1], unsigned(ci.lineMoved[0]), unsigned(ci.lineMoved[1]));
      gRefreshBroken = gPanelBroken = true;
    } else if (!ci.enabled) {
      note("slices: INTF count-en read %x/%x but counters advance in lockstep (frames +%d/+%d, lines %u/%u->%u/%u)",
           ci.countEn[0], ci.countEn[1], ci.frameDelta[0], ci.frameDelta[1], ci.firstLine[0], ci.firstLine[1],
           ci.lastLine[0], ci.lastLine[1]);
    }
  }
  if (gA.pcc || gA.nightShift) {
    __atomic_store_n(&piano_dpu_slices_stage, 3, __ATOMIC_RELEASE);
    pccStart();
  }
  if (gA.refresh) {
    __atomic_store_n(&piano_dpu_slices_stage, 4, __ATOMIC_RELEASE);
    refreshStart();
  }
  IOLockLock(gLock);
  const uint32_t idleBoot = __atomic_load_n(&gIdleRefreshLive, __ATOMIC_ACQUIRE);
  const bool fixed = gA.refresh == 60 || gA.refresh == 120 || gA.refresh == kRefreshPlan;
  const Mode *deep = modes::modeByHz(30u);
  const bool seamless30 = deep && modes::sameGroup(*modes::modeByHz(120u), *deep);
  gS.idle.start({gA.vrrMinHz, gA.dynRefresh, gA.dynIdle, fixed, gA.policy.idleMs, gA.policy.dwellMs,
                 seamless30, gA.autoRefreshAllowed()}, idleBoot, gHz, nowMs());
  if (gRefreshBroken) gS.idle.failed(nowMs());
  gS.publishIdle = true;
  IOLockUnlock(gLock);
  if (gA.panel) {
    __atomic_store_n(&piano_dpu_slices_stage, 5, __ATOMIC_RELEASE);
    panelStart();
  }
  __atomic_store_n(&piano_dpu_slices_stage, 6, __ATOMIC_RELEASE);
  note("slices: serving (refresh %s, idle-refresh %u, dyn-refresh %u, dyn-idle %u, vrr-min %u, modes %u Hz, pcc %s [dspps %x lms %02x], panel %s)",
       gA.autoRefreshAllowed() && !gRefreshBroken ? "auto" : gRefreshBroken ? "off" : gA.refresh ? "fixed" : "idle-only",
       idleBoot, unsigned(gA.dynRefresh), unsigned(gA.dynIdle), gA.vrrMinHz, gA.modeHz,
       (gA.pcc || gA.nightShift) && !gPccBroken ? "on" : "off",
       gPath.dspps, gPath.lms, gA.panel && !gPanelBroken ? "on" : "off");
  publish();
  publishIdleStats();
  serve();
}

void ensureSlicesThread(IOService *dpu)
{
  if (gLock) return;
  if (!gA.level) return;
  (void)ensurePanelPowerLock();
  IOLock *lock = IOLockAlloc();
  if (!lock) {
    __atomic_store_n(&piano_dpu_slices_stage, -1, __ATOMIC_RELEASE);
    note("slices: FAILED to allocate lock");
    return;
  }
  IOLock *expected = nullptr;
  if (!__atomic_compare_exchange_n(&gLock, &expected, lock, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    IOLockFree(lock);
    return;
  }
  gS.policy = refresh::Policy(gA.policy);
  if (dpu) gService = dpu;
  thread_t t = nullptr;
  if (kernel_thread_start(worker, nullptr, &t) != KERN_SUCCESS) {
    __atomic_store_n(&piano_dpu_slices_stage, -1, __ATOMIC_RELEASE);
    note("slices: FAILED to start worker thread");
    return;
  }
  thread_deallocate(t);
  IOLockLock(gLock);
  gS.started = true;
  IOLockUnlock(gLock);
  if (gService) gService->registerService();
  if ((gA.pcc || gA.nightShift || gA.idleRefresh || gA.dynIdle) && !startDisplayFollow())
    note("night shift: display-power follow unavailable; display-off gating and automatic wake PCC replay off");
  updateSleepFlags();
}

IOMemoryMap *sleepMap(uint64_t pa, uint32_t size, bool readOnly)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, size);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache | (readOnly ? kIOMapReadOnly : 0u)) : nullptr;
  if (m) m->release();
  return map;
}

bool sleepClockOpen(const char **why)
{
  if (!gSleepGcc || !gSleepDispcc) {
    if (why) *why = !gSleepGcc ? "gcc-unmapped" : "dispcc-unmapped";
    return false;
  }
  const uintptr_t gccBase = uintptr_t(gSleepGcc->getVirtualAddress());
  const uintptr_t dispccBase = uintptr_t(gSleepDispcc->getVirtualAddress());
  return sleep_scanout::probeClockGateOpen(
      [gccBase]() { return rd32(gccBase + sleep_scanout::kGccDispAhbOff); },
      [dispccBase](uint32_t off) { return rd32(dispccBase + off); },
      why);
}

void publishSleepScanout(IOService *dpu)
{
  updateSleepFlags();
  if (!dpu) return;
  const bool active = panel::scanoutActive(gAsleep, gEnginesStopped, gPanelBroken,
                                           gSleepScanoutStopped, gSleepExternalActive);
  gScanoutActive = active;
  dpu->setProperty("piano-display-scanout", active ? kOSBooleanTrue : kOSBooleanFalse);
}

void sleepScanoutInit(IOService *dpu)
{
  if (!dpu || gSleepSvc || gA.level < 2u) return;
  (void)ensurePanelPowerLock();
  uint32_t en = 1u;
  readBootNumber("piano-dpu-sleep-scanout", &en, sizeof en);
  // Whenever piano-dpu-panel != 0 (e.g. panel=2 full cold or panel=1 light), NativeGopDisplay::setPanelPower ->
  // panelSleep()/panelWake() exclusively owns sleep/wake; NEVER arm a competing IOPlatformSleepAction /
  // IOPlatformWakeAction cold-on path inside IOPlatformActionsPostResume.
  gSleepOn = sleep_scanout::shouldArmSleepScanout(en, gA.panel);
  gSleepSvc = dpu;
  if (!gSleepOn) {
    updateSleepFlags();
    note("sleep scanout: disabled (%s, panel=%u)",
         gA.panel != 0u ? "panel owns sleep/wake" : "boot-arg=0", gA.panel);
    return;
  }
  gSleepGcc = sleepMap(sleep_scanout::kGccDispPage, sleep_scanout::kGccDispPageSize, true);
  gSleepDispcc = sleepMap(sleep_scanout::kDispccPage, sleep_scanout::kDispccPageSize, true);
  gSleepIntf = sleepMap(sleep_scanout::kIntfWindowPage, sleep_scanout::kIntfWindowSize, false);
  dpu->setProperty("IOPlatformSleepAction", sleep_scanout::kPlatformActionPriority, 32);
  dpu->setProperty("IOPlatformWakeAction", sleep_scanout::kPlatformActionPriority, 32);
  (void)startDisplayFollow();
  updateSleepFlags();
  note("sleep scanout: armed (priority=%u, panel=%u, gcc=%u dispcc=%u intf=%u)",
       sleep_scanout::kPlatformActionPriority, gA.panel,
       unsigned(gSleepGcc != nullptr), unsigned(gSleepDispcc != nullptr), unsigned(gSleepIntf != nullptr));
}

bool sleepColdOff(unsigned seq)
{
  if (gA.panel != cold::kPanelSleepCold || !gColdRt.ready || !gColdSnap) return false;
  bool mmcxBusy = false;
  if (const char *busyWhy = coldio::mmcxContentionReason(gColdRt, &mmcxBusy)) {
    note("sleep scanout #%u: cold off skipped (%s, busy=%u)", seq, busyWhy, unsigned(mmcxBusy));
    return false;
  }
  const char *capWhy = nullptr;
  if (!cold::capture(gColdIo, gColdCfg, cold::kMdssDepth, *gColdSnap, &capWhy)) {
    note("sleep scanout #%u: cold capture skipped (%s)", seq, capWhy ? capWhy : "?");
    return false;
  }
  // INTF1/2 were already stopped by sleep_scanout::stop(); keep intfEn=0 in snapshot so
  // cold::powerOn() rebuilds clocks/PHY/DSI/DPU/DSC cleanly and sleep_scanout::start() restarts INTF1/2.
  gColdSnap->intfEn[0] = 0u;
  gColdSnap->intfEn[1] = 0u;
  gColdSnap->rateHz = gHz ? gHz : 120u;
  gColdRt.lastMmcxBusy = false;
  gColdRt.lastError = "";
  const cold::Report off = cold::powerOffWithRollback(gColdIo, gColdCfg, *gColdSnap);
  if (off.ok) {
    ++gColdSleeps;
    note("sleep scanout #%u: cold off ok (depth=%u, rscDropped=%u, dcs=%u, stores=%u, %llu us)",
         seq, off.reached, unsigned(off.rscVoteDropped), off.dcsSent, off.stores, (unsigned long long)off.us);
    return true;
  }
  note("sleep scanout #%u: cold off skipped/rolled back at %s (%s, rollback=%u/%u)",
       seq, off.step, (off.failed && off.failed[0]) ? off.failed : gColdRt.lastError,
       unsigned(off.rollbackAttempted), unsigned(off.rollbackOk));
  return false;
}

bool sleepColdOn(unsigned seq, bool *rebuilt)
{
  if (rebuilt) *rebuilt = false;
  if (!gColdRt.ready || !gColdSnap) return true;
  gColdRt.lastMmcxBusy = false;
  gColdRt.lastError = "";
  const cold::Report on = cold::powerOn(gColdIo, gColdCfg, *gColdSnap, gColdSnap->depth);
  if (on.ok) {
    if (rebuilt) *rebuilt = true;
    ++gColdWakes;
    note("sleep scanout #%u: cold on ok (dcs=%u, stores=%u, %llu us)",
         seq, on.dcsSent, on.stores, (unsigned long long)on.us);
    return true;
  }
  note("sleep scanout #%u: cold on FAILED at %s (%s)",
       seq, on.step, (on.failed && on.failed[0]) ? on.failed : gColdRt.lastError);
  if (gColdRt.mmcxDropped || gColdRt.drv2SleepDropped || gColdRt.dispRscDropped)
    (void)coldio::mmcxVote(gColdRt, gColdBackend, true);
  return false;
}

void callBeforeScanoutResume() { (void)beforeScanout("sleep-resume"); }

struct KernelSleepScanoutOps {
  sleep_scanout::DisplayPolicy readPolicy()
  {
    sleep_scanout::DisplayPolicy pol{};
    const uint32_t f = __atomic_load_n(&gSleepFlags, __ATOMIC_ACQUIRE);
    const bool asleep = (f & (1u << 2)) != 0u;
    const bool engStopped = (f & (1u << 3)) != 0u;
    const bool sleepStopped = (f & (1u << 6)) != 0u;
    const bool coldAsleep = (f & (1u << 8)) != 0u;
    pol.panelAlreadyStopped = asleep || engStopped || coldAsleep || sleepStopped;
    pol.panelManaged = gA.panel != 0u;
    const int32_t follow = __atomic_load_n(&gDisplayFollow.state, __ATOMIC_ACQUIRE);
    if (follow != DisplayFollow::kUnknown) {
      pol.internalKnown = true;
      pol.internalOff = (follow == DisplayFollow::kOff);
    } else if (pol.panelAlreadyStopped) {
      pol.internalKnown = true;
      pol.internalOff = true;
    }
    // Never touch GCC/DISP_CC/INTF MMIO when panelSleep() or prior s2idle already stopped scanout.
    pol.externalActive = sleep_scanout::checkExternalActiveIfNeeded(
        pol, hasIntf(),
        [](const char **why) { return sleepClockOpen(why); },
        [this](uint32_t o) { return rdIntf(o); });
    return pol;
  }
  bool clockOpen(const char **why) { return sleepClockOpen(why); }
  bool hasIntf() const { return gSleepIntf != nullptr; }
  bool externalHeldAfterPause(bool gateOpen)
  {
    return hasIntf() && sleep_scanout::externalIntf0Active(
        [this](uint32_t o) { return rdIntf(o); }, gateOpen);
  }
  uint32_t rdIntf(uint32_t off) const
  {
    return gSleepIntf ? rd32(uintptr_t(gSleepIntf->getVirtualAddress()) + off) : 0xffffffffu;
  }
  void wrIntf(uint32_t off, uint32_t v) const
  {
    if (gSleepIntf) wr32(uintptr_t(gSleepIntf->getVirtualAddress()) + off, v);
  }
  void delayUs(uint32_t us) const { IODelay(us); }
  void flipPanelBegin() const { pianodpu::flipPanelBegin(); }
  void flipPanelEnd(bool paused, bool woke) const { pianodpu::flipPanelEnd(paused, woke); }
  void setQuiesced(bool q) const { piano_s2idle_set_display_quiesced(q); }
  bool coldOff(unsigned seq) const { return sleepColdOff(seq); }
  bool coldOn(unsigned seq, bool *rebuilt) const { return sleepColdOn(seq, rebuilt); }
  void beforeScanout() const { callBeforeScanoutResume(); }
  void interruptsOn() const
  {
    if (gColdSnap) cold::interruptsOn(gColdIo, *gColdSnap);
  }
};

void sleepScanoutPreSleep()
{
  if (!gSleepOn || !gSleepSvc || gA.panel != 0u) return;
  ScopedPanelPowerGate powerGate;
  KernelSleepScanoutOps ops{};
  const sleep_scanout::PreSleepResult res = sleep_scanout::runPreSleep(ops, gSleepState);
  gSleepExternalActive = res.policy.externalActive || res.externalLateRace;
  gSleepScanoutStopped = gSleepState.stopped;
  publishSleepScanout(gSleepSvc);
  if (res.action != sleep_scanout::PolicyAction::StopEngines) {
    note("sleep scanout: %s (int=%u/%u ext=%u asleep=%u)",
         res.action == sleep_scanout::PolicyAction::AlreadyStopped ? "panel-asleep" : "kept-running",
         unsigned(res.policy.internalKnown), unsigned(res.policy.internalOff),
         unsigned(gSleepExternalActive), unsigned(res.policy.panelAlreadyStopped));
    return;
  }
  note("sleep scanout: %s (wrote=%#x cold=%u st=%#x/%#x f=%u/%u)",
       res.intfOut.why, res.intfOut.wroteMask, unsigned(res.coldOff),
       res.intfOut.after.st[0], res.intfOut.after.st[1],
       res.intfOut.after.f[0], res.intfOut.after.f[1]);
}

void sleepScanoutPostResume()
{
  if (!gSleepSvc || !gSleepOn || gA.panel != 0u) return;
  ScopedPanelPowerGate powerGate;
  gSleepExternalActive = false;
  KernelSleepScanoutOps ops{};
  const sleep_scanout::PostResumeResult res = sleep_scanout::runPostResume(ops, gSleepState);
  gSleepScanoutStopped = gSleepState.stopped;
  publishSleepScanout(gSleepSvc);
  if (!res.wasStopped) return;
  if (!res.powered) {
    note("sleep scanout: resume skipped: display clocks not powered (quiesced/stopped preserved; flips stay paused)");
    return;
  }
  // Display-follow may have fired before the platform finished restoring
  // scanout. Re-arm the worker once, without changing any timing here.
  if (!gSleepScanoutStopped && gLock) {
    IOLockLock(gLock);
    if (gS.idle.ownsTiming()) {
      gS.displayWake = gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
  }
  note("sleep scanout: resume %s (wrote=%#x rebuilt=%u st=%#x/%#x f=%u/%u)",
       res.intfOut.why, res.intfOut.wroteMask, unsigned(res.rebuilt),
       res.intfOut.after.st[0], res.intfOut.after.st[1],
       res.intfOut.after.f[0], res.intfOut.after.f[1]);
}

sleep_scanout::PanelWakeRecoveryResult recoverSleepScanoutWake()
{
  gSleepExternalActive = false;
  KernelSleepScanoutOps ops{};
  return sleep_scanout::recoverSleepScanoutInPanelWake(ops, gSleepState, gSleepScanoutStopped);
}

int idleStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock || __atomic_load_n(&piano_dpu_slices_stage, __ATOMIC_ACQUIRE) != 6) return EAGAIN;
  IOLockLock(lock);
  const uint64_t now = nowMs();
  const auto &idle = gS.idle;
  const uint64_t low = idle.residency(now);
  const uint32_t generation = idle.generation(), mode = idle.mode(), hz = idle.currentHz();
  const unsigned enabled = idle.enabled(), pinned = idle.pinned();
  const auto stats = idle.stats();
  IOLockUnlock(lock);
  char buf[256];
  const int n = snprintf(buf, sizeof(buf),
      "ms=%llu low_ms=%llu generation=%u mode=%u enabled=%u pinned=%u hz=%u drops=%llu wakes=%llu failures=%llu underruns=%u",
      (unsigned long long)now, (unsigned long long)low, generation, mode, enabled, pinned, hz,
      (unsigned long long)stats.dropsTo60, (unsigned long long)stats.wakesTo120,
      (unsigned long long)stats.switchesFailed, flipUnderrunEpoch());
  if (n < 0 || size_t(n) >= sizeof(buf)) return EOVERFLOW;
  return SYSCTL_OUT(req, buf, size_t(n) + 1u);
}

int idleRefreshSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  int value = int(__atomic_load_n(&gIdleRefreshLive, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  uint32_t next = 0u;
  if (!idlerefresh::parseSysctlMode(value, &next)) return EINVAL;
  __atomic_store_n(&gIdleRefreshLive, next, __ATOMIC_RELEASE);
  if (next != 0u && !__atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    ensureSlicesThread(gService);
  }
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    gS.idle.configure(__atomic_load_n(&gIdleRefreshLive, __ATOMIC_ACQUIRE), nowMs());
    gS.publishIdle = true;
    gS.wake = true;
    IOLockWakeup(lock, &gS, false);
    IOLockUnlock(lock);
  }
  note("idle-refresh: machdep.piano_dpu_idle_refresh=%u (vrr-min=%u Hz)", next, gA.vrrMinHz);
  return 0;
}

}  // namespace

void pianodpu::dpuSlicesIdleEvent(unsigned kind)
{
  if (__atomic_load_n(&gIdleRefreshLive, __ATOMIC_ACQUIRE) == 0u) return;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return;
  const uint64_t now = nowMs();
  IOLockLock(lock);
  const auto reason = kind == kDpuIdleInput ? idlerefresh::WakeReason::Input :
                      kind == kDpuIdleCursor ? idlerefresh::WakeReason::Cursor : idlerefresh::WakeReason::DirtyFrame;
  if (gS.idle.event(reason, now)) {
    gS.wake = true;
    IOLockWakeup(lock, &gS, false);
  }
  IOLockUnlock(lock);
}

void dpuSlicesReadArgs()
{
  if (gArgsRead) return;
  gArgsRead = true;
  gA = readStartupArgs(readBootNumber, readBootString);
  __atomic_store_n(&gIdleRefreshLive, gA.idleRefresh, __ATOMIC_RELEASE);
}

bool dpuSlicesWanted()
{
  dpuSlicesReadArgs();
  return gA.wanted();
}

void dpuSlicesRegisterIdleSysctl(IOService *dpu)
{
  dpuSlicesReadArgs();
  if (dpu) gService = dpu;
  if (gIdleRefreshRegistered) return;
  bzero(&gIdleRefreshOid, sizeof gIdleRefreshOid);
  gIdleRefreshOid.oid_parent = &sysctl__machdep_children;
  gIdleRefreshOid.oid_number = OID_AUTO;
  gIdleRefreshOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gIdleRefreshOid.oid_name = "piano_dpu_idle_refresh";
  gIdleRefreshOid.oid_handler = idleRefreshSysctl;
  gIdleRefreshOid.oid_fmt = "I";
  gIdleRefreshOid.oid_descr = "PianoDpu VFP idle refresh (0=off, 1=120<->60, 2=deep if same group; O81 limited to 60)";
  gIdleRefreshOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gIdleRefreshOid);
  bzero(&gIdleStatsOid, sizeof gIdleStatsOid);
  gIdleStatsOid.oid_parent = &sysctl__machdep_children;
  gIdleStatsOid.oid_number = OID_AUTO;
  gIdleStatsOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gIdleStatsOid.oid_name = "piano_dpu_idle_stats";
  gIdleStatsOid.oid_handler = idleStatsSysctl;
  gIdleStatsOid.oid_fmt = "A";
  gIdleStatsOid.oid_descr = "Verified VFP idle residency in ms (compare only within the same generation)";
  gIdleStatsOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gIdleStatsOid);
  gIdleRefreshRegistered = true;
}

void dpuSlicesStart(IOService *dpu)
{
  dpuSlicesReadArgs();
  sleepScanoutInit(dpu);
  if (!dpuSlicesWanted() || gLock) return;
  note("slices: SM8635 CSOT O81 active (refresh=%s idleRefresh=%u vrrMin=%u modes=%u pcc=%u nightShift=%u panel=%u)",
       gA.refresh == kRefreshAuto ? "auto" : gA.refresh == kRefreshPlan ? "plan" : gA.refresh == 60 ? "60" : gA.refresh == 120 ? "120" : "off",
       gA.idleRefresh, gA.vrrMinHz, gA.modeHz, gA.pcc, unsigned(gA.nightShift), gA.panel);
  ensureSlicesThread(dpu);
}

bool dpuSlicesPlatformFunction(const OSSymbol *name, void *p1, void *p2, void *p3, IOReturn *result)
{
  if (!name) return false;
  const bool suspend = name->isEqualTo("IOPlatformSleepAction");
  const bool resume = name->isEqualTo("IOPlatformWakeAction");
  // Scanout-only callbacks are for panel=0. Managed panels must reach
  // the serialized Request::suspend / resume path below; otherwise the
  // display never releases MMCX and the SoC cannot collapse DDR.
  if ((suspend || resume) && (!gA.panel || !gLock)) {
    if (!gA.panel) {
      if (suspend) sleepScanoutPreSleep();
      else sleepScanoutPostResume();
    }
    *result = kIOReturnSuccess;
    return true;
  }
  if (name->isEqualTo("PianoDpuCabc")) {
    const unsigned mode = unsigned(uintptr_t(p1));
    if (mode > 2u) {
      *result = kIOReturnBadArgument;
      return true;
    }
    IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!lock) {
      *result = kIOReturnNotReady;
      return true;
    }
    const bool sendCtrl = uintptr_t(p2) != 0u;
    IOLockLock(lock);
    if (gS.cabcWaiting || __atomic_load_n(&piano_dpu_slices_stage, __ATOMIC_ACQUIRE) != 6 || gAsleep || gEnginesStopped || gSleepScanoutStopped) {
      *result = gS.cabcWaiting ? kIOReturnBusy : kIOReturnNotReady;
      IOLockUnlock(lock);
      return true;
    }
    gS.cabcWaiting = true;
    gS.cabcDone = false;
    gS.cabcWant = int(mode);
    gS.cabcCtrl = sendCtrl;
    gS.wake = true;
    IOLockWakeup(lock, &gS, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(1500, kMillisecondScale, &deadline);
    while (!gS.cabcDone) {
      if (gS.cabcWant < 0) {
        IOLockSleep(lock, &gS.cabcDone, THREAD_UNINT);
      } else if (IOLockSleepDeadline(lock, &gS.cabcDone, deadline, THREAD_UNINT) != THREAD_AWAKENED &&
                 gS.cabcWant >= 0) {
        gS.cabcWant = -1;
        gS.cabcResult = kIOReturnTimeout;
        break;
      }
    }
    *result = gS.cabcResult;
    gS.cabcWaiting = false;
    IOLockUnlock(lock);
    return true;
  }
  if (!gLock) return false;
  if (name->isEqualTo("PianoDpuTouch") || name->isEqualTo("PianoDpuCursor")) {
    dpuSlicesIdleEvent(name->isEqualTo("PianoDpuCursor") ? kDpuIdleCursor : kDpuIdleInput);
    *result = kIOReturnSuccess;
    return true;
  }
  if (name->isEqualTo("PianoDpuSwap")) {
    IOLockLock(gLock);
    ++gS.swapCalls;
    bool wake = false;
    // p1 is non-null for a completed fallback copy. A selection alone
    // belongs to the legacy burst policy, not the physical idle policy.
    if (gS.idle.ownsTiming()) {
      wake = p1 && gS.idle.event(idlerefresh::WakeReason::DirtyFrame, nowMs());
    } else if (!p1 && gS.policy.swap(nowMs())) {
      wake = true;
    }
    if (wake) {
      gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
    *result = kIOReturnSuccess;
    return true;
  }
  if (name->isEqualTo("PianoDpuMode")) {
    const unsigned reqHz = unsigned(uintptr_t(p1));
    unsigned *verifiedOut = static_cast<unsigned *>(p2);
    const int32_t st = __atomic_load_n(&piano_dpu_slices_stage, __ATOMIC_ACQUIRE);
    if (st < 0) {
      *result = kIOReturnOffline;
      return true;
    }
    if (st < 6) {
      *result = kIOReturnNotReady;
      return true;
    }
    IOLockLock(gLock);
    // Default picker modes (60/90/120 Hz) are enabled without requiring piano-dpu-modes
    // boot-arg (saves boot-args headroom) as long as DSI timing shadow (refreshDb) is active.
    // 144 Hz and other modes remain gated behind explicit piano-dpu-modes opt-in.
    const bool pickerAllowed = gA.refreshDb != 0u && modes::isPickerModeHz(reqHz);
    if (!modes::modeByHz(reqHz) || (!gA.modesEnabled() && !pickerAllowed) || gS.modeWaiting) {
      *result = gS.modeWaiting ? kIOReturnBusy : kIOReturnUnsupported;
      IOLockUnlock(gLock);
      return true;
    }
    gS.modeWaiting = true;
    const uint64_t seq = ++gS.modeSeq;
    gS.modeWant = reqHz;
    gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(1500, kMillisecondScale, &deadline);
    while (gS.modeDone != seq) {
      if (IOLockSleepDeadline(gLock, &gS.modeDone, deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED && gS.modeDone != seq) {
        if (!gS.modeWant) {
          // The worker owns this request until it publishes the verified result.
          while (gS.modeDone != seq) IOLockSleep(gLock, &gS.modeDone, THREAD_UNINT);
          break;
        }
        gS.modeWant = 0;
        gS.modeWaiting = false;
        IOLockUnlock(gLock);
        *result = kIOReturnTimeout;
        return true;
      }
    }
    gS.modeWaiting = false;
    if (verifiedOut) *verifiedOut = gS.modeVerifiedHz;
    *result = gS.modeResult;
    IOLockUnlock(gLock);
    return true;
  }
  if (gA.nightShift && (name->isEqualTo("PianoDpuNightShiftMatrix") ||
                        name->isEqualTo("PianoDpuNightShiftCorrection") ||
                        name->isEqualTo("PianoDpuNightShiftModeSet"))) {
    IOLockLock(gLock);
    *result = kIOReturnSuccess;
    if (name->isEqualTo("PianoDpuNightShiftMatrix")) {
      if (!p1 || gS.night.setMatrix(static_cast<const uint64_t *>(p1)) == pcc::NightShift::Input::invalid)
        *result = kIOReturnBadArgument;
    } else if (name->isEqualTo("PianoDpuNightShiftCorrection")) {
      gS.night.setCorrection(uint32_t(uintptr_t(p1)));
    } else {
      gS.replayColor = true;
    }
    if (*result == kIOReturnSuccess) {
      gS.colorDirty = gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
    return true;
  }
  if (name->isEqualTo("PianoDpuColorMatrix")) {
    if ((!gA.pcc && !gA.nightShift) || !p1) {
      *result = kIOReturnUnsupported;
      return true;
    }
    uint64_t raw[9];
    memcpy(raw, p1, sizeof raw);
    const pcc::Decoded d = pcc::decodeS3132(raw);
    const uint32_t function = uint32_t(uintptr_t(p2));
    IOLockLock(gLock);
    ++gS.matrixCalls;
    memcpy(gS.lastRaw, raw, sizeof raw);
    gS.lastFunction = function;
    gS.lastArg = uint32_t(uintptr_t(p3));
    gS.lastMatrixOk = d.ok && gS.color.setMatrix(function, d.m);
    const bool accepted = gS.lastMatrixOk;
    if (accepted) gS.colorDirty = true;
    else ++gS.matrixRefused;
    gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    *result = accepted ? kIOReturnSuccess : kIOReturnBadArgument;
    return true;
  }
  if (name->isEqualTo("PianoDpuGammaTable")) {
    const uint32_t words = uint32_t(uintptr_t(p2));
    pcc::GammaFit f;
    if (gA.pcc >= 2 && p1 && words >= pcc::kGammaWords) f = pcc::fitGamma(static_cast<const uint32_t *>(p1), words);
    IOLockLock(gLock);
    ++gS.gammaCalls;
    if (f.ok) {
      ++gS.gammaFits;
      gS.color.setGamma(f.m);
      gS.colorDirty = gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
    *result = f.ok ? kIOReturnSuccess : kIOReturnUnsupported;
    return true;
  }
  if (suspend || resume || name->isEqualTo("PianoDpuPanel")) {
    IOLockLock(gLock);
    // PreSleep runs before CPU park. PostResume also runs after a veto.
    // Never let a platform action overtake a dispatched GOP transaction.
    while (gS.panelWaiting) IOLockSleep(gLock, &gS.panelWaiting, THREAD_UNINT);
    if (!gA.panel || __atomic_load_n(&piano_dpu_slices_stage, __ATOMIC_ACQUIRE) != 6) {
      *result = (suspend || resume) ? kIOReturnSuccess : !gA.panel ? kIOReturnUnsupported : kIOReturnNotReady;
      IOLockUnlock(gLock);
      return true;
    }
    gS.panelWaiting = true;
    gS.panelDone = false;
    ++gS.panelCalls;
    using dpusleep::Request;
    gS.panelWant = int(suspend ? Request::suspend : resume ? Request::resume : p1 ? Request::show : Request::blank);
    gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    uint64_t deadline = 0;
    clock_interval_to_deadline(1500, kMillisecondScale, &deadline);
    while (!gS.panelDone) {
      // Only a queued request can be cancelled. Once DCS begins, the copy
      // worker must not unblank or resume touch until the transaction finishes.
      if (gS.panelWant < 0 || resume) {
        IOLockSleep(gLock, &gS.panelDone, THREAD_UNINT);
      } else if (IOLockSleepDeadline(gLock, &gS.panelDone, deadline, THREAD_UNINT) != THREAD_AWAKENED &&
                 gS.panelWant >= 0) {
        gS.panelWant = -1;
        gS.panelResult = kIOReturnTimeout;
        break;
      }
    }
    *result = gS.panelResult;
    gS.panelWaiting = false;
    IOLockWakeup(gLock, &gS.panelWaiting, false);
    IOLockUnlock(gLock);
    return true;
  }
  return false;
}

void dpuSlicesSleepStatus(bool *started, bool *displayOff, bool *panelManaged, const char **panelState, bool *scanout)
{
  const uint32_t f = __atomic_load_n(&gSleepFlags, __ATOMIC_ACQUIRE);
  const bool st = (f & (1u << 0)) != 0u;
  const bool managed = (f & (1u << 1)) != 0u;
  const bool asleep = (f & (1u << 2)) != 0u;
  const bool engStopped = (f & (1u << 3)) != 0u;
  const bool broken = (f & (1u << 4)) != 0u;
  const bool dispOff = (f & (1u << 5)) != 0u;
  const bool sleepStopped = (f & (1u << 6)) != 0u;
  const bool extActive = (f & (1u << 7)) != 0u;
  if (started) *started = st;
  if (displayOff) *displayOff = dispOff || asleep;
  if (panelManaged) *panelManaged = managed;
  if (panelState) *panelState = !gA.panel ? "unmanaged" : broken ? "broken" : asleep ? "asleep" : "awake";
  if (scanout) *scanout = panel::scanoutActive(asleep, engStopped, broken, sleepStopped, extActive);
}
