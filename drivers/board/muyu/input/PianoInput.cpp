// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoInput: native physical button HID driver for Xiaomi Pad 7 Pro (muyu, SM8635 cliffs) on macOS 27.3.
// Reads PMK8550 PON (KPDPWR = power, RESIN = vol-) and PMXR2230@1 GPIO6 (vol+) via read-only SPMI observer
// channels under the shared Sm8750Spmi bus lock, and publishes a pure 3-key Consumer Control IOHIDDevice
// (Power 0x30, Volume Increment 0xE9, Volume Decrement 0xEA) matched by in-kernel IOHIDEventDriver.
//
// Boot arguments (default: piano-input=1 enabled; set piano-input=0 to disable):
//   piano-input=0        disable (inert, probe() returns nullptr)
//   piano-input=1        publish the buttons HID device and poll (default)
//   piano-input=2        the same, and log every debounced key edge and HID report
//   piano-input-mask=N   bitmask of keys reported to macOS (bit 0 power, bit 1 vol+, bit 2 vol-; default 7)
//   piano-input-idle=MS  poll period in ms while idle (default 100; 0/<=10: 10 ms always; capped at 200)
//   piano-input-dark=MS  poll period in ms while display is off (NativeGopDisplay piano-display-power; default 200, <= 200)
//   piano-input-irq=0/1  attach SPMI periph_irq (default 0 opt-in until live SM8635 QPNPINT/PIC unmask + PDC INTID 513 coexistence is verified)
//   piano-input-irq-intid=N  SPMI periph_irq GIC INTID (default 513 on SM8635 cliffs; 778 on SM8750)
//   piano-wake-log=S     periodic wakeup summary period in seconds (default 60, 0 disables)
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <PianoPerfInput.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/hid/IOHIDDevice.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/hidevent/IOHIDEventService.h>
#pragma clang diagnostic pop
#include <LogLine.h>
#include <MuyuConfig.h>
#include <Sm8750DisplayFollow.h>
#include <Sm8750PowerContract.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include "Buttons.h"
#include "HidReports.h"
#include "PowerKey.h"
#include "SpmiObserver.h"

using namespace pianoinput;

extern "C" {
volatile int32_t piano_input_stage = 0;
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
}

namespace {

struct Args {
  uint32_t level;
  uint32_t mask;
  uint32_t idle;
  uint32_t dark;
  uint32_t irq;
  uint32_t irqIntid;
};
Args gArgs;
sm8750display::Follow gDisplay;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  MuyuConfig::Options opts;
  opts.adtPath = "/arm-io/input";
  return MuyuConfig::get(name, fallback, opts);
}

void readArgs()
{
  gArgs.level = bootArg("piano-input", 1u);
  gArgs.mask = bootArg("piano-input-mask", kKeysAll) & kKeysAll;
  gArgs.idle = PollPlan::clampIdle(bootArg("piano-input-idle", kIdlePollMs));
  gArgs.dark = clampDark(bootArg("piano-input-dark", kDefaultDarkPollMs));
  gArgs.irq = bootArg("piano-input-irq", 0u);
  gArgs.irqIntid = bootArg("piano-input-irq-intid", kSpmiPeriphIntidSm8635);
}

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }

struct Region {
  IOMemoryMap *map = nullptr;
  uintptr_t va = 0;
};

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfffu) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("PianoInput: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  piano_input_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ULL;
}

Region gCore, gCnfg, gObsv, gIntr, gPonChnl, gGpioChnl;

uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
void ioWr(void *, Window w, uint32_t offset, uint32_t value) { wr32(windowBase(w) + offset, value); }
void ioDelay(void *, unsigned us) { IODelay(us); }
const Io gIo = {nullptr, ioRd, ioWr, ioDelay};

const char *resultName(ReadResult r) { return r == ReadResult::ok ? "ok" : r == ReadResult::error ? "error" : "timeout"; }

}  // namespace

class PianoHIDDevice : public IOHIDDevice {
  OSDeclareDefaultStructors(PianoHIDDevice)

 public:
  Kind fKind = Kind::buttons;

  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  OSString *newTransportString() const override { return OSString::withCString("SPMI"); }
  OSString *newManufacturerString() const override { return OSString::withCString("UniXNU"); }
  OSString *newProductString() const override { return OSString::withCString(deviceInfo(fKind).product); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(deviceInfo(fKind).productId, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x50490000u | unsigned(fKind), 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(deviceInfo(fKind).usagePage, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(deviceInfo(fKind).usage, 32); }
};

OSDefineMetaClassAndStructors(PianoHIDDevice, IOHIDDevice)

IOReturn PianoHIDDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  const DeviceInfo &info = deviceInfo(fKind);
  *descriptor = IOBufferMemoryDescriptor::withBytes(info.descriptor, info.descriptorBytes, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

// The USB nub delivers controller interrupts, including storage traffic.
// Observe only Generic Desktop / Keyboard event services in a separate
// matching category. No report bytes, usage codes or key values are read.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
class MuyuKeyboardActivity : public IOService {
  OSDeclareDefaultStructors(MuyuKeyboardActivity)
  pianoperf::InputNotifier fInput;
  IOHIDEventService *fKeyboard = nullptr;

  static void activity(OSObject *, OSObject *, void *context, OSObject *, IOOptionBits)
  {
    static_cast<MuyuKeyboardActivity *>(context)->fInput.notify(pianoperf::kKeyboard);
  }

 public:
  bool start(IOService *provider) override
  {
    auto *keyboard = OSDynamicCast(IOHIDEventService, provider);
    if (!keyboard || !IOService::start(provider)) return false;
    if (!fInput.prepare() || !keyboard->open(this, 0, this, activity)) {
      fInput.finish();
      IOService::stop(provider);
      return false;
    }
    fKeyboard = keyboard;
    return true;
  }

  void stop(IOService *provider) override
  {
    if (fKeyboard) fKeyboard->close(this);
    fKeyboard = nullptr;
    fInput.finish();
    IOService::stop(provider);
  }
};
#pragma clang diagnostic pop

OSDefineMetaClassAndStructors(MuyuKeyboardActivity, IOService)

// Observe USB/BT mouse, pointer, and trackpad HID event services in separate
// matching categories so input wakes both MuyuThermal and MuyuGpu DCVS.
// No report bytes, coordinates, or button values are read.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
class MuyuPointerActivity : public IOService {
  OSDeclareDefaultStructors(MuyuPointerActivity)
  pianoperf::InputNotifier fInput;
  IOHIDEventService *fPointer = nullptr;

  static void activity(OSObject *, OSObject *, void *context, OSObject *, IOOptionBits)
  {
    static_cast<MuyuPointerActivity *>(context)->fInput.notify(pianoperf::kPointer);
  }

 public:
  bool start(IOService *provider) override
  {
    auto *pointer = OSDynamicCast(IOHIDEventService, provider);
    if (!pointer || !IOService::start(provider)) return false;
    if (!fInput.prepare() || !pointer->open(this, 0, this, activity)) {
      fInput.finish();
      IOService::stop(provider);
      return false;
    }
    fPointer = pointer;
    return true;
  }

  void stop(IOService *provider) override
  {
    if (fPointer) fPointer->close(this);
    fPointer = nullptr;
    fInput.finish();
    IOService::stop(provider);
  }
};
#pragma clang diagnostic pop

OSDefineMetaClassAndStructors(MuyuPointerActivity, IOService)

class PianoInput : public IOService {
  OSDeclareDefaultStructors(PianoInput)

  PianoHIDDevice *fButtons = nullptr;
  IOBufferMemoryDescriptor *fReportBuf = nullptr;
  IONotifier *fPublished = nullptr;
  int fPonApid = -1, fGpioApid = -1;
  uint32_t fPonOwner = 0xffu, fGpioOwner = 0xffu, fArbiterWords = 0u;
  pianoirq::SpiLine fIrqLine{};
  pianoirq::Waiter fIrqWait{};
  volatile uint32_t fIrqFallback = 0u;
  volatile uint32_t fIrqSourcesArmed = 0u;
  volatile uint64_t fIrqCount = 0u;
  Debounce fFilter;
  uint8_t fDown = 0, fSent = 0, fPon = 0, fGpio = 0xffu;
  uint64_t fSamples = 0, fStartMs = 0;
  uint32_t fReadErrors = 0, fEdges = 0, fReports = 0, fSendErrors = 0;
  PowerKey fPower;
  pianoperf::InputNotifier fPerf;
  IOService *fPolicy = nullptr;
  bool fPolicyActive = false;
  uint32_t fPolicyTaken = 0, fPolicyPassed = 0;
  IOLock *fLock = nullptr;
  bool fRunning = false, fStopping = false, fSleepWanted = false, fParked = false;
  uint32_t fSleeps = 0;

  bool probeKeys();
  bool refreshIrqSourcesArmed();
  void setupSpmiIrq();
  bool irqLive() const {
    return fIrqLine.live() && __atomic_load_n(&fIrqFallback, __ATOMIC_ACQUIRE) == 0u &&
           __atomic_load_n(&fIrqSourcesArmed, __ATOMIC_ACQUIRE) != 0u;
  }
  bool publishButtons();
  void poll();
  void send(uint8_t keys);
  IOService *policy();
  void askPolicy(uint32_t heldMs, uint8_t report);
  bool park();
  void describe(uint64_t seconds);
  static void spmiIrqHandler(void *context);
  static void pollThread(void *self, wait_result_t);
  static bool eventServicePublished(void *target, void *refCon, IOService *service, IONotifier *notifier);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(PianoInput, IOService)

IOService *PianoInput::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

static void unmapKeys()
{
  gCore.va = gCnfg.va = gObsv.va = gIntr.va = gPonChnl.va = gGpioChnl.va = 0;
  OSSafeReleaseNULL(gGpioChnl.map);
  OSSafeReleaseNULL(gPonChnl.map);
  OSSafeReleaseNULL(gIntr.map);
  OSSafeReleaseNULL(gObsv.map);
  OSSafeReleaseNULL(gCnfg.map);
  OSSafeReleaseNULL(gCore.map);
}

bool PianoInput::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: piano-input=%u mask %#x: power, vol-, vol+ over SPMI, "
       "polled every %u ms (%u ms while idle%s), debounce %u ms, read only",
       gArgs.level, gArgs.mask, kPollMs, gArgs.idle, gArgs.idle > kPollMs ? "" : ": not adaptive", kDebounceMs);
  setProperty("piano-input", gArgs.level, 32);
  if (!probeKeys() || !publishButtons()) {
    unmapKeys();
    OSSafeReleaseNULL(fReportBuf);
    setProperty("piano-input-stage", uint64_t(uint32_t(piano_input_stage)), 32);
    IOService::stop(provider);
    return false;
  }
  setupSpmiIrq();
  if (gArgs.dark > gArgs.idle && gDisplay.start(nullptr, nullptr))
    note("piano-input-dark=%u: every %u ms while idle with the display off (NativeGopDisplay's messages)", gArgs.dark, gArgs.dark);
  stage(5, "poll thread");
  fPerf.prepare();
  fStartMs = nowMs();
  fLock = IOLockAlloc();
  thread_t thread = nullptr;
  if (fLock) fRunning = true;
  if (!fLock || kernel_thread_start(pollThread, this, &thread) != KERN_SUCCESS) {
    fRunning = false;
    fPerf.finish();
    gDisplay.stop();
    unmapKeys();
    if (fPublished) {
      fPublished->remove();
      fPublished = nullptr;
    }
    if (fButtons) {
      fButtons->terminate();
      OSSafeReleaseNULL(fButtons);
    }
    OSSafeReleaseNULL(fReportBuf);
    if (fLock) {
      IOLockFree(fLock);
      fLock = nullptr;
    }
    stage(-5, "poll thread: kernel_thread_start");
    setProperty("piano-input-stage", uint64_t(uint32_t(piano_input_stage)), 32);
    IOService::stop(provider);
    return false;
  }
  thread_deallocate(thread);
  registerService();
  stage(6, "running: the keys go to macOS as consumer usages Power 0x30, Volume Increment 0xE9, Volume Decrement 0xEA");
  setProperty("piano-input-stage", uint64_t(uint32_t(piano_input_stage)), 32);
  note("power key: %s; system sleep: the poll thread parks while suspended (power tree joined: %#x)",
       gArgs.mask & kKeyPower ? "pass-through when acting Sm8750Policy absent (else held up to 600 ms)"
                              : "masked (piano-input-mask): neither macOS nor Sm8750Policy gets it",
       sm8750power::join(this));
  return true;
}

bool PianoInput::probeKeys()
{
  char stageMsg[160];
  snprintf(stageMsg, sizeof(stageMsg), "map the SPMI arbiter (core %#llx, cnfg %#llx, obsv %#llx)",
           (unsigned long long)kSpmiCore, (unsigned long long)kSpmiCnfg, (unsigned long long)kSpmiObsv);
  stage(1, stageMsg);
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    stage(-1, "cannot map the SPMI arbiter");
    return false;
  }
  snprintf(stageMsg, sizeof(stageMsg), "SPMI arbiter v7 and APIDs (PON PPID %#05x, GPIO PPID %#05x)",
           kPonPpid, kVolUpGpioPpid);
  stage(2, stageMsg);
  const Arbiter arbiter = spmiArbiter(gIo);
  note("SPMI arbiter version %08x, %u peripherals%s", arbiter.version, arbiter.count, arbiter.v7 ? "" : ": not the v7 layout");
  if (!arbiter.v7) {
    stage(-2, "not an SPMI arbiter v7: nothing read");
    return false;
  }
  const Apid pon = spmiFindApid(gIo, arbiter, kPonPpid);
  const Apid gpio = kNeedsGpio ? spmiFindApid(gIo, arbiter, kVolUpGpioPpid) : Apid{0, 0};
  note("PMK8550 PON (SID %u %#06x) APID %d owner EE %u; PMXR2230 GPIO6 (SID %u %#06x) APID %d owner EE %u",
       kPonPpid >> 8, (kPonPpid & 0xffu) << 8, pon.apid, pon.owner,
       kVolUpGpioPpid >> 8, (kVolUpGpioPpid & 0xffu) << 8, gpio.apid, gpio.owner);
  if (pon.apid < 0 || (kNeedsGpio && gpio.apid < 0)) {
    stage(-2, "a key peripheral is not in the APID map");
    return false;
  }
  fPonApid = pon.apid;
  fPonOwner = pon.owner;
  fGpioApid = kNeedsGpio ? gpio.apid : -1;
  fGpioOwner = kNeedsGpio ? gpio.owner : 0u;
  fArbiterWords = (arbiter.count + 31u) / 32u;
  if (fArbiterWords > kSpmiMaxOwnerWords) fArbiterWords = kSpmiMaxOwnerWords;

  stage(3, "raw key registers, read once");
  struct Raw {
    const char *what;
    int apid;
    uint8_t reg, value;
    ReadResult result;
    uint32_t status;
  } raw[] = {
    {"PON type", fPonApid, kRegType, 0, ReadResult::timeout, 0},
    {"PON subtype", fPonApid, kRegSubtype, 0, ReadResult::timeout, 0},
    {"PON rt", fPonApid, kRegRtStatus, 0, ReadResult::timeout, 0},
    {"GPIO6 type", fGpioApid, kRegType, 0, ReadResult::timeout, 0},
    {"GPIO6 subtype", fGpioApid, kRegSubtype, 0, ReadResult::timeout, 0},
    {"GPIO6 rt", fGpioApid, kRegRtStatus, 0, ReadResult::timeout, 0},
    {"GPIO6 mode", fGpioApid, kRegGpioMode, 0, ReadResult::timeout, 0},
    {"GPIO6 enable", fGpioApid, kRegGpioEnable, 0, ReadResult::timeout, 0},
  };
  const unsigned rawCount = kNeedsGpio ? 8u : 3u;
  char line[300];
  size_t used = 0;
  line[0] = 0;
  for (unsigned i = 0; i < rawCount; ++i) {
    Raw &r = raw[i];
    r.result = spmiRead8(gIo, r.apid, r.reg, &r.value, &r.status);
    if (used < sizeof(line)) {
      if (r.result == ReadResult::ok)
        used += size_t(snprintf(line + used, sizeof(line) - used, "%s%s [%02x] %02x", used ? ", " : "", r.what, r.reg, r.value));
      else
        used += size_t(snprintf(line + used, sizeof(line) - used, "%s%s [%02x] %s (status %08x)", used ? ", " : "", r.what, r.reg,
                                resultName(r.result), r.status));
    }
  }
  note("raw: %s", line);

  const struct {
    const char *name;
    int apid;
  } peripherals[] = {{"PON", fPonApid}, {"GPIO6", fGpioApid}};
  const unsigned periphCount = kNeedsGpio ? 2u : 1u;
  for (unsigned p = 0; p < periphCount; ++p) {
    static const uint8_t kIrqRegs[] = {kRegIntSetType, kRegIntPolarityHigh, kRegIntPolarityLow, kRegIntEnable, kRegIntLatched,
                                       kRegIntPending};
    static const char *const kIrqNames[] = {"type", "pol-high", "pol-low", "enabled", "latched", "pending"};
    used = 0;
    line[0] = 0;
    for (unsigned i = 0; i < sizeof(kIrqRegs); ++i) {
      uint8_t value = 0;
      uint32_t status = 0;
      const ReadResult result = spmiRead8(gIo, peripherals[p].apid, kIrqRegs[i], &value, &status);
      if (used < sizeof(line)) {
        const char *sep = used ? ", " : "";
        used += size_t(result == ReadResult::ok
                           ? snprintf(line + used, sizeof(line) - used, "%s%s [%02x] %02x", sep, kIrqNames[i], kIrqRegs[i],
                                      value)
                           : snprintf(line + used, sizeof(line) - used, "%s%s [%02x] %s", sep, kIrqNames[i], kIrqRegs[i],
                                      resultName(result)));
      }
    }
    note("irq registers %s: %s", peripherals[p].name, line);
  }
  if (raw[2].result != ReadResult::ok || (kNeedsGpio && raw[5].result != ReadResult::ok)) {
    stage(-3, "the key status registers cannot be read");
    return false;
  }
  fPon = raw[2].value;
  fGpio = kNeedsGpio ? raw[5].value : 0xffu;
  const uint8_t keys = decodeKeys(fPon, fGpio);
  note("keys now: power %s, vol- %s, vol+ %s (PON [10] %02x, GPIO6 [10] %02x)%s",
       keys & kKeyPower ? "DOWN" : "up", keys & kKeyVolumeDown ? "DOWN" : "up", keys & kKeyVolumeUp ? "DOWN" : "up", fPon, fGpio,
       keys ? "; a key down now is reported only after it has been up once" : "");
  return true;
}

void PianoInput::spmiIrqHandler(void *context)
{
  auto *self = static_cast<PianoInput *>(context);
  uint32_t words[kSpmiMaxOwnerWords] = {};
  const uint32_t n = self->fArbiterWords;
  for (uint32_t w = 0u; w < n; ++w) {
    words[w] = gIntr.va ? rd32(gIntr.va + 4u * w) : 0u;
  }
  const SpmiIrqMatch match = spmiClassifyOwnerStatus(words, n, self->fPonApid, self->fGpioApid);
  if (match.foreign) {
    // Foreign SPMI APID asserted on the shared level-high line: disable immediately and fall back to polling.
    self->fIrqLine.disable();
    __atomic_store_n(&self->fIrqFallback, 1u, __ATOMIC_RELEASE);
    self->fIrqWait.kick();
    return;
  }
  if (match.pon && gPonChnl.va) {
    const uint32_t sts = rd32(gPonChnl.va + kSpmiPicIrqStatus);
    if (sts) wr32(gPonChnl.va + kSpmiPicIrqClear, sts);
    __asm__ volatile("dsb sy" ::: "memory");
  }
  if (match.gpio && gGpioChnl.va) {
    const uint32_t sts = rd32(gGpioChnl.va + kSpmiPicIrqStatus);
    if (sts) wr32(gGpioChnl.va + kSpmiPicIrqClear, sts);
    __asm__ volatile("dsb sy" ::: "memory");
  }
  if (match.pon || match.gpio) {
    __atomic_fetch_add(&self->fIrqCount, 1u, __ATOMIC_RELAXED);
    self->fIrqWait.kick();
    return;
  }
  if (self->fIrqLine.stray()) {
    __atomic_store_n(&self->fIrqFallback, 1u, __ATOMIC_RELEASE);
    self->fIrqWait.kick();
  }
}

bool PianoInput::refreshIrqSourcesArmed()
{
  if (!gPonChnl.va || (kNeedsGpio && !gGpioChnl.va)) {
    __atomic_store_n(&fIrqSourcesArmed, 0u, __ATOMIC_RELEASE);
    return false;
  }
  const uint32_t ponAcc = rd32(gPonChnl.va + kSpmiPicAccEnable);
  uint8_t ponEn = 0u;
  const bool ponOk = spmiRead8(gIo, fPonApid, kRegIntEnable, &ponEn) == ReadResult::ok;
  uint32_t gpioAcc = 0u;
  uint8_t gpioEn = 0u;
  bool gpioOk = !kNeedsGpio;
  if (kNeedsGpio) {
    gpioAcc = rd32(gGpioChnl.va + kSpmiPicAccEnable);
    gpioOk = spmiRead8(gIo, fGpioApid, kRegIntEnable, &gpioEn) == ReadResult::ok;
  }
  const uint8_t ponMaskBits = uint8_t(kPonPowerBit | kPonVolUpBit | kPonVolDownBit);
  const uint8_t gpioMaskBits = uint8_t(kGpioVolUpBit | kGpioVolDownBit);
  const bool armed = ponOk && gpioOk &&
                     spmiIrqSourcesArmed(ponAcc, ponEn, ponMaskBits, kNeedsGpio, gpioAcc, gpioEn, gpioMaskBits);
  __atomic_store_n(&fIrqSourcesArmed, armed ? 1u : 0u, __ATOMIC_RELEASE);
  return armed;
}

void PianoInput::setupSpmiIrq()
{
  if (!gArgs.irq || !gArgs.irqIntid) {
    note("spmi-irq: disabled (piano-input-irq=0), using adaptive poll");
    return;
  }
  if (fPonOwner != 0u || (kNeedsGpio && fGpioOwner != 0u)) {
    note("spmi-irq: non-EE0 owner (PON EE%u, GPIO6 EE%u), falling back to adaptive poll", fPonOwner, fGpioOwner);
    return;
  }
  if (!mapRegion(gIntr, kSpmiIntrPa, kSpmiIntrBytes) ||
      !mapRegion(gPonChnl, kSpmiChnlsPa + uint64_t(fPonApid) * kSpmiChnlStride, kSpmiChnlStride) ||
      (kNeedsGpio && !mapRegion(gGpioChnl, kSpmiChnlsPa + uint64_t(fGpioApid) * kSpmiChnlStride, kSpmiChnlStride))) {
    note("spmi-irq: failed to map SPMI PIC intr/chnls, falling back to adaptive poll");
    return;
  }
  // Never stretch polling to 1-2 s or unmask INTID 513 unless PIC ACC_ENABLE and QPNPINT EN_SET
  // actually arm all active button sources (avoids missing short presses while awake).
  if (!refreshIrqSourcesArmed()) {
    note("spmi-irq: PIC ACC_ENABLE or QPNPINT EN_SET not armed for PON/GPIO6, falling back to adaptive poll");
    return;
  }
  // Refuse attaching level-high SPMI line if a foreign APID is already asserted.
  uint32_t words[kSpmiMaxOwnerWords] = {};
  for (uint32_t w = 0u; w < fArbiterWords; ++w) words[w] = rd32(gIntr.va + 4u * w);
  if (spmiClassifyOwnerStatus(words, fArbiterWords, fPonApid, fGpioApid).foreign) {
    __atomic_store_n(&fIrqSourcesArmed, 0u, __ATOMIC_RELEASE);
    note("spmi-irq: foreign SPMI APID already pending on INTID %u, falling back to adaptive poll", gArgs.irqIntid);
    return;
  }
  const IOReturn rc = fIrqLine.attach(gArgs.irqIntid, false, spmiIrqHandler, this);
  if (rc != kIOReturnSuccess) {
    __atomic_store_n(&fIrqSourcesArmed, 0u, __ATOMIC_RELEASE);
    note("spmi-irq: INTID %u unavailable (%#x; e.g. owned by kernel PDC), falling back to adaptive poll",
         gArgs.irqIntid, rc);
    return;
  }
  note("spmi-irq: attached INTID %u (PON APID %d, GPIO6 APID %d, watchdog %u/%u ms)",
       gArgs.irqIntid, fPonApid, fGpioApid, kIrqIdleWatchdogMs, kIrqDarkWatchdogMs);
}

bool PianoInput::publishButtons()
{
  stage(4, "HID device: Consumer Control (Power 0x30, Volume Increment 0xE9, Volume Decrement 0xEA)");
  PianoHIDDevice *hid = OSTypeAlloc(PianoHIDDevice);
  if (hid) hid->fKind = Kind::buttons;
  if (!hid || !hid->init(nullptr)) {
    OSSafeReleaseNULL(hid);
    stage(-4, "HID device: init");
    return false;
  }
  hid->setProperty(kIOHIDBuiltInKey, true);
  if (!hid->attach(this)) {
    OSSafeReleaseNULL(hid);
    stage(-4, "HID device: attach");
    return false;
  }
  if (!hid->start(this)) {
    hid->detach(this);
    OSSafeReleaseNULL(hid);
    stage(-4, "HID device: IOHIDDevice::start");
    return false;
  }
  fReportBuf = IOBufferMemoryDescriptor::withCapacity(kButtonsReportBytes, kIODirectionNone);
  if (!fReportBuf) {
    hid->terminate();
    OSSafeReleaseNULL(hid);
    stage(-4, "HID device: report buffer");
    return false;
  }
  fButtons = hid;
  const DeviceInfo &btnInfo = deviceInfo(Kind::buttons);
  note("HID device %s: vendor %#x product %#x, usage %#x/%#x, %u-byte descriptor, registry ID %#llx", btnInfo.product,
       kVendorId, kProductButtons, btnInfo.usagePage, btnInfo.usage, btnInfo.descriptorBytes, hid->getRegistryEntryID());
  if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
    fPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, eventServicePublished, this, nullptr);
    matching->release();
  }
  return true;
}

bool PianoInput::eventServicePublished(void *, void *, IOService *service, IONotifier *)
{
  for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider())
    if (OSDynamicCast(PianoHIDDevice, provider)) {
      IOService *interface = service->getProvider();
      note("event service %s published on %s of %s: macOS has the keys", service->getMetaClass()->getClassName(),
           interface ? interface->getMetaClass()->getClassName() : "-",
           deviceInfo(static_cast<PianoHIDDevice *>(provider)->fKind).product);
      break;
    }
  return true;
}

void PianoInput::pollThread(void *self, wait_result_t)
{
  PianoInput *input = static_cast<PianoInput *>(self);
  note("poll thread running (APIDs %d and %d)", input->fPonApid, input->fGpioApid);
  uint64_t nextDescribe = 15000ULL;
  PollPlan plan(gArgs.idle);
  pianoirq::WakeStats wakes = pianoirq::wakeStats(pianoirq::wakeLogMs());
  uint32_t fastWakes = 0;
  for (;;) {
    const bool parked = input->park();
    IOLockLock(input->fLock);
    if (input->fStopping) {
      IOLockUnlock(input->fLock);
      break;
    }
    IOLockUnlock(input->fLock);
    if (parked) {
      input->fFilter = Debounce();
      input->fPower.reset();
      plan = PollPlan(gArgs.idle);
      note("wake %u: polling again; the keys are read afresh (a key down now is reported only after it has been up once)",
           input->fSleeps);
    }
    input->poll();
    const uint64_t now = nowMs(), elapsed = now - input->fStartMs;
    if (elapsed >= nextDescribe) {
      input->describe(elapsed / 1000ULL);
      nextDescribe = nextDescribe < 60000ULL ? 60000ULL : nextDescribe + 300000ULL;
    }
    const bool dark = gArgs.dark > gArgs.idle && gDisplay.dark();
    const uint32_t fallbackPeriod = darkPeriod(plan.next(input->fFilter, now), dark, gArgs.dark);
    const bool useIrq = input->irqLive();
    const uint32_t period = irqWatchdogPeriodMs(useIrq, input->fFilter.busy(), dark, fallbackPeriod);
    pianoirq::WakeStats::Window w;
    if (wakes.due(now, &w)) {
      note("idle: %u wakeups in %u s, irq %u (mode=%s: %u at %u ms while a key was busy, %u at %u ms idle)", w.wakeups,
           w.seconds, w.irqs, useIrq ? "spmi-irq" : "poll", fastWakes, kPollMs, w.wakeups - fastWakes,
           useIrq ? kIrqIdleWatchdogMs : gArgs.idle);
      fastWakes = 0;
    }
    if (period == kPollMs) ++fastWakes;
    if (useIrq) {
      const uint32_t seen = input->fIrqWait.now();
      bool quitOrSleep = false;
      IOLockLock(input->fLock);
      quitOrSleep = input->fStopping || input->fSleepWanted;
      IOLockUnlock(input->fLock);
      if (!quitOrSleep) {
        const bool wokeByIrq = input->fIrqWait.wait(seen, period);
        wakes.count(wokeByIrq ? pianoirq::Woke::irq : pianoirq::Woke::timeout);
      }
    } else {
      uint64_t deadline = 0;
      clock_interval_to_deadline(period, kMillisecondScale, &deadline);
      IOLockLock(input->fLock);
      if (!input->fStopping && !input->fSleepWanted)
        IOLockSleepDeadline(input->fLock, &input->fStopping, deadline, THREAD_UNINT);
      IOLockUnlock(input->fLock);
      wakes.count(pianoirq::Woke::timeout);
    }
  }
  IOLockLock(input->fLock);
  input->fRunning = false;
  IOLockWakeup(input->fLock, &input->fRunning, false);
  IOLockUnlock(input->fLock);
}

void PianoInput::poll()
{
  uint8_t pon = 0, gpio = 0xffu;
  uint32_t ponStatus = 0, gpioStatus = 0;
  const ReadResult ponRes = spmiRead8(gIo, fPonApid, kRegRtStatus, &pon, &ponStatus);
  const bool ponOk = ponRes == ReadResult::ok;
  if (ponOk) {
    fPon = pon;
  } else if (++fReadErrors <= 5u || fReadErrors % 1000u == 0u) {
    note("read error %u: PON %s (status %08x); ignoring invalid PON sample for wake arming", fReadErrors, resultName(ponRes), ponStatus);
  }
  bool gpioOk = !kNeedsGpio;
  if (kNeedsGpio) {
    const ReadResult gpioRes = spmiRead8(gIo, fGpioApid, kRegRtStatus, &gpio, &gpioStatus);
    gpioOk = gpioRes == ReadResult::ok;
    if (gpioOk) {
      fGpio = gpio;
    } else if (++fReadErrors <= 5u || fReadErrors % 1000u == 0u) {
      note("read error %u: GPIO6 %s (status %08x); GPIO6 keys counted as up", fReadErrors, resultName(gpioRes), gpioStatus);
    }
  }
  const uint64_t now = nowMs();
  ++fSamples;
  const uint8_t validMask = uint8_t((ponOk ? kPonKeysMask : 0u) | (gpioOk ? kGpioKeysMask : 0u));
  const uint8_t rawKeys = decodeKeys(ponOk ? pon : 0u, gpioOk ? gpio : 0xffu);
  const uint8_t down = fFilter.updateMasked(validMask, rawKeys, now);
  if (const uint8_t changed = down ^ fDown) {
    if (changed & down & gArgs.mask) fPerf.notify(pianoperf::kButtons);
    fDown = down;
    for (uint8_t bit = 1u; bit & kKeysAll; bit = uint8_t(bit << 1)) {
      if (!(changed & bit)) continue;
      ++fEdges;
      if (gArgs.level >= 2u)
        note("key %s %s (PON [10] %02x, GPIO6 [10] %02x)%s", keyName(bit), down & bit ? "down" : "up", fPon, fGpio,
             gArgs.mask & bit ? "" : ", masked: not reported");
    }
  }
  const bool power = (down & kKeyPower) != 0u;
  const bool otherKeys = (down & uint8_t(~kKeyPower & kKeysAll)) != 0u;
  const bool hold = fPower.starts(power) && (gArgs.mask & kKeyPower) && policy() != nullptr;
  uint32_t heldMs = 0;
  const uint32_t longs = fPower.longPresses();
  const uint32_t combos = fPower.comboSuppressed();
  const PowerStep step = fPower.update(power, hold, now, &heldMs, otherKeys);
  const uint8_t report = fPower.report(down, uint8_t(gArgs.mask));
  if (step == PowerStep::ask)
    askPolicy(heldMs, report);
  else if (fPower.longPresses() != longs)
    note("power key: held %u ms: a long press, macOS's (HID Power usage down now, up at the release)", kLongPressMs);
  else if (fPower.comboSuppressed() != combos && gArgs.level >= 2u)
    note("power key: combo press released; skipped short-press policy");
  if (report != fSent) send(report);
}

IOService *PianoInput::policy()
{
  if (fPolicy && fPolicy->isInactive()) {
    OSSafeReleaseNULL(fPolicy);
    fPolicyActive = false;
  }
  if (!fPolicy) {
    OSDictionary *match = IOService::serviceMatching("Sm8750Policy");
    fPolicy = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (fPolicy) {
      OSObject *lvlObj = fPolicy->copyProperty("sm8750-policy");
      if (!lvlObj) lvlObj = fPolicy->copyProperty("piano-policy");
      OSObject *pkObj = fPolicy->copyProperty("sm8750-policy-powerkey");
      if (!pkObj) pkObj = fPolicy->copyProperty("piano-policy-powerkey");
      const uint32_t lvl = OSDynamicCast(OSNumber, lvlObj) ? static_cast<OSNumber *>(lvlObj)->unsigned32BitValue() : 0u;
      const uint32_t pk = OSDynamicCast(OSNumber, pkObj) ? static_cast<OSNumber *>(pkObj)->unsigned32BitValue() : 0u;
      OSSafeReleaseNULL(lvlObj);
      OSSafeReleaseNULL(pkObj);
      fPolicyActive = (lvl >= 2u && pk != 0u);
      note("power key: Sm8750Policy found (%s): %s", fPolicyActive ? "acting" : "passive",
           fPolicyActive ? "presses under 600 ms are asked of it on release" : "power key passed directly to macOS");
    }
  }
  return fPolicyActive ? fPolicy : nullptr;
}

void PianoInput::askPolicy(uint32_t heldMs, uint8_t report)
{
  const IOReturn r =
      fPolicy ? fPolicy->callPlatformFunction("sm8750-policy-power-key", false, reinterpret_cast<void *>(uintptr_t(heldMs)),
                                              nullptr, nullptr, nullptr)
              : kIOReturnUnsupported;
  if (r == kIOReturnSuccess) {
    ++fPolicyTaken;
    note("power key: short press %u ms: Sm8750Policy took it", heldMs);
    return;
  }
  ++fPolicyPassed;
  note("power key: short press %u ms: macOS's (HID Power usage)", heldMs);
  send(uint8_t(report | kKeyPower));
  IOSleep(20);
  send(report);
}

bool PianoInput::park()
{
  if (!__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE)) return false;
  const bool pauseIrq = irqLive();
  if (pauseIrq) (void)armcpu_spi_set_enabled(gArgs.irqIntid, false);
  IOLockLock(fLock);
  const bool parking = fSleepWanted;
  if (parking) {
    fParked = true;
    IOLockWakeup(fLock, &fParked, false);
    while (fSleepWanted) IOLockSleep(fLock, &fSleepWanted, THREAD_UNINT);
    fParked = false;
  }
  IOLockUnlock(fLock);
  if (pauseIrq) {
    // Re-check PIC ACC_ENABLE + QPNPINT EN_SET after s2idle wake (piano_pdc_disarm_s2idle masks PON QPNPINT).
    if (refreshIrqSourcesArmed() && irqLive()) {
      (void)armcpu_spi_set_enabled(gArgs.irqIntid, true);
    }
  }
  return parking;
}

IOReturn PianoInput::setPowerState(unsigned long state, IOService *)
{
  if (!fLock) return sm8750power::kAckNow;
  IOLockLock(fLock);
  if (!fRunning || fStopping) {
    IOLockUnlock(fLock);
    return sm8750power::kAckNow;
  }
  if (state == sm8750power::kOff) {
    __atomic_store_n(&fSleepWanted, true, __ATOMIC_RELEASE);
    IOLockWakeup(fLock, &fStopping, false);
    fIrqWait.kick();
    uint64_t deadline = 0;
    clock_interval_to_deadline(500, kMillisecondScale, &deadline);
    while (!fStopping && !fParked && IOLockSleepDeadline(fLock, &fParked, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
    }
    const bool parked = fParked;
    IOLockUnlock(fLock);
    // The kernel takes over the shared PON line and no longer waits for
    // key-up. The input thread must have stopped reading before handoff.
    if (!parked) {
      const IOReturn rc = sm8750power::cancelSystemSleep("PianoInput", "PON polling still active");
      note("sleep: PON handoff failed, cancel rc=%#x", unsigned(rc));
    }
    note("sleep %u: %s; power key presses %u short (Sm8750Policy took %u, macOS %u), %u long", ++fSleeps,
         parked ? "the poll thread is parked (the kernel reads the power key while suspended)"
                : "the poll thread did not park within 500 ms (it parks at its next sample)",
         fPower.shortPresses(), fPolicyTaken, fPolicyPassed, fPower.longPresses());
    return sm8750power::kAckNow;
  }
  __atomic_store_n(&fSleepWanted, false, __ATOMIC_RELEASE);
  IOLockWakeup(fLock, &fSleepWanted, false);
  IOLockUnlock(fLock);
  return sm8750power::kAckNow;
}

void PianoInput::send(uint8_t keys)
{
  if (!fReportBuf) {
    fReportBuf = IOBufferMemoryDescriptor::withCapacity(kButtonsReportBytes, kIODirectionNone);
  }
  IOReturn rc = kIOReturnNoMemory;
  if (fReportBuf) {
    void *bytes = fReportBuf->getBytesNoCopy();
    if (bytes) {
      memcpy(bytes, &keys, kButtonsReportBytes);
      rc = fButtons->handleReport(fReportBuf);
    }
  }
  ++fReports;
  if (rc == kIOReturnSuccess) fSent = keys;
  if (rc != kIOReturnSuccess && ++fSendErrors > 5u && fSendErrors % 1000u) return;
  if (gArgs.level >= 2u || rc != kIOReturnSuccess)
    note("report %u: %02x (power %u, vol+ %u, vol- %u) handleReport %#x", fReports, keys, keys & kKeyPower ? 1 : 0,
         keys & kKeyVolumeUp ? 1 : 0, keys & kKeyVolumeDown ? 1 : 0, rc);
}

void PianoInput::describe(uint64_t seconds)
{
  note("alive at %llu s: %llu samples, %u read errors, %u key edges, %u reports, "
       "keys %02x, PON [10] %02x, GPIO6 [10] %02x",
       seconds, fSamples, fReadErrors, fEdges, fReports, fDown, fPon, fGpio);
  char lockLine[300];
  sm8750spmi::format(lockLine, sizeof(lockLine), Sm8750SpmiLineOurs);
  note("%s", lockLine);
  sm8750spmi::format(lockLine, sizeof(lockLine), Sm8750SpmiLineAll);
  note("%s", lockLine);
  OSIterator *interfaces = fButtons->getChildIterator(gIOServicePlane);
  while (OSObject *object = interfaces ? interfaces->getNextObject() : nullptr) {
    IOService *interface = OSDynamicCast(IOService, object);
    if (!interface) continue;
    OSIterator *drivers = interface->getChildIterator(gIOServicePlane);
    unsigned n = 0;
    while (OSObject *child = drivers ? drivers->getNextObject() : nullptr) {
      IOService *driver = OSDynamicCast(IOService, child);
      unsigned users = 0;
      OSIterator *clients = driver ? driver->getClientIterator() : nullptr;
      while (OSObject *client = clients ? clients->getNextObject() : nullptr) {
        users += OSDynamicCast(IOUserClient, client) != nullptr;
      }
      OSSafeReleaseNULL(clients);
      note("buttons: %s -> %s, %u user client(s)", interface->getMetaClass()->getClassName(),
           child->getMetaClass()->getClassName(), users);
      ++n;
    }
    if (!n) note("buttons: %s has no client (no event driver: the keys go nowhere)", interface->getMetaClass()->getClassName());
    OSSafeReleaseNULL(drivers);
  }
  OSSafeReleaseNULL(interfaces);
}

void PianoInput::stop(IOService *provider)
{
  if (fIrqLine.up) fIrqLine.disable();
  if (fLock) {
    IOLockLock(fLock);
    const bool joined = fRunning;
    fStopping = true;
    __atomic_store_n(&fSleepWanted, false, __ATOMIC_RELEASE);
    IOLockWakeup(fLock, &fSleepWanted, false);
    IOLockWakeup(fLock, &fParked, false);
    IOLockWakeup(fLock, &fStopping, false);
    fIrqWait.kick();
    while (fRunning) IOLockSleep(fLock, &fRunning, THREAD_UNINT);
    IOLockUnlock(fLock);
    if (joined) PMstop();
  }
  gDisplay.stop();
  unmapKeys();
  if (fPublished) {
    fPublished->remove();
    fPublished = nullptr;
  }
  fPerf.finish();
  OSSafeReleaseNULL(fPolicy);
  OSSafeReleaseNULL(fReportBuf);
  OSSafeReleaseNULL(fButtons);
  IOService::stop(provider);
}

void PianoInput::free()
{
  if (fLock) {
    IOLockFree(fLock);
    fLock = nullptr;
  }
  IOService::free();
}
