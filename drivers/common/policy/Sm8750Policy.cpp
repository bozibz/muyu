// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Policy: short-press Power key coordinator for Xiaomi Pad 7 Pro (muyu) on macOS 27.3.
// Connects PianoInput ("sm8750-policy-power-key" / alias "piano-policy-power-key"), NativeGopDisplay (piano-display-power via Sm8750DisplayFollow),
// MuyuBacklight ("ErhaiBacklight" / "ErhaiBacklightBlank"), MuyuTouch ("MuyuTouchHID" / "MuyuTouchBlank"),
// IOPMPowerSource, and IOPMrootDomain without link dependencies on any other kext.
//
// Boot arguments (default: piano-policy=2 acting; set piano-policy=0 to disable, 1 for decisions only):
//   piano-policy=0           disabled (probe returns nullptr)
//   piano-policy=1           decisions logged only (platform functions return kIOReturnUnsupported)
//   piano-policy=2           acting: routes short-press Power to sleep / wake / backlight+touch blank toggle (default)
//   piano-policy-powerkey=0  leave power key to macOS (default 1)
//   piano-policy-blank=0     disable backlight+touch+display blanking fallback when system sleep is off (default 1)
//   sm8750-policy-lid=0|1    dual Hall lid sensor (lid_hall=GPIO 99, table_hall=GPIO 100; default 1, =0 rolls back)
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#ifndef kIOPMSettingSilentRunningKey
#define kIOPMSettingSilentRunningKey "SilentRunning"
#endif
#ifndef kIOPMSettingAutoWakeCalendarKey
#define kIOPMSettingAutoWakeCalendarKey "WakeByCalendarDate"
#endif
#include <LogLine.h>
#include <MuyuConfig.h>
#include <Sm8750DisplayFollow.h>
#include <Sm8750PowerContract.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include "Policy.h"

using namespace sm8750policy;

static_assert(kErrPerm == EPERM && kErrNoEnt == ENOENT && kErrNoMem == ENOMEM, "Policy.h errno values");
static_assert(kSleepNow == kIOPMSleepNow && kClamshellClosed == kIOPMClamshellClosed &&
              kClamshellOpened == kIOPMClamshellOpened && kDisableClamshell == kIOPMDisableClamshell &&
              kEnableClamshell == kIOPMEnableClamshell, "Policy.h IOPM message values");

extern "C" {
int kernel_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
uint64_t native_gop_display_swaps(void) __attribute__((weak));
void piano_sleep_alarm(uint32_t utc) __attribute__((weak));
volatile int32_t sm8750_policy_stage = 0;
}

namespace {

struct Args {
  uint32_t level;
  uint32_t powerKey;
  uint32_t blankOnNoSleep;
  uint32_t lid;
  uint32_t sleep;
  uint32_t sleepWake;
  uint32_t pmSettings;
  uint32_t btnStretch;
  uint32_t antiFlash;
};
Args gArgs;

uint32_t bootArg(const char *name, const char *alias, uint32_t fallback)
{
  MuyuConfig::Options opts;
  opts.adtPath = "/arm-io/policy";
  opts.alias = alias;
  return MuyuConfig::get(name, fallback, opts);
}

void readArgs()
{
  const uint32_t rawLevel = bootArg("sm8750-policy", "piano-policy", 2u);
  gArgs.level = rawLevel > 2u ? 2u : rawLevel;
  gArgs.powerKey = bootArg("sm8750-policy-powerkey", "piano-policy-powerkey", 1u) != 0u ? 1u : 0u;
  gArgs.blankOnNoSleep = bootArg("sm8750-policy-blank", "piano-policy-blank", 1u) != 0u ? 1u : 0u;
  gArgs.lid = bootArg("sm8750-policy-lid", "piano-policy-lid", 1u) != 0u ? 1u : 0u;
  gArgs.sleep = bootArg("sm8750-sleep", "piano-sleep", 0u);
  gArgs.sleepWake = bootArg("sm8750-sleep-wake", "piano-sleep-wake", kWakePowerKey);
  // Expose the 5 battery/power settings to IOPMrootDomain by default (explicit =0 disables).
  gArgs.pmSettings = bootArg("sm8750-policy-pmsettings", "piano-policy-pmsettings", 1u) != 0u ? 1u : 0u;
  gArgs.btnStretch = bootArg("sm8750-policy-btn-stretch", "piano-policy-btn-stretch", 0u) != 0u ? 1u : 0u;
  gArgs.antiFlash = bootArg("sm8750-policy-antiflash", "piano-policy-antiflash", 0u) != 0u ? 1u : 0u;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("Sm8750Policy: ", fmt, ap);
  va_end(ap);
}

static inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}

static IOService *copyPanelDisplay()
{
  OSDictionary *match = IOService::serviceMatching("NativeGopDisplay");
  if (!match) return nullptr;
  OSIterator *it = IOService::getMatchingServices(match);
  match->release();
  if (!it) return nullptr;
  IOService *fallback = nullptr;
  IOService *marked = nullptr;
  while (OSObject *obj = it->getNextObject()) {
    IOService *s = OSDynamicCast(IOService, obj);
    if (!s) continue;
    if (sm8750display::marked(s)) {
      s->retain();
      marked = s;
      break;
    }
    if (!fallback) {
      s->retain();
      fallback = s;
    }
  }
  it->release();
  if (marked) {
    OSSafeReleaseNULL(fallback);
    return marked;
  }
  return fallback;
}

static bool logged(uint32_t n) { return n <= 64u || (n % 16u) == 0u; }

uint64_t nowMs()
{
  uint64_t ns = 0u;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ULL;
}

WakeReason readRootWakeReason()
{
  IOPMrootDomain *root = IOService::getPMRootDomain();
  if (!root) return WakeReason::unknown;
  static const char *const kKeys[] = {"piano-wake-reason", kIOPMRootDomainWakeReasonKey};
  for (const char *key : kKeys) {
    OSObject *obj = root->copyProperty(key);
    OSString *str = OSDynamicCast(OSString, obj);
    if (str) {
      const WakeReason r = parseWakeReasonName(str->getCStringNoCopy());
      OSSafeReleaseNULL(obj);
      return r;
    }
    OSSafeReleaseNULL(obj);
  }
  return WakeReason::none;
}

IOService *copyByClass(const char *name)
{
  OSDictionary *match = IOService::serviceMatching(name);
  if (!match) return nullptr;
  IOService *s = IOService::copyMatchingService(match);
  match->release();
  return s;
}

int numberProperty(IOService *s, const char *key)
{
  if (!s) return -1;
  OSObject *o = s->copyProperty(key);
  int r = -1;
  if (OSNumber *n = OSDynamicCast(OSNumber, o)) r = int(n->unsigned32BitValue());
  else if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) r = b->isTrue() ? 1 : 0;
  OSSafeReleaseNULL(o);
  return r;
}

IOLock *gStatusLock = nullptr;
char gStatus[512] = "starting\n";
struct sysctl_oid gOidStatus;
struct sysctl_oid gOidStatusAlias;

// Allocate a heap buffer (starting at 2048 B to match sysctl_piano_sleep and
// doubling up to 8192 B on ENOMEM) so long machdep.piano_sleep outputs never truncate.
int readSleepSysctl(const char *name, char **outBuf, size_t *outCap, size_t *outLen)
{
  constexpr size_t kInitialCap = 2048u;
  constexpr size_t kMaxCap = 8192u;
  *outBuf = nullptr;
  *outCap = 0u;
  *outLen = 0u;
  for (size_t cap = kInitialCap; cap <= kMaxCap; cap *= 2u) {
    char *buf = static_cast<char *>(IOMallocZero(cap));
    if (!buf) return ENOMEM;
    size_t len = cap - 1u;
    const int err = kernel_sysctlbyname(name, buf, &len, nullptr, 0u);
    if (err == 0) {
      buf[len < cap ? len : cap - 1u] = '\0';
      *outBuf = buf;
      *outCap = cap;
      *outLen = len;
      return 0;
    }
    IOFree(buf, cap);
    if (err != ENOMEM) return err;
  }
  return ENOMEM;
}

}  // namespace

SYSCTL_DECL(_machdep);

namespace {

void fillOid(struct sysctl_oid &o, const char *name, int kind,
             int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
             const char *fmt, const char *descr)
{
  o.oid_parent = &sysctl__machdep_children;
  o.oid_number = OID_AUTO;
  o.oid_kind = kind | CTLFLAG_OID2;
  o.oid_arg1 = nullptr;
  o.oid_arg2 = 0;
  o.oid_name = name;
  o.oid_handler = handler;
  o.oid_fmt = fmt;
  o.oid_descr = descr;
  o.oid_version = SYSCTL_OID_VERSION;
  o.oid_refcnt = 0;
}

}  // namespace

class Sm8750Policy : public IOService {
  OSDeclareDefaultStructors(Sm8750Policy)

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn setPowerState(unsigned long state, IOService *whatDevice) override;
  using IOService::callPlatformFunction;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                void *param3, void *param4) override;

 private:
  static void onDisplayChange(void *ctx, int state);
  static void refreshCall(thread_call_param_t self, thread_call_param_t);
  static void antiFlashCall(thread_call_param_t self, thread_call_param_t);
  static IOReturn pmSettingCallback(OSObject *target, const OSSymbol *type, OSObject *val, uintptr_t refcon);
  static IOReturn wakeDateCallback(OSObject *target, const OSSymbol *type, OSObject *val, uintptr_t refcon);
  static void lidPollThread(void *self, wait_result_t);
  static bool powerPublished(void *target, void *ref, IOService *service, IONotifier *notifier);
  static IOReturn powerInterest(void *target, void *ref, UInt32 type, IOService *provider, void *arg, vm_size_t size);
  static IOReturn rootInterest(void *target, void *ref, UInt32 type, IOService *provider, void *arg, vm_size_t size);
  static int sysctlStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req);

  Inputs gather() const;
  bool syncSleepFromKernel(bool force, size_t *outLen = nullptr, WakeReason *outWakeReason = nullptr,
                           uint32_t *outSuspends = nullptr, bool *outHasSuspends = nullptr,
                           int *outErr = nullptr, bool *outHasLastBy = nullptr);
  void processPendingWake(bool forceRetry = false);
  void clearWakeRetry();
  void formatStatusLocked(Screen screen, Power power, bool sleepOn, uint32_t wakeMask, bool blanked,
                          Lid lid, bool tableClosed) const;
  IOReturn callDriver(const char *serviceClass, const char *fn, uint32_t value, bool sync);
  void applyDisplayPower(bool on);
  void recordSleepAsked(uint64_t now);
  void executeActions(const Actions &out, Screen screen);
  void refreshState();
  void registerPmSettings();
  void registerAutoWake();
  void applyAutoWake(OSObject *val);
  void applyPmSetting(uint32_t bit, OSObject *val);
  void armAntiFlashUnblank();
  void pollAntiFlash();
  void wakeLidPoll(bool markEdge = false);

  Config fConfig{};
  Engine fEngine{Config()};
  sm8750display::Follow fDisplay;
  thread_call_t fRefreshCall = nullptr;
  thread_call_t fAntiFlashCall = nullptr;
  OSObject *fPmSettingHandle = nullptr;
  OSObject *fWakeDateHandle = nullptr;
  PowerPolicyState fPowerPolicy{};
  PowerButtonStretch fBtnStretch{};
  WakeAntiFlashGate fAntiFlash{};
  IOLock *fWakeLock = nullptr;  // Ordered strictly outside gStatusLock; never acquired in sysctlStatus/rootInterest.
  IOLock *fLidLock = nullptr;
  IOMemoryMap *fLidMap = nullptr;
  IOMemoryMap *fTableMap = nullptr;
  bool fLidRunning = false;
  bool fLidStop = false;
  bool fSystemAsleep = false;
  bool fLidSeenEdge = false;
  uint64_t fLidLastEdgeMs = 0ULL;
  uint32_t fLidState = uint32_t(Lid::unknown);
  uint32_t fTableClosed = 0u;
  IONotifier *fPowerMatch = nullptr;
  IONotifier *fPowerInterest = nullptr;
  IONotifier *fRootInterest = nullptr;
  IOService *fPowerSource = nullptr;
  bool fSleepOn = false;
  uint32_t fWakeMask = 0u;
  SleepSource fSleepSource = SleepSource::absent;
  int fSleepErr = ENOENT;
  bool fSm8750SleepAbsent = false;
  Screen fLastScreen = Screen::unknown;
  Power fLastPower = Power::unknown;
  uint32_t fBlanked = 0u;
  uint32_t fStopped = 0u;
  bool fSysctlRegistered = false;
  uint32_t fKeys = 0u;
  uint32_t fBlanks = 0u;
  uint32_t fWakes = 0u;
  uint32_t fSleeps = 0u;
  uint32_t fSuppressedKeys = 0u;
  uint32_t fSystemWakes = 0u;
  uint32_t fPendingSystemWake = 0u;
  uint32_t fWakeSignalSeq = 0u;
  uint32_t fSeenWakeSignalSeq = 0u;
  WakeRetryState fWakeRetry{};
  WakeReason fLastWakeReason = WakeReason::none;
  uint32_t fDisplayChanges = 0u;
  uint32_t fLidChanges = 0u;
  volatile uint64_t fSleepAskedMs = 0ULL;
  volatile uint64_t fSleepEnterMs = 0ULL;
  volatile uint64_t fWakeAskedMs = 0ULL;
  volatile uint32_t fCancelWakePending = 0u;
  bool fPmJoined = false;
  bool fWentOff = false;
};

OSDefineMetaClassAndStructors(Sm8750Policy, IOService)

namespace {
Sm8750Policy *gInstance = nullptr;
}  // namespace

int Sm8750Policy::sysctlStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char buf[sizeof(gStatus)];
  // Never call kernel_sysctlbyname() synchronously inside a sysctl handler
  // (avoids sysctl_geometry_lock re-entrancy/deadlock); kick the async refresh
  // worker instead when a lazy retry is still needed.
  IOLockLock(gStatusLock);
  strlcpy(buf, gStatus, sizeof(buf));
  if (gInstance && __atomic_load_n(&gInstance->fStopped, __ATOMIC_ACQUIRE) == 0u &&
      gInstance->fRefreshCall &&
      shouldRetrySleepQuery(gInstance->fSleepSource, gInstance->fSleepOn, gArgs.sleep)) {
    thread_call_enter(gInstance->fRefreshCall);
  }
  IOLockUnlock(gStatusLock);
  return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}

void Sm8750Policy::formatStatusLocked(Screen screen, Power power, bool sleepOn, uint32_t wakeMask, bool blanked,
                                      Lid lid, bool tableClosed) const
{
  snprintf(gStatus, sizeof(gStatus),
           "level %u (%s); display %s; %s; sleep %s (wake mask %#x); blanked %u; lid %u (state %u, tbl %u, chg %u); "
           "keys %u (blanks %u, wakes %u, sleeps %u, supp %u); sysWakes %u (last %s); dispChanges %u\n",
           gArgs.level, fConfig.act ? "acting" : "decisions only", screenName(screen), powerName(power),
           sleepOn ? "on" : "off", wakeMask, blanked ? 1u : 0u,
           fConfig.lid ? 1u : 0u, unsigned(lid), unsigned(tableClosed),
           __atomic_load_n(&fLidChanges, __ATOMIC_ACQUIRE),
           __atomic_load_n(&fKeys, __ATOMIC_ACQUIRE), __atomic_load_n(&fBlanks, __ATOMIC_ACQUIRE),
           __atomic_load_n(&fWakes, __ATOMIC_ACQUIRE), __atomic_load_n(&fSleeps, __ATOMIC_ACQUIRE),
           __atomic_load_n(&fSuppressedKeys, __ATOMIC_ACQUIRE),
           __atomic_load_n(&fSystemWakes, __ATOMIC_ACQUIRE), wakeReasonName(fLastWakeReason),
           __atomic_load_n(&fDisplayChanges, __ATOMIC_ACQUIRE));
}

bool Sm8750Policy::syncSleepFromKernel(bool force, size_t *outLen, WakeReason *outWakeReason,
                                       uint32_t *outSuspends, bool *outHasSuspends,
                                       int *outErr, bool *outHasLastBy)
{
  if (outWakeReason) *outWakeReason = WakeReason::none;
  if (outSuspends) *outSuspends = 0u;
  if (outHasSuspends) *outHasSuspends = false;
  if (outErr) *outErr = ENOENT;
  if (outHasLastBy) *outHasLastBy = false;
  IOLockLock(gStatusLock);
  const bool need = force || shouldRetrySleepQuery(fSleepSource, fSleepOn, gArgs.sleep);
  const bool skipAlias = fSm8750SleepAbsent;
  IOLockUnlock(gStatusLock);
  if (!need) return false;

  char *sleep = nullptr;
  size_t cap = 0u;
  size_t len = 0u;
  bool aliasAbsent = skipAlias;
  int err = ENOENT;
  if (!skipAlias) {
    err = readSleepSysctl("machdep.sm8750_sleep", &sleep, &cap, &len);
    if (err == ENOENT) aliasAbsent = true;
  }
  if (err != 0) {
    err = readSleepSysctl("machdep.piano_sleep", &sleep, &cap, &len);
  }
  bool newOn = false;
  uint32_t newMask = 0u;
  WakeReason lastReason = WakeReason::none;
  uint32_t suspends = 0u;
  bool hasSuspends = false;
  bool hasLastBy = false;
  const SleepSource newSrc = resolveSleep(err, sleep, gArgs.sleep, gArgs.sleepWake, &newOn, &newMask);
  if (err == 0 && sleep) {
    parseSleepLastWake(sleep, &lastReason, &suspends, &hasSuspends, &hasLastBy);
  }
  if (sleep) IOFree(sleep, cap);
  if (outLen) *outLen = len;
  if (outWakeReason) *outWakeReason = lastReason;
  if (outSuspends) *outSuspends = suspends;
  if (outHasSuspends) *outHasSuspends = hasSuspends;
  if (outErr) *outErr = err;
  if (outHasLastBy) *outHasLastBy = hasLastBy;

  IOLockLock(gStatusLock);
  if (aliasAbsent) fSm8750SleepAbsent = true;
  const bool curOn = fSleepOn;
  const uint32_t curMask = fWakeMask;
  const SleepSource curSrc = fSleepSource;
  const int curErr = fSleepErr;
  // Never downgrade an already-live kernel result to absent/unreadable/bootArgs
  // on a concurrent retry race or transient read failure.
  if (curSrc == SleepSource::kernel && newSrc != SleepSource::kernel) {
    IOLockUnlock(gStatusLock);
    return false;
  }
  fSleepOn = newOn;
  fWakeMask = newMask;
  fSleepSource = newSrc;
  fSleepErr = err;
  const bool changed = (newOn != curOn) || (newMask != curMask) || (newSrc != curSrc) || (err != curErr);
  if (!force && changed) {
    formatStatusLocked(fLastScreen, fLastPower, newOn, newMask,
                       __atomic_load_n(&fBlanked, __ATOMIC_ACQUIRE) != 0u,
                       static_cast<Lid>(__atomic_load_n(&fLidState, __ATOMIC_ACQUIRE)),
                       __atomic_load_n(&fTableClosed, __ATOMIC_ACQUIRE) != 0u);
  }
  IOLockUnlock(gStatusLock);

  if (!force && changed) {
    note("sleep sync: sleep=%s (src=%u, err=%d, wake=%#x, len=%zu)",
         newOn ? "on" : "off", unsigned(newSrc), err, newMask, len);
  }
  return changed;
}

IOService *Sm8750Policy::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

void Sm8750Policy::wakeLidPoll(bool markEdge)
{
  if (!fLidLock) return;
  IOLockLock(fLidLock);
  if (markEdge) {
    fLidSeenEdge = true;
    fLidLastEdgeMs = nowMs();
  }
  IOLockWakeup(fLidLock, &fLidStop, false);
  IOLockUnlock(fLidLock);
}

void Sm8750Policy::onDisplayChange(void *ctx, int state)
{
  auto *self = static_cast<Sm8750Policy *>(ctx);
  if (__atomic_load_n(&self->fStopped, __ATOMIC_ACQUIRE) != 0u) return;
  // Only clear blanked when the display actually turns ON; turning off keeps
  // fBlanked latched so wakeDisplay restores backlight, touch, and display power.
  if (state == sm8750display::kOn) __atomic_store_n(&self->fBlanked, 0u, __ATOMIC_RELEASE);
  __atomic_add_fetch(&self->fDisplayChanges, 1u, __ATOMIC_ACQ_REL);
  self->wakeLidPoll(false);
  if (self->fRefreshCall) thread_call_enter(self->fRefreshCall);
}

void Sm8750Policy::lidPollThread(void *ctx, wait_result_t)
{
  auto *self = static_cast<Sm8750Policy *>(ctx);
  const uintptr_t lidVa = self->fLidMap ? uintptr_t(self->fLidMap->getVirtualAddress()) : 0u;
  const uintptr_t tblVa = self->fTableMap ? uintptr_t(self->fTableMap->getVirtualAddress()) : 0u;
  for (;;) {
    IOLockLock(self->fLidLock);
    while (!self->fLidStop && self->fSystemAsleep) {
      IOLockSleep(self->fLidLock, &self->fLidStop, THREAD_UNINT);
    }
    const bool stop = self->fLidStop;
    IOLockUnlock(self->fLidLock);
    if (stop) break;
    if (lidVa) {
      const Lid lid = decodeHallActiveLow(rd32(lidVa + kTlmmInOutOffset));
      const uint32_t tbl = tblVa ? (decodeTableFoldedActiveLow(rd32(tblVa + kTlmmInOutOffset)) ? 1u : 0u) : 0u;
      const uint32_t prevLid = __atomic_exchange_n(&self->fLidState, uint32_t(lid), __ATOMIC_ACQ_REL);
      const uint32_t prevTbl = __atomic_exchange_n(&self->fTableClosed, tbl, __ATOMIC_ACQ_REL);
      if (prevLid != uint32_t(lid) || prevTbl != tbl) {
        IOLockLock(self->fLidLock);
        self->fLidSeenEdge = true;
        self->fLidLastEdgeMs = nowMs();
        IOLockUnlock(self->fLidLock);
        __atomic_add_fetch(&self->fLidChanges, 1u, __ATOMIC_ACQ_REL);
        if (self->fRefreshCall) thread_call_enter(self->fRefreshCall);
      }
    }
    const uint64_t tMs = nowMs();
    const bool dispOff = (self->fDisplay.state() == 0) || (__atomic_load_n(&self->fBlanked, __ATOMIC_ACQUIRE) != 0u);
    IOLockLock(self->fLidLock);
    if (!self->fLidStop && !self->fSystemAsleep) {
      const uint64_t elapsed = (self->fLidSeenEdge && tMs >= self->fLidLastEdgeMs) ? (tMs - self->fLidLastEdgeMs) : 0ULL;
      const uint32_t waitMs = lidPollIntervalMs(false, dispOff, self->fLidSeenEdge, elapsed);
      uint64_t deadline = 0;
      clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
      IOLockSleepDeadline(self->fLidLock, &self->fLidStop, deadline, THREAD_UNINT);
    }
    IOLockUnlock(self->fLidLock);
  }
  IOLockLock(self->fLidLock);
  self->fLidRunning = false;
  IOLockWakeup(self->fLidLock, &self->fLidRunning, false);
  IOLockUnlock(self->fLidLock);
}

void Sm8750Policy::refreshCall(thread_call_param_t self, thread_call_param_t)
{
  auto *p = static_cast<Sm8750Policy *>(self);
  if (__atomic_load_n(&p->fStopped, __ATOMIC_ACQUIRE) != 0u) return;
  p->refreshState();
}

bool Sm8750Policy::powerPublished(void *target, void *, IOService *service, IONotifier *)
{
  auto *self = static_cast<Sm8750Policy *>(target);
  if (!service || !gStatusLock) return true;
  IOLockLock(gStatusLock);
  if (__atomic_load_n(&self->fStopped, __ATOMIC_ACQUIRE) != 0u ||
      __atomic_load_n(&self->fPowerSource, __ATOMIC_ACQUIRE) != nullptr) {
    IOLockUnlock(gStatusLock);
    return true;
  }
  service->retain();
  __atomic_store_n(&self->fPowerSource, service, __ATOMIC_RELEASE);
  self->fPowerInterest = service->registerInterest(gIOGeneralInterest, &Sm8750Policy::powerInterest, self, nullptr);
  IOLockUnlock(gStatusLock);
  note("watching %s (power source)", service->getMetaClass()->getClassName());
  if (self->fRefreshCall && __atomic_load_n(&self->fStopped, __ATOMIC_ACQUIRE) == 0u)
    thread_call_enter(self->fRefreshCall);
  return true;
}

IOReturn Sm8750Policy::powerInterest(void *target, void *, UInt32 type, IOService *, void *, vm_size_t)
{
  auto *self = static_cast<Sm8750Policy *>(target);
  if (__atomic_load_n(&self->fStopped, __ATOMIC_ACQUIRE) != 0u) return kIOReturnUnsupported;
  if (type == kIOPMMessageBatteryStatusHasChanged) {
    if (self->fRefreshCall) thread_call_enter(self->fRefreshCall);
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}

IOReturn Sm8750Policy::rootInterest(void *target, void *, UInt32 type, IOService *, void *, vm_size_t)
{
  auto *self = static_cast<Sm8750Policy *>(target);
  if (__atomic_load_n(&self->fStopped, __ATOMIC_ACQUIRE) != 0u) return kIOReturnUnsupported;
  if (type == kIOMessageSystemWillSleep) {
    const uint64_t now = nowMs();
    const uint64_t stamp = now ? now : 1ULL;
    const uint64_t wakeAsked = __atomic_load_n(&self->fWakeAskedMs, __ATOMIC_ACQUIRE);
    if (shouldClearCancelWakeOnWillSleep(wakeAsked, now)) {
      __atomic_store_n(&self->fCancelWakePending, 0u, __ATOMIC_RELEASE);
    }
    const uint64_t asked = __atomic_load_n(&self->fSleepAskedMs, __ATOMIC_ACQUIRE);
    if (shouldOverwriteSleepEnterOnWillSleep(asked, now)) {
      __atomic_store_n(&self->fSleepEnterMs, stamp, __ATOMIC_RELEASE);
    } else {
      uint64_t expected = 0ULL;
      __atomic_compare_exchange_n(&self->fSleepEnterMs, &expected, stamp, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (self->fLidLock) {
      IOLockLock(self->fLidLock);
      self->fSystemAsleep = true;
      IOLockWakeup(self->fLidLock, &self->fLidStop, false);
      IOLockUnlock(self->fLidLock);
    }
    return kIOReturnSuccess;
  }
  if (type == kIOMessageSystemWillNotSleep) {
    __atomic_store_n(&self->fSleepEnterMs, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&self->fCancelWakePending, 0u, __ATOMIC_RELEASE);
    if (self->fLidLock) {
      IOLockLock(self->fLidLock);
      self->fSystemAsleep = false;
      IOLockWakeup(self->fLidLock, &self->fLidStop, false);
      IOLockUnlock(self->fLidLock);
    }
    if (self->fRefreshCall) thread_call_enter(self->fRefreshCall);
    return kIOReturnSuccess;
  }
  if (type == kIOMessageSystemHasPoweredOn) {
    __atomic_store_n(&self->fSleepEnterMs, 0ULL, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&self->fCancelWakePending, 0u, __ATOMIC_ACQ_REL)) {
      if (IOPMrootDomain *root = getPMRootDomain()) {
        root->requestUserActive(self, "power-key cancel wake");
        note("root domain: user active re-requested after cancelled sleep");
      }
    }
    // Full-wake notification may arrive only after PMRD promotes a key.
    if (self->fLidLock) {
      IOLockLock(self->fLidLock);
      self->fSystemAsleep = false;
      self->fLidSeenEdge = true;
      self->fLidLastEdgeMs = nowMs();
      IOLockWakeup(self->fLidLock, &self->fLidStop, false);
      IOLockUnlock(self->fLidLock);
    }
    __atomic_add_fetch(&self->fWakeSignalSeq, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&self->fPendingSystemWake, 1u, __ATOMIC_RELEASE);
    if (self->fRefreshCall) thread_call_enter(self->fRefreshCall);
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}

Inputs Sm8750Policy::gather() const
{
  Inputs in;
  in.lid = static_cast<Lid>(__atomic_load_n(&fLidState, __ATOMIC_ACQUIRE));
  in.tableClosed = __atomic_load_n(&fTableClosed, __ATOMIC_ACQUIRE) != 0u;
  const int disp = fDisplay.state();
  in.screen = disp < 0 ? Screen::unknown : disp ? Screen::on : Screen::off;
  IOLockLock(gStatusLock);
  IOService *ps = __atomic_load_n(&fPowerSource, __ATOMIC_ACQUIRE);
  if (ps) ps->retain();
  in.sleepOn = fSleepOn;
  in.wakeMask = fWakeMask;
  IOLockUnlock(gStatusLock);
  const int ext = numberProperty(ps, "ExternalConnected");
  OSSafeReleaseNULL(ps);
  in.power = ext < 0 ? Power::unknown : ext ? Power::external : Power::battery;
  in.blanked = __atomic_load_n(&fBlanked, __ATOMIC_ACQUIRE) != 0u;
  return in;
}

IOReturn Sm8750Policy::callDriver(const char *serviceClass, const char *fn, uint32_t value, bool sync)
{
  IOService *s = copyByClass(serviceClass);
  if (!s) return kIOReturnNotFound;
  const IOReturn r = s->callPlatformFunction(fn, false, reinterpret_cast<void *>(uintptr_t(value)),
                                             nullptr, nullptr, sync ? this : nullptr);
  s->release();
  return r;
}

void Sm8750Policy::applyDisplayPower(bool on)
{
  // GOP owns the panel transaction, including touch park and confirmed blank.
  // A policy request must never race it by sending DCS independently.
  IOService *panel = copyPanelDisplay();
  if (!panel) return;
  const IOReturn blankRc = panel->callPlatformFunction("piano-display-blank", false,
                                                       reinterpret_cast<void *>(uintptr_t(on ? 0u : 1u)),
                                                       nullptr, nullptr, nullptr);
  if (blankRc == kIOReturnUnsupported) {
    (void)panel->setPowerState(on ? 1ul : 0ul, this);
  }
  panel->release();
}

void Sm8750Policy::applyPmSetting(uint32_t bit, OSObject *val)
{
  bool enabled = false;
  if (OSNumber *num = OSDynamicCast(OSNumber, val)) enabled = num->unsigned32BitValue() != 0u;
  else if (OSBoolean *flag = OSDynamicCast(OSBoolean, val)) enabled = flag->isTrue();
  else return;

  uint32_t mask = 0u;
  uint32_t mode = 0u;
  IOLockLock(gStatusLock);
  const bool modeChanged = fPowerPolicy.applySetting(bit, enabled);
  mask = fPowerPolicy.mask;
  mode = fPowerPolicy.effectiveMode;
  IOLockUnlock(gStatusLock);

  setProperty("sm8750-pm-settings-mask", uint64_t(mask), 32);
  setProperty("sm8750-effective-power-mode", uint64_t(mode), 32);
  if (modeChanged) {
    note("pmsetting mode -> %u (mask=%#x)", mode, mask);
    (void)callDriver("MuyuThermal", "muyu-thermal-power-mode", mode, false);
  }
}

IOReturn Sm8750Policy::pmSettingCallback(OSObject *target, const OSSymbol *type, OSObject *val, uintptr_t)
{
  auto *self = OSDynamicCast(Sm8750Policy, target);
  if (!self || !type || __atomic_load_n(&self->fStopped, __ATOMIC_ACQUIRE) != 0u) return kIOReturnSuccess;
  const char *name = type->getCStringNoCopy();
  if (!name) return kIOReturnSuccess;
  static const struct { const char *key; uint32_t bit; } kKeys[] = {
      {kIOPMSettingWakeOnClamshellKey, kPmBitWakeOnClamshell},
      {kIOPMSettingWakeOnACChangeKey, kPmBitWakeOnAc},
      {kIOPMSettingDisplaySleepUsesDimKey, kPmBitDisplayDim},
      {kIOPMSettingSilentRunningKey, kPmBitSilentRunning},
      {kIOPMSettingProModeControl, kPmBitProMode},
  };
  for (const auto &entry : kKeys) {
    if (strcmp(name, entry.key) == 0) {
      self->applyPmSetting(entry.bit, val);
      break;
    }
  }
  return kIOReturnSuccess;
}

void Sm8750Policy::registerPmSettings()
{
  if (!gArgs.pmSettings) return;
  IOPMrootDomain *root = getPMRootDomain();
  if (!root) return;
  static const char *const kKeyNames[] = {
      kIOPMSettingWakeOnClamshellKey,
      kIOPMSettingWakeOnACChangeKey,
      kIOPMSettingDisplaySleepUsesDimKey,
      kIOPMSettingSilentRunningKey,
      kIOPMSettingProModeControl,
  };
  constexpr unsigned kCount = sizeof(kKeyNames) / sizeof(kKeyNames[0]);
  const OSSymbol *syms[kCount + 1] = {};
  bool allocOk = true;
  for (unsigned i = 0u; i < kCount; ++i) {
    syms[i] = OSSymbol::withCString(kKeyNames[i]);
    if (!syms[i]) allocOk = false;
  }
  if (allocOk) {
    const IOReturn rc = root->registerPMSettingController(
        syms, kIOPMSupportedOnAC | kIOPMSupportedOnBatt, &Sm8750Policy::pmSettingCallback, this, 0u, &fPmSettingHandle);
    if (rc == kIOReturnSuccess) {
      for (unsigned i = 0u; i < kCount; ++i) {
        OSSymbol *key = const_cast<OSSymbol *>(syms[i]);
#if defined(IOKIT_ENABLE_SHARED_PTR)
        if (OSSharedPtr<OSObject> cur = root->copyPMSetting(key)) {
          applyPmSetting(1u << i, cur.get());
        }
#else
        if (OSObject *cur = root->copyPMSetting(key)) {
          applyPmSetting(1u << i, cur);
          cur->release();
        }
#endif
      }
      note("registered %u IOPMrootDomain PM settings (opt-in)", kCount);
    } else {
      note("registerPMSettingController failed (%#x)", unsigned(rc));
    }
  }
  for (unsigned i = 0u; i < kCount; ++i) {
    if (syms[i]) syms[i]->release();
  }
}

namespace {
// BEGIN_AUTOWAKE_EPOCH
// Convert IOPMCalendarStruct UTC fields to a 32-bit Unix epoch second (0 clears/none or invalid).
// Rejects dates outside [1970-01-01 00:00:00, 2106-02-07 06:28:15] to prevent 32-bit wraparound.
inline bool isLeapYear(uint32_t year)
{
  return (year % 4u == 0u && year % 100u != 0u) || (year % 400u == 0u);
}

inline uint32_t daysInMonth(uint32_t year, uint32_t month)
{
  static const uint8_t kDays[12] = {31u, 28u, 31u, 30u, 31u, 30u, 31u, 31u, 30u, 31u, 30u, 31u};
  if (month < 1u || month > 12u) return 0u;
  if (month == 2u && isLeapYear(year)) return 29u;
  return kDays[month - 1u];
}

inline uint32_t wakeSecond(uint32_t year, uint32_t month, uint32_t day,
                           uint32_t hour, uint32_t minute, uint32_t second)
{
  if (year < 1970u || month < 1u || month > 12u) return 0u;
  const uint32_t maxDay = daysInMonth(year, month);
  if (day < 1u || day > maxDay || hour >= 24u || minute >= 60u || second >= 60u) return 0u;
  const uint64_t y = month <= 2u ? uint64_t(year) - 1u : uint64_t(year);
  const uint64_t m = (uint64_t(month) + 9u) % 12u;
  const uint64_t days = y * 365ULL + y / 4ULL - y / 100ULL + y / 400ULL +
                        (m * 153ULL + 2ULL) / 5ULL + uint64_t(day) - 1ULL - 719468ULL;
  const uint64_t sec = days * 86400ULL + uint64_t(hour) * 3600ULL + uint64_t(minute) * 60ULL + uint64_t(second);
  return sec <= UINT32_MAX ? uint32_t(sec) : 0u;
}
// END_AUTOWAKE_EPOCH
}  // namespace

void Sm8750Policy::applyAutoWake(OSObject *val)
{
  if (&piano_sleep_alarm == nullptr) return;
  uint32_t utc = 0u;
  bool clear = false;
  if (!val) {
    clear = true;
  } else if (OSData *data = OSDynamicCast(OSData, val)) {
    if (data->getLength() == 0u) {
      clear = true;
    } else if (data->getLength() == sizeof(IOPMCalendarStruct)) {
      const auto *c = static_cast<const IOPMCalendarStruct *>(data->getBytesNoCopy());
      if (!c) return;
      if (c->year == 0u) {
        clear = true;
      } else {
        utc = wakeSecond(c->year, c->month, c->day, c->hour, c->minute, c->second);
        if (utc == 0u) {
          note("auto-wake ignored invalid calendar: %u-%02u-%02u %02u:%02u:%02u UTC",
               unsigned(c->year), c->month, c->day, c->hour, c->minute, c->second);
          return;
        }
        note("auto-wake scheduled: %u-%02u-%02u %02u:%02u:%02u UTC (epoch %u)",
             unsigned(c->year), c->month, c->day, c->hour, c->minute, c->second, utc);
      }
    } else {
      return;
    }
  } else {
    return;
  }
  // SM8635 RTC wake alarm behavior 待对照 muyu 实时 FDT/厂商模块核实.
  piano_sleep_alarm(clear ? 0u : utc);
  setProperty("sm8750-policy-autowake-utc", uint64_t(clear ? 0u : utc), 32);
  if (clear) note("auto-wake cleared");
}

IOReturn Sm8750Policy::wakeDateCallback(OSObject *target, const OSSymbol *type, OSObject *val, uintptr_t)
{
  auto *self = OSDynamicCast(Sm8750Policy, target);
  if (!self || !type || __atomic_load_n(&self->fStopped, __ATOMIC_ACQUIRE) != 0u) return kIOReturnSuccess;
  if (!type->isEqualTo(kIOPMSettingAutoWakeCalendarKey)) return kIOReturnSuccess;
  self->applyAutoWake(val);
  return kIOReturnSuccess;
}

void Sm8750Policy::registerAutoWake()
{
  // Do not register kIOPMSettingMaintenanceWakeCalendarKey (avoids waking all night for maintenance).
  IOPMrootDomain *root = getPMRootDomain();
  if (!root || &piano_sleep_alarm == nullptr) return;
  const OSSymbol *sym = OSSymbol::withCString(kIOPMSettingAutoWakeCalendarKey);
  if (!sym) return;
  const OSSymbol *syms[2] = {sym, nullptr};
  const IOReturn rc = root->registerPMSettingController(
      syms, kIOPMSupportedOnAC | kIOPMSupportedOnBatt, &Sm8750Policy::wakeDateCallback, this, 0u, &fWakeDateHandle);
  if (rc == kIOReturnSuccess) {
#if defined(IOKIT_ENABLE_SHARED_PTR)
    if (OSSharedPtr<OSObject> cur = root->copyPMSetting(const_cast<OSSymbol *>(sym))) {
      applyAutoWake(cur.get());
    }
#else
    if (OSObject *cur = root->copyPMSetting(const_cast<OSSymbol *>(sym))) {
      applyAutoWake(cur);
      cur->release();
    }
#endif
    note("registered %s for pmset scheduled wake", kIOPMSettingAutoWakeCalendarKey);
  } else {
    note("auto-wake registerPMSettingController failed (%#x)", unsigned(rc));
  }
  sym->release();
}

void Sm8750Policy::antiFlashCall(thread_call_param_t self, thread_call_param_t)
{
  auto *p = static_cast<Sm8750Policy *>(self);
  if (__atomic_load_n(&p->fStopped, __ATOMIC_ACQUIRE) != 0u) return;
  p->pollAntiFlash();
}

void Sm8750Policy::armAntiFlashUnblank()
{
  const bool hasCounter = (&native_gop_display_swaps != nullptr);
  const uint32_t swapsNow = hasCounter ? static_cast<uint32_t>(native_gop_display_swaps()) : 0u;
  const uint64_t tMs = nowMs();
  IOLockLock(gStatusLock);
  if (__atomic_load_n(&fStopped, __ATOMIC_ACQUIRE) != 0u) {
    IOLockUnlock(gStatusLock);
    return;
  }
  fAntiFlash.arm(hasCounter, swapsNow, tMs);
  if (fAntiFlashCall) {
    uint64_t deadline = 0u;
    clock_interval_to_deadline(20u, kMillisecondScale, &deadline);
    thread_call_enter_delayed(fAntiFlashCall, deadline);
  }
  IOLockUnlock(gStatusLock);
}

void Sm8750Policy::pollAntiFlash()
{
  const bool hasCounter = (&native_gop_display_swaps != nullptr);
  const uint32_t swapsNow = hasCounter ? static_cast<uint32_t>(native_gop_display_swaps()) : 0u;
  const uint64_t tMs = nowMs();
  bool ready = false;
  IOLockLock(gStatusLock);
  if (__atomic_load_n(&fStopped, __ATOMIC_ACQUIRE) != 0u) {
    IOLockUnlock(gStatusLock);
    return;
  }
  ready = fAntiFlash.poll(hasCounter, swapsNow, tMs);
  if (!ready && fAntiFlash.armed && fAntiFlashCall) {
    uint64_t deadline = 0u;
    clock_interval_to_deadline(20u, kMillisecondScale, &deadline);
    thread_call_enter_delayed(fAntiFlashCall, deadline);
  }
  IOLockUnlock(gStatusLock);
  if (ready) {
    (void)callDriver("ErhaiBacklight", "ErhaiBacklightBlank", 0u, false);
    __atomic_store_n(&fBlanked, 0u, __ATOMIC_RELEASE);
    note("anti-flash gate released backlight (swaps=%u)", swapsNow);
  }
}

void Sm8750Policy::recordSleepAsked(uint64_t now)
{
  if (!fConfig.act) return;
  __atomic_store_n(&fSleepAskedMs, now, __ATOMIC_RELEASE);
  __atomic_store_n(&fSleepEnterMs, now ? now : 1ULL, __ATOMIC_RELEASE);
  __atomic_store_n(&fCancelWakePending, 0u, __ATOMIC_RELEASE);
}

void Sm8750Policy::executeActions(const Actions &out, Screen screen)
{
  for (unsigned i = 0u; i < out.n; ++i) {
    const sm8750policy::Action &x = out.a[i];
    if (x.kind == Kind::backlightBlank) {
      if (x.value == 0u && gArgs.antiFlash) {
        armAntiFlashUnblank();
      } else {
        if (x.value != 0u) {
          IOLockLock(gStatusLock);
          fAntiFlash.cancel();
          IOLockUnlock(gStatusLock);
          if (fAntiFlashCall) thread_call_cancel(fAntiFlashCall);
        }
        (void)callDriver("ErhaiBacklight", "ErhaiBacklightBlank", x.value, false);
        __atomic_store_n(&fBlanked, x.value ? 1u : 0u, __ATOMIC_RELEASE);
      }
    } else if (x.kind == Kind::touchBlank) {
      (void)callDriver("MuyuTouchHID", "MuyuTouchBlank", x.value, false);
    } else if (x.kind == Kind::displayPower) {
      applyDisplayPower(x.value != 0u);
    } else if (x.kind == Kind::userActive) {
      const uint64_t now = nowMs();
      if (fConfig.act) __atomic_store_n(&fWakeAskedMs, now, __ATOMIC_RELEASE);
      if (IOPMrootDomain *root = getPMRootDomain()) {
        if (fConfig.act) {
          const uint64_t sleepEnterMs = __atomic_load_n(&fSleepEnterMs, __ATOMIC_ACQUIRE);
          const uint64_t sleepMs = __atomic_load_n(&fSleepAskedMs, __ATOMIC_ACQUIRE);
          if (shouldCancelSleepOnUserWake(screen, sleepEnterMs, sleepMs, now)) {
            const IOReturn cr = sm8750power::cancelSystemSleep("Sm8750Policy", x.why);
            if (cr == kIOReturnSuccess) {
              __atomic_store_n(&fSleepEnterMs, 0ULL, __ATOMIC_RELEASE);
              __atomic_store_n(&fCancelWakePending, 1u, __ATOMIC_RELEASE);
              note("root domain: cancelled in-flight sleep/darkwake on user wake (%s)", x.why);
            }
          }
        }
        root->requestUserActive(this, x.why);
      }
    } else if (x.kind == Kind::root) {
      if (x.value == kSleepNow) recordSleepAsked(nowMs());
      if (IOPMrootDomain *root = getPMRootDomain()) root->receivePowerNotification(x.value);
    }
  }
}

void Sm8750Policy::clearWakeRetry()
{
  if (!fWakeLock) return;
  IOLockLock(fWakeLock);
  fWakeRetry.clear();
  IOLockUnlock(fWakeLock);
}

void Sm8750Policy::processPendingWake(bool forceRetry)
{
  if (!fWakeLock) return;
  IOLockLock(fWakeLock);
  const uint32_t sig = __atomic_load_n(&fWakeSignalSeq, __ATOMIC_ACQUIRE);
  const bool newSignal = (sig != fSeenWakeSignalSeq);
  if (newSignal) {
    fSeenWakeSignalSeq = sig;
    fWakeRetry.armNewWake();
  }
  const uint32_t pendingFlag = __atomic_exchange_n(&fPendingSystemWake, 0u, __ATOMIC_ACQ_REL);
  if (!newSignal && pendingFlag == 0u && !fWakeRetry.pending) {
    IOLockUnlock(fWakeLock);
    return;
  }
  const uint64_t tMs = nowMs();
  if (!newSignal && pendingFlag == 0u && !forceRetry && !fWakeRetry.due(tMs)) {
    // Re-arm the delayed retry if another event preempted fRefreshCall before the deadline.
    if (fRefreshCall && __atomic_load_n(&fStopped, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&fWakeSignalSeq, __ATOMIC_ACQUIRE) == sig) {
      const uint64_t rawRem = fWakeRetry.nextRetryMs - tMs;
      const uint32_t remMs = rawRem > kWakeRetryDelayMs ? kWakeRetryDelayMs : uint32_t(rawRem);
      uint64_t deadline = 0u;
      clock_interval_to_deadline(remMs, kMillisecondScale, &deadline);
      thread_call_enter_delayed(fRefreshCall, deadline);
    }
    IOLockUnlock(fWakeLock);
    return;
  }

  WakeReason reason = WakeReason::none;
  uint32_t suspends = 0u;
  bool hasSuspends = false;
  int sleepErr = ENOENT;
  bool hasLastBy = false;
  (void)syncSleepFromKernel(true, nullptr, &reason, &suspends, &hasSuspends, &sleepErr, &hasLastBy);
  // The sysctl keeps the last suspend even if this transition skipped it.
  bool promoted = false;
  if (IOPMrootDomain *root = getPMRootDomain()) {
    OSObject *marker = root->copyProperty("muyu-wake-promoted");
    promoted = marker == kOSBooleanTrue;
    if (marker || sleepErr != 0 || !hasLastBy) {
      const WakeReason current = readRootWakeReason();
      if (current != WakeReason::unknown) reason = current;
      if (reason == WakeReason::cancelled) hasSuspends = false;
    }
    OSSafeReleaseNULL(marker);
  }

  const Inputs in = gather();
  Actions wakeOut;
  const char *why = "";
  bool staleSuspend = false;
  IOLockLock(gStatusLock);
  fLastWakeReason = reason;
  const bool wake = fEngine.systemWake(in, reason, tMs, suspends, hasSuspends, wakeOut, &why, &staleSuspend, promoted);
  IOLockUnlock(gStatusLock);

  const bool scheduleRetry = fWakeRetry.onResult(staleSuspend, tMs);
  const uint32_t retryAttempt = fWakeRetry.retries;
  if (scheduleRetry && fRefreshCall && __atomic_load_n(&fStopped, __ATOMIC_ACQUIRE) == 0u &&
      __atomic_load_n(&fWakeSignalSeq, __ATOMIC_ACQUIRE) == sig) {
    uint64_t deadline = 0u;
    clock_interval_to_deadline(kWakeRetryDelayMs, kMillisecondScale, &deadline);
    thread_call_enter_delayed(fRefreshCall, deadline);
  }
  IOLockUnlock(fWakeLock);

  if (scheduleRetry) {
    note("s2idle wake stale suspends=%u: retry %u/%u in %u ms",
         suspends, retryAttempt, kWakeRetryMax, kWakeRetryDelayMs);
    return;
  }

  if (wake) {
    __atomic_add_fetch(&fSystemWakes, 1u, __ATOMIC_ACQ_REL);
    __atomic_add_fetch(&fWakes, 1u, __ATOMIC_ACQ_REL);
    if (gArgs.antiFlash && !in.blanked) {
      armAntiFlashUnblank();
    }
    if (wakeOut.n) executeActions(wakeOut, in.screen);
    note("s2idle wake by %s -> %s (suspends=%u, screen=%s, lid=%u, tbl=%u, %s)",
         wakeReasonName(reason), promoted ? "already promoted by PMRD" : "requestUserActive", suspends, screenName(in.screen), unsigned(in.lid), unsigned(in.tableClosed), why);
  } else if (reason != WakeReason::none) {
    note("s2idle wake by %s -> no requestUserActive (suspends=%u, screen=%s, lid=%u, tbl=%u, %s)",
         wakeReasonName(reason), suspends, screenName(in.screen), unsigned(in.lid), unsigned(in.tableClosed), why);
  }

  setProperty("sm8750-policy-last-wake", wakeReasonName(reason));
  setProperty("sm8750-policy-system-wakes", __atomic_load_n(&fSystemWakes, __ATOMIC_ACQUIRE), 32);
}

void Sm8750Policy::refreshState()
{
  processPendingWake();
  (void)syncSleepFromKernel(false);
  Inputs in = gather();
  if (fConfig.lid && fConfig.act && in.lid != Lid::unknown) {
    Actions lidOut;
    const char *why = "";
    IOLockLock(gStatusLock);
    (void)fEngine.stepLid(in, lidOut, &why);
    IOLockUnlock(gStatusLock);
    if (lidOut.n > 0u) {
      executeActions(lidOut, in.screen);
      in.blanked = __atomic_load_n(&fBlanked, __ATOMIC_ACQUIRE) != 0u;
      note("lid (%u/table=%u): %s (%u actions)", unsigned(in.lid), unsigned(in.tableClosed), why, lidOut.n);
    }
  }
  setProperty("sm8750-policy-blanked", in.blanked ? 1u : 0u, 32);
  setProperty("piano-policy-blanked", in.blanked ? 1u : 0u, 32);
  setProperty("sm8750-policy-lid", fConfig.lid ? 1u : 0u, 32);
  (void)callDriver("MuyuThermal", "muyu-thermal-blank", in.blanked ? 1u : 0u, false);
  const uint32_t keys = __atomic_load_n(&fKeys, __ATOMIC_ACQUIRE);
  setProperty("sm8750-policy-keys", keys, 32);
  setProperty("piano-policy-keys", keys, 32);
  IOLockLock(gStatusLock);
  fLastScreen = in.screen;
  fLastPower = in.power;
  formatStatusLocked(in.screen, in.power, in.sleepOn, in.wakeMask, in.blanked, in.lid, in.tableClosed);
  IOLockUnlock(gStatusLock);
}

bool Sm8750Policy::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  gStatusLock = IOLockAlloc();
  fWakeLock = IOLockAlloc();
  fRefreshCall = thread_call_allocate_with_options(refreshCall, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
  fAntiFlashCall = thread_call_allocate_with_options(antiFlashCall, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
  if (!gStatusLock || !fWakeLock || !fRefreshCall || !fAntiFlashCall) {
    note("FAILED: could not allocate lock or thread_call");
    return false;
  }

  fConfig.act = gArgs.level >= 2u;
  fConfig.powerKey = gArgs.powerKey != 0u;
  fConfig.blankOnNoSleep = gArgs.blankOnNoSleep != 0u;
  fConfig.lid = gArgs.lid != 0u;
  fEngine = Engine(fConfig);

  if (fConfig.lid && fConfig.act) {
    auto mapPin = [](uint32_t gpio) -> IOMemoryMap * {
      const uint64_t pa = kTlmmBase + uint64_t(gpio) * kTlmmPinStride;
      IODeviceMemory *m = IODeviceMemory::withRange(pa, kTlmmPinStride);
      IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
      OSSafeReleaseNULL(m);
      return map;
    };
    fLidLock = IOLockAlloc();
    fLidMap = mapPin(kLidHallGpio);
    fTableMap = mapPin(kTableHallGpio);
    if (fLidLock && fLidMap) {
      fLidRunning = true;
      thread_t t = nullptr;
      if (kernel_thread_start(&Sm8750Policy::lidPollThread, this, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
        note("dual Hall lid enabled (opt-in): lid_hall=GPIO %u, table_hall=GPIO %u (%s)",
             kLidHallGpio, kTableHallGpio, fTableMap ? "mapped" : "unmapped");
      } else {
        fLidRunning = false;
        note("FAILED: lid poll thread start failed");
      }
    } else {
      note("lid enabled but TLMM map/lock failed (lidMap=%p tblMap=%p)", fLidMap, fTableMap);
    }
  }

  size_t sleepLen = 0u;
  (void)syncSleepFromKernel(true, &sleepLen);
  IOLockLock(gStatusLock);
  const bool startSleepOn = fSleepOn;
  const uint32_t startWakeMask = fWakeMask;
  const SleepSource src = fSleepSource;
  const int err = fSleepErr;
  IOLockUnlock(gStatusLock);

  (void)fDisplay.start(&Sm8750Policy::onDisplayChange, this);
  if (OSDictionary *match = IOService::serviceMatching("IOPMPowerSource")) {
    fPowerMatch = IOService::addMatchingNotification(gIOPublishNotification, match, &Sm8750Policy::powerPublished, this, nullptr);
    match->release();
  }
  if (IOPMrootDomain *root = getPMRootDomain()) {
    fRootInterest = root->registerInterest(gIOGeneralInterest, &Sm8750Policy::rootInterest, this, nullptr);
  }
  if (sm8750power::join(this) == kIOReturnSuccess) fPmJoined = true;
  registerPmSettings();
  registerAutoWake();

  fillOid(gOidStatus, "sm8750_policy", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, &Sm8750Policy::sysctlStatus, "A",
          "Sm8750Policy: short-press power key, display blank, and sleep status");
  fillOid(gOidStatusAlias, "piano_policy", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, &Sm8750Policy::sysctlStatus, "A",
          "Sm8750Policy (legacy alias): short-press power key, display blank, and sleep status");
  IOLockLock(gStatusLock);
  gInstance = this;
  IOLockUnlock(gStatusLock);
  sysctl_register_oid(&gOidStatus);
  sysctl_register_oid(&gOidStatusAlias);
  fSysctlRegistered = true;

  setProperty("sm8750-policy", gArgs.level, 32);
  setProperty("piano-policy", gArgs.level, 32);
  setProperty("sm8750-policy-powerkey", fConfig.powerKey ? 1u : 0u, 32);
  setProperty("piano-policy-powerkey", fConfig.powerKey ? 1u : 0u, 32);
  setProperty("sm8750-policy-pmsettings", gArgs.pmSettings, 32);
  setProperty("sm8750-policy-btn-stretch", gArgs.btnStretch, 32);
  setProperty("sm8750-policy-antiflash", gArgs.antiFlash, 32);
  refreshState();
  registerService();
  sm8750_policy_stage = 2;

  note("start: sm8750-policy=%u (%s), powerKey=%u, blankOnNoSleep=%u, lid=%u, sleep=%s (src=%u, err=%d, wake=%#x, len=%zu)",
       gArgs.level, fConfig.act ? "acting" : "decisions only", unsigned(fConfig.powerKey),
       unsigned(fConfig.blankOnNoSleep), unsigned(fConfig.lid), startSleepOn ? "on" : "off", unsigned(src), err,
       startWakeMask, sleepLen);
  return true;
}

IOReturn Sm8750Policy::setPowerState(unsigned long state, IOService *)
{
  if (!fPmJoined || __atomic_load_n(&fStopped, __ATOMIC_ACQUIRE) != 0u) return sm8750power::kAckNow;
  if (state == sm8750power::kOff) {
    fWentOff = true;
    const uint64_t sleepEnterMs = __atomic_load_n(&fSleepEnterMs, __ATOMIC_ACQUIRE);
    const uint64_t wakeMs = __atomic_load_n(&fWakeAskedMs, __ATOMIC_ACQUIRE);
    const uint64_t now = nowMs();
    const Inputs in = gather();
    // Only cancel an in-flight sleep when user wake was requested AFTER this sleep
    // transition began (never on stale post-wake timestamps) and never while the lid is closed.
    if (shouldCancelSleepInPowerOff(fConfig.act, fConfig.lid, in.lid, in.tableClosed, sleepEnterMs, wakeMs, now)) {
      const IOReturn cr = sm8750power::cancelSystemSleep("Sm8750Policy", "user wake requested during sleep entry");
      if (cr == kIOReturnSuccess) {
        __atomic_store_n(&fCancelWakePending, 1u, __ATOMIC_RELEASE);
        note("sleep: cancelled in-flight suspend (user wake %llu ms after sleep entry)",
             static_cast<unsigned long long>(wakeMs - sleepEnterMs));
      }
    }
    return sm8750power::kAckNow;
  }
  if (!fWentOff) return sm8750power::kAckNow;
  fWentOff = false;
  __atomic_store_n(&fSleepEnterMs, 0ULL, __ATOMIC_RELEASE);
  if (__atomic_exchange_n(&fCancelWakePending, 0u, __ATOMIC_ACQ_REL)) {
    if (IOPMrootDomain *root = getPMRootDomain()) {
      root->requestUserActive(this, "power-key cancel wake");
      note("wake: user active re-requested after cancelled sleep");
    }
  }
  return sm8750power::kAckNow;
}

IOReturn Sm8750Policy::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                           void *param3, void *param4)
{
  if (functionName &&
      (functionName->isEqualTo("piano-policy-user-wake") || functionName->isEqualTo("sm8750-policy-user-wake"))) {
    if (__atomic_load_n(&fStopped, __ATOMIC_ACQUIRE) != 0u || !fConfig.act) return kIOReturnUnsupported;
    const Inputs in = gather();
    const uint64_t now = nowMs();
    const uint64_t sleepMs = __atomic_load_n(&fSleepAskedMs, __ATOMIC_ACQUIRE);
    const uint64_t prevWake = __atomic_load_n(&fWakeAskedMs, __ATOMIC_ACQUIRE);
    if (!shouldAcceptUserWake(fConfig.lid, in.lid, in.tableClosed, in.screen, in.blanked, sleepMs, prevWake, now)) {
      return kIOReturnSuccess;
    }
    Actions out;
    if (in.blanked) {
      out.add(Kind::backlightBlank, 0u, "user wake");
      out.add(Kind::touchBlank, 0u, "user wake");
      out.add(Kind::displayPower, 1u, "user wake");
    }
    out.add(Kind::userActive, 0u, param1 ? static_cast<const char *>(param1) : "keyboard");
    clearWakeRetry();
    if (!gArgs.antiFlash && in.blanked) __atomic_store_n(&fBlanked, 0u, __ATOMIC_RELEASE);
    wakeLidPoll(false);
    __atomic_add_fetch(&fWakes, 1u, __ATOMIC_ACQ_REL);
    executeActions(out, in.blanked ? Screen::off : in.screen);
    refreshState();
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("sm8750-policy-power-key-edge")) {
    if (__atomic_load_n(&fStopped, __ATOMIC_ACQUIRE) != 0u) return kIOReturnUnsupported;
    const bool physicalDown = param1 != nullptr;
    const bool swallow = param2 != nullptr;
    const uint64_t tMs = nowMs();
    bool outDown = physicalDown;
    uint64_t holdUntilMs = 0ULL;
    IOLockLock(gStatusLock);
    if (gArgs.btnStretch) {
      outDown = fBtnStretch.update(physicalDown, swallow, tMs);
      holdUntilMs = fBtnStretch.needsReleaseTimer() ? fBtnStretch.holdUntilMs : 0ULL;
    } else {
      fBtnStretch.cancel();
    }
    IOLockUnlock(gStatusLock);
    if (param3) *static_cast<uint32_t *>(param3) = outDown ? 1u : 0u;
    if (param4) *static_cast<uint64_t *>(param4) = holdUntilMs;
    return kIOReturnSuccess;
  }
  if (functionName &&
      (functionName->isEqualTo("sm8750-policy-power-key") || functionName->isEqualTo("piano-policy-power-key"))) {
    if (__atomic_load_n(&fStopped, __ATOMIC_ACQUIRE) != 0u) return kIOReturnUnsupported;
    processPendingWake(false);
    (void)syncSleepFromKernel(false);
    Inputs in = gather();
    Actions out;
    const char *why = "";
    const uint32_t rawHeld = uint32_t(uintptr_t(param1));
    const uint32_t held = (gArgs.btnStretch && rawHeld < kPowerBtnStretchMs) ? kPowerBtnStretchMs : rawHeld;
    const uint64_t tMs = nowMs();
    const uint64_t sleepMs = __atomic_load_n(&fSleepAskedMs, __ATOMIC_ACQUIRE);
    const uint64_t wakeMs = __atomic_load_n(&fWakeAskedMs, __ATOMIC_ACQUIRE);
    if (shouldTreatPowerKeyAsScreenOff(in.screen, sleepMs, wakeMs, tMs)) {
      in.screen = Screen::off;
    }
    IOLockLock(gStatusLock);
    const Key k = fEngine.powerKey(in, held, out, &why, tMs);
    IOLockUnlock(gStatusLock);
    const uint32_t n = __atomic_add_fetch(&fKeys, 1u, __ATOMIC_ACQ_REL);

    if (k == Key::suppress) {
      __atomic_add_fetch(&fSuppressedKeys, 1u, __ATOMIC_ACQ_REL);
      note("power key (%u ms): suppressed (%s)", held, why);
      refreshState();
      return kIOReturnSuccess;
    }

    if (k == Key::passThrough) {
      if (logged(n)) {
        note("power key: short/long (%u ms), display %s -> %s (%s)", held, screenName(in.screen), keyName(k), why);
      }
      refreshState();
      return kIOReturnUnsupported;
    }

    if (k == Key::blankDisplay) {
      const IOReturn bl = callDriver("ErhaiBacklight", "ErhaiBacklightBlank", 1u, true);
      if (bl != kIOReturnSuccess) {
        note("power key (%u ms): ErhaiBacklightBlank(1) failed (%#x); falling back to macOS power key", held, bl);
        refreshState();
        return kIOReturnUnsupported;
      }
      clearWakeRetry();
      __atomic_store_n(&fBlanked, 1u, __ATOMIC_RELEASE);
      wakeLidPoll(false);
      __atomic_add_fetch(&fBlanks, 1u, __ATOMIC_ACQ_REL);
      const IOReturn tch = callDriver("MuyuTouchHID", "MuyuTouchBlank", 1u, false);
      applyDisplayPower(false);
      if (logged(n)) {
        note("power key (%u ms): blankDisplay (backlight=0, touch=%#x, display=off)", held, tch);
      }
      refreshState();
      return kIOReturnSuccess;
    }

    if (k == Key::unblankDisplay || k == Key::wakeDisplay) {
      clearWakeRetry();
      if (!gArgs.antiFlash) __atomic_store_n(&fBlanked, 0u, __ATOMIC_RELEASE);
      wakeLidPoll(false);
      __atomic_add_fetch(&fWakes, 1u, __ATOMIC_ACQ_REL);
      executeActions(out, in.screen);
      if (logged(n)) {
        note("power key (%u ms): %s (%s)", held, keyName(k), why);
      }
      refreshState();
      return kIOReturnSuccess;
    }

    if (k == Key::sleep) {
      clearWakeRetry();
      __atomic_add_fetch(&fSleeps, 1u, __ATOMIC_ACQ_REL);
      recordSleepAsked(tMs);
      if (IOPMrootDomain *root = getPMRootDomain()) root->receivePowerNotification(kIOPMSleepNow);
      if (logged(n)) {
        note("power key (%u ms): kIOPMSleepNow (%s)", held, why);
      }
      refreshState();
      return kIOReturnSuccess;
    }
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void Sm8750Policy::stop(IOService *provider)
{
  __atomic_store_n(&fStopped, 1u, __ATOMIC_RELEASE);
  // Synchronize with processPendingWake() so no thread_call_enter_delayed can
  // observe fStopped == 0 and re-arm fRefreshCall after thread_call_cancel_wait().
  if (fWakeLock) {
    IOLockLock(fWakeLock);
    fWakeRetry.clear();
    IOLockUnlock(fWakeLock);
  }
  if (gStatusLock) {
    IOLockLock(gStatusLock);
    gInstance = nullptr;
    IOLockUnlock(gStatusLock);
  }
  if (fLidLock) {
    IOLockLock(fLidLock);
    fLidStop = true;
    IOLockWakeup(fLidLock, &fLidStop, false);
    while (fLidRunning) IOLockSleep(fLidLock, &fLidRunning, THREAD_UNINT);
    IOLockUnlock(fLidLock);
  }
  OSSafeReleaseNULL(fTableMap);
  OSSafeReleaseNULL(fLidMap);
  fDisplay.stop();
  if (fSysctlRegistered) {
    sysctl_unregister_oid(&gOidStatusAlias);
    sysctl_unregister_oid(&gOidStatus);
    fSysctlRegistered = false;
  }
  if (fPowerMatch) {
    fPowerMatch->remove();
    fPowerMatch = nullptr;
  }
  if (fPowerInterest) {
    fPowerInterest->remove();
    fPowerInterest = nullptr;
  }
  if (fRootInterest) {
    fRootInterest->remove();
    fRootInterest = nullptr;
  }
  if (fPmJoined) {
    fPmJoined = false;
    PMstop();
  }
  if (fRefreshCall) {
    thread_call_cancel_wait(fRefreshCall);
  }
  if (gStatusLock) {
    IOLockLock(gStatusLock);
    fAntiFlash.cancel();
    IOLockUnlock(gStatusLock);
  }
  if (fAntiFlashCall) {
    thread_call_cancel_wait(fAntiFlashCall);
  }
  OSSafeReleaseNULL(fWakeDateHandle);
  OSSafeReleaseNULL(fPmSettingHandle);
  if (gStatusLock) IOLockLock(gStatusLock);
  IOService *ps = __atomic_exchange_n(&fPowerSource, nullptr, __ATOMIC_ACQ_REL);
  if (gStatusLock) IOLockUnlock(gStatusLock);
  OSSafeReleaseNULL(ps);
  IOService::stop(provider);
}

void Sm8750Policy::free()
{
  if (fLidLock) {
    IOLockFree(fLidLock);
    fLidLock = nullptr;
  }
  if (fAntiFlashCall) {
    thread_call_free(fAntiFlashCall);
    fAntiFlashCall = nullptr;
  }
  if (fRefreshCall) {
    thread_call_free(fRefreshCall);
    fRefreshCall = nullptr;
  }
  if (fWakeLock) {
    IOLockFree(fWakeLock);
    fWakeLock = nullptr;
  }
  if (gStatusLock) {
    IOLockFree(gStatusLock);
    gStatusLock = nullptr;
  }
  IOService::free();
}
