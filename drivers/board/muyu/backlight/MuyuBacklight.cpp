// SPDX-License-Identifier: BSD-2-Clause-Patent
// MuyuBacklight (IOClass "ErhaiBacklight"): dual KTZ8866 backlight controller driver for Xiaomi Pad 7 Pro (muyu, SM8635).
// Hardware facts (verified from live-fdt.dts and stock msm_drm.ko):
//   - Primary KTZ8866 on i2c-2@0x11 (qup0_se0, TLMM GPIO 52 SDA / 53 SCL, shared with wcd939x_i2c@0e)
//   - Secondary KTZ8866 on i2c-7@0x11 (qup1_se4, TLMM GPIO 176 SDA / 177 SCL)
//   - Only brightness registers 0x04/0x05 (11-bit code) and 0x08 (BL_EN bit 6 | sink mask) are written.
//   - TLMM pins are muxed open-drain strictly for the duration of an I2C burst and immediately restored.
//
// Boot arguments (default: erhai-backlight=2 active; set erhai-backlight=0 to disable, 1 for read-only survey):
//   erhai-backlight=0  disabled (probe returns nullptr)
//   erhai-backlight=1  read-only probe of both KTZ8866 devices (logs registers 0x01..0x0f, zero writes)
//   erhai-backlight=2  active backlight control (default; also enables NativeGopDisplay callout & Sm8750Policy blanking)
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <LogLine.h>
#include <MuyuConfig.h>
#include <Sm8750PowerContract.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <PianoSharedI2cLock.h>
#include "BacklightI2c.h"
#include "BacklightLogic.h"
#include "CabcLogic.h"
#include "MuyuBacklightBoard.h"

SYSCTL_DECL(_machdep);

namespace {

volatile uint32_t gBacklightCoalesce = 1u; // default 1 = coalesce + dedicated worker (muyu-backlight-coalesce=0 rollback)
struct sysctl_oid gCoalesceOid;
bool gCoalesceRegistered = false;
bool (*gEnsureWorkerFn)(void *) = nullptr;
void *gEnsureWorkerCtx = nullptr;

// Default-OFF CABC mode control (0=off, 1=ui, 2=still).
// Dispatched fail-closed over PianoDpu's "PianoDpuCabc" DSI DCS short-write channel (0x15 {0x55, mode} / 0x53 ctrl).
muyubacklight::cabc::State gCabcState{};
struct sysctl_oid gCabcOid;
bool gCabcRegistered = false;

IOReturn dispatchCabcDcs(muyubacklight::cabc::Mode mode, bool sendCtrl)
{
  OSDictionary *match = IOService::serviceMatching("PianoDpu");
  if (!match) return kIOReturnNoMemory;
  IOService *dpu = IOService::copyMatchingService(match);
  match->release();
  if (!dpu) return kIOReturnNotReady;
  const IOReturn r = dpu->callPlatformFunction("PianoDpuCabc", false,
                                               reinterpret_cast<void *>(uintptr_t(unsigned(mode))),
                                               reinterpret_cast<void *>(uintptr_t(sendCtrl ? 1u : 0u)),
                                               nullptr, nullptr);
  dpu->release();
  return r;
}

int cabcSysctl(struct sysctl_oid *oid, void *arg1, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  IOLock *lock = static_cast<IOLock *>(arg1);
  if (lock) IOLockLock(lock);
  int value = int(gCabcState.requested);
  if (lock) IOLockUnlock(lock);
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  muyubacklight::cabc::Mode next = muyubacklight::cabc::Mode::Off;
  if (!muyubacklight::cabc::parseMode(value, &next)) return EINVAL;
  bool changed = false;
  muyubacklight::cabc::Mode prevApplied = muyubacklight::cabc::Mode::Off;
  if (lock) IOLockLock(lock);
  prevApplied = gCabcState.applied;
  changed = gCabcState.request(next);
  if (lock) IOLockUnlock(lock);
  if (!changed) return 0;

  // Never write DCS 0x53 = 0x00 on CABC disable (clearing BCTRL/BL risks panel blackout on CSOT O81).
  const bool sendCtrl = (next != muyubacklight::cabc::Mode::Off) && (prevApplied == muyubacklight::cabc::Mode::Off);
  const auto cmd = muyubacklight::cabc::encodePowerSave(next);
  const IOReturn tx = dispatchCabcDcs(next, sendCtrl);
  const bool ok = (tx == kIOReturnSuccess);
  if (lock) IOLockLock(lock);
  gCabcState.markApplied(next, ok);
  if (ok && sendCtrl) {
    gCabcState.controlDisplay = muyubacklight::cabc::encodeControlDisplay(true, false, true).bytes[1];
  }
  if (lock) IOLockUnlock(lock);
  IOLog("MuyuBacklight: cabc mode=%s (%u) dcs=[0x%02x 0x%02x] ctrl=%u tx=0x%x\n",
        muyubacklight::cabc::modeName(next), unsigned(next), cmd.bytes[0], cmd.bytes[1],
        unsigned(sendCtrl), unsigned(tx));
  return ok ? 0 : (tx == kIOReturnBadArgument ? EINVAL : tx == kIOReturnNotReady ? ENXIO : EIO);
}

void registerCabcSysctl(IOLock *lock)
{
  if (gCabcRegistered) return;
  bzero(&gCabcOid, sizeof gCabcOid);
  gCabcOid.oid_parent = &sysctl__machdep_children;
  gCabcOid.oid_number = OID_AUTO;
  gCabcOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gCabcOid.oid_arg1 = lock;
  gCabcOid.oid_name = "muyu_backlight_cabc";
  gCabcOid.oid_handler = cabcSysctl;
  gCabcOid.oid_fmt = "I";
  gCabcOid.oid_descr = "MuyuBacklight CABC DCS 0x55 mode (0=off default, 1=ui, 2=still)";
  gCabcOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gCabcOid);
  gCabcRegistered = true;
}

void unregisterCabcSysctl()
{
  if (!gCabcRegistered) return;
  sysctl_unregister_oid(&gCabcOid);
  gCabcOid.oid_arg1 = nullptr;
  gCabcRegistered = false;
}

int coalesceSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  int value = int(__atomic_load_n(&gBacklightCoalesce, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  if (value == 1 && gEnsureWorkerFn && gEnsureWorkerCtx) {
    (void)gEnsureWorkerFn(gEnsureWorkerCtx);
  }
  __atomic_store_n(&gBacklightCoalesce, uint32_t(value), __ATOMIC_RELEASE);
  return 0;
}

void registerCoalesceSysctl()
{
  if (gCoalesceRegistered) return;
  bzero(&gCoalesceOid, sizeof gCoalesceOid);
  gCoalesceOid.oid_parent = &sysctl__machdep_children;
  gCoalesceOid.oid_number = OID_AUTO;
  gCoalesceOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gCoalesceOid.oid_name = "muyu_backlight_coalesce";
  gCoalesceOid.oid_handler = coalesceSysctl;
  gCoalesceOid.oid_fmt = "I";
  gCoalesceOid.oid_descr = "MuyuBacklight dedup + dedicated worker (0=legacy thread_call, 1=coalesce+worker default)";
  gCoalesceOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gCoalesceOid);
  gCoalesceRegistered = true;
}

void unregisterCoalesceSysctl()
{
  if (!gCoalesceRegistered) return;
  sysctl_unregister_oid(&gCoalesceOid);
  gEnsureWorkerFn = nullptr;
  gEnsureWorkerCtx = nullptr;
  gCoalesceRegistered = false;
}

using muyubacklight::BitI2c;
using muyubacklight::I2c;
using muyubacklight::kAddress;
using muyubacklight::kDefaultCode;
using muyubacklight::kLastLevel;
using muyubacklight::kMinLevel;
using muyubacklight::kPanel;
using muyubacklight::kPins;
using muyubacklight::kSinks;
using muyubacklight::kTlmm;

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("MuyuBacklight: ", fmt, ap);
  va_end(ap);
}

void delayUs(void *, unsigned us)
{
  uint64_t interval = 0;
  nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
  const uint64_t start = mach_absolute_time();
  while (mach_absolute_time() - start < interval) {
    __asm__ volatile("yield" ::: "memory");
  }
}

struct Pin {
  IOMemoryMap *map = nullptr;
  volatile uint32_t *regs = nullptr;
  uint32_t original = 0, output = 0, released = 0;
  bool owned = false;

  void write(unsigned word, uint32_t value)
  {
    regs[word] = value;
    __asm__ volatile("dsb sy" ::: "memory");
  }
  bool acquire(unsigned number)
  {
    IODeviceMemory *memory = IODeviceMemory::withRange(kTlmm + number * 0x1000ULL, 4096u);
    if (!memory) return false;
    map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    if (!map) return false;
    regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    original = regs[0];
    output = regs[1] & 2u;
    // Do not touch pins configured as eGPIO owned by another subsystem (bit 11 set, AP enable bit 12 clear).
    if ((original & (1u << 11)) && !(original & (1u << 12))) {
      OSSafeReleaseNULL(map);
      regs = nullptr;
      return false;
    }
    released = (original & ~0x23fu) | 3u;
    owned = true;
    return true;
  }
  void mux()
  {
    if (!owned) return;
    write(1u, 0u);
    write(0u, released);
  }
  void restore()
  {
    if (!owned) return;
    write(0u, released);
    write(1u, output);
    write(0u, original);
  }
  void line(bool high) { write(0u, high ? released : (released | (1u << 9))); }
  bool high() const { return (regs[1] & 1u) != 0u; }
  void close()
  {
    // Each burst already restored its pins under SharedI2cLock. Closing
    // an idle mapping must never replay old register values onto another owner.
    owned = false;
    OSSafeReleaseNULL(map);
    regs = nullptr;
  }
};

struct Lamp {
  Pin sda, scl;
  BitI2c bus;
  bool muxed = false;
  using State = muyubacklight::LampState;

  bool acquire(unsigned i)
  {
    if (!sda.acquire(kPins[i][0])) return false;
    if (!scl.acquire(kPins[i][1])) {
      sda.close();
      return false;
    }
    bus.configure({this,
                   [](void *ctx, bool high) { static_cast<Lamp *>(ctx)->sda.line(high); },
                   [](void *ctx, bool high) { static_cast<Lamp *>(ctx)->scl.line(high); },
                   [](void *ctx) { return static_cast<Lamp *>(ctx)->sda.high(); },
                   [](void *ctx) { return static_cast<Lamp *>(ctx)->scl.high(); },
                   delayUs},
                  5u, 2000u);
    return true;
  }
  void ensureMuxed()
  {
    if (muxed) return;
    sda.mux();
    scl.mux();
    muxed = true;
    delayUs(nullptr, 12u);
  }
  void finishBurst()
  {
    if (!muxed) return;
    sda.restore();
    scl.restore();
    muxed = false;
  }
  void close()
  {
    scl.close();
    sda.close();
  }
  struct MuxScope {
    Lamp &lamp;
    void enter() { lamp.ensureMuxed(); }
    void exit() { lamp.finishBurst(); }
  };
  bool recover()
  {
    return muyubacklight::withLockedMux<pianoaudio::SharedI2cLock>(
        MuxScope{*this}, [this] { return bus.recoverUnlocked(); });
  }
  bool write(uint8_t reg, uint8_t value)
  {
    const uint8_t tx[] = {reg, value};
    return muyubacklight::withLockedMux<pianoaudio::SharedI2cLock>(
        MuxScope{*this}, [this, &tx] { return bus.writeUnlocked(kAddress, tx, sizeof(tx)) == I2c::ok; });
  }
  bool read(uint8_t reg, uint8_t &value)
  {
    return muyubacklight::withLockedMux<pianoaudio::SharedI2cLock>(
        MuxScope{*this},
        [this, reg, &value] { return bus.writeReadUnlocked(kAddress, &reg, 1u, &value, 1u) == I2c::ok; });
  }
};

struct LampArrayIo {
  Lamp *lamps;

  void finishBurst()
  {
    lamps[0].finishBurst();
    lamps[1].finishBurst();
  }
  bool read(unsigned i, uint8_t reg, uint8_t &value) { return lamps[i].read(reg, value); }
  bool write(unsigned i, uint8_t reg, uint8_t value) { return lamps[i].write(reg, value); }
  void recover()
  {
    (void)lamps[0].recover();
    (void)lamps[1].recover();
  }
};

uint32_t milli(uint32_t fixed) { return uint32_t((uint64_t(fixed) * 1000ULL + 32768ULL) >> 16); }

class NativeProperties {
 public:
  explicit NativeProperties(IOService &service) : service_(service), fields_(OSDictionary::withCapacity(6)) {}
  ~NativeProperties() { OSSafeReleaseNULL(fields_); }

  bool range(const char *key, uint32_t min, uint32_t max, uint32_t value)
  {
    OSDictionary *r = OSDictionary::withCapacity(3);
    const bool ok = fields_ && r && put(r, "min", min) && put(r, "max", max) && put(r, "value", value) &&
                    fields_->setObject(key, r);
    OSSafeReleaseNULL(r);
    return ok;
  }
  bool number(const char *key, uint32_t value) { return put(fields_, key, value); }
  bool scalar(const char *key, uint32_t value) { return service_.setProperty(key, uint64_t(value), 32); }
  bool data(const char *key, const void *bytes, unsigned size)
  {
    OSData *d = OSData::withBytes(bytes, size);
    const bool ok = d && service_.setProperty(key, d);
    OSSafeReleaseNULL(d);
    return ok;
  }
  bool commit(const char *key) { return fields_ && service_.setProperty(key, fields_); }

 private:
  static bool put(OSDictionary *dict, const char *key, uint32_t value)
  {
    OSNumber *n = OSNumber::withNumber(uint64_t(value), 32);
    const bool ok = dict && n && dict->setObject(key, n);
    OSSafeReleaseNULL(n);
    return ok;
  }
  IOService &service_;
  OSDictionary *fields_;
};

}  // namespace

class ErhaiBacklight : public IOService {
  OSDeclareDefaultStructors(ErhaiBacklight)

  Lamp lamps[2];
  IOLock *stateLock = nullptr;
  IOLock *hwLock = nullptr;
  thread_call_t work = nullptr;
  bool workerRunning = false;
  bool workerStop = false;
  bool workerDone = false;
  bool pmJoined = false;
  uint32_t level = 0u;
  muyubacklight::PolicyState policy{};
  uint64_t failures = 0u;

  static void applyCall(thread_call_param_t self, thread_call_param_t);
  static void workerEntry(void *self, wait_result_t);
  static bool ensureWorkerThunk(void *self);
  bool ensureWorkerStarted();
  void workerLoop();
  void scheduleAsyncLocked();
  bool publish(unsigned code, bool calibration);
  bool recordReadback(const Lamp::State readback[2], bool ok, unsigned code, bool on, uint64_t seq);
  bool syncNow(Lamp::State readback[2], bool *okOut = nullptr, bool onlyIfPending = false);
  IOReturn requestDisplay(bool on, bool sync);
  IOReturn requestBlank(bool blank, bool sync);
  IOReturn requestNits(int64_t value);
  IOReturn requestStep(intptr_t delta);
  void runReadOnlySurvey();
  void shutdown();

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
  using IOService::callPlatformFunction;
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};

OSDefineMetaClassAndStructors(ErhaiBacklight, IOService)

IOService *ErhaiBacklight::probe(IOService *provider, SInt32 *score)
{
  MuyuConfig::Options opts;
  opts.adtPath = "/arm-io/backlight";
  opts.alias = "erhai-backlight";
  const uint32_t mode = MuyuConfig::get("muyu-backlight", 2u, opts);
  if (mode == 0u || !OSDynamicCast(IOPlatformExpertDevice, provider)) {
    return nullptr;
  }
  return IOService::probe(provider, score);
}

bool ErhaiBacklight::publish(unsigned code, bool calibration)
{
  const uint32_t lo = kPanel[kMinLevel].nits, hi = kPanel[kLastLevel].nits;
  const uint32_t nits = muyubacklight::nitsForCode(kPanel, kLastLevel + 1u, code);
  NativeProperties params(*this);
  if (!params.range("brightness", kPanel[kMinLevel].code, kPanel[kLastLevel].code, code) ||
      !params.range("BrightnessMilliNits", milli(lo), milli(hi), milli(nits)) ||
      !params.commit("IODisplayParameters")) {
    return false;
  }
  if (!calibration) return true;
  const uint32_t table[] = {lo, lo + (hi - lo) / 2u, hi};
  NativeProperties props(*this);
  return props.number("lMinProduct", table[0]) && props.number("lMidProduct", table[1]) &&
         props.number("lMaxProduct", table[2]) && props.number("lMinPanel", table[0]) &&
         props.number("lMidPanel", table[1]) && props.number("lMaxPanel", table[2]) &&
         props.commit("backlight-calibration-parameters") &&
         props.data("backlight-marketing-table", table, sizeof(table)) &&
         props.data("LmaxProduct", &table[2], sizeof(table[2])) &&
         props.scalar("LminProduct", (table[0] + 32768u) >> 16) &&
         props.scalar("LmidProduct", (table[1] + 32768u) >> 16) &&
         setProperty("backlight-control", true);
}

bool ErhaiBacklight::recordReadback(const Lamp::State readback[2], bool ok, unsigned code, bool on, uint64_t seq)
{
  for (unsigned i = 0u; i < 2u; ++i) {
    setProperty(i == 0u ? "erhai-primary-code" : "erhai-secondary-code", uint64_t(readback[i].code), 32);
    setProperty(i == 0u ? "erhai-primary-bl-en" : "erhai-secondary-bl-en", uint64_t(readback[i].blEn), 32);
  }
  const bool done = ok && publish(on ? code : 0u, false);
  if (!done) {
    IOLockLock(stateLock);
    const uint64_t errs = ++failures;
    IOLockUnlock(stateLock);
    setProperty("erhai-backlight-errors", errs, 64);
  }
  setProperty("erhai-backlight-applied", done);
  setProperty("erhai-backlight-request", seq, 64);
  return done;
}

bool ErhaiBacklight::syncNow(Lamp::State readback[2], bool *okOut, bool onlyIfPending)
{
  IOLockLock(hwLock);
  if (onlyIfPending) {
    IOLockLock(stateLock);
    const bool skip = workerStop || !policy.ready || policy.seq == policy.appliedSeq;
    IOLockUnlock(stateLock);
    if (skip) {
      IOLockUnlock(hwLock);
      if (okOut) *okOut = true;
      return true;
    }
  }
  LampArrayIo io{lamps};
  const bool ok = muyubacklight::syncLamps(
      io, kSinks,
      [this](bool &r, unsigned &c, bool &o, uint64_t &s) {
        IOLockLock(stateLock);
        r = policy.ready;
        c = policy.wantCode();
        o = policy.wantOn();
        s = policy.seq;
        IOLockUnlock(stateLock);
      },
      [this](uint64_t seq, bool appliedOk, unsigned code, bool on, const Lamp::State rb[2]) {
        const bool done = recordReadback(rb, appliedOk, code, on, seq);
        IOLockLock(stateLock);
        policy.appliedSeq = seq;
        policy.appliedOk = done;
        IOLockUnlock(stateLock);
      },
      readback);
  IOLockUnlock(hwLock);
  if (okOut) *okOut = ok;
  return ok;
}

void ErhaiBacklight::applyCall(thread_call_param_t arg, thread_call_param_t)
{
  auto *self = static_cast<ErhaiBacklight *>(arg);
  Lamp::State readback[2]{};
  (void)self->syncNow(readback);
}

void ErhaiBacklight::workerEntry(void *arg, wait_result_t)
{
  static_cast<ErhaiBacklight *>(arg)->workerLoop();
}

bool ErhaiBacklight::ensureWorkerThunk(void *self)
{
  return static_cast<ErhaiBacklight *>(self)->ensureWorkerStarted();
}

bool ErhaiBacklight::ensureWorkerStarted()
{
  IOLockLock(stateLock);
  if (workerRunning) {
    IOLockUnlock(stateLock);
    return true;
  }
  if (workerStop) {
    IOLockUnlock(stateLock);
    return false;
  }
  workerDone = false;
  workerRunning = true;
  IOLockUnlock(stateLock);

  thread_t worker = nullptr;
  if (kernel_thread_start(workerEntry, this, &worker) == KERN_SUCCESS) {
    thread_set_thread_name(worker, "MuyuBacklight");
    thread_deallocate(worker);
    return true;
  }
  note("warning: dedicated worker thread unavailable; falling back to thread_call");
  IOLockLock(stateLock);
  workerRunning = false;
  IOLockWakeup(stateLock, &workerDone, false);
  IOLockUnlock(stateLock);
  return false;
}

// Dedicated worker thread keeps bit-banged I2C busy-waits off the shared kernel thread-call pool.
void ErhaiBacklight::workerLoop()
{
  for (;;) {
    IOLockLock(stateLock);
    while (!workerStop && (!policy.ready || policy.seq == policy.appliedSeq)) {
      IOLockSleep(stateLock, &policy, THREAD_UNINT);
    }
    if (workerStop) {
      workerDone = true;
      IOLockWakeup(stateLock, &workerDone, false);
      IOLockUnlock(stateLock);
      return;
    }
    IOLockUnlock(stateLock);
    Lamp::State readback[2]{};
    (void)syncNow(readback, nullptr, true);
  }
}

void ErhaiBacklight::scheduleAsyncLocked()
{
  if (__atomic_load_n(&gBacklightCoalesce, __ATOMIC_ACQUIRE) && workerRunning) {
    IOLockWakeup(stateLock, &policy, true);
  } else if (work) {
    thread_call_enter(work);
  }
}

IOReturn ErhaiBacklight::requestDisplay(bool on, bool sync)
{
  IOLockLock(stateLock);
  if (!policy.ready) {
    IOLockUnlock(stateLock);
    return kIOReturnNotReady;
  }
  const bool coalesce = __atomic_load_n(&gBacklightCoalesce, __ATOMIC_ACQUIRE) != 0u;
  bool needsSync = true;
  if (coalesce) {
    needsSync = policy.updateRequest(muyubacklight::PolicyState::RequestKind::DisplayPower, on ? 1u : 0u, sync);
  } else {
    policy.displayPower = on;
    if (on) policy.policyBlank = false;
    ++policy.seq;
  }
  if (needsSync && !sync) scheduleAsyncLocked();
  IOLockUnlock(stateLock);
  if (!sync || !needsSync) return kIOReturnSuccess;
  Lamp::State readback[2]{};
  return syncNow(readback) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn ErhaiBacklight::requestBlank(bool blank, bool sync)
{
  IOLockLock(stateLock);
  if (!policy.ready) {
    IOLockUnlock(stateLock);
    return kIOReturnNotReady;
  }
  const bool coalesce = __atomic_load_n(&gBacklightCoalesce, __ATOMIC_ACQUIRE) != 0u;
  bool needsSync = true;
  if (coalesce) {
    needsSync = policy.updateRequest(muyubacklight::PolicyState::RequestKind::Blank, blank ? 1u : 0u, sync);
  } else {
    policy.policyBlank = blank;
    ++policy.seq;
  }
  if (needsSync && !sync) scheduleAsyncLocked();
  IOLockUnlock(stateLock);
  if (!sync || !needsSync) return kIOReturnSuccess;
  Lamp::State readback[2]{};
  return syncNow(readback) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn ErhaiBacklight::requestNits(int64_t value)
{
  IOLockLock(stateLock);
  if (!policy.ready) {
    IOLockUnlock(stateLock);
    return kIOReturnNotReady;
  }
  unsigned code = 0u;
  if (!muyubacklight::codeForNits(kPanel, kLastLevel + 1u, value, code)) {
    IOLockUnlock(stateLock);
    return kIOReturnBadArgument;
  }
  const bool coalesce = __atomic_load_n(&gBacklightCoalesce, __ATOMIC_ACQUIRE) != 0u;
  bool needsSync = true;
  if (coalesce) {
    needsSync = policy.updateRequest(muyubacklight::PolicyState::RequestKind::Target, code, false);
  } else {
    policy.target = code;
    ++policy.seq;
  }
  if (needsSync) scheduleAsyncLocked();
  IOLockUnlock(stateLock);
  return kIOReturnSuccess;
}

IOReturn ErhaiBacklight::requestStep(intptr_t delta)
{
  IOLockLock(stateLock);
  if (!policy.ready) {
    IOLockUnlock(stateLock);
    return kIOReturnNotReady;
  }
  const int d = delta > 16 ? 16 : delta < -16 ? -16 : int(delta);
  const unsigned nextCode = muyubacklight::stepTarget(kPanel, kLastLevel + 1u, policy.target, d);
  const bool coalesce = __atomic_load_n(&gBacklightCoalesce, __ATOMIC_ACQUIRE) != 0u;
  bool needsSync = true;
  if (coalesce) {
    const bool b = policy.updateRequest(muyubacklight::PolicyState::RequestKind::Blank, 0u, false);
    const bool t = policy.updateRequest(muyubacklight::PolicyState::RequestKind::Target, nextCode, false);
    needsSync = b || t;
  } else {
    policy.target = nextCode;
    policy.policyBlank = false;
    ++policy.seq;
  }
  if (needsSync) scheduleAsyncLocked();
  IOLockUnlock(stateLock);
  return kIOReturnSuccess;
}

IOReturn ErhaiBacklight::setPowerState(unsigned long powerStateOrdinal, IOService *)
{
  const bool wake = powerStateOrdinal != 0u;
  IOLockLock(stateLock);
  if (!policy.ready) {
    IOLockUnlock(stateLock);
    return kIOPMAckImplied;
  }
  policy.systemAwake = wake;
  ++policy.seq;
  const uint32_t sleepId = wake ? 0u : ++policy.sleepSeq;
  IOLockUnlock(stateLock);

  Lamp::State readback[2]{};
  bool ok = false;
  (void)syncNow(readback, &ok);
  if (!wake) {
    char line[160];
    muyubacklight::formatSleepLine(line, sizeof(line), sleepId, ok, readback);
    IOLog("%s\n", line);
    if (const char *why = muyubacklight::sleepCancelReason(ok, readback)) {
      const IOReturn cr = sm8750power::cancelSystemSleep("ErhaiBacklight", why);
      note("system sleep #%u: %s (cancelling sleep, rc=%#x)", sleepId, why, unsigned(cr));
    }
  }
  return kIOPMAckImplied;
}

IOReturn ErhaiBacklight::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
  if (level >= 2u && name) {
    if (name->isEqualTo("ErhaiBacklightNits")) {
      const intptr_t value = reinterpret_cast<intptr_t>(p1);
      if (value < INT32_MIN || value > INT32_MAX) return kIOReturnBadArgument;
      return requestNits(int32_t(value));
    }
    if (name->isEqualTo("ErhaiBacklightDisplay")) return requestDisplay(uintptr_t(p1) != 0u, p4 != nullptr);
    if (name->isEqualTo("ErhaiBacklightBlank")) return requestBlank(uintptr_t(p1) != 0u, p4 != nullptr);
    if (name->isEqualTo("ErhaiBacklightStep")) return requestStep(intptr_t(p1));
  }
  return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

void ErhaiBacklight::runReadOnlySurvey()
{
  static const uint8_t kRegs[] = {
    muyubacklight::kRegDevId, muyubacklight::kRegCfg1,   muyubacklight::kRegCfg2,   muyubacklight::kRegBrtLsb,
    muyubacklight::kRegBrtMsb, muyubacklight::kRegBlEn,  muyubacklight::kRegLcdBias1, muyubacklight::kRegFlags,
  };
  for (unsigned i = 0u; i < 2u; ++i) {
    Lamp::State st{};
    uint8_t vals[sizeof(kRegs)]{};
    bool ok = true;
    {
      LampArrayIo io{lamps};
      for (unsigned r = 0u; r < sizeof(kRegs); ++r) {
        if (!lamps[i].read(kRegs[r], vals[r])) {
          ok = false;
          break;
        }
      }
      if (ok) ok = muyubacklight::readLampState(io, i, st);
    }
    if (ok) {
      note("survey lamp %u (GPIO %u/%u addr 0x%02x): id=%02x cfg1=%02x cfg2=%02x "
           "bl_lsb=%02x bl_msb=%02x bl_en=%02x bias=%02x flags=%02x (code=%u on=%u)",
           i, kPins[i][0], kPins[i][1], kAddress, vals[0], vals[1], vals[2], vals[3], vals[4], vals[5], vals[6], vals[7],
           st.code, unsigned(st.on()));
      setProperty(i == 0u ? "erhai-primary-code" : "erhai-secondary-code", uint64_t(st.code), 32);
      setProperty(i == 0u ? "erhai-primary-bl-en" : "erhai-secondary-bl-en", uint64_t(st.blEn), 32);
    } else {
      note("survey lamp %u (GPIO %u/%u addr 0x%02x): I2C read failed", i, kPins[i][0], kPins[i][1], kAddress);
    }
  }
}

bool ErhaiBacklight::start(IOService *provider)
{
  MuyuConfig::Options opts;
  opts.adtPath = "/arm-io/backlight";
  opts.alias = "erhai-backlight";
  level = MuyuConfig::get("muyu-backlight", 2u, opts);
  if (level == 0u) return false;
  if (!IOService::start(provider)) return false;

  setProperty("erhai-backlight", level, 32);
  stateLock = IOLockAlloc();
  hwLock = IOLockAlloc();
  work = thread_call_allocate_with_options(applyCall, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
  if (!stateLock || !hwLock || !work || !lamps[0].acquire(0u) || !lamps[1].acquire(1u)) {
    note("FAILED: could not acquire TLMM GPIO pins (%u/%u, %u/%u) or locks",
         kPins[0][0], kPins[0][1], kPins[1][0], kPins[1][1]);
    shutdown();
    return false;
  }

  if (level == 1u) {
    runReadOnlySurvey();
    for (Lamp &lamp : lamps) lamp.close();
    setProperty("muyu-backlight-survey", true);
    registerService();
    return true;
  }

  Lamp::State s[2]{};
  bool probed = false;
  {
    LampArrayIo io{lamps};
    probed = muyubacklight::readLampState(io, 0u, s[0]) && muyubacklight::readLampState(io, 1u, s[1]);
    if (!probed) {
      (void)lamps[0].recover();
      (void)lamps[1].recover();
      probed = muyubacklight::readLampState(io, 0u, s[0]) && muyubacklight::readLampState(io, 1u, s[1]);
    }
  }
  if (!probed) {
    note("FAILED: initial KTZ8866 I2C readback failed");
    shutdown();
    return false;
  }

  policy.target = s[0].code ? s[0].code : kDefaultCode;
  policy.displayPower = s[0].on();
  policy.systemAwake = true;
  policy.policyBlank = false;

  Lamp::State rb[2]{};
  bool applied = false;
  {
    LampArrayIo io{lamps};
    applied = muyubacklight::applyLamps(io, policy.target, policy.displayPower, kSinks, rb);
  }
  if (!applied || !publish(policy.displayPower ? policy.target : 0u, true)) {
    note("FAILED: initial apply or property publish failed");
    shutdown();
    return false;
  }
  const bool initialApplied = recordReadback(rb, true, policy.target, policy.displayPower, 0u);
  IOLockLock(stateLock);
  policy.appliedSeq = 0u;
  policy.appliedOk = initialApplied;
  workerStop = false;
  workerDone = false;
  workerRunning = false;
  policy.ready = true;
  IOLockUnlock(stateLock);
  gEnsureWorkerFn = &ErhaiBacklight::ensureWorkerThunk;
  gEnsureWorkerCtx = this;
  {
    MuyuConfig::Options coalesceOpts;
    coalesceOpts.adtPath = "/arm-io/backlight";
    const uint32_t coalesceBoot = MuyuConfig::get("muyu-backlight-coalesce", 1u, coalesceOpts);
    __atomic_store_n(&gBacklightCoalesce, coalesceBoot != 0u ? 1u : 0u, __ATOMIC_RELEASE);
  }
  // Spawn the dedicated worker thread when coalescing mode is enabled (default 1; muyu-backlight-coalesce=0 rollback).
  if (__atomic_load_n(&gBacklightCoalesce, __ATOMIC_ACQUIRE) != 0u) {
    (void)ensureWorkerStarted();
  }
  registerCoalesceSysctl();
  {
    MuyuConfig::Options cabcOpts;
    cabcOpts.adtPath = "/arm-io/backlight";
    const uint32_t cabcBoot = MuyuConfig::get("muyu-backlight-cabc", 0u, cabcOpts);
    if (cabcBoot != 0u) {
      muyubacklight::cabc::Mode bootMode = muyubacklight::cabc::Mode::Off;
      if (muyubacklight::cabc::parseMode(int(cabcBoot), &bootMode)) {
        IOLockLock(stateLock);
        (void)gCabcState.request(bootMode);
        IOLockUnlock(stateLock);
        const IOReturn tx = dispatchCabcDcs(bootMode, true);
        IOLockLock(stateLock);
        gCabcState.markApplied(bootMode, tx == kIOReturnSuccess);
        IOLockUnlock(stateLock);
        const auto cmd = muyubacklight::cabc::encodePowerSave(bootMode);
        note("boot-arg muyu-backlight-cabc=%u (%s) dcs=[0x%02x 0x%02x] tx=0x%x",
             cabcBoot, muyubacklight::cabc::modeName(bootMode), cmd.bytes[0], cmd.bytes[1], unsigned(tx));
      } else {
        note("warning: ignoring unsupported muyu-backlight-cabc=%u (valid: 0=off, 1=ui, 2=still)", cabcBoot);
      }
    }
  }
  registerCabcSysctl(stateLock);

  static IOPMPowerState states[2] = {
    {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
  };
  PMinit();
  pmJoined = true;
  if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
  if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);

  registerService();
  note("dual KTZ8866 ready (GPIO %u/%u, %u/%u), inherited code %u (bl_en 0x%02x/0x%02x), display power %u",
       kPins[0][0], kPins[0][1], kPins[1][0], kPins[1][1],
       policy.target, rb[0].blEn, rb[1].blEn, unsigned(policy.displayPower));
  return true;
}

void ErhaiBacklight::shutdown()
{
  bool wasReady = false;
  if (stateLock) {
    IOLockLock(stateLock);
    wasReady = policy.ready;
    policy.systemAwake = false;
    ++policy.seq;
    IOLockUnlock(stateLock);
  }
  if (wasReady && hwLock) {
    Lamp::State rb[2]{};
    (void)syncNow(rb);
  }
  unregisterCabcSysctl();
  unregisterCoalesceSysctl();
  if (stateLock) {
    IOLockLock(stateLock);
    policy.ready = false;
    workerStop = true;
    IOLockWakeup(stateLock, &policy, false);
    while (workerRunning && !workerDone) {
      IOLockSleep(stateLock, &workerDone, THREAD_UNINT);
    }
    workerRunning = false;
    IOLockUnlock(stateLock);
  }
  if (work) {
    thread_call_cancel_wait(work);
    thread_call_free(work);
    work = nullptr;
  }
  if (pmJoined) {
    pmJoined = false;
    PMstop();
  }
  for (Lamp &lamp : lamps) lamp.close();
}

void ErhaiBacklight::stop(IOService *provider)
{
  shutdown();
  IOService::stop(provider);
}

void ErhaiBacklight::free()
{
  shutdown();
  if (stateLock) {
    IOLockFree(stateLock);
    stateLock = nullptr;
  }
  if (hwLock) {
    IOLockFree(hwLock);
    hwLock = nullptr;
  }
  IOService::free();
}
