// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// MuyuKeyboard: opt-in native IOKit driver for the Xiaomi Pad 7 Pro (muyu, SM8635)
// Nanosic WN8030 magnetic pogo keyboard cover (nanosic@4c on qupv3_se3_i2c@a8c000)
// and Hall sensors (lid_hall GPIO99, table_hall GPIO100).
//
// muyu-keyboard=0 (default): publish the disabled service and diagnostics.
// No worker, PM registration, bus access, power votes or HID devices.
// muyu-keyboard=1: bound the probe and wait for a validated staged image if
// only the ROM responds. Poll the IRQ pin and both Hall inputs in the worker.
// Retry observed failures without another edge. Park until staging or a power
// transition after exhausting recovery. Pulses between polls can be missed.
// A short disconnect releases input but retains the HID services. The FIFO
// child uses one stream at a time: a relative mouse by default, MTCompactV7
// on an explicit host mode selection or a matching TopCase feature window.
// Command write completion is not a firmware ACK. Physical gestures, hotplug
// and PM quiescence still need device validation. Host tests use synthetic I/O.
// muyu-keyboard-lid=1 additionally publishes lid and tablet-mode properties.
#include "KeyboardBoardMuyu.h"
#include "BitI2c.h"
#include "HidDescriptors.h"
#include "KeyboardRuntime.h"

#include <CmdDb.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <PianoPerfInput.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#ifdef KERNEL
#include "../../../common/privilege/CallerPrivilege.h"
extern "C" {
void thread_set_thread_name(thread_t thread, const char *name);
// Exported by XNU (owns sm8750_rpmh_drv2_owner internally; never touch DRV-2 TCS directly).
struct piano_rpmh_cmd {
  uint32_t addr;
  uint32_t data;
  uint32_t wait;
};
int piano_rpmh_write_batch(uint32_t state, const struct piano_rpmh_cmd *cmds, uint32_t count);
}
SYSCTL_DECL(_kern);
#endif

#ifdef MUYU_KEYBOARD_HAS_EMBEDDED_FW
extern "C" {
extern const uint8_t muyu_keyboard_firmware[];
extern const uint32_t muyu_keyboard_firmware_size;
}
#endif

using namespace muyukb;

namespace {

constexpr uint32_t kTlmmFuncSelMask = (0xfu << 2);  // bits [5:2]: FUNC_SEL (0 = GPIO)

// Read-only telemetry published via `kern.muyu_keyboard_diag` (zero hardware access).
static volatile int32_t gDiagState = static_cast<int32_t>(LinkState::disabled);
static volatile int32_t gDiagAttached = -1;
static volatile int32_t gDiagLidClosed = -1;
static volatile int32_t gDiagTableMode = -1;
static volatile uint32_t gDiagFrames = 0;
static volatile uint32_t gDiagProbeErrs = 0;
static uint32_t gDiagProbeReadErrors, gDiagProbeBadFrames, gDiagProbeLastStatus;
static uint32_t gDiagBootId, gDiagSource, gDiagKeyboardSent, gDiagConsumerSent;
static volatile uint32_t gDiagMtSent = 0;
static volatile uint32_t gDiagSleepCycles = 0;
static volatile uint32_t gDiagResyncs = 0;
static volatile uint32_t gDiagStuckRel = 0;
static volatile int32_t gDiagIrqArmed = 0;
static volatile int32_t gDiagRailsOn = 0;
static volatile int32_t gDiagFwOutcome = static_cast<int32_t>(BringupOutcome::disabled);

static uint32_t gDiagReadErrors, gDiagBadFrames, gDiagWriteErrors, gDiagRecoveries, gDiagBusStuck;
static uint32_t gDiagLastStatus, gDiagEpoch, gDiagWritten, gDiagConfirmed, gDiagAckIgnored;
static uint32_t gDiagAckTimeouts, gDiagAckRejected, gDiagHard, gDiagMode, gDiagHidErrors;
static uint32_t gDiagRailFault, gDiagRailUnknown, gDiagRailHeld, gDiagExplicit, gDiagReleaseRetries;
static uint32_t gDiagGets, gDiagSets, gDiagRefusals, gDiagMatched, gDiagMouseSent;
static uint32_t gDiagAttachCode, gDiagQueries, gDiagBlocked, gDiagIdleFrames, gDiagDuplicates, gDiagObserved;
static uint32_t gDiagForwarded, gDiagLastCmd, gDiagLastAck, gDiagEffects;
static uint32_t gDiagAmbiguous, gDiagWaiting, gDiagRetries, gDiagBusy;
static uint32_t gDiagUnsupported, gDiagDisconnected, gDiagSendFailed, gDiagGated;
static uint32_t gDiagBadScans, gDiagScroll;

static uint32_t bootArgU32(const char *name, uint32_t fallback) {
  uint32_t v = fallback;
  return PE_parse_boot_argn(name, &v, sizeof(v)) ? v : fallback;
}

static uint32_t monotonicMs() {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return static_cast<uint32_t>(ns / 1000000ULL);
}

static inline uint32_t rd32(uintptr_t va, uint32_t off) {
  return *reinterpret_cast<volatile uint32_t *>(va + off);
}

static inline void wr32(uintptr_t va, uint32_t off, uint32_t val) {
  *reinterpret_cast<volatile uint32_t *>(va + off) = val;
}

struct SavedGpioState {
  uint32_t gpio = 0;
  uint32_t ctl = 0;
  uint32_t io = 0;
  uint32_t intrCfg = 0;
  bool valid = false;
};

struct TlmmBusCtx {
  uintptr_t tlmmVa = 0;
  SavedGpioState saved[2]{};
  SavedGpioState savedIrq{};
  SavedGpioState savedSleep{};
  bool savedValid = false;

  void saveAndEnterGpioMode() {
    const uint32_t pins[2] = {kGpioSda, kGpioScl};
    for (unsigned i = 0; i < 2; ++i) {
      const uint32_t g = pins[i];
      saved[i].gpio = g;
      saved[i].ctl = rd32(tlmmVa, tlmmCtlOffset(g));
      saved[i].io = rd32(tlmmVa, tlmmIoOffset(g));
      saved[i].valid = true;
      // Switch pin to GPIO mode (FUNC_SEL=0), input/released (OE=0), keeping drive/pull.
      wr32(tlmmVa, tlmmCtlOffset(g), saved[i].ctl & ~(kTlmmFuncSelMask | kTlmmOeBit));
    }
    savedValid = true;
  }

  void restore() {
    if (!savedValid || !tlmmVa) return;
    for (unsigned i = 0; i < 2; ++i) {
      const uint32_t g = saved[i].gpio;
      wr32(tlmmVa, tlmmIoOffset(g), saved[i].io);
      wr32(tlmmVa, tlmmCtlOffset(g), saved[i].ctl);
    }
    savedValid = false;
  }

  void parkIrq() {
    if (!tlmmVa) return;
    const uint32_t cfgOff = tlmmIntrCfgOffset(kGpioIrq);
    if (!savedIrq.valid) {
      savedIrq.gpio = kGpioIrq;
      savedIrq.intrCfg = rd32(tlmmVa, cfgOff);
      savedIrq.valid = true;
    }
    wr32(tlmmVa, cfgOff, rd32(tlmmVa, cfgOff) & ~(kTlmmIntrEnableBit | kTlmmIntrRawStatusEnableBit));
    wr32(tlmmVa, tlmmIntrStatusOffset(kGpioIrq), 0u);
  }

  void armIrq() {
    if (!tlmmVa) return;
    const uint32_t cfgOff = tlmmIntrCfgOffset(kGpioIrq);
    if (savedIrq.valid) {
      wr32(tlmmVa, cfgOff, savedIrq.intrCfg | kTlmmIntrRawStatusEnableBit);
    } else {
      savedIrq.gpio = kGpioIrq;
      savedIrq.intrCfg = rd32(tlmmVa, cfgOff);
      savedIrq.valid = true;
      wr32(tlmmVa, cfgOff, savedIrq.intrCfg | kTlmmIntrRawStatusEnableBit);
    }
  }

  void restoreIrq() {
    if (!tlmmVa || !savedIrq.valid) return;
    wr32(tlmmVa, tlmmIntrCfgOffset(kGpioIrq), savedIrq.intrCfg);
    savedIrq.valid = false;
  }

  void setSleepPin(bool assertSleep) {
    if (!tlmmVa) return;
    if (!savedSleep.valid) {
      savedSleep.gpio = kGpioSleep;
      savedSleep.ctl = rd32(tlmmVa, tlmmCtlOffset(kGpioSleep));
      savedSleep.io = rd32(tlmmVa, tlmmIoOffset(kGpioSleep));
      savedSleep.valid = true;
    }
    uint32_t ctl = rd32(tlmmVa, tlmmCtlOffset(kGpioSleep)) & ~kTlmmFuncSelMask;
    // Live nanodev polarity: GPIO98 HIGH (1) = awake, LOW (0) = sleep (DT bias-pull-down).
    wr32(tlmmVa, tlmmIoOffset(kGpioSleep), sleepPinIoOut(assertSleep));
    ctl |= kTlmmOeBit;
    wr32(tlmmVa, tlmmCtlOffset(kGpioSleep), ctl);
  }

  void restoreSleepPin() {
    if (!tlmmVa || !savedSleep.valid) return;
    wr32(tlmmVa, tlmmIoOffset(kGpioSleep), savedSleep.io);
    wr32(tlmmVa, tlmmCtlOffset(kGpioSleep), savedSleep.ctl);
    savedSleep.valid = false;
  }

  void pulseResetPin() {
    if (!tlmmVa) return;
    const uint32_t ctlOff = tlmmCtlOffset(kGpioReset);
    const uint32_t ioOff = tlmmIoOffset(kGpioReset);
    const uint32_t origCtl = rd32(tlmmVa, ctlOff);
    const uint32_t origIo = rd32(tlmmVa, ioOff);
    wr32(tlmmVa, ioOff, 0u);
    wr32(tlmmVa, ctlOff, (origCtl & ~kTlmmFuncSelMask) | kTlmmOeBit);
    IOSleep(10);
    wr32(tlmmVa, ioOff, kTlmmIoOutBit);
    IOSleep(20);
    wr32(tlmmVa, ioOff, origIo);
    wr32(tlmmVa, ctlOff, origCtl);
  }

  bool readIrqAsserted() const {
    if (!tlmmVa) return false;
    // Active-low irq_pin (GPIO116, flags 0x2001).
    return (rd32(tlmmVa, tlmmIoOffset(kGpioIrq)) & kTlmmIoInBit) == 0;
  }

  uint32_t readLidIo() const {
    return tlmmVa ? rd32(tlmmVa, tlmmIoOffset(kGpioLidHall)) : UINT32_MAX;
  }

  uint32_t readTableIo() const {
    return tlmmVa ? rd32(tlmmVa, tlmmIoOffset(kGpioTableHall)) : UINT32_MAX;
  }

  bool readStatusHigh() const {
    return (rd32(tlmmVa, tlmmIoOffset(kGpioStatus)) & kTlmmIoInBit) != 0;
  }
};

static void tlmmSetOpenDrain(uintptr_t va, uint32_t gpio, bool release) {
  const uint32_t ctlOff = tlmmCtlOffset(gpio);
  uint32_t ctl = rd32(va, ctlOff) & ~kTlmmFuncSelMask;  // enforce FUNC_SEL=0 (GPIO)
  if (release) {
    ctl &= ~kTlmmOeBit;
  } else {
    wr32(va, tlmmIoOffset(gpio), 0u);
    ctl |= kTlmmOeBit;
  }
  wr32(va, ctlOff, ctl);
}

static void busSda(void *ctx, bool release) {
  tlmmSetOpenDrain(static_cast<TlmmBusCtx *>(ctx)->tlmmVa, kGpioSda, release);
}

static void busScl(void *ctx, bool release) {
  tlmmSetOpenDrain(static_cast<TlmmBusCtx *>(ctx)->tlmmVa, kGpioScl, release);
}

static bool busReadSda(void *ctx) {
  const uintptr_t va = static_cast<TlmmBusCtx *>(ctx)->tlmmVa;
  return (rd32(va, tlmmIoOffset(kGpioSda)) & kTlmmIoInBit) != 0;
}

static bool busReadScl(void *ctx) {
  const uintptr_t va = static_cast<TlmmBusCtx *>(ctx)->tlmmVa;
  return (rd32(va, tlmmIoOffset(kGpioScl)) & kTlmmIoInBit) != 0;
}

static void busDelayUs(void *, unsigned us) {
  IODelay(us);
}

#ifdef KERNEL
// Fail-safe cmd-db + XNU piano_rpmh_write_batch VRM transport (ldob23 1.8 V / ldob22 3.3 V).
static bool vrmResolveRail(void *, const char *name, uint32_t *addrOut) {
  if (!name || !addrOut) return false;
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
  if (!copy) return false;
  IODeviceMemory *mem = IODeviceMemory::withRange(kCmdDbPhys, kCmdDbSize);
  IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (mem) mem->release();
  if (!map) {
    IOFreeData(copy, kCmdDbSize);
    return false;
  }
  const uintptr_t va = static_cast<uintptr_t>(map->getVirtualAddress());
  for (uint32_t off = 0; off < kCmdDbSize; off += 4u) {
    const uint32_t w = rd32(va, off);
    memcpy(copy + off, &w, 4u);
  }
  map->release();
  uint32_t addr = 0;
  const int rc = pianokeyboard::cmdDbFind(copy, kCmdDbSize, name, &addr);
  IOFreeData(copy, kCmdDbSize);
  if (rc != 0 || addr == 0u) return false;
  *addrOut = addr;
  return true;
}

static bool vrmWriteBatch(void *, const VrmCmd *cmds, unsigned count) {
  if (!cmds || count == 0u || count > 3u) return false;
  struct piano_rpmh_cmd batch[3];
  for (unsigned i = 0; i < count; ++i) {
    batch[i] = {cmds[i].addr, cmds[i].data, cmds[i].wait};
  }
  return piano_rpmh_write_batch(0u, batch, count) == 0;
}

static KeyboardVrmOps kernelVrmOps() {
  return KeyboardVrmOps{nullptr, vrmResolveRail, vrmWriteBatch};
}
#else
static KeyboardVrmOps kernelVrmOps() {
  return KeyboardVrmOps{nullptr, nullptr, nullptr};
}
#endif

#ifdef KERNEL
static int muyuKeyboardDiagSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
  // Split the variadic calls to keep the kernel stack bounded.
  char buf[1344];
  const int n = snprintf(
      buf, sizeof(buf),
      "muyu-kb: st=%d att=%d lid=%d table=%d frames=%u probe_err=%u mt_sent=%u "
      "sleep=%u resync=%u stuck_rel=%u irq=%d rails=%d fw=%d "
      "read_err=%u bad_frame=%u write_err=%u recover=%u stuck=%u hard=%u last_i2c=%u "
      "epoch=%u written=%x confirmed=%x ack_ignored=%u ack_timeout=%u ack_reject=%u "
      "feature_get=%u feature_set=%u feature_reject=%u matched=%u mode=%u mouse_sent=%u hid_err=%u ",
      __atomic_load_n(&gDiagState, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagAttached, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagLidClosed, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagTableMode, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagFrames, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagProbeErrs, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagMtSent, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagSleepCycles, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagResyncs, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagStuckRel, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagIrqArmed, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagRailsOn, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagFwOutcome, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagReadErrors, __ATOMIC_RELAXED), __atomic_load_n(&gDiagBadFrames, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagWriteErrors, __ATOMIC_RELAXED), __atomic_load_n(&gDiagRecoveries, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagBusStuck, __ATOMIC_RELAXED), __atomic_load_n(&gDiagHard, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagLastStatus, __ATOMIC_RELAXED), __atomic_load_n(&gDiagEpoch, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagWritten, __ATOMIC_RELAXED), __atomic_load_n(&gDiagConfirmed, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagAckIgnored, __ATOMIC_RELAXED), __atomic_load_n(&gDiagAckTimeouts, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagAckRejected, __ATOMIC_RELAXED), __atomic_load_n(&gDiagGets, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagSets, __ATOMIC_RELAXED), __atomic_load_n(&gDiagRefusals, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagMatched, __ATOMIC_RELAXED), __atomic_load_n(&gDiagMode, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagMouseSent, __ATOMIC_RELAXED), __atomic_load_n(&gDiagHidErrors, __ATOMIC_RELAXED));
  if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) return EOVERFLOW;
  const int tail = snprintf(buf + n, sizeof(buf) - n,
      "explicit=%u release_retry=%u rail_fault=%x rail_unknown=%x rail_held=%x "
      "attach_code=%u queries=%u blocked=%u idle=%u ack_forwarded=%u ack_cmd=%x "
      "ack_status=%u effects=%u ambiguous=%u pending=%x retries=%u busy=%u "
      "unsupported=%u disconnected=%u send_failed=%u filtered=%u bad_scans=%u scroll=%u "
      "dups=%u echo_seen=%x probe_read_err=%u probe_bad_frame=%u probe_i2c=%u "
      "rom_id=%u fw_source=%u keyboard_sent=%u consumer_sent=%u\n",
      __atomic_load_n(&gDiagExplicit, __ATOMIC_RELAXED), __atomic_load_n(&gDiagReleaseRetries, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagRailFault, __ATOMIC_RELAXED), __atomic_load_n(&gDiagRailUnknown, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagRailHeld, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagAttachCode, __ATOMIC_RELAXED), __atomic_load_n(&gDiagQueries, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagBlocked, __ATOMIC_RELAXED), __atomic_load_n(&gDiagIdleFrames, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagForwarded, __ATOMIC_RELAXED), __atomic_load_n(&gDiagLastCmd, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagLastAck, __ATOMIC_RELAXED), __atomic_load_n(&gDiagEffects, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagAmbiguous, __ATOMIC_RELAXED), __atomic_load_n(&gDiagWaiting, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagRetries, __ATOMIC_RELAXED), __atomic_load_n(&gDiagBusy, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagUnsupported, __ATOMIC_RELAXED), __atomic_load_n(&gDiagDisconnected, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagSendFailed, __ATOMIC_RELAXED), __atomic_load_n(&gDiagGated, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagBadScans, __ATOMIC_RELAXED), __atomic_load_n(&gDiagScroll, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagDuplicates, __ATOMIC_RELAXED), __atomic_load_n(&gDiagObserved, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagProbeReadErrors, __ATOMIC_RELAXED), __atomic_load_n(&gDiagProbeBadFrames, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagProbeLastStatus, __ATOMIC_RELAXED), __atomic_load_n(&gDiagBootId, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagSource, __ATOMIC_RELAXED), __atomic_load_n(&gDiagKeyboardSent, __ATOMIC_RELAXED),
      __atomic_load_n(&gDiagConsumerSent, __ATOMIC_RELAXED));
  if (tail <= 0 || static_cast<size_t>(tail) >= sizeof(buf) - n) return EOVERFLOW;
  return SYSCTL_OUT(req, buf, static_cast<size_t>(n + tail) + 1);
}
#endif

}  // namespace

// Built-in Apple Multitouch trackpad child device (Transport="FIFO", VID=0, PID=0,
// Built-In=true, Family ID 110, MTCompactV7 report 0x31).
class MuyuTrackpadHid : public IOHIDDevice {
  OSDeclareDefaultStructors(MuyuTrackpadHid)

 public:
  using IOHIDDevice::getReport;
  using IOHIDDevice::setReport;

  bool deliver(const uint8_t *bytes, uint32_t length);
  bool nativeMode(uint32_t now);
  IOWorkLoop *getWorkLoop() const override { return fLoop; }
  OSString *newTransportString() const override { return OSString::withCString(kCoverTrackpadTransport); }
  OSString *newProductString() const override { return OSString::withCString(kCoverTrackpadProduct); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kCoverTrackpadVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kCoverTrackpadProductId, 32); }
  IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override;
  IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override;
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;

 private:
  static IOReturn submitAction(OSObject *owner, void *bytes, void *length, void *, void *);

  IOWorkLoop *fLoop = nullptr;
  IOCommandGate *fGate = nullptr;
  IOBufferMemoryDescriptor *fInputReport = nullptr;
  bool fGateAdded = false;
  bool fStopping = false;
  bool fReporting = false;
  uint64_t matchWindow();
  TrackpadMode fMode{};
  uint32_t fLastMatch = 0;
};

OSDefineMetaClassAndStructors(MuyuTrackpadHid, IOHIDDevice)

IOReturn MuyuTrackpadHid::submitAction(OSObject *owner, void *bytes, void *length, void *, void *) {
  auto *self = OSDynamicCast(MuyuTrackpadHid, owner);
  if (!self) return kIOReturnBadArgument;
  const uintptr_t count = reinterpret_cast<uintptr_t>(length);
  if (self->fStopping || self->fReporting) return kIOReturnNotReady;
  if (!self->fInputReport || count == 0 || count > kCoverMtMaxReportBytes) return kIOReturnBadArgument;
  self->fReporting = true;
  self->fInputReport->setLength(count);
  const IOReturn rc = (self->fInputReport->writeBytes(0, bytes, count) == count)
                          ? self->handleReport(self->fInputReport, kIOHIDReportTypeInput, 0)
                          : kIOReturnNoSpace;
  self->fReporting = false;
  return rc;
}

bool MuyuTrackpadHid::deliver(const uint8_t *bytes, uint32_t length) {
  if (!fGate || !bytes || length == 0 || length > kCoverMtMaxReportBytes) return false;
  uint8_t copy[kCoverMtMaxReportBytes];
  memcpy(copy, bytes, length);
  return fGate->runAction(&MuyuTrackpadHid::submitAction, copy,
                          reinterpret_cast<void *>(uintptr_t(length))) == kIOReturnSuccess;
}

IOReturn MuyuTrackpadHid::newReportDescriptor(IOMemoryDescriptor **out) const {
  if (!out) return kIOReturnBadArgument;
  *out = IOBufferMemoryDescriptor::withBytes(kTrackpadMtDescriptor, sizeof(kTrackpadMtDescriptor),
                                             kIODirectionNone);
  return *out ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn MuyuTrackpadHid::getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
  if (!report || type != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
  const uint8_t *bytes = nullptr;
  size_t total = 0;
  const uint8_t id = static_cast<uint8_t>(options & 0xffu);
  const uint64_t window = matchWindow();
  const uint8_t mode[] = {kCoverReportIdMode, fMode.native() ? kTouchpadMode : kMouseMode};
  if (id == kCoverReportIdMode) {
    bytes = mode;
    total = sizeof(mode);
  } else if (!lookupMtFeatureReport(id, &bytes, &total)) {
    return kIOReturnUnsupported;
  }
  if (IOBufferMemoryDescriptor *buf = OSDynamicCast(IOBufferMemoryDescriptor, report)) {
    if (buf->getCapacity() < total) return kIOReturnNoSpace;
    buf->setLength(total);
  } else if (report->getLength() < total) {
    return kIOReturnNoSpace;
  }
  if (report->writeBytes(0, bytes, total) != total) return kIOReturnNoSpace;
  fMode.got(id, window);
  __atomic_fetch_add(&gDiagGets, 1u, __ATOMIC_RELAXED);
  return kIOReturnSuccess;
}

IOReturn MuyuTrackpadHid::setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
  if (!report || type != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
  const uint64_t window = matchWindow();
  uint8_t b[2] = {};
  const auto n = report->getLength();
  if (!n || n > sizeof(b) || report->readBytes(0, b, n) != n ||
      !fMode.set(static_cast<uint8_t>(options & 0xffu), b, n, window)) {
    __atomic_fetch_add(&gDiagRefusals, 1u, __ATOMIC_RELAXED);
    return kIOReturnUnsupported;
  }
  __atomic_fetch_add(&gDiagSets, 1u, __ATOMIC_RELAXED);
  return kIOReturnSuccess;
}

uint64_t MuyuTrackpadHid::matchWindow() {
  // Only inspect our own service subtree. Multiple candidate consumers are
  // ambiguous. IDs remain internal, never exposed through diagnostics.
  uint64_t unique = 0;
  bool ambiguous = false;
  auto consider = [&](OSObject *obj) {
    auto *entry = OSDynamicCast(IOService, obj);
    if (!entry || entry->isInactive() || !entry->metaCast("AppleTopCaseDriverV2")) return;
    const uint64_t id = entry->getRegistryEntryID();
    if (!id || (unique && id != unique)) ambiguous = true;
    unique = id;
  };
  if (auto *clients = getChildIterator(gIOServicePlane)) {
    while (auto *client = clients->getNextObject()) {
      consider(client);
      auto *entry = OSDynamicCast(IORegistryEntry, client);
      auto *children = entry ? entry->getChildIterator(gIOServicePlane) : nullptr;
      if (!children) continue;
      while (auto *child = children->getNextObject()) consider(child);
      if (!children->isValid()) ambiguous = true;
      children->release();
    }
    if (!clients->isValid()) ambiguous = true;
    clients->release();
  }
  const uint64_t window = fMode.match(ambiguous ? 0u : unique);
  __atomic_store_n(&gDiagMatched, (window & TrackpadMode::kOwner) ? 1u : 0u, __ATOMIC_RELAXED);
  return window;
}

bool MuyuTrackpadHid::nativeMode(uint32_t now) {
  if (!fLastMatch || now - fLastMatch >= 1000u) {
    fLastMatch = now;
    (void)matchWindow();
  }
  __atomic_store_n(&gDiagExplicit, fMode.explicitMode() ? 1u : 0u, __ATOMIC_RELAXED);
  return fMode.native();
}

bool MuyuTrackpadHid::start(IOService *provider) {
  fLoop = IOWorkLoop::workLoop();
  if (!fLoop) return false;
  fGate = IOCommandGate::commandGate(this);
  if (!fGate || fLoop->addEventSource(fGate) != kIOReturnSuccess) return false;
  fGateAdded = true;
  fInputReport = IOBufferMemoryDescriptor::withCapacity(kCoverMtMaxReportBytes, kIODirectionNone);
  if (!fInputReport) return false;
  if (!setProperty("Built-In", true)) return false;
  return IOHIDDevice::start(provider);
}

void MuyuTrackpadHid::stop(IOService *provider) {
  if (fGateAdded) {
    fGate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
      static_cast<MuyuTrackpadHid *>(owner)->fStopping = true;
      return kIOReturnSuccess;
    });
  }
  IOHIDDevice::stop(provider);
}

void MuyuTrackpadHid::free() {
  if (fGateAdded) fLoop->removeEventSource(fGate);
  OSSafeReleaseNULL(fInputReport);
  OSSafeReleaseNULL(fGate);
  OSSafeReleaseNULL(fLoop);
  IOHIDDevice::free();
}

// Generic I2C HID keyboard + consumer device (non-Apple VID so Apple TopCase
// keyboard mapper does not alter Xiaomi's key layout). Owns child MuyuTrackpadHid.
class MuyuKeyboardHid : public IOHIDDevice {
  OSDeclareDefaultStructors(MuyuKeyboardHid)

 public:
  using IOHIDDevice::getReport;
  using IOHIDDevice::setReport;

  bool submitKeyboard(const uint8_t report[kCoverKeyboardReportBytes]);
  bool submitConsumer(const uint8_t report[kCoverConsumerReportBytes]);
  bool submitTrackpadBatch(const MtBatch &batch);
  bool hasTrackpad() const { return fTrackpad != nullptr; }
  bool nativeMode(uint32_t now) { return fTrackpad && fTrackpad->nativeMode(now); }
  bool capsOn() const { return __atomic_load_n(&fCapsValue, __ATOMIC_ACQUIRE) != 0; }

  IOWorkLoop *getWorkLoop() const override { return fLoop; }
  OSString *newTransportString() const override { return OSString::withCString(kCoverKeyboardTransport); }
  OSString *newProductString() const override { return OSString::withCString(kCoverKeyboardProduct); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kCoverKeyboardVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kCoverKeyboardProductId, 32); }
  IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override;
  IOReturn getReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits) override {
    return kIOReturnUnsupported;
  }
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;

 private:
  static IOReturn submitAction(OSObject *owner, void *bytes, void *length, void *, void *);
  bool deliver(const uint8_t *bytes, uint32_t length);

  IOWorkLoop *fLoop = nullptr;
  IOCommandGate *fGate = nullptr;
  IOBufferMemoryDescriptor *fInputReport = nullptr;
  MuyuTrackpadHid *fTrackpad = nullptr;
  uint32_t fCapsValue = 0;
  pianoperf::InputNotifier fPerf;
  bool fGateAdded = false;
  bool fStopping = false;
  bool fReporting = false;
};

OSDefineMetaClassAndStructors(MuyuKeyboardHid, IOHIDDevice)

IOReturn MuyuKeyboardHid::submitAction(OSObject *owner, void *bytes, void *length, void *, void *) {
  auto *self = OSDynamicCast(MuyuKeyboardHid, owner);
  if (!self) return kIOReturnBadArgument;
  const uintptr_t count = reinterpret_cast<uintptr_t>(length);
  if (self->fStopping || self->fReporting) return kIOReturnNotReady;
  if (!self->fInputReport || count == 0 || count > kCoverMaxKeyboardReportBytes) return kIOReturnBadArgument;
  self->fReporting = true;
  self->fInputReport->setLength(count);
  const IOReturn rc = (self->fInputReport->writeBytes(0, bytes, count) == count)
                          ? self->handleReport(self->fInputReport, kIOHIDReportTypeInput, 0)
                          : kIOReturnNoSpace;
  self->fReporting = false;
  return rc;
}

bool MuyuKeyboardHid::deliver(const uint8_t *bytes, uint32_t length) {
  if (!fGate || !bytes || length == 0 || length > kCoverMaxKeyboardReportBytes) return false;
  uint8_t copy[kCoverMaxKeyboardReportBytes];
  memcpy(copy, bytes, length);
  if (fGate->runAction(&MuyuKeyboardHid::submitAction, copy, reinterpret_cast<void *>(uintptr_t(length))) == kIOReturnSuccess)
    return true;
  __atomic_fetch_add(&gDiagHidErrors, 1u, __ATOMIC_RELAXED);
  return false;
}

bool MuyuKeyboardHid::submitKeyboard(const uint8_t report[kCoverKeyboardReportBytes]) {
  fPerf.notify(pianoperf::kKeyboard);
  if (!deliver(report, kCoverKeyboardReportBytes)) return false;
  __atomic_fetch_add(&gDiagKeyboardSent, 1u, __ATOMIC_RELAXED);
  return true;
}

bool MuyuKeyboardHid::submitConsumer(const uint8_t report[kCoverConsumerReportBytes]) {
  fPerf.notify(pianoperf::kKeyboard);
  if (!deliver(report, kCoverConsumerReportBytes)) return false;
  __atomic_fetch_add(&gDiagConsumerSent, 1u, __ATOMIC_RELAXED);
  return true;
}

bool MuyuKeyboardHid::submitTrackpadBatch(const MtBatch &batch) {
  if (!fTrackpad || fStopping) return false;
  if (batch.count > 0) fPerf.notify(pianoperf::kPointer);
  for (unsigned i = 0; i < batch.count; ++i) {
    if (!fTrackpad->deliver(batch.data[i], batch.length[i])) {
      __atomic_fetch_add(&gDiagHidErrors, 1u, __ATOMIC_RELAXED);
      return false;
    } else if (batch.data[i][0] == kCoverReportIdMtMouse) {
      __atomic_fetch_add(&gDiagMouseSent, 1u, __ATOMIC_RELAXED);
    } else {
      __atomic_fetch_add(&gDiagMtSent, 1u, __ATOMIC_RELAXED);
    }
  }
  return true;
}

IOReturn MuyuKeyboardHid::newReportDescriptor(IOMemoryDescriptor **out) const {
  if (!out) return kIOReturnBadArgument;
  *out = IOBufferMemoryDescriptor::withBytes(kCoverKeyboardDescriptor, sizeof(kCoverKeyboardDescriptor),
                                             kIODirectionNone);
  return *out ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn MuyuKeyboardHid::setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
  if (!report || type != kIOHIDReportTypeOutput) return kIOReturnUnsupported;
  uint8_t bytes[2] = {0, 0};
  const IOByteCount length = report->getLength();
  if (!length || length > sizeof(bytes) || report->readBytes(0, bytes, length) != length)
    return kIOReturnBadArgument;
  uint8_t leds = 0;
  const auto id = options & 0xffu;
  if (length == 2 && (!id || id == kCoverReportIdKeyboard) && bytes[0] == kCoverReportIdKeyboard) leds = bytes[1];
  else if (length == 1 && id == kCoverReportIdKeyboard) leds = bytes[0];
  else return kIOReturnUnsupported;
  __atomic_store_n(&fCapsValue, uint32_t(leds & 1u), __ATOMIC_RELEASE);
  return kIOReturnSuccess;
}

bool MuyuKeyboardHid::start(IOService *provider) {
  fLoop = IOWorkLoop::workLoop();
  if (!fLoop) return false;
  fGate = IOCommandGate::commandGate(this);
  if (!fGate || fLoop->addEventSource(fGate) != kIOReturnSuccess) return false;
  fGateAdded = true;
  fInputReport = IOBufferMemoryDescriptor::withCapacity(kCoverMaxKeyboardReportBytes, kIODirectionNone);
  if (!fInputReport) return false;
  // Keep Built-In unset on keyboard so Apple's TopCase mapper leaves Xiaomi's layout untouched.
  if (!setProperty("HIDDefaultBehavior", true)) return false;

  // Child-before-parent startup: start MuyuTrackpadHid before parent keyboard registers.
  fTrackpad = new MuyuTrackpadHid;
  bool tpAttached = false;
  bool tpStarted = false;
  if (fTrackpad && fTrackpad->init()) {
    tpAttached = fTrackpad->attach(provider);
    tpStarted = tpAttached && fTrackpad->start(provider);
  }
  if (!tpStarted) {
    if (tpAttached) fTrackpad->detach(provider);
    OSSafeReleaseNULL(fTrackpad);
    IOLog("MuyuKeyboard: cover trackpad did not start; keyboard only\n");
  }

  if (!fPerf.prepare()) {
    if (fTrackpad) {
      fTrackpad->terminate();
      OSSafeReleaseNULL(fTrackpad);
    }
    return false;
  }
  if (!IOHIDDevice::start(provider)) {
    fPerf.finish();
    if (fTrackpad) {
      fTrackpad->terminate();
      OSSafeReleaseNULL(fTrackpad);
    }
    return false;
  }
  return true;
}

void MuyuKeyboardHid::stop(IOService *provider) {
  if (fGateAdded) {
    fGate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
      static_cast<MuyuKeyboardHid *>(owner)->fStopping = true;
      return kIOReturnSuccess;
    });
  }
  if (fTrackpad) {
    fTrackpad->terminate();
    OSSafeReleaseNULL(fTrackpad);
  }
  fPerf.finish();
  IOHIDDevice::stop(provider);
}

void MuyuKeyboardHid::free() {
  OSSafeReleaseNULL(fTrackpad);
  if (fGateAdded) fLoop->removeEventSource(fGate);
  OSSafeReleaseNULL(fInputReport);
  OSSafeReleaseNULL(fGate);
  OSSafeReleaseNULL(fLoop);
  IOHIDDevice::free();
}

// Primary driver service (muyu-keyboard=0 default inert, muyu-keyboard=1 full cover + s2idle recovery).
class MuyuKeyboard : public IOService {
  OSDeclareDefaultStructors(MuyuKeyboard)

 public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setProperties(OSObject *properties) override;
  IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

 private:
  static void workerEntry(void *arg, wait_result_t);
  void worker();
  void finishWorker();
  void releaseMapping();
  void registerSysctl();
  void unregisterSysctl();
  bool ensureHidAttached();
  void detachHid();
  struct RuntimeIo;
  bool interrupted() const;
  void reportHealth();
  void waitUntil(uint32_t ms);
  bool probeBootRom(BitI2c &i2c, uint8_t &bootIdOut);
  bool probeRuntimeFrame(BitI2c &i2c);
  FwUploadStatus uploadFirmware(BitI2c &i2c, const uint8_t *image, size_t imageLen);
  OSData *retainStagedFirmware(uint32_t &generation);
  void releaseStagedFirmware();
  void publishHallProperties();
  void emitReleaseAll(uint32_t nowMs);
  bool sendPointer(const MtBatch &batch, uint32_t nowMs);
  bool retryRelease();
  void drainReleases();
  bool runRuntimeLoop(TlmmBusCtx &busCtx, BitI2c &i2c, bool resuming);

  IOLock *fLock = nullptr;
  IOMemoryMap *fTlmmMap = nullptr;
  uintptr_t fTlmmVa = 0;
  MuyuKeyboardHid *fHid = nullptr;
  thread_t fWorker = nullptr;
  bool fWorkerStarted = false;
  bool fWorkerDone = false;
  bool fPmStarted = false;
  volatile uint32_t fQuit = 0;
  volatile uint32_t fSleeping = 0;
  volatile uint32_t fSuspendPending = 0;
  uint32_t fFwGeneration = 0;
  OSData *fFirmware = nullptr;
  ProbeHealth fProbe{};
  bool fUseEmbedded = false;
  uint32_t fMode = 0;
  bool fVoteRails = true;
  bool fLidPublish = false;
  uint32_t fTouchpadArg = 1u;
  uint32_t fBacklightArg = 101u;
  KeyboardPowerRails fRails{};
  PollPlan fPoll{};
  HallDebounce fLidHall{};
  HallDebounce fTableHall{};
  CoverHidState fInput{};
  CoverService fCover{};
  uint8_t fFirstFrame[kFrameBytes]{};
#ifdef KERNEL
  struct sysctl_oid fOidDiag{};
  bool fSysctlRegistered = false;
#endif
};

OSDefineMetaClassAndStructors(MuyuKeyboard, IOService)

void MuyuKeyboard::registerSysctl() {
#ifdef KERNEL
  if (fSysctlRegistered) return;
  bzero(&fOidDiag, sizeof(fOidDiag));
  fOidDiag.oid_parent = &sysctl__kern_children;
  fOidDiag.oid_number = OID_AUTO;
  fOidDiag.oid_kind = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  fOidDiag.oid_arg1 = this;
  fOidDiag.oid_name = "muyu_keyboard_diag";
  fOidDiag.oid_handler = muyuKeyboardDiagSysctl;
  fOidDiag.oid_fmt = "A";
  fOidDiag.oid_descr = "Read-only MuyuKeyboard pogo keyboard, MTCompactV7 and Hall telemetry";
  fOidDiag.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&fOidDiag);
  fSysctlRegistered = true;
#endif
}

void MuyuKeyboard::unregisterSysctl() {
#ifdef KERNEL
  if (!fSysctlRegistered) return;
  sysctl_unregister_oid(&fOidDiag);
  fSysctlRegistered = false;
#endif
}

bool MuyuKeyboard::ensureHidAttached() {
  if (fHid) return true;
  auto *hid = new MuyuKeyboardHid;
  if (!hid || !hid->init()) {
    OSSafeReleaseNULL(hid);
    return false;
  }
  const bool attached = hid->attach(this);
  if (!attached || !hid->start(this)) {
    if (attached) hid->detach(this);
    OSSafeReleaseNULL(hid);
    return false;
  }
  fHid = hid;
  return true;
}

void MuyuKeyboard::detachHid() {
  if (fHid) {
    fHid->terminate();
    OSSafeReleaseNULL(fHid);
  }
}

void MuyuKeyboard::publishHallProperties() {
  __atomic_store_n(&gDiagLidClosed, !fLidHall.readable ? -1 : fLidHall.closed ? 1 : 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gDiagTableMode, !fTableHall.readable ? -1 : fTableHall.closed ? 1 : 0, __ATOMIC_RELEASE);
  if (fLidPublish) {
    setProperty("muyu-keyboard-hall", !fLidHall.readable ? "unknown" : fLidHall.closed ? "closed" : "open");
    setProperty("muyu-keyboard-table", !fTableHall.readable ? "unknown" : fTableHall.closed ? "tablet" : "dock");
  }
}

bool MuyuKeyboard::sendPointer(const MtBatch &batch, uint32_t nowMs) {
  return fInput.sendPointer(fHid, batch, nowMs);
}

bool MuyuKeyboard::retryRelease() {
  if (!fInput.releases.pending()) return true;
  __atomic_fetch_add(&gDiagReleaseRetries, 1u, __ATOMIC_RELAXED);
  return fHid && fInput.releases.retry(*fHid);
}

void MuyuKeyboard::drainReleases() {
  if (!fHid) return;
  while (fInput.releases.pending() && fInput.releases.attempts < ReleaseQueue::kLimit) (void)retryRelease();
  // An endpoint which cannot accept a neutral report must not survive
  // into the next generation with live keys or contacts.
  if (fInput.releases.pending()) {
    detachHid();
    fInput.releases = ReleaseQueue{};
  }
}

void MuyuKeyboard::emitReleaseAll(uint32_t nowMs) {
  if (fInput.release(fHid, nowMs))
    __atomic_fetch_add(&gDiagStuckRel, 1u, __ATOMIC_RELAXED);
}

bool MuyuKeyboard::probeBootRom(BitI2c &i2c, uint8_t &bootIdOut) {
  uint8_t idCmd[2] = {};
  buildRomCmd(kRomCmdId, idCmd);
  if (i2c.write(kI2cAddr, idCmd, sizeof(idCmd)) == I2cStatus::ok) {
    uint8_t id = 0;
    if (i2c.readReg(kI2cAddr, kRegBoot, &id, 1u) == I2cStatus::ok && id == kBootIdExpected) {
      bootIdOut = id;
      return true;
    }
  }
  return false;
}

bool MuyuKeyboard::probeRuntimeFrame(BitI2c &i2c) {
  const auto rc = i2c.readReg(kI2cAddr, kRegRuntime, fFirstFrame, sizeof(fFirstFrame));
  return fProbe.accept(rc, fFirstFrame);
}

OSData *MuyuKeyboard::retainStagedFirmware(uint32_t &generation) {
  // Retain the private immutable snapshot with its generation. A second
  // allocation here used to turn low memory into "no firmware" and park
  // indefinitely even though a valid image had just been staged.
  IOLockLock(fLock);
  OSData *image = fFirmware;
  if (image) image->retain();
  generation = fFwGeneration;
  IOLockUnlock(fLock);
  return image;
}

void MuyuKeyboard::releaseStagedFirmware() {
  if (!fLock) return;
  IOLockLock(fLock);
  OSData *old = fFirmware;
  fFirmware = nullptr;
  IOLockUnlock(fLock);
  OSSafeReleaseNULL(old);
}

IOReturn MuyuKeyboard::setProperties(OSObject *properties) {
  auto *dict = OSDynamicCast(OSDictionary, properties);
  if (!dict) return IOService::setProperties(properties);
  if (auto *fwData = OSDynamicCast(OSData, dict->getObject("MuyuKeyboardFirmware"))) {
    if (dict->getCount() != 1u) return kIOReturnBadArgument;
    if (fMode == 0u || !fLock) return kIOReturnNotReady;
#ifdef KERNEL
    if (callerPrivilege(current_task()) == CallerPrivilege::None) {
      return kIOReturnNotPrivileged;
    }
#endif
    const size_t len = static_cast<size_t>(fwData->getLength());
    const uint8_t *bytes = static_cast<const uint8_t *>(fwData->getBytesNoCopy());
    constexpr size_t kMaxStagedFwBytes = kImageCodeOffset + kImageMaxCodeBytes;
    if (!bytes || len < kImageCodeOffset + 4u || len > kMaxStagedFwBytes) {
      return kIOReturnBadArgument;
    }
    OSData *copy = OSData::withBytes(bytes, static_cast<unsigned>(len));
    if (!copy) return kIOReturnNoMemory;
    if (!parseFirmwareImage(static_cast<const uint8_t *>(copy->getBytesNoCopy()), len).valid) {
      copy->release();
      return kIOReturnBadArgument;
    }
    IOLockLock(fLock);
    OSData *old = fFirmware;
    fFirmware = copy;
    ++fFwGeneration;
    IOLockWakeup(fLock, const_cast<uint32_t *>(&fSleeping), false);
    IOLockUnlock(fLock);
    OSSafeReleaseNULL(old);
    setProperty("muyu-keyboard-fw-staged", static_cast<uint64_t>(len), 32);
    return kIOReturnSuccess;
  }
  return IOService::setProperties(properties);
}

FwUploadStatus MuyuKeyboard::uploadFirmware(BitI2c &i2c, const uint8_t *image, size_t imageLen) {
  struct Ctx {
    MuyuKeyboard *self;
    BitI2c *bus;
  } ctx{this, &i2c};
  FirmwareUploadOps ops{};
  ops.ctx = &ctx;
  ops.writeBytes = [](void *p, const uint8_t *data, size_t len) -> bool {
    auto *c = static_cast<Ctx *>(p);
    return c->bus->write(kI2cAddr, data, len) == I2cStatus::ok;
  };
  ops.readBootByte = [](void *p, uint8_t *out) -> bool {
    auto *c = static_cast<Ctx *>(p);
    return c->bus->readReg(kI2cAddr, kRegBoot, out, 1u) == I2cStatus::ok;
  };
  ops.shouldAbort = [](void *p) -> bool {
    auto *c = static_cast<Ctx *>(p);
    return c->self->interrupted();
  };
  return uploadWn8030Firmware(image, imageLen, ops);
}

bool MuyuKeyboard::interrupted() const {
  return __atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&fSuspendPending, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE);
}

void MuyuKeyboard::waitUntil(uint32_t ms) {
  uint64_t deadline = 0;
  clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
  IOLockLock(fLock);
  if (!interrupted())
    IOLockSleepDeadline(fLock, const_cast<uint32_t *>(&fSleeping), deadline, THREAD_UNINT);
  IOLockUnlock(fLock);
}

void MuyuKeyboard::reportHealth() {
  const auto &c = fCover.controls;
  __atomic_store_n(&gDiagProbeReadErrors, fProbe.readErrors, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagProbeBadFrames, fProbe.badFrames, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagProbeLastStatus, fProbe.lastStatus, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagRailFault, fRails.firstError, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagRailHeld, fRails.onMask, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagRailUnknown, fRails.unconfirmed, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagRailsOn, fRails.unconfirmed ? -1 : fRails.ready() ? 1 : 0, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagReadErrors, fCover.readErrors, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagBadFrames, fCover.badFrames, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagWriteErrors, fCover.writeErrors, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagLastStatus, fCover.lastStatus, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagRecoveries, fCover.recoveries, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagBusStuck, fCover.busStuck, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagHard, fCover.hardRestarts, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagFrames, fCover.frames, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagEpoch, c.epoch, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagWritten, c.written, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagConfirmed, c.confirmed, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagAckIgnored, c.ignored, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagAckTimeouts, c.timeouts, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagAckRejected, c.rejected, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagAttachCode, static_cast<uint32_t>(fCover.attachment), __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagQueries, fCover.statusQueries, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagBlocked, fCover.blockedInputs, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagIdleFrames, fCover.idleFrames, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagDuplicates, fCover.duplicates, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagObserved, c.observed, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagForwarded, c.forwarded, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagLastCmd, c.lastOp, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagLastAck, c.lastStatus, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagEffects, c.effects, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagAmbiguous, c.ambiguous, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagWaiting, c.waiting, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagRetries, c.retries, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagBusy, c.busy, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagUnsupported, c.unsupported, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagDisconnected, c.disconnected, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagSendFailed, c.sendFailed, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagGated, fInput.pointer.gated, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagBadScans, fInput.pointer.badScans, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagScroll, fInput.pointer.scrollReports, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagMode, fInput.pointer.native ? kTouchpadMode : kMouseMode, __ATOMIC_RELAXED);
  __atomic_store_n(&gDiagState, static_cast<int32_t>(fPoll.state), __ATOMIC_RELEASE);
}

struct MuyuKeyboard::RuntimeIo {
  MuyuKeyboard &kb;
  TlmmBusCtx &pins;
  BitI2c &bus;
  uint32_t now() const { return monotonicMs(); }
  bool stopping() const { return kb.interrupted(); }
  // GPIO level is polled. We can preserve an observed request through a
  // failed read, not a pulse that ended entirely between polls.
  bool irq() const { return pins.readIrqAsserted(); }
  bool needsRelease() const { return kb.fInput.releases.pending(); }
  bool caps() const { return kb.fHid && kb.fHid->capsOn(); }
  uint32_t touch() const { return kb.fTouchpadArg; }
  uint32_t light() const { return kb.fBacklightArg; }
  bool micLight() const { return false; } // no advertised mute-light capability in this profile
  bool recover() { return bus.recover(); }
  void release() { kb.emitReleaseAll(now()); }
  I2cStatus read(uint8_t *p) { return bus.readReg(kI2cAddr, kRegRuntime, p, kFrameBytes); }
  I2cStatus write(ControlCommand op) {
    if (!validRuntimeCommand(op.cmd, op.value)) return I2cStatus::notConfigured;
    uint8_t wire[kCommandWireBytes];
    buildRuntimeCommand(op.cmd, op.value, wire);
    return bus.write(kI2cAddr, wire, sizeof(wire));
  }
  void connected(bool attached) {
    if (!attached) kb.fInput.wake = WakeFilter{};
    __atomic_store_n(&gDiagAttached, attached ? 1 : 0, __ATOMIC_RELEASE);
    kb.setProperty("muyu-keyboard-attached", attached ? kOSBooleanTrue : kOSBooleanFalse);
  }
  void input(FrameInput &fr, uint32_t nowMs) {
    kb.fInput.dispatch(fr, nowMs, *kb.fHid, kb.fTouchpadArg != 0u && kb.fHid->hasTrackpad());
  }
};

bool MuyuKeyboard::runRuntimeLoop(TlmmBusCtx &busCtx, BitI2c &i2c, bool resuming) {
  if (interrupted() || !ensureHidAttached()) return false;
  bool replacedHid = false, retryBus = false;
  RuntimeIo io{*this, busCtx, i2c};
  fCover.begin(io.now());
  __atomic_store_n(&gDiagAttached, 0, __ATOMIC_RELEASE);
  setProperty("muyu-keyboard-attached", kOSBooleanFalse);
  busCtx.armIrq();
  __atomic_store_n(&gDiagIrqArmed, 1, __ATOMIC_RELEASE);
  const uint8_t *first = fFirstFrame;
  const char *lastState = nullptr;
  while (!interrupted()) {
    if (advanceHalls(fLidHall, fTableHall, busCtx.readLidIo(), busCtx.readTableIo()))
      publishHallProperties();
    if (!retryRelease()) {
      if (fInput.releases.attempts >= ReleaseQueue::kLimit) {
        // A failed HID endpoint is not an I2C failure. Revoke the stale
        // service before retrying input, without a rail or MCU reset.
        drainReleases();
        fInput.keys = KeyStateTracker{};
        fInput.pointer = PointerStream{};
        fInput.lastButtons = 0;
        if (replacedHid || !ensureHidAttached()) break;
        replacedHid = true;
        continue;
      }
      waitUntil(PollPlan::kActiveMs);
      continue;
    }
    const uint32_t frameTime = io.now();
    MtBatch lift{};
    fInput.pointer.request(fHid->nativeMode(frameTime), frameTime, lift);
    if (!sendPointer(lift, frameTime)) continue;
    if (fInput.pointer.expired(frameTime)) {
      fInput.pointer.release(frameTime, lift);
      fInput.lastButtons = 0;
      if (!sendPointer(lift, frameTime)) continue;
    } else if (fInput.pointer.staged()) {
      // Promptly service the rest of a hybrid group even if the level
      // deasserted before the next poll. The group has an explicit deadline.
      fCover.health.pending = true;
    }
    const uint32_t wait = fCover.step(io, fPoll, first, fInput.holdsInput());
    if (first) {
      for (auto &byte : fFirstFrame) byte = 0;
      first = nullptr;
    }
    if (!wait) { retryBus = !interrupted(); break; }
    if (resuming && fCover.validated) {
      __atomic_fetch_add(&gDiagResyncs, 1u, __ATOMIC_RELAXED);
      resuming = false;
    }
    const char *state = fCover.stateName();
    if (lastState != state) {
      lastState = state;
      setProperty("muyu-keyboard-state", state);
    }
    reportHealth();
    waitUntil((fInput.releases.pending() || fInput.pointer.staged()) && wait > PollPlan::kActiveMs ? PollPlan::kActiveMs : wait);
  }
  if (interrupted()) fInput.wake.arm(fInput.keys, fInput.lastButtons | fInput.pointer.suppressClick);
  else fInput.wake = WakeFilter{};
  emitReleaseAll(io.now());
  drainReleases();
  fCover.controls.invalidate();
  fCover.attached = false;
  busCtx.parkIrq();
  __atomic_store_n(&gDiagIrqArmed, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gDiagAttached, 0, __ATOMIC_RELEASE);
  setProperty("muyu-keyboard-attached", kOSBooleanFalse);
  fPoll.state = interrupted() ? LinkState::sleeping : LinkState::recovering;
  reportHealth();
  return retryBus;
}

bool MuyuKeyboard::start(IOService *provider) {
  if (!IOService::start(provider)) return false;

  fLock = IOLockAlloc();
  if (!fLock) {
    IOLog("MuyuKeyboard: IOLockAlloc failed\n");
    return false;
  }

  fMode = bootArgU32("muyu-keyboard", 0);
  fUseEmbedded = bootArgU32("muyu-keyboard-bridge", 0) == 1u;
  fVoteRails = bootArgU32("muyu-keyboard-rails", 1) != 0;
  fLidPublish = bootArgU32("muyu-keyboard-lid", 0) != 0;
  fTouchpadArg = bootArgU32("muyu-keyboard-touchpad", 1);
  // Only an explicit 0..100 request opts into a model-dependent command.
  fBacklightArg = bootArgU32("muyu-keyboard-backlight", 101);
  IOLockLock(fLock);
  fRails.reset(fMode != 0 && fVoteRails);
  fPoll.reset(fMode != 0);
  fWorkerDone = true;
  const int32_t st = static_cast<int32_t>(fPoll.state);
  IOLockUnlock(fLock);
  __atomic_store_n(&gDiagState, st, __ATOMIC_RELEASE);
  __atomic_store_n(&gDiagRailsOn, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&gDiagFwOutcome, static_cast<int32_t>(BringupOutcome::disabled), __ATOMIC_RELEASE);

  registerSysctl();

  if (fMode == 0) {
    // Opt-in default: completely inert, zero MMIO, zero VRM votes, zero threads, zero HID devices, zero wakeups.
    setProperty("muyu-keyboard-state", "disabled");
    registerService();
    return true;
  }

  static IOPMPowerState kPowerStates[2] = {
      {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
      {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
  };
  PMinit();
  provider->joinPMtree(this);
  registerPowerDriver(this, kPowerStates, 2);
  fPmStarted = true;

  IOLockLock(fLock);
  fWorkerStarted = true;
  fWorkerDone = false;
  IOLockUnlock(fLock);

  thread_t th = nullptr;
  if (kernel_thread_start(workerEntry, this, &th) != KERN_SUCCESS) {
    IOLockLock(fLock);
    fWorkerStarted = false;
    fWorkerDone = true;
    IOLockUnlock(fLock);
    if (fPmStarted) {
      PMstop();
      fPmStarted = false;
    }
    unregisterSysctl();
    IOLockFree(fLock);
    fLock = nullptr;
    IOLog("MuyuKeyboard: failed to start worker thread\n");
    return false;
  }
  fWorker = th;
  registerService();
  return true;
}

void MuyuKeyboard::stop(IOService *provider) {
  if (fLock) {
    IOLockLock(fLock);
    __atomic_store_n(&fQuit, 1u, __ATOMIC_RELEASE);
    IOLockWakeup(fLock, const_cast<uint32_t *>(&fSleeping), false);
    while (fWorkerStarted && !fWorkerDone) {
      IOLockSleep(fLock, &fWorkerDone, THREAD_UNINT);
    }
    IOLockUnlock(fLock);
  } else {
    __atomic_store_n(&fQuit, 1u, __ATOMIC_RELEASE);
  }
  if (fWorker) {
    thread_deallocate(fWorker);
    fWorker = nullptr;
  }
  if (fMode != 0u && fVoteRails) {
    (void)fRails.powerOff(kernelVrmOps());
    reportHealth();
  }
  releaseStagedFirmware();
  drainReleases();
  detachHid();
  releaseMapping();
  if (fPmStarted) {
    PMstop();
    fPmStarted = false;
  }
  unregisterSysctl();
  if (fLock) {
    IOLockFree(fLock);
    fLock = nullptr;
  }
  IOService::stop(provider);
}

IOReturn MuyuKeyboard::setPowerState(unsigned long powerStateOrdinal, IOService *) {
  // Existing PM contract: the notification is asynchronous, and this ACK
  // does not certify that the last transfer, HID release or rail drop has
  // finished. Verify physical quiescence separately on the device.
  if (!fLock || !fMode) return kIOPMAckImplied;
  IOLockLock(fLock);
  const uint32_t next = powerStateOrdinal ? 0u : 1u;
  if (__atomic_exchange_n(&fSleeping, next, __ATOMIC_ACQ_REL) != next) {
    // Preserve an OFF even if ON overtakes the worker. The worker alone owns
    // the planner, transfer deadlines and all GPIO transitions.
    if (next) __atomic_store_n(&fSuspendPending, 1u, __ATOMIC_RELEASE);
    IOLockWakeup(fLock, const_cast<uint32_t *>(&fSleeping), false);
  }
  IOLockUnlock(fLock);
  return kIOPMAckImplied;
}

void MuyuKeyboard::releaseMapping() {
  if (fTlmmMap) {
    fTlmmMap->release();
    fTlmmMap = nullptr;
    fTlmmVa = 0;
  }
}

void MuyuKeyboard::finishWorker() {
  // Always drop the 2 MiB TLMM mapping before signaling completion.
  releaseMapping();
  if (fLock) {
    IOLockLock(fLock);
    fWorkerDone = true;
    IOLockWakeup(fLock, &fWorkerDone, false);
    IOLockUnlock(fLock);
  }
}

void MuyuKeyboard::workerEntry(void *arg, wait_result_t) {
  auto *self = static_cast<MuyuKeyboard *>(arg);
  self->worker();
  self->finishWorker();
}

void MuyuKeyboard::worker() {
#ifdef KERNEL
  thread_set_thread_name(current_thread(), "muyu-keyboard");
#endif
  IODeviceMemory *mem = IODeviceMemory::withRange(kTlmmBase, kTlmmWindowSize);
  if (!mem) {
    IOLockLock(fLock);
    fPoll.noteProbeFailure();
    fPoll.noteProbeFailure();
    fPoll.noteProbeFailure();
    const int32_t st = static_cast<int32_t>(fPoll.state);
    IOLockUnlock(fLock);
    __atomic_store_n(&gDiagState, st, __ATOMIC_RELEASE);
    IOLog("MuyuKeyboard: TLMM map unavailable; parked\n");
    return;
  }
  fTlmmMap = mem->map(kIOMapInhibitCache);
  mem->release();
  if (!fTlmmMap) {
    IOLockLock(fLock);
    fPoll.noteProbeFailure();
    fPoll.noteProbeFailure();
    fPoll.noteProbeFailure();
    const int32_t st = static_cast<int32_t>(fPoll.state);
    IOLockUnlock(fLock);
    __atomic_store_n(&gDiagState, st, __ATOMIC_RELEASE);
    IOLog("MuyuKeyboard: TLMM VA map failed; parked\n");
    return;
  }
  fTlmmVa = fTlmmMap->getVirtualAddress();

  TlmmBusCtx busCtx{fTlmmVa};
  unsigned restarts = 0;
  bool resuming = false;
  const KeyboardVrmOps vrmOps = kernelVrmOps();
  while (!__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE)) {
    IOLockLock(fLock);
    if (__atomic_exchange_n(&fSuspendPending, 0u, __ATOMIC_ACQ_REL) ||
        __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE)) {
      fPoll.noteSleep(true);
      __atomic_fetch_add(&gDiagSleepCycles, 1u, __ATOMIC_RELAXED);
      reportHealth();
      while (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) && !__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE))
        IOLockSleep(fLock, const_cast<uint32_t *>(&fSleeping), THREAD_UNINT);
      restarts = 0;
      resuming = true;
      fLidHall.initialized = fTableHall.initialized = false;
    }
    uint32_t firmware = fFwGeneration;
    IOLockUnlock(fLock);
    if (interrupted()) continue;
    (void)advanceHalls(fLidHall, fTableHall, busCtx.readLidIo(), busCtx.readTableIo());
    publishHallProperties();
    busCtx.saveAndEnterGpioMode();
    LineIo io{&busCtx, busSda, busScl, busReadSda, busReadScl, busDelayUs};
    BitI2c i2c;
    i2c.configure(io, 2u, 2000u);
    setProperty("muyu-keyboard-state", "probing");

    struct BringupCtx {
      MuyuKeyboard *self;
      BitI2c *bus;
      TlmmBusCtx *pins;
      bool reset;
    } bCtx{this, &i2c, &busCtx, (resuming && fHid != nullptr) || restarts != 0u};

    KeyboardBringupOps bOps{};
    bOps.ctx = &bCtx;
    bOps.probeBootRom = [](void *p, uint8_t *idOut) -> bool {
      auto *c = static_cast<BringupCtx *>(p);
      if (c->reset) {
        c->reset = false;
        c->pins->pulseResetPin();
        if (c->self->interrupted()) return false;
      }
      uint8_t id = 0;
      if (!c->self->probeBootRom(*c->bus, id)) return false;
      if (idOut) *idOut = id;
      return true;
    };
    bOps.probeRuntime = [](void *p) -> bool {
      auto *c = static_cast<BringupCtx *>(p);
      return !c->self->interrupted() && c->self->probeRuntimeFrame(*c->bus);
    };
    bOps.uploadFirmware = [](void *p, const uint8_t *img, size_t len) -> FwUploadStatus {
      auto *c = static_cast<BringupCtx *>(p);
      return c->self->uploadFirmware(*c->bus, img, len);
    };
    bOps.shouldAbort = [](void *p) -> bool {
      auto *c = static_cast<BringupCtx *>(p);
      return c->self->interrupted();
    };
    bOps.delayMs = [](void *, uint32_t ms) { IOSleep(ms); };

    busCtx.setSleepPin(false);
    KeyboardBringupResult bRes{};
    for (;;) {
      OSData *staged = retainStagedFirmware(firmware);
      const uint8_t *embedded = nullptr;
      size_t embeddedSize = 0;
#ifdef MUYU_KEYBOARD_HAS_EMBEDDED_FW
      embedded = muyu_keyboard_firmware;
      embeddedSize = muyu_keyboard_firmware_size;
#endif
      const auto image = selectBridgeImage(staged ? static_cast<const uint8_t *>(staged->getBytesNoCopy()) : nullptr,
                                           staged ? staged->getLength() : 0u, embedded, embeddedSize, fUseEmbedded);
      __atomic_store_n(&gDiagSource, static_cast<uint32_t>(image.source), __ATOMIC_RELAXED);
      bRes = runKeyboardBringup(fMode, fVoteRails, image.bytes, image.size, fRails, vrmOps, fPoll, bOps);
      OSSafeReleaseNULL(staged);
      __atomic_store_n(&gDiagBootId, bRes.bootId, __ATOMIC_RELAXED);
      __atomic_fetch_add(&gDiagProbeErrs, bRes.probeErrors, __ATOMIC_RELAXED);
      __atomic_store_n(&gDiagRailsOn, fRails.unconfirmed ? -1 : fRails.ready() ? 1 : 0, __ATOMIC_RELEASE);
      __atomic_store_n(&gDiagFwOutcome, static_cast<int32_t>(bRes.outcome), __ATOMIC_RELEASE);
      if (bRes.outcome != BringupOutcome::romAwaitingFirmware || interrupted()) break;

      // Stay in ROM, with the existing rails and sleep pin, until a validated
      // image is staged. Check the generation under the same lock as staging.
      setProperty("muyu-keyboard-state", "rom-awaiting-fw");
      setProperty("muyu-keyboard-attached", kOSBooleanFalse);
      __atomic_store_n(&gDiagAttached, 0, __ATOMIC_RELEASE);
      reportHealth();
      IOLockLock(fLock);
      while (firmware == fFwGeneration && !interrupted())
        IOLockSleep(fLock, const_cast<uint32_t *>(&fSleeping), THREAD_UNINT);
      firmware = fFwGeneration;
      IOLockUnlock(fLock);
      if (interrupted()) break;
    }

    const bool runtime = bRes.outcome == BringupOutcome::runtimeAlreadyAlive ||
                         bRes.outcome == BringupOutcome::fwUploadedAndRunning;
    bool retryBus = false;
    if (runtime) {
      retryBus = runRuntimeLoop(busCtx, i2c, resuming);
      resuming = false;
    }
    busCtx.setSleepPin(true);
    busCtx.restore();
    const auto off = fRails.powerOff(vrmOps);
    __atomic_store_n(&gDiagRailsOn, off == PowerRailStatus::ok ? 0 : -1, __ATOMIC_RELEASE);
    if (interrupted()) {
      setProperty("muyu-keyboard-state", "sleeping");
      continue;
    }
    if (retryBus && restarts == 0u && off == PowerRailStatus::ok) {
      // One bounded reload for an established runtime. Repeated boot successes
      // without a usable runtime cannot start an unbounded reset loop.
      ++restarts;
      ++fCover.hardRestarts;
      fPoll.state = LinkState::recovering;
      reportHealth();
      setProperty("muyu-keyboard-state", "recovering");
      waitUntil(250u);
      continue;
    }
    fPoll.state = LinkState::absentParked;
    reportHealth();
    __atomic_store_n(&gDiagAttached, 0, __ATOMIC_RELEASE);
    setProperty("muyu-keyboard-attached", kOSBooleanFalse);
    setProperty("muyu-keyboard-state",
                bRes.outcome == BringupOutcome::fwUploadFailed ? "fw-upload-failed" :
                runtime ? "runtime-parked" : "absent-parked");
    busCtx.restoreIrq();
    busCtx.restoreSleepPin();
    // No timer while absent or waiting for legitimate firmware. Staging a
    // corrected image or a real power transition supplies a new probe budget.
    IOLockLock(fLock);
    while (!interrupted() && firmware == fFwGeneration)
      IOLockSleep(fLock, const_cast<uint32_t *>(&fSleeping), THREAD_UNINT);
    IOLockUnlock(fLock);
    restarts = 0;
  }
  busCtx.restoreIrq();
  busCtx.restoreSleepPin();
}
