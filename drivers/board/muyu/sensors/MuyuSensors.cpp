// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// MuyuSensors: opt-in native IOKit driver for Xiaomi Pad 7 Pro (muyu, SM8635)
// ADSP/SLPI sensor subsystem:
//   - QSH ALS ("ambient_light") auto-brightness + QSH RGB/CCT ("rgb") True Tone
//     feeding native AppleVendor 0xFF00 / 0x04 IOHIDEventService for macOS
//     CoreBrightness with full IOHIDEvent::ambientLightSensorEvent dispatch
//     (ALSSensorType=8, SensorLocation=0x0101, crgb=1, kIOHIDEventColorSpaceXYZ
//     + ColorTemperature + Illuminance when "rgb" is active, with automatic
//     graceful fallback to lux-only ch0=raw_adc events if "rgb" is absent/fails,
//     100/99/250 ms integration times, 32-bit HBM lux, and wake replay).
//   - QSH IMU accelerometer ("accel") orientation reporting reusing SensorsCore.c
//     integer hysteresis filtering (ready for auto-rotation consumers)
//   - Clean s2idle pause/resume (disables streams & suppresses QRTR TX while sleeping
//     while the DSP may still have independent power clients)
//   - Zero-poll read-only `kern.unixnu_als_diag` telemetry
//
// Architecture note (live-fdt.dts):
//   SM8635 has NO separate slpi_pas remoteproc. Sensors run on adsp_pas@03000000
//   using adspslpi_region@9d400000 (69 MiB) and qcom,fastrpc-adsp-sensors-pdr
//   (compute_cb12, pd-type=2, SIDs 0x1005/0x1045).
//
// Boot arguments:
//   muyu-sensors=0: completely inert — no hardware access, no worker
//                   thread, no QRTR ports, no HID service, zero wakeups.
//                   Only registers read-only `kern.unixnu_als_diag`.
//                   (Default 0 on 4K builds; 1 on mixed16k builds via MUYU_SENSORS_DEFAULT.)
//   muyu-sensors=1: activates IPCRTR/QRTR sensor ports (ALS + RGB/CCT + accel),
//                   publishes 0xFF00/0x04 IOHIDEventService, and manages
//                   s2idle pause/resume cleanly.
//   muyu-sensors-apss=1: use the APSS client identity for all requests,
//                   including SUID lookup and DISABLE. Delivery stays NO_WAKEUP.
//   muyu-sensors-truetone=0|1:
//                   controls QSH "rgb" subscription & CoreBrightness "crgb"/XYZ
//                   True Tone reporting (default 1 with automatic graceful fallback
//                   to lux-only if QSH "rgb" SUID is absent or fails).
//   muyu-sensors-rgb-layout=0..5:
//                   optional QSH "rgb" channel layout override (0=auto, 1=cct0,
//                   2=rgb012, 3=cct3, 4=cct4, 5=cct5; default 0).
#ifndef MUYU_SENSORS_DEFAULT
#define MUYU_SENSORS_DEFAULT 0
#endif
#ifndef MUYU_SENSORS_TRUETONE_DEFAULT
#define MUYU_SENSORS_TRUETONE_DEFAULT 1
#endif
#include "MuyuAlsHidCore.h"
#include "MuyuAlsDelivery.h"
#include "MuyuAutoStream.h"
#include "MuyuSuidDiscovery.h"
#include "QcomQshAls.h"
#include "SensorsBoardMuyu.h"
#include "SensorsColour.h"
#include "SensorsCore.h"

#ifdef MUYU_ALS_STUB_NO_EVENT
#error "MUYU_ALS_STUB_NO_EVENT is forbidden; MuyuAlsHidService requires real IOHIDEvent dispatch"
#endif

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/hid/IOHIDEvent.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/hidevent/IOHIDEventService.h>
#pragma clang diagnostic pop
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

#ifndef _IOKIT_HID_IOHIDEVENT_H
#error "drivers/common/hid/IOKit/hid/IOHIDEvent.h must supply real IOHIDEvent"
#endif
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#ifdef KERNEL
extern "C" void thread_set_thread_name(thread_t thread, const char *name);
SYSCTL_DECL(_kern);
#endif

// MuyuAdspCore exported sensor transport ABI (declared without including drivers/soc/adsp).
struct MuyuAdspSensorsStatusAbi {
  int32_t enabled;
  int32_t paused;
  int32_t qrtrStage;
  int32_t qrtrStats[16];
  char qrtrText[96];
  uint32_t servlocAnswered;
  int32_t fastrpcStats[16];
  uint16_t fastrpcSidA;
  uint16_t fastrpcSidB;
  uint32_t fastrpcPdType;
  char fastrpcNote[80];
  char fastrpcPack[128];
  char fastrpcLastLine[160];
  char fastrpcLog[1024];
};

typedef void (*MuyuAdspQrtrRxFn)(void *context, uint32_t port, uint32_t node, uint32_t from_port,
                                 const uint8_t *data, uint32_t length);
typedef void (*MuyuAdspQrtrSvcFn)(void *context, uint32_t service, uint32_t instance,
                                  uint32_t node, uint32_t port, int added);

extern "C" {
int muyu_adsp_sensors_enabled(void);
int muyu_adsp_qrtr_register_port(uint32_t service, uint32_t instance, uint32_t port,
                                 MuyuAdspQrtrRxFn receive, void *context);
int muyu_adsp_qrtr_unregister_port(uint32_t port);
int muyu_adsp_qrtr_send_data(uint32_t from_port, uint32_t node, uint32_t port,
                             const uint8_t *data, uint32_t length);
int muyu_adsp_qrtr_find_remote(uint32_t service, uint32_t *node_out, uint32_t *port_out);
void muyu_adsp_qrtr_set_service_hook(MuyuAdspQrtrSvcFn hook, void *context);
void muyu_adsp_sensors_set_power_paused(int paused);
void muyu_adsp_sensors_get_status(MuyuAdspSensorsStatusAbi *out);
int muyu_adsp_fastrpc_step(int step);

// Exported zero-poll telemetry symbols matching UniXNU-sheng 40f37b0.
volatile int32_t native_als_stats[16] = {};
volatile int32_t native_qrtr_stats[16] = {};
char native_qrtr_text[96] = {};
volatile int32_t native_tftp_stats[8] = {};
volatile int32_t native_fastrpc_stats[16] = {};
// [0] stage, [1] reports_in, [2] events_dispatched (live IOHIDEvent), [3] copy_events,
// [4] report_interval_sets, [5] last_lux, [6] report_interval_us, [7] wake_replays
volatile int32_t native_als_hid_stats[8] = {};
// [0] en, [1] port_ok, [2] suid (0=pend 1=ok -1=absent), [3] stream_state, [4] rx_ind,
// [5] valid_smp, [6] last_cct_k, [7] src_mode, [8] data_cnt, [9] data_total, [10] errs, [11] color_ev
volatile int32_t native_rgb_stats[12] = {};
}

// ---- Native macOS 0xFF00 / 0x04 AppleVendor ALS IOHIDEventService ----
class MuyuAlsHidService : public IOHIDEventService {
  OSDeclareDefaultStructors(MuyuAlsHidService)

 public:
  IOWorkLoop *getWorkLoop() const override { return fWorkLoop; }
  bool handleStart(IOService *provider) override;
  void handleStop(IOService *provider) override;
  void free() override;

  OSString *getTransport() override { return fTransport; }
  OSString *getManufacturer() override { return fManufacturer; }
  OSString *getProduct() override { return fProduct; }
  UInt32 getLocationID() override { return 5u; }
  UInt32 getVendorID() override { return 0u; }
  UInt32 getProductID() override { return 0u; }
  UInt32 getPrimaryUsagePage() override { return MUYU_ALS_HID_USAGE_PAGE_APPLE_VENDOR; }
  UInt32 getPrimaryUsage() override { return MUYU_ALS_HID_USAGE_ALS; }
  UInt32 getReportInterval() override;
  IOReturn setSystemProperties(OSDictionary *properties) override;

  IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override;
  IOHIDEvent *copyMatchingEvent(OSDictionary *matching) override;

  void configureTrueTone(bool enabled) { fTrueToneEnabled = enabled; }
  void setColorAvailable(bool available);
  void resetSource();
  void onAlsSample(uint32_t lux, double luxD, uint32_t rawAdc, bool forceReplay = false);
  void onColorSample(const SensorsQshRgbDecoded &decoded, bool forceReplay = false);
  void replayOnWake();
  void setSuspended(bool suspended);

 private:
  static void timerFired(OSObject *owner, IOTimerEventSource *);
  static uint64_t nowMs();
  static IOHIDEvent *makeAlsEvent(uint32_t lux, double luxD, const MuyuAlsChannels &ch,
                                  bool useColor, double kelvin, const double xyzUnit[3]);
  void publishContainerID();
  void flushPending();
  void schedulePending(uint32_t delayMs = 0, uint64_t generation = 0);

  IOWorkLoop *fWorkLoop = nullptr;
  IOTimerEventSource *fTimer = nullptr;
  IOLock *fLock = nullptr;
  OSString *fTransport = nullptr;
  OSString *fManufacturer = nullptr;
  OSString *fProduct = nullptr;
  MuyuAlsHidFilter fFilter{};
  muyusensors::AlsDelivery fPending{};
  uint32_t fAllocationErrors = 0;
  uint32_t fLastLux = 0u;
  double fLastLuxD = 0.0;
  uint32_t fLastRawAdc = 0u;
  MuyuAlsChannels fLastCh{};
  bool fHasSample = false;
  bool fTrueToneEnabled = false;
  bool fColorAvailable = false;
  MuyuAlsCrgbGate fCrgbGate{};
  bool fHasColor = false;
  double fLastKelvin = 0.0;
  double fLastXyzUnit[3] = {0.0, 0.0, 0.0};
  uint32_t fLastCctK = 0u;
  uint32_t fEventsDispatched = 0u;
  uint32_t fColorEventsDispatched = 0u;
  uint32_t fCopyEventCount = 0u;
  uint32_t fCopyMatchingEventCount = 0u;
  uint32_t fReportIntervalSetCount = 0u;
  uint32_t fWakeReplayCount = 0u;
};

OSDefineMetaClassAndStructors(MuyuAlsHidService, IOHIDEventService)

uint64_t MuyuAlsHidService::nowMs() {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ULL;
}

void MuyuAlsHidService::publishContainerID() {
  // Prefer pairing with the built-in NativeGopDisplay IOMFBUUID (skipping fake external displays).
  bool paired = false;
  if (OSDictionary *match = IOService::serviceMatching("NativeGopDisplay")) {
    if (OSIterator *it = IOService::getMatchingServices(match)) {
      while (OSObject *obj = it->getNextObject()) {
        IOService *disp = OSDynamicCast(IOService, obj);
        if (!disp) continue;
        OSObject *fake = disp->copyProperty("piano-dp-fake");
        const bool isFake = (fake == kOSBooleanTrue);
        OSSafeReleaseNULL(fake);
        if (isFake) continue;
        OSObject *prop = disp->copyProperty("IOMFBUUID");
        if (OSString *uuid = OSDynamicCast(OSString, prop)) {
          if (uuid->getLength() > 0u) {
            setProperty("kUSBContainerID", uuid);
            paired = true;
          }
        }
        OSSafeReleaseNULL(prop);
        if (paired) break;
      }
      it->release();
    }
    match->release();
  }
  if (paired) return;

  uint64_t seed = 0;
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
    if (id && id->getLength() >= sizeof(seed)) {
      memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
    }
    chosen->release();
  }
  char uuid[37];
  muyu_als_format_container_uuid(seed, uuid);
  setProperty("kUSBContainerID", uuid);
}

void MuyuAlsHidService::timerFired(OSObject *owner, IOTimerEventSource *) {
  if (auto *self = OSDynamicCast(MuyuAlsHidService, owner)) self->flushPending();
}

IOHIDEvent *MuyuAlsHidService::makeAlsEvent(uint32_t lux, double luxD, const MuyuAlsChannels &ch,
                                            bool useColor, double kelvin, const double xyzUnit[3]) {
  const uint64_t now = mach_absolute_time();
  if (useColor && sensors_colour_kelvin_valid(kelvin)) {
    double xyz[3];
    sensors_colour_scale_xyz(xyzUnit, luxD, xyz);
    IOHIDEvent *event = IOHIDEvent::ambientLightSensorEvent(
        now, lux, kIOHIDEventColorSpaceXYZ, xyz[0], xyz[1], xyz[2], 0u);
    if (event) {
      event->setDoubleValue(kIOHIDEventFieldAmbientLightSensorColorTemperature, kelvin);
      event->setDoubleValue(kIOHIDEventFieldAmbientLightSensorIlluminance, luxD);
    }
    return event;
  }
  return IOHIDEvent::ambientLightSensorEvent(now, lux, ch.ch0, ch.ch1, ch.ch2, ch.ch3, 0u);
}

void MuyuAlsHidService::setColorAvailable(bool available) {
  if (!fLock || !fTrueToneEnabled) return;
  bool changed = false;
  bool publishCrgb = false, fire = false;
  IOLockLock(fLock);
  fColorAvailable = available;
  if (available) {
    changed = (muyu_als_crgb_gate_on_sample(&fCrgbGate, 1) != 0);
  } else {
    fHasColor = false;
    fLastKelvin = 0.0;
    fLastCctK = 0u;
    fLastXyzUnit[0] = 0.0;
    fLastXyzUnit[1] = 0.0;
    fLastXyzUnit[2] = 0.0;
    changed = (muyu_als_crgb_gate_on_fallback(&fCrgbGate) != 0);
    if (changed && !fFilter.suspended) {
      // An on-change ALS may never repeat a steady sample after RGB loss.
      if (fPending.valid) fPending.refresh();
      else if (fHasSample && fFilter.last_has_color) fPending.submit(fLastLux, fLastLuxD, fLastRawAdc, false);
      fire = fPending.valid;
    }
  }
  publishCrgb = (muyu_als_crgb_gate_is_published(&fCrgbGate) != 0);
  IOLockUnlock(fLock);
  if (!changed) return;
  if (muyu_als_should_publish_crgb(fTrueToneEnabled ? 1 : 0, publishCrgb ? 1 : 0)) {
    setProperty("crgb", static_cast<unsigned long long>(MUYU_ALS_HID_CRGB_SUPPORTED), 32);
    setProperty("ColorSupportState", "active-rgb");
  } else {
    removeProperty("crgb");
    removeProperty("CurrentColorTemperature");
    setProperty("ColorSupportState", "fallback-lux-only");
  }
  if (fire) schedulePending();
}

void MuyuAlsHidService::resetSource() {
  if (!fLock) return;
  IOLockLock(fLock);
  fPending.clear();
  fHasSample = fHasColor = fColorAvailable = false;
  fFilter.has_dispatched = 0;
  muyu_als_crgb_gate_init(&fCrgbGate, fTrueToneEnabled);
  IOLockUnlock(fLock);
  removeProperty("CurrentLux");
  removeProperty("CurrentLuxValue");
  removeProperty("RawAdc");
  removeProperty("CurrentColorTemperature");
  removeProperty("crgb");
  if (fTrueToneEnabled) setProperty("ColorSupportState", "awaiting-rgb");
}

void MuyuAlsHidService::schedulePending(uint32_t delayMs, uint64_t generation) {
  IOLockLock(fLock);
  auto *timer = fPending.valid && !fFilter.suspended ? fTimer : nullptr;
  if (timer) timer->retain();
  IOLockUnlock(fLock);
  if (!timer) return;
  if (delayMs) {
    timer->setTimeoutMS(delayMs);
    // A new sample may have requested an immediate flush while we were
    // scheduling a delay for the old one. Never postpone the new sample.
    IOLockLock(fLock);
    const bool superseded = fPending.valid && generation != fPending.generation;
    IOLockUnlock(fLock);
    if (superseded) timer->setTimeoutUS(1);
  } else timer->setTimeoutUS(1);
  timer->release();
}

void MuyuAlsHidService::flushPending() {
  if (!fLock) return;
  const uint64_t ms = nowMs();
  IOLockLock(fLock);
  if (!fPending.valid || fFilter.suspended) {
    IOLockUnlock(fLock);
    return;
  }
  const uint32_t lux = fPending.lux, rawAdc = fPending.adc;
  const double luxD = fPending.exact;
  const bool forceReplay = fPending.force;
  MuyuAlsChannels ch{};
  muyu_als_derive_channels(lux, rawAdc, &ch);
  fLastLux = lux;
  fLastLuxD = luxD;
  fLastRawAdc = rawAdc;
  fLastCh = ch;
  fHasSample = true;
  const bool useColor = fTrueToneEnabled && fColorAvailable && fHasColor &&
                        sensors_colour_kelvin_valid(fLastKelvin);
  const double kelvin = useColor ? fLastKelvin : 0.0;
  const uint32_t cctK = useColor ? fLastCctK : 0u;
  const double xyzUnit[3] = {fLastXyzUnit[0], fLastXyzUnit[1], fLastXyzUnit[2]};
  auto attempt = fPending.prepare(fFilter, useColor, cctK, ms);
  IOLockUnlock(fLock);
  __atomic_store_n(&native_als_hid_stats[5], static_cast<int32_t>(lux), __ATOMIC_RELAXED);
  if (!attempt.emit) {
    if (attempt.delayMs) schedulePending(attempt.delayMs, attempt.generation);
    return;
  }

  IOHIDEvent *event = makeAlsEvent(lux, luxD, ch, useColor, kelvin, xyzUnit);
  IOLockLock(fLock);
  const bool send = fPending.finish(attempt, fFilter, event != nullptr);
  const uint64_t current = fPending.generation;
  IOLockUnlock(fLock);
  if (!event) {
    const uint32_t errors = __atomic_add_fetch(&fAllocationErrors, 1u, __ATOMIC_RELAXED);
    setProperty("EventAllocationErrors", static_cast<unsigned long long>(errors), 32);
    if (attempt.delayMs) schedulePending(attempt.delayMs, current);
    return;
  }
  if (!send) {
    event->release();
    return;
  }
  setProperty("CurrentLux", static_cast<unsigned long long>(lux), 32);
  setProperty("CurrentLuxValue", static_cast<unsigned long long>(lux), 32);
  setProperty("RawAdc", static_cast<unsigned long long>(rawAdc), 32);
  if (useColor) setProperty("CurrentColorTemperature", static_cast<unsigned long long>(cctK), 32);
  dispatchEvent(event, 0u);
  event->release();
  const uint32_t dispatched = __atomic_add_fetch(&fEventsDispatched, 1u, __ATOMIC_RELAXED);
  __atomic_fetch_add(&native_als_hid_stats[2], 1, __ATOMIC_RELAXED);
  setProperty("EventsDispatched", static_cast<unsigned long long>(dispatched), 32);
  if (useColor) {
    const uint32_t colorDispatched =
        __atomic_add_fetch(&fColorEventsDispatched, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_rgb_stats[11], 1, __ATOMIC_RELAXED);
    setProperty("ColorEventsDispatched", static_cast<unsigned long long>(colorDispatched), 32);
  }
  if (forceReplay) {
    const uint32_t replays = __atomic_add_fetch(&fWakeReplayCount, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_als_hid_stats[7], 1, __ATOMIC_RELAXED);
    setProperty("WakeReplayCount", static_cast<unsigned long long>(replays), 32);
  }
}

bool MuyuAlsHidService::handleStart(IOService *provider) {
  if (!IOHIDEventService::handleStart(provider)) return false;

  fLock = IOLockAlloc();
  fWorkLoop = IOWorkLoop::workLoop();
  if (!fLock || !fWorkLoop) return false;

  fTimer = IOTimerEventSource::timerEventSource(this, &MuyuAlsHidService::timerFired);
  if (!fTimer || fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) {
    OSSafeReleaseNULL(fTimer);
    return false;
  }

  fTransport = OSString::withCString("ADSP");
  fManufacturer = OSString::withCString("Xiaomi");
  fProduct = OSString::withCString("als");
  if (!fTransport || !fManufacturer || !fProduct) return false;

  muyu_als_hid_filter_init(&fFilter, MUYU_ALS_HID_DEFAULT_INTERVAL_US);
  muyu_als_crgb_gate_init(&fCrgbGate, fTrueToneEnabled ? 1 : 0);

  setProperty("Built-In", true);
  setProperty("HIDServiceSupport", true);
  setProperty("PrimaryUsagePage", static_cast<unsigned long long>(MUYU_ALS_HID_USAGE_PAGE_APPLE_VENDOR), 32);
  setProperty("PrimaryUsage", static_cast<unsigned long long>(MUYU_ALS_HID_USAGE_ALS), 32);
  setProperty("Orientation", static_cast<unsigned long long>(MUYU_ALS_HID_ORIENTATION_NORTH), 32);
  setProperty("Placement", static_cast<unsigned long long>(MUYU_ALS_HID_PLACEMENT_FRONT), 32);
  setProperty("SensorLocation", static_cast<unsigned long long>(MUYU_ALS_HID_LOCATION_FRONT), 32);
  setProperty("ALSSensorType", static_cast<unsigned long long>(MUYU_ALS_HID_SENSOR_TYPE), 32);
  setProperty("ALSFastIntegrationTime", static_cast<unsigned long long>(MUYU_ALS_HID_FAST_INTEGRATION_US), 32);
  setProperty("ALSSuperFastIntegrationTime", static_cast<unsigned long long>(MUYU_ALS_HID_SUPER_FAST_INTEGRATION_US), 32);
  setProperty("ALSSlowIntegrationTime", static_cast<unsigned long long>(MUYU_ALS_HID_SLOW_INTEGRATION_US), 32);
  setProperty("ReportInterval", static_cast<unsigned long long>(fFilter.report_interval_us), 32);
  setProperty("SensorPropertySupported", static_cast<unsigned long long>(MUYU_ALS_HID_SENSOR_PROP_REPORT_INT), 32);
  setProperty("TrueToneEnabled", fTrueToneEnabled);
  if (fTrueToneEnabled) {
    // Do NOT publish "crgb"=1 at startup/probe before QSH "rgb" produces a valid
    // sample; setColorAvailable(true) publishes "crgb"=1 only after the first
    // valid decoded "rgb" sample arrives so CoreBrightness is never misled when
    // "rgb" is silent or absent.
    setProperty("ColorSupportState", "awaiting-rgb");
    setProperty("CurrentColorTemperature", 0ULL, 32);
    setProperty("ColorEventsDispatched", 0ULL, 32);
  } else {
    setProperty("ColorSupportState", "disabled");
  }
  setProperty("HIDEventDispatchMode", "live-iohidevent");
  setProperty("EventsDispatched", 0ULL, 32);
  setProperty("EventAllocationErrors", 0ULL, 32);
  setProperty("CopyEventCount", 0ULL, 32);
  setProperty("CopyMatchingEventCount", 0ULL, 32);
  setProperty("ReportIntervalSetCount", 0ULL, 32);
  setProperty("WakeReplayCount", 0ULL, 32);
  publishContainerID();

  __atomic_store_n(&native_als_hid_stats[6], static_cast<int32_t>(fFilter.report_interval_us), __ATOMIC_RELAXED);
  __atomic_store_n(&native_als_hid_stats[0], 1, __ATOMIC_RELAXED);
  return true;
}

void MuyuAlsHidService::handleStop(IOService *provider) {
  __atomic_store_n(&native_als_hid_stats[0], 0, __ATOMIC_RELAXED);
  if (fLock) IOLockLock(fLock);
  auto *timer = fTimer;
  fTimer = nullptr;
  fPending.clear();
  fFilter.suspended = 1;
  if (fLock) IOLockUnlock(fLock);
  if (timer) {
    timer->cancelTimeout();
    if (fWorkLoop) fWorkLoop->removeEventSource(timer);
    timer->release();
  }
  IOHIDEventService::handleStop(provider);
}

void MuyuAlsHidService::free() {
  if (fTimer) {
    fTimer->cancelTimeout();
    if (fWorkLoop) fWorkLoop->removeEventSource(fTimer);
    OSSafeReleaseNULL(fTimer);
  }
  OSSafeReleaseNULL(fTransport);
  OSSafeReleaseNULL(fManufacturer);
  OSSafeReleaseNULL(fProduct);
  OSSafeReleaseNULL(fWorkLoop);
  if (fLock) {
    IOLockFree(fLock);
    fLock = nullptr;
  }
  IOHIDEventService::free();
}

UInt32 MuyuAlsHidService::getReportInterval() {
  if (!fLock) return MUYU_ALS_HID_DEFAULT_INTERVAL_US;
  IOLockLock(fLock);
  const UInt32 interval = fFilter.report_interval_us;
  IOLockUnlock(fLock);
  return interval;
}

IOReturn MuyuAlsHidService::setSystemProperties(OSDictionary *properties) {
  if (properties && fLock) {
    if (OSNumber *ri = OSDynamicCast(OSNumber, properties->getObject("ReportInterval"))) {
      const uint32_t clamped = muyu_als_clamp_report_interval_us(ri->unsigned32BitValue());
      IOLockLock(fLock);
      muyu_als_hid_filter_set_interval(&fFilter, clamped);
      const bool pending = fPending.valid;
      IOLockUnlock(fLock);
      if (pending) schedulePending();
      setProperty("ReportInterval", static_cast<unsigned long long>(clamped), 32);
      const uint32_t sets = __atomic_add_fetch(&fReportIntervalSetCount, 1u, __ATOMIC_RELAXED);
      setProperty("ReportIntervalSetCount", static_cast<unsigned long long>(sets), 32);
      __atomic_fetch_add(&native_als_hid_stats[4], 1, __ATOMIC_RELAXED);
      __atomic_store_n(&native_als_hid_stats[6], static_cast<int32_t>(clamped), __ATOMIC_RELAXED);
    }
  }
  return IOHIDEventService::setSystemProperties(properties);
}

IOHIDEvent *MuyuAlsHidService::copyEvent(IOHIDEventType type, IOHIDEvent *, IOOptionBits) {
  if (type != kIOHIDEventTypeAmbientLightSensor || !fLock) return nullptr;
  IOLockLock(fLock);
  const bool ok = fHasSample;
  const uint32_t lux = fLastLux;
  const double luxD = fLastLuxD;
  const MuyuAlsChannels ch = fLastCh;
  const bool useColor = fTrueToneEnabled && fColorAvailable && fHasColor &&
                        sensors_colour_kelvin_valid(fLastKelvin);
  const double kelvin = useColor ? fLastKelvin : 0.0;
  const double xyzUnit[3] = {fLastXyzUnit[0], fLastXyzUnit[1], fLastXyzUnit[2]};
  IOLockUnlock(fLock);
  if (!ok) return nullptr;
  IOHIDEvent *event = makeAlsEvent(lux, luxD, ch, useColor, kelvin, xyzUnit);
  if (!event) return nullptr;
  const uint32_t copies = __atomic_add_fetch(&fCopyEventCount, 1u, __ATOMIC_RELAXED);
  setProperty("CopyEventCount", static_cast<unsigned long long>(copies), 32);
  __atomic_fetch_add(&native_als_hid_stats[3], 1, __ATOMIC_RELAXED);
  return event;
}

IOHIDEvent *MuyuAlsHidService::copyMatchingEvent(OSDictionary *matching) {
  int hasType = 0;
  uint32_t evType = 0u;
  if (matching) {
    if (OSNumber *typeNum = OSDynamicCast(OSNumber, matching->getObject("EventType"))) {
      hasType = 1;
      evType = typeNum->unsigned32BitValue();
    }
  }
  if (!muyu_als_matching_accepts(hasType, evType)) return nullptr;
  IOHIDEvent *event = copyEvent(kIOHIDEventTypeAmbientLightSensor, nullptr, 0u);
  if (!event) return nullptr;
  const uint32_t matches = __atomic_add_fetch(&fCopyMatchingEventCount, 1u, __ATOMIC_RELAXED);
  setProperty("CopyMatchingEventCount", static_cast<unsigned long long>(matches), 32);
  return event;
}

void MuyuAlsHidService::onAlsSample(uint32_t lux, double luxD, uint32_t rawAdc, bool forceReplay) {
  if (!fLock) return;
  if (!sensors_colour_is_finite(luxD) || luxD < 0.0) luxD = static_cast<double>(lux);
  IOLockLock(fLock);
  if (fFilter.suspended) {
    IOLockUnlock(fLock);
    return;
  }
  fPending.submit(lux, luxD, rawAdc, forceReplay);
  IOLockUnlock(fLock);
  __atomic_fetch_add(&native_als_hid_stats[1], 1, __ATOMIC_RELAXED);
  schedulePending();
}

void MuyuAlsHidService::onColorSample(const SensorsQshRgbDecoded &decoded, bool forceReplay) {
  if (!fLock || !fTrueToneEnabled || !decoded.valid) return;
  if (!sensors_colour_kelvin_valid(decoded.kelvin)) return;
  const uint32_t cctK = muyu_als_clamp_cct_k(static_cast<uint32_t>(decoded.kelvin + 0.5));
  bool fire = false;
  IOLockLock(fLock);
  if (!fFilter.suspended) {
    fColorAvailable = true;
    fHasColor = true;
    fLastKelvin = decoded.kelvin;
    fLastCctK = cctK;
    fLastXyzUnit[0] = decoded.xyz_unit[0];
    fLastXyzUnit[1] = decoded.xyz_unit[1];
    fLastXyzUnit[2] = decoded.xyz_unit[2];
    if (fPending.valid) fPending.refresh(forceReplay);
    else if (fHasSample) fPending.submit(fLastLux, fLastLuxD, fLastRawAdc, forceReplay);
    else if (decoded.has_lux && sensors_colour_is_finite(decoded.lux) && decoded.lux >= 0.0) {
      const double limit = static_cast<double>(MUYU_ALS_HID_MAX_LUX);
      const double value = decoded.lux > limit ? limit : decoded.lux;
      fPending.submit(static_cast<uint32_t>(value + 0.5), value, 0u, forceReplay);
    }
    fire = fPending.valid;
  }
  IOLockUnlock(fLock);
  if (fire) schedulePending();
}

void MuyuAlsHidService::replayOnWake() {
  if (!fLock) return;
  bool fire = false;
  IOLockLock(fLock);
  if (!fFilter.suspended && (fPending.valid || fHasSample)) {
    if (fPending.valid) fPending.refresh(true);
    else fPending.submit(fLastLux, fLastLuxD, fLastRawAdc, true);
    fire = true;
  }
  IOLockUnlock(fLock);
  if (fire) schedulePending();
}

void MuyuAlsHidService::setSuspended(bool suspended) {
  if (!fLock) return;
  IOLockLock(fLock);
  muyu_als_hid_filter_set_suspended(&fFilter, suspended ? 1 : 0);
  if (suspended) fPending.clear();
  auto *timer = suspended ? fTimer : nullptr;
  if (timer) timer->retain();
  IOLockUnlock(fLock);
  if (timer) {
    timer->cancelTimeout();
    timer->release();
  }
}

namespace {

constexpr uint32_t kAlsClientPort = 0x4001u;
constexpr uint32_t kAccelClientPort = 0x4002u;
constexpr uint32_t kRgbClientPort = 0x4003u;
constexpr uint32_t kSleepWaitMs = MUYU_STREAM_SLEEP_WAIT_MS;
constexpr uint32_t kRgbMaxFailsBeforeFallback = 3u;
constexpr const char *kAlsDataType = "ambient_light";
constexpr const char *kAccelDataType = "accel";
constexpr const char *kRgbDataType = "rgb";
constexpr const char *kRegistryDataType = "registry";

static uint32_t gAccelRawRxCount = 0u;

static uint32_t bootArgU32(const char *name, uint32_t fallback) {
  uint32_t v = fallback;
  return PE_parse_boot_argn(name, &v, sizeof(v)) ? v : fallback;
}

static bool strEq(const char *a, const char *b) {
  if (!a || !b) return false;
  while (*a && *b) {
    if (*a != *b) return false;
    ++a;
    ++b;
  }
  return *a == *b;
}

static uint64_t nowMsSys() {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ULL;
}

static char gFastrpcNote[80] = {};
static char gFastrpcPack[128] = {};
static char gFastrpcLastLine[160] = {};
static char gFastrpcLog[1024] = {};

static void syncAdspTelemetry() {
  MuyuAdspSensorsStatusAbi st;
  memset(&st, 0, sizeof(st));
  muyu_adsp_sensors_get_status(&st);
  if (!st.enabled) return;
  for (size_t i = 0; i < 16; ++i) {
    __atomic_store_n(&native_qrtr_stats[i], st.qrtrStats[i], __ATOMIC_RELAXED);
    __atomic_store_n(&native_fastrpc_stats[i], st.fastrpcStats[i], __ATOMIC_RELAXED);
  }
  memcpy(native_qrtr_text, st.qrtrText, sizeof(native_qrtr_text) - 1);
  native_qrtr_text[sizeof(native_qrtr_text) - 1] = '\0';
  memcpy(gFastrpcNote, st.fastrpcNote, sizeof(gFastrpcNote) - 1);
  gFastrpcNote[sizeof(gFastrpcNote) - 1] = '\0';
  memcpy(gFastrpcPack, st.fastrpcPack, sizeof(gFastrpcPack) - 1);
  gFastrpcPack[sizeof(gFastrpcPack) - 1] = '\0';
  memcpy(gFastrpcLastLine, st.fastrpcLastLine, sizeof(gFastrpcLastLine) - 1);
  gFastrpcLastLine[sizeof(gFastrpcLastLine) - 1] = '\0';
  memcpy(gFastrpcLog, st.fastrpcLog, sizeof(gFastrpcLog) - 1);
  gFastrpcLog[sizeof(gFastrpcLog) - 1] = '\0';
}

#ifdef KERNEL
static int unixnuAlsDiagSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
  syncAdspTelemetry();

  MuyuAlsDiagSnapshot snap;
  memset(&snap, 0, sizeof(snap));
  for (size_t i = 0; i < 16; ++i) {
    snap.als[i] = __atomic_load_n(&native_als_stats[i], __ATOMIC_RELAXED);
    snap.qrtr[i] = __atomic_load_n(&native_qrtr_stats[i], __ATOMIC_RELAXED);
    snap.fastrpc[i] = __atomic_load_n(&native_fastrpc_stats[i], __ATOMIC_RELAXED);
  }
  for (size_t i = 0; i < 8; ++i) {
    snap.tftp[i] = __atomic_load_n(&native_tftp_stats[i], __ATOMIC_RELAXED);
  }
  memcpy(snap.qrtr_text, native_qrtr_text, sizeof(snap.qrtr_text) - 1);
  snap.qrtr_text[sizeof(snap.qrtr_text) - 1] = '\0';

  constexpr size_t kTextBytes = 2560;
  char *text = static_cast<char *>(IOMallocData(kTextBytes));
  if (!text) return ENOMEM;
  size_t len = muyu_als_diag_format(&snap, text, kTextBytes);
  if (!len) {
    IOFreeData(text, kTextBytes);
    return ENOTSUP;
  }
  int32_t rgbStats[12] = {};
  for (size_t i = 0; i < 12; ++i) {
    rgbStats[i] = __atomic_load_n(&native_rgb_stats[i], __ATOMIC_RELAXED);
  }
  const int extra = snprintf(text + len, kTextBytes - len,
                             "rgb: en=%d port=%d suid=%d st=%d rx=%d smp=%d cct=%d src=%d n=%d/%d err=%d ev=%d\n"
                             "rpc_detail: st=%d err=%d bank=%d att=%d calls=%d opens=%d miss=%d rd=%d kib=%d heap=%d up=%d fr=%d inits=%d rel=%d pack=%d on=%d\n"
                             "rpc_pack: %s\nrpc_note: %s\nrpc_last: %s\nrpc_log:\n%s",
                             rgbStats[0], rgbStats[1], rgbStats[2], rgbStats[3],
                             rgbStats[4], rgbStats[5], rgbStats[6], rgbStats[7],
                             rgbStats[8], rgbStats[9], rgbStats[10], rgbStats[11],
                             snap.fastrpc[0], snap.fastrpc[1], snap.fastrpc[2], snap.fastrpc[3],
                             snap.fastrpc[4], snap.fastrpc[5], snap.fastrpc[6], snap.fastrpc[7],
                             snap.fastrpc[8], snap.fastrpc[9], snap.fastrpc[10], snap.fastrpc[11],
                             snap.fastrpc[12], snap.fastrpc[13], snap.fastrpc[14], snap.fastrpc[15],
                             gFastrpcPack, gFastrpcNote, gFastrpcLastLine, gFastrpcLog);
  if (extra > 0 && static_cast<size_t>(extra) < kTextBytes - len) {
    len += static_cast<size_t>(extra);
  }
  const int err = SYSCTL_OUT(req, text, len + 1);
  IOFreeData(text, kTextBytes);
  return err;
}

static volatile uint32_t gRequerySeq = 0;

static int gFastrpcGoVal = 0;
static int muyuFastrpcGoSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
  int val = gFastrpcGoVal;
  const int err = sysctl_handle_int(oidp, &val, 0, req);
  if (err || !req->newptr) return err;
  if (val < 1 || val > 6) return EINVAL;
  if (val == 6) {
    __atomic_fetch_add(&gRequerySeq, 1u, __ATOMIC_RELEASE);
    gFastrpcGoVal = 6;
    return 0;
  }
  const int rc = muyu_adsp_fastrpc_step(val);
  gFastrpcGoVal = (rc == 0) ? val : rc;
  return rc == 0 ? 0 : EIO;
}
#endif

}  // namespace

class MuyuSensors : public IOService {
  OSDeclareDefaultStructors(MuyuSensors)

 public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;

 private:
  enum class StreamKind : uint8_t { kAls = 0, kAccel = 1, kRgb = 2 };

  static void workerEntry(void *arg, wait_result_t);
  static void qrtrServiceCb(void *ctx, uint32_t service, uint32_t instance,
                            uint32_t node, uint32_t port, int added);
  static void qrtrAlsRxCb(void *ctx, uint32_t port, uint32_t node, uint32_t from_port,
                          const uint8_t *data, uint32_t length);
  static void qrtrAccelRxCb(void *ctx, uint32_t port, uint32_t node, uint32_t from_port,
                            const uint8_t *data, uint32_t length);
  static void qrtrRgbRxCb(void *ctx, uint32_t port, uint32_t node, uint32_t from_port,
                          const uint8_t *data, uint32_t length);

  void worker();
  void finishWorker();
  void registerSysctl();
  void unregisterSysctl();
  bool sendPbTo(uint32_t fromPort, uint32_t node, uint32_t port, uint16_t txn,
                const uint8_t *pb, size_t pbLen, bool allowWhileSleeping = false);
  bool waitForAdspSensors();
  void sendSuidLookup(uint32_t fromPort, const char *dataType, uint32_t service = 0);
  void requeryAll();
  void wakeStateLocked();
  bool driveStream(StreamKind kind, bool allowWhileSleeping);
  void driveAllStreams(bool allowWhileSleeping);
  void drainStreamsForSleep();
  void notifyRgbFallback();
  bool currentSource(uint32_t node, uint32_t port);
  void handleServiceEvent(uint32_t service, uint32_t node, uint32_t port, int added);
  void handleAlsRx(const uint8_t *data, uint32_t length);
  void handleAccelRx(const uint8_t *data, uint32_t length);
  void handleRgbRx(const uint8_t *data, uint32_t length);
  void publishAlsHid();
  void teardownAlsHid();

  IOLock *fLock = nullptr;
  thread_t fWorker = nullptr;
  MuyuAlsHidService *fAlsHid = nullptr;  // guarded by fLock
  bool fWorkerStarted = false;
  bool fWorkerDone = true;
  bool fPmStarted = false;
  volatile uint32_t fQuit = 0;
  volatile uint32_t fSleeping = 0;
  uint32_t fMode = 0;
  uint32_t fClientProc = QSH_CLIENT_PROC_SSC;
  bool fTrueToneEnabled = false;
  uint32_t fRgbLayout = SENSORS_RGB_LAYOUT_AUTO;
  bool fRgbPortRegistered = false;

  // All protocol state below is guarded by fLock.
  uint32_t fRemoteNode = 0u;
  uint32_t fRemotePort = 0u;
  uint16_t fTxn = 0u;
  bool fSvcUp = false;
  bool fAlsHasSuid = false;
  bool fAccelHasSuid = false;
  bool fRgbHasSuid = false;
  bool fRgbUnavailable = false;
  bool fRgbFallbackLogged = false;
  QshSuid fAlsSuid{};
  QshSuid fAccelSuid{};
  QshSuid fRgbSuid{};
  MuyuStreamConfig fStreamCfg{};
  MuyuAutoStream fAlsStream{};
  MuyuAutoStream fAccelStream{};
  MuyuAutoStream fRgbStream{};
  uint32_t fRgbRxCount = 0u;
  uint32_t fStateWakeSeq = 0u;
  uint32_t fSleepDrainSeq = 0u;
  uint32_t fSleepDrainedCount = 0u;
  uint32_t fSleepForceOffCount = 0u;
  uint32_t fServiceEpoch = 0u;

  MuyuSensorGuard fGuard{};
  MuyuOrientFilter fOrient{};
  MuyuAlsFilter fAls{};
  uint32_t fOrientSeq = 0u;
#ifdef KERNEL
  struct sysctl_oid fOidAlsDiag{};
  struct sysctl_oid fOidFastrpcGo{};
  bool fSysctlRegistered = false;
#endif
};

OSDefineMetaClassAndStructors(MuyuSensors, IOService)

void MuyuSensors::registerSysctl() {
#ifdef KERNEL
  if (fSysctlRegistered) return;
  bzero(&fOidAlsDiag, sizeof(fOidAlsDiag));
  fOidAlsDiag.oid_parent = &sysctl__kern_children;
  fOidAlsDiag.oid_number = OID_AUTO;
  fOidAlsDiag.oid_kind = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  fOidAlsDiag.oid_arg1 = this;
  fOidAlsDiag.oid_name = "unixnu_als_diag";
  fOidAlsDiag.oid_handler = unixnuAlsDiagSysctl;
  fOidAlsDiag.oid_fmt = "A";
  fOidAlsDiag.oid_descr = "Read-only QSH ALS, QRTR, TFTP and FastRPC sensorspd telemetry";
  fOidAlsDiag.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&fOidAlsDiag);
  bzero(&fOidFastrpcGo, sizeof(fOidFastrpcGo));
  fOidFastrpcGo.oid_parent = &sysctl__kern_children;
  fOidFastrpcGo.oid_number = OID_AUTO;
  fOidFastrpcGo.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  fOidFastrpcGo.oid_arg1 = this;
  fOidFastrpcGo.oid_name = "muyu_fastrpc_go";
  fOidFastrpcGo.oid_handler = muyuFastrpcGoSysctl;
  fOidFastrpcGo.oid_fmt = "I";
  fOidFastrpcGo.oid_descr = "Step FastRPC listener bring-up (1=bufs 2=arena 3=pack 4=smmu 5=run)";
  fOidFastrpcGo.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&fOidFastrpcGo);
  fSysctlRegistered = true;
#endif
}

void MuyuSensors::unregisterSysctl() {
#ifdef KERNEL
  if (!fSysctlRegistered) return;
  sysctl_unregister_oid(&fOidFastrpcGo);
  sysctl_unregister_oid(&fOidAlsDiag);
  fSysctlRegistered = false;
#endif
}

bool MuyuSensors::sendPbTo(uint32_t fromPort, uint32_t node, uint32_t port, uint16_t txn,
                           const uint8_t *pb, size_t pbLen, bool allowWhileSleeping) {
  if (!pb || !pbLen || pbLen > 360u) return false;
  if (!allowWhileSleeping && __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u) return false;
  uint8_t qmi[384];
  const size_t qlen = qsh_qmi_encode_sns_req(qmi, sizeof(qmi), txn, pb, static_cast<uint16_t>(pbLen));
  if (!qlen) {
    __atomic_fetch_add(&native_als_stats[15], 1, __ATOMIC_RELAXED);
    return false;
  }
  if (muyu_adsp_qrtr_send_data(fromPort, node, port, qmi, static_cast<uint32_t>(qlen)) != 0) {
    __atomic_fetch_add(&native_als_stats[15], 1, __ATOMIC_RELAXED);
    return false;
  }
  __atomic_fetch_add(&native_als_stats[7], 1, __ATOMIC_RELAXED);
  return true;
}

void MuyuSensors::sendSuidLookup(uint32_t fromPort, const char *dataType, uint32_t service) {
  uint32_t node = 0u, port = 0u;
  uint16_t txn = 0u;
  IOLockLock(fLock);
  const bool up = fSvcUp && (!service || (service == fServiceEpoch &&
      !__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE)));
  if (up) {
    node = fRemoteNode;
    port = fRemotePort;
    txn = ++fTxn;
  }
  IOLockUnlock(fLock);
  if (!up) return;

  uint8_t pb[160];
  const size_t n = qsh_pb_encode_suid_lookup(pb, sizeof(pb), dataType, fClientProc);
  const bool ok = n && sendPbTo(fromPort, node, port, txn, pb, n);
  if (fromPort != kRgbClientPort) {
    IOLockLock(fLock);
    muyu_guard_result(&fGuard, ok ? 1 : 0);
    IOLockUnlock(fLock);
  }
  if (ok && fromPort == kAlsClientPort) {
    __atomic_store_n(&native_als_stats[1], 3, __ATOMIC_RELAXED);
  }
}

void MuyuSensors::wakeStateLocked() {
  ++fStateWakeSeq;
  ++fSleepDrainSeq;
  IOLockWakeup(fLock, &fStateWakeSeq, false);
  IOLockWakeup(fLock, &fSleepDrainSeq, false);
}

void MuyuSensors::notifyRgbFallback() {
  MuyuAlsHidService *hid = nullptr;
  IOLockLock(fLock);
  if (fAlsHid) {
    hid = fAlsHid;
    hid->retain();
  }
  IOLockUnlock(fLock);
  if (hid) {
    hid->setColorAvailable(false);
    hid->release();
  }
}

bool MuyuSensors::driveStream(StreamKind kind, bool allowWhileSleeping) {
  if (!fLock) return false;
  uint32_t node = 0u, port = 0u;
  uint16_t txn = 0u;
  QshSuid suid{};
  int action = MUYU_STREAM_ACT_NONE;
  const uint64_t now = nowMsSys();

  IOLockLock(fLock);
  MuyuAutoStream &st = (kind == StreamKind::kAls)
                           ? fAlsStream
                           : ((kind == StreamKind::kAccel) ? fAccelStream : fRgbStream);
  const bool hasSuid = (kind == StreamKind::kAls)
                           ? fAlsHasSuid
                           : ((kind == StreamKind::kAccel)
                                  ? fAccelHasSuid
                                  : (fTrueToneEnabled && fRgbPortRegistered && fRgbHasSuid && !fRgbUnavailable));
  if (fSvcUp && hasSuid) {
    muyu_stream_tick(&st, now);
    action = muyu_stream_action(&st, now);
    if (action == MUYU_STREAM_ACT_ENABLE) {
      if ((!allowWhileSleeping && __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u) ||
          (kind != StreamKind::kRgb && !muyu_guard_allow(&fGuard))) {
        action = MUYU_STREAM_ACT_NONE;
      }
    }
    if (action != MUYU_STREAM_ACT_NONE) {
      node = fRemoteNode;
      port = fRemotePort;
      suid = (kind == StreamKind::kAls)
                 ? fAlsSuid
                 : ((kind == StreamKind::kAccel) ? fAccelSuid : fRgbSuid);
      ++fTxn;
      if (fTxn == 0u) ++fTxn;
      txn = fTxn;
      muyu_stream_sent(&st, action, txn, now);
      if (kind == StreamKind::kRgb) {
        __atomic_store_n(&native_rgb_stats[3], st.state, __ATOMIC_RELAXED);
      }
      wakeStateLocked();
    }
  }
  IOLockUnlock(fLock);

  if (action == MUYU_STREAM_ACT_NONE) return false;

  uint8_t pb[128];
  size_t n = 0u;
  if (action == MUYU_STREAM_ACT_ENABLE) {
    n = (kind == StreamKind::kAccel)
            ? qsh_pb_encode_sensor_cfg(pb, sizeof(pb), suid, QSH_ACCEL_5HZ_F32_BITS, fClientProc)
            : qsh_pb_encode_on_change_enable(pb, sizeof(pb), suid, fClientProc);
  } else {
    n = qsh_pb_encode_client_disable(pb, sizeof(pb), suid, fClientProc);
  }

  const uint32_t fromPort = (kind == StreamKind::kAls)
                                ? kAlsClientPort
                                : ((kind == StreamKind::kAccel) ? kAccelClientPort : kRgbClientPort);
  const bool ok = (n > 0u) && sendPbTo(fromPort, node, port, txn, pb, n, allowWhileSleeping);
  if (ok) {
    if (kind == StreamKind::kAls && action == MUYU_STREAM_ACT_ENABLE) {
      __atomic_store_n(&native_als_stats[1], 5, __ATOMIC_RELAXED);
    }
    return true;
  }

  bool rgbFallback = false;
  IOLockLock(fLock);
  MuyuAutoStream &stFail = (kind == StreamKind::kAls)
                               ? fAlsStream
                               : ((kind == StreamKind::kAccel) ? fAccelStream : fRgbStream);
  (void)muyu_stream_response_txn(&stFail, txn, 0, nowMsSys());
  if (kind == StreamKind::kRgb) {
    __atomic_store_n(&native_rgb_stats[3], stFail.state, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_rgb_stats[10], 1, __ATOMIC_RELAXED);
    if (stFail.fails >= kRgbMaxFailsBeforeFallback) {
      rgbFallback = true;
    }
  } else if (action == MUYU_STREAM_ACT_ENABLE) {
    muyu_guard_result(&fGuard, 0);
  }
  wakeStateLocked();
  IOLockUnlock(fLock);
  if (rgbFallback) notifyRgbFallback();
  return false;
}

void MuyuSensors::driveAllStreams(bool allowWhileSleeping) {
  (void)driveStream(StreamKind::kAls, allowWhileSleeping);
  (void)driveStream(StreamKind::kAccel, allowWhileSleeping);
  if (fTrueToneEnabled && fRgbPortRegistered) {
    (void)driveStream(StreamKind::kRgb, allowWhileSleeping);
  }
}

void MuyuSensors::drainStreamsForSleep() {
  if (!fLock) return;
  const uint64_t startMs = nowMsSys();
  const uint64_t endMs = startMs + static_cast<uint64_t>(kSleepWaitMs);

  IOLockLock(fLock);
  const uint32_t epoch = fServiceEpoch;
  const uint32_t before[] = {fAlsStream.disable_acks, fAccelStream.disable_acks, fRgbStream.disable_acks};
  const unsigned needed = (fAlsHasSuid && !muyu_stream_is_idle(&fAlsStream) ? 1u : 0u) |
                          (fAccelHasSuid && !muyu_stream_is_idle(&fAccelStream) ? 2u : 0u) |
                          (fTrueToneEnabled && fRgbPortRegistered && fRgbHasSuid &&
                           !muyu_stream_is_idle(&fRgbStream) ? 4u : 0u);
  muyu_stream_want(&fAlsStream, 0, startMs);
  muyu_stream_want(&fAccelStream, 0, startMs);
  if (fTrueToneEnabled && fRgbPortRegistered) {
    muyu_stream_want(&fRgbStream, 0, startMs);
  }
  wakeStateLocked();
  IOLockUnlock(fLock);

  for (;;) {
    driveAllStreams(true);
    const uint64_t now = nowMsSys();
    IOLockLock(fLock);
    muyu_stream_tick(&fAlsStream, now);
    muyu_stream_tick(&fAccelStream, now);
    if (fTrueToneEnabled && fRgbPortRegistered) {
      muyu_stream_tick(&fRgbStream, now);
    }
    const bool alsIdle = !fAlsHasSuid || (muyu_stream_is_idle(&fAlsStream) != 0);
    const bool accIdle = !fAccelHasSuid || (muyu_stream_is_idle(&fAccelStream) != 0);
    const bool rgbIdle = !fTrueToneEnabled || !fRgbPortRegistered || !fRgbHasSuid ||
                         (muyu_stream_is_idle(&fRgbStream) != 0);
    if (!fSvcUp || (alsIdle && accIdle && rgbIdle) ||
        __atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) != 0u || now >= endMs) {
      const unsigned forced = (alsIdle ? 0u : 1u) | (accIdle ? 0u : 2u) | (rgbIdle ? 0u : 4u);
      const bool sameService = fSvcUp && fServiceEpoch == epoch;
      const unsigned acked = sameService ? ((fAlsStream.disable_acks != before[0] ? 1u : 0u) |
                                            (fAccelStream.disable_acks != before[1] ? 2u : 0u) |
                                            (fRgbStream.disable_acks != before[2] ? 4u : 0u)) : 0u;
      if (!alsIdle || !accIdle || !rgbIdle) {
        if (!alsIdle) muyu_stream_force_off(&fAlsStream);
        if (!accIdle) muyu_stream_force_off(&fAccelStream);
        if (!rgbIdle) {
          muyu_stream_force_off(&fRgbStream);
          __atomic_store_n(&native_rgb_stats[3], fRgbStream.state, __ATOMIC_RELAXED);
        }
        ++fSleepForceOffCount;
      } else {
        ++fSleepDrainedCount;
      }
      const uint32_t n = fSleepDrainedCount + fSleepForceOffCount;
      wakeStateLocked();
      IOLockUnlock(fLock);
      char report[148];
      snprintf(report, sizeof(report), "n=%u service=%u needed=%#x acked=%#x forced=%#x elapsed=%llu",
               n, unsigned(sameService), needed, acked, forced, (unsigned long long)(now - startMs));
      setProperty("muyu-sensors-sleep", report);
      break;
    }
    const uint32_t needAct = (muyu_stream_action(&fAlsStream, now) != MUYU_STREAM_ACT_NONE) ||
                             (muyu_stream_action(&fAccelStream, now) != MUYU_STREAM_ACT_NONE) ||
                             (fTrueToneEnabled && fRgbPortRegistered && fRgbHasSuid &&
                              (muyu_stream_action(&fRgbStream, now) != MUYU_STREAM_ACT_NONE));
    if (needAct) {
      IOLockUnlock(fLock);
      continue;
    }
    const uint64_t remMs = endMs - now;
    const uint32_t waitMs = (remMs > 20u) ? 20u : static_cast<uint32_t>(remMs);
    uint64_t dl = 0;
    clock_interval_to_deadline(waitMs, kMillisecondScale, &dl);
    (void)IOLockSleepDeadline(fLock, &fSleepDrainSeq, dl, THREAD_UNINT);
    IOLockUnlock(fLock);
  }
}

bool MuyuSensors::currentSource(uint32_t node, uint32_t port) {
  if (!fLock) return false;
  IOLockLock(fLock);
  const bool current = muyusensors::currentService(fSvcUp, fRemoteNode, fRemotePort, node, port);
  IOLockUnlock(fLock);
  return current;
}

void MuyuSensors::handleServiceEvent(uint32_t service, uint32_t node, uint32_t port, int added) {
  if (service != MUYU_QMI_SVC_SNS_CLIENT || !fLock) return;

  bool query = false;
  bool queryRgb = false;
  const uint64_t now = nowMsSys();
  IOLockLock(fLock);
  if (!muyu_guard_allow(&fGuard)) {
    IOLockUnlock(fLock);
    return;
  }
  // A delayed removal for the previous endpoint must not tear down the
  // replacement. Duplicate advertisements must not reset the active stream.
  const bool same = muyusensors::currentService(fSvcUp, fRemoteNode, fRemotePort, node, port);
  if ((added && same) || (!added && !same)) {
    IOLockUnlock(fLock);
    return;
  }
  MuyuAlsHidService *old = fSvcUp ? fAlsHid : nullptr;
  if (old) old->retain();
  ++fServiceEpoch;
  fAls.valid = 0;
  fAls.last_target = -1;
  if (!added) {
    fSvcUp = false;
    fAlsHasSuid = false;
    fAccelHasSuid = false;
    fRgbHasSuid = false;
    fRgbUnavailable = false;
    muyu_stream_init(&fAlsStream, &fStreamCfg);
    muyu_stream_init(&fAccelStream, &fStreamCfg);
    muyu_stream_init(&fRgbStream, &fStreamCfg);
    wakeStateLocked();
    IOLockUnlock(fLock);
    if (old) {
      old->resetSource();
      old->release();
    }
    __atomic_store_n(&native_als_stats[1], 1, __ATOMIC_RELAXED);
    __atomic_store_n(&native_als_stats[2], -1, __ATOMIC_RELAXED);
    __atomic_store_n(&native_als_stats[3], -1, __ATOMIC_RELAXED);
    __atomic_store_n(&native_rgb_stats[2], 0, __ATOMIC_RELAXED);
    __atomic_store_n(&native_rgb_stats[3], MUYU_STREAM_OFF, __ATOMIC_RELAXED);
    setProperty("muyu-sensors-state", "active-awaiting-qrtr");
    return;
  }
  fRemoteNode = node;
  fRemotePort = port;
  fSvcUp = true;
  fAlsHasSuid = false;
  fAccelHasSuid = false;
  fRgbHasSuid = false;
  fRgbUnavailable = false;
  muyu_stream_init(&fAlsStream, &fStreamCfg);
  muyu_stream_init(&fAccelStream, &fStreamCfg);
  muyu_stream_init(&fRgbStream, &fStreamCfg);
  query = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) == 0u);
  queryRgb = query && fTrueToneEnabled && fRgbPortRegistered;
  if (query) {
    muyu_stream_want(&fAlsStream, 1, now);
    muyu_stream_want(&fAccelStream, 1, now);
    if (queryRgb) muyu_stream_want(&fRgbStream, 1, now);
  }
  wakeStateLocked();
  IOLockUnlock(fLock);

  if (old) {
    old->resetSource();
    old->release();
  }
  setProperty("muyu-sensors-state", "active-awaiting-qrtr");
  __atomic_store_n(&native_als_stats[1], 2, __ATOMIC_RELAXED);
  __atomic_store_n(&native_als_stats[2], static_cast<int32_t>(node), __ATOMIC_RELAXED);
  __atomic_store_n(&native_als_stats[3], static_cast<int32_t>(port), __ATOMIC_RELAXED);
  if (query) {
    sendSuidLookup(kAlsClientPort, kAlsDataType);
    sendSuidLookup(kAlsClientPort, kRegistryDataType);
    sendSuidLookup(kAccelClientPort, kAccelDataType);
    if (queryRgb) sendSuidLookup(kRgbClientPort, kRgbDataType);
  }
}

void MuyuSensors::requeryAll() {
  if (!fLock) return;
  IOLockLock(fLock);
  const bool up = fSvcUp;
  const bool queryRgb = up && fTrueToneEnabled && fRgbPortRegistered;
  IOLockUnlock(fLock);
  if (!up) return;
  sendSuidLookup(kAlsClientPort, kAlsDataType);
  sendSuidLookup(kAlsClientPort, kRegistryDataType);
  sendSuidLookup(kAccelClientPort, kAccelDataType);
  if (queryRgb) sendSuidLookup(kRgbClientPort, kRgbDataType);
}

void MuyuSensors::handleAlsRx(const uint8_t *data, uint32_t length) {
  if (!fLock || !data || !length) return;
  const uint64_t now = nowMsSys();
  if (data[0] == QSH_QMI_TYPE_RESP) {
    uint16_t txn = 0u;
    int ok = 0;
    uint32_t resErr = 0u;
    if (qsh_qmi_parse_sns_resp(data, length, &txn, &ok, &resErr) != 0) return;
    bool matched = false;
    IOLockLock(fLock);
    matched = (muyu_stream_response_txn(&fAlsStream, txn, ok, now) != 0);
    if (matched) {
      muyu_guard_result(&fGuard, ok);
      wakeStateLocked();
    }
    IOLockUnlock(fLock);
    if (matched) {
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      (void)driveStream(StreamKind::kAls, sleeping);
    }
    return;
  }
  if (data[0] != QSH_QMI_TYPE_IND) return;
  const uint8_t *pb = nullptr;
  size_t pbLen = 0u;
  uint64_t clientId = 0u;
  if (qsh_qmi_extract_ind_pb(data, length, &clientId, &pb, &pbLen) != 0) {
    __atomic_fetch_add(&native_als_stats[5], 1, __ATOMIC_RELAXED);
    return;
  }
  __atomic_fetch_add(&native_als_stats[4], 1, __ATOMIC_RELAXED);

  QshEventParsed ev;
  const int parseRc = qsh_pb_parse_client_event(pb, pbLen, &ev);
  if (parseRc != 0) {
    __atomic_fetch_add(&native_als_stats[5], 1, __ATOMIC_RELAXED);
    return;
  }

  if (ev.has_suid_resp && strEq(ev.suid_data_type, kRegistryDataType)) {
    char regBuf[96];
    snprintf(regBuf, sizeof(regBuf), "suid=%016llx:%016llx ready=%d",
             (unsigned long long)ev.found_suid.high,
             (unsigned long long)ev.found_suid.low,
             (ev.found_suid.low != 0u || ev.found_suid.high != 0u) ? 1 : 0);
    setProperty("diag-registry-suid", regBuf);
    IOLog("MuyuSensors: diag registry-%s\n", regBuf);
    return;
  }

  if (ev.has_suid_resp && strEq(ev.suid_data_type, kAlsDataType)) {
    if (ev.found_suid.low != 0u || ev.found_suid.high != 0u) {
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      IOLockLock(fLock);
      fAlsSuid = ev.found_suid;
      fAlsHasSuid = true;
      muyu_stream_want(&fAlsStream, sleeping ? 0 : 1, now);
      wakeStateLocked();
      IOLockUnlock(fLock);
      __atomic_store_n(&native_als_stats[1], 4, __ATOMIC_RELAXED);
      if (!sleeping) (void)driveStream(StreamKind::kAls, false);
    }
    return;
  }

  if (ev.has_error_event) {
    bool handled = false;
    IOLockLock(fLock);
    if (fAlsHasSuid && qsh_suid_eq(ev.src_suid, fAlsSuid) &&
        (fAlsStream.state == MUYU_STREAM_ENABLING || fAlsStream.state == MUYU_STREAM_ON)) {
      muyu_stream_error(&fAlsStream, now);
      muyu_guard_result(&fGuard, 0);
      wakeStateLocked();
      handled = true;
    }
    IOLockUnlock(fLock);
    if (handled) {
      __atomic_fetch_add(&native_als_stats[15], 1, __ATOMIC_RELAXED);
      IOLog("MuyuSensors: ALS QSH error event 130 (code=%u); dirty backoff recovery\n", ev.error_code);
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      (void)driveStream(StreamKind::kAls, sleeping);
    }
    return;
  }

  if (!ev.has_sensor_data || ev.data_count < 1u) return;

  uint32_t lux = 0u;
  if (!qsh_f32_bits_to_u32(ev.data_bits[0], &lux)) {
    __atomic_fetch_add(&native_als_stats[5], 1, __ATOMIC_RELAXED);
    return;
  }
  uint32_t rawAdc = 0u;
  if (ev.data_count >= 2u) {
    (void)qsh_f32_bits_to_u32(ev.data_bits[1], &rawAdc);
  }
  uint32_t mlux = 0u;
  if (!qsh_f32_bits_to_millilux(ev.data_bits[0], &mlux)) {
    mlux = muyu_als_lux_to_mlux(lux);
  }

  bool match = false;
  int evKind = MUYU_STREAM_EV_DROP;
  bool targetChanged = false;
  int32_t target = -1;
  MuyuAlsHidService *hid = nullptr;
  IOLockLock(fLock);
  match = fAlsHasSuid && qsh_suid_eq(ev.src_suid, fAlsSuid);
  if (match) {
    evKind = muyu_stream_event(&fAlsStream, now);
    if (evKind != MUYU_STREAM_EV_DROP && __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) == 0u) {
      if (evKind == MUYU_STREAM_EV_FIRST) {
        // First sample of a new session (or wake): jump immediately without pre-sleep hysteresis.
        fAls.valid = 0u;
      }
      if (muyu_als_update(&fAls, lux)) {
        targetChanged = true;
        target = fAls.last_target;
      }
      if (fAlsHid) {
        hid = fAlsHid;
        hid->retain();
      }
    }
  }
  IOLockUnlock(fLock);

  if (!match) return;
  if (evKind == MUYU_STREAM_EV_DROP || __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u) {
    __atomic_fetch_add(&native_als_stats[12], 1, __ATOMIC_RELAXED);
    if (hid) hid->release();
    return;
  }

  __atomic_store_n(&native_als_stats[1], 6, __ATOMIC_RELAXED);
  __atomic_fetch_add(&native_als_stats[6], 1, __ATOMIC_RELAXED);
  __atomic_store_n(&native_als_stats[8], static_cast<int32_t>(mlux), __ATOMIC_RELAXED);

  if (targetChanged) {
    setProperty("muyu-sensors-light-target", static_cast<int64_t>(target), 32);
    __atomic_store_n(&native_als_stats[10], target, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_als_stats[11], 1, __ATOMIC_RELAXED); // policy targets, not panel applies
  }
  if (hid) {
    const double luxD = sensors_colour_f32_bits_to_double(ev.data_bits[0]);
    hid->onAlsSample(lux, luxD, rawAdc, evKind == MUYU_STREAM_EV_FIRST);
    hid->release();
  }
  setProperty("muyu-sensors-state", "streaming");
}

void MuyuSensors::handleAccelRx(const uint8_t *data, uint32_t length) {
  if (!fLock || !data || !length) return;
  const uint64_t now = nowMsSys();
  if (data[0] == QSH_QMI_TYPE_RESP) {
    uint16_t txn = 0u;
    int ok = 0;
    uint32_t resErr = 0u;
    if (qsh_qmi_parse_sns_resp(data, length, &txn, &ok, &resErr) != 0) return;
    bool matched = false;
    IOLockLock(fLock);
    matched = (muyu_stream_response_txn(&fAccelStream, txn, ok, now) != 0);
    if (matched) {
      muyu_guard_result(&fGuard, ok);
      wakeStateLocked();
    }
    IOLockUnlock(fLock);
    if (matched) {
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      (void)driveStream(StreamKind::kAccel, sleeping);
    }
    return;
  }
  const uint32_t rawSeq = __atomic_add_fetch(&gAccelRawRxCount, 1u, __ATOMIC_RELAXED);
  if (data[0] != QSH_QMI_TYPE_IND) return;
  const uint8_t *pb = nullptr;
  size_t pbLen = 0u;
  uint64_t clientId = 0u;
  if (qsh_qmi_extract_ind_pb(data, length, &clientId, &pb, &pbLen) != 0) return;

  QshEventParsed ev;
  if (qsh_pb_parse_client_event(pb, pbLen, &ev) != 0) return;

  if (ev.has_suid_resp && strEq(ev.suid_data_type, kAccelDataType)) {
    if (ev.found_suid.low != 0u || ev.found_suid.high != 0u) {
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      IOLockLock(fLock);
      fAccelSuid = ev.found_suid;
      fAccelHasSuid = true;
      muyu_stream_want(&fAccelStream, sleeping ? 0 : 1, now);
      wakeStateLocked();
      IOLockUnlock(fLock);
      if (!sleeping) (void)driveStream(StreamKind::kAccel, false);
    }
    return;
  }

  if (ev.has_error_event) {
    bool handled = false;
    IOLockLock(fLock);
    if (fAccelHasSuid && qsh_suid_eq(ev.src_suid, fAccelSuid) &&
        (fAccelStream.state == MUYU_STREAM_ENABLING || fAccelStream.state == MUYU_STREAM_ON)) {
      muyu_stream_error(&fAccelStream, now);
      muyu_guard_result(&fGuard, 0);
      wakeStateLocked();
      handled = true;
    }
    IOLockUnlock(fLock);
    if (handled) {
      IOLog("MuyuSensors: Accel QSH error event 130 (code=%u); dirty backoff recovery\n", ev.error_code);
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      (void)driveStream(StreamKind::kAccel, sleeping);
    }
    return;
  }

  if (!ev.has_sensor_data || ev.data_count < 3u) return;
  if (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u) return;

  int32_t ax = 0, ay = 0, az = 0;
  if (!qsh_f32_bits_to_mg(ev.data_bits[0], &ax) ||
      !qsh_f32_bits_to_mg(ev.data_bits[1], &ay) ||
      !qsh_f32_bits_to_mg(ev.data_bits[2], &az)) {
    return;
  }

  bool match = false;
  int evKind = MUYU_STREAM_EV_DROP;
  bool orientChanged = false;
  MuyuOrient orient = MUYU_ORIENT_NONE;
  uint32_t orientSeq = 0u;
  IOLockLock(fLock);
  match = fAccelHasSuid && qsh_suid_eq(ev.src_suid, fAccelSuid);
  if (match) {
    evKind = muyu_stream_event(&fAccelStream, now);
    if (evKind != MUYU_STREAM_EV_DROP) {
      if (evKind == MUYU_STREAM_EV_FIRST) {
        fOrient.candidate = MUYU_ORIENT_NONE;
        fOrient.candidate_since_ms = 0u;
      }
      // SM8635 muyu lsm6dso (.orient = -x, -y, +z) verified live on Z63l:
      //   flat face-up:            (28, 19, +1002) -> +Z out of screen
      //   landscape (camera top):  (+751, +6, +666) -> +X is camera/top edge
      //   right-handed frame => +Y is left short edge, -Y is right short edge.
      // SensorsCore classify_pose() maps (+Y->TOP/0, +X->RIGHT/90, -Y->BOTTOM/180, -X->LEFT/270),
      // and live Z63l confirmed display_rot=90 rotates 90 deg CCW.
      // Swap (ax, ay) -> (ay, ax) so:
      //   +X (camera top)    -> TOP    (1 -> 0 deg)
      //   +Y (camera right)  -> RIGHT  (2 -> 90 deg CCW)
      //   -X (camera bottom) -> BOTTOM (3 -> 180 deg)
      //   -Y (camera left)   -> LEFT   (4 -> 270 deg CW)
      orientChanged = (muyu_orient_update(&fOrient, ay, ax, az, now, 0) != 0);
      orient = fOrient.current;
      if (orientChanged) orientSeq = ++fOrientSeq;
    }
  }
  IOLockUnlock(fLock);

  if (!match || evKind == MUYU_STREAM_EV_DROP) return;
  if (orientChanged) {
    setProperty("muyu-sensors-edge", muyu_orient_name(orient));
    setProperty("muyu-sensors-orient", static_cast<unsigned long long>(orient), 32);
    setProperty("muyu-sensors-orient-seq", static_cast<unsigned long long>(orientSeq), 32);
  }
  if (orientChanged || (rawSeq % 20u) == 1u) {
    setProperty("muyu-sensors-accel-rx", static_cast<unsigned long long>(rawSeq), 32);
    char mgBuf[48];
    snprintf(mgBuf, sizeof(mgBuf), "%d,%d,%d", ax, ay, az);
    setProperty("muyu-sensors-accel-mg", mgBuf);
  }
}

void MuyuSensors::handleRgbRx(const uint8_t *data, uint32_t length) {
  if (!fLock || !data || !length || !fTrueToneEnabled) return;
  const uint64_t now = nowMsSys();
  if (data[0] == QSH_QMI_TYPE_RESP) {
    uint16_t txn = 0u;
    int ok = 0;
    uint32_t resErr = 0u;
    if (qsh_qmi_parse_sns_resp(data, length, &txn, &ok, &resErr) != 0) return;
    bool matched = false;
    bool fallback = false;
    IOLockLock(fLock);
    matched = (muyu_stream_response_txn(&fRgbStream, txn, ok, now) != 0);
    if (matched) {
      __atomic_store_n(&native_rgb_stats[3], fRgbStream.state, __ATOMIC_RELAXED);
      if (!ok) {
        __atomic_fetch_add(&native_rgb_stats[10], 1, __ATOMIC_RELAXED);
        if (fRgbStream.fails >= kRgbMaxFailsBeforeFallback) fallback = true;
      }
      wakeStateLocked();
    }
    IOLockUnlock(fLock);
    if (fallback) notifyRgbFallback();
    if (matched) {
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      (void)driveStream(StreamKind::kRgb, sleeping);
    }
    return;
  }
  if (data[0] != QSH_QMI_TYPE_IND) return;
  const uint8_t *pb = nullptr;
  size_t pbLen = 0u;
  uint64_t clientId = 0u;
  if (qsh_qmi_extract_ind_pb(data, length, &clientId, &pb, &pbLen) != 0) {
    __atomic_fetch_add(&native_rgb_stats[10], 1, __ATOMIC_RELAXED);
    return;
  }
  __atomic_fetch_add(&native_rgb_stats[4], 1, __ATOMIC_RELAXED);

  QshEventParsed ev;
  if (qsh_pb_parse_client_event(pb, pbLen, &ev) != 0) {
    __atomic_fetch_add(&native_rgb_stats[10], 1, __ATOMIC_RELAXED);
    return;
  }

  if (ev.has_suid_resp && strEq(ev.suid_data_type, kRgbDataType)) {
    if (ev.found_suid.low != 0u || ev.found_suid.high != 0u) {
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      IOLockLock(fLock);
      fRgbSuid = ev.found_suid;
      fRgbHasSuid = true;
      fRgbUnavailable = false;
      muyu_stream_want(&fRgbStream, sleeping ? 0 : 1, now);
      wakeStateLocked();
      IOLockUnlock(fLock);
      __atomic_store_n(&native_rgb_stats[2], 1, __ATOMIC_RELAXED);
      // Do NOT call setColorAvailable(true) / publish "crgb"=1 on SUID discovery;
      // defer until handleRgbRx() decodes the first valid "rgb" sample.
      if (!sleeping) (void)driveStream(StreamKind::kRgb, false);
    } else {
      bool markAbsent = false;
      bool logOnce = false;
      IOLockLock(fLock);
      if (fAlsHasSuid && !fRgbHasSuid) {
        fRgbUnavailable = true;
        markAbsent = true;
        if (!fRgbFallbackLogged) {
          fRgbFallbackLogged = true;
          logOnce = true;
        }
        wakeStateLocked();
      }
      IOLockUnlock(fLock);
      if (markAbsent) {
        __atomic_store_n(&native_rgb_stats[2], -1, __ATOMIC_RELAXED);
        notifyRgbFallback();
        if (logOnce) {
          IOLog("MuyuSensors: QSH \"rgb\" SUID absent; falling back cleanly to lux-only ALS\n");
        }
      }
    }
    return;
  }

  if (ev.has_error_event) {
    bool handled = false;
    bool fallback = false;
    IOLockLock(fLock);
    if (fRgbHasSuid && qsh_suid_eq(ev.src_suid, fRgbSuid) &&
        (fRgbStream.state == MUYU_STREAM_ENABLING || fRgbStream.state == MUYU_STREAM_ON)) {
      muyu_stream_error(&fRgbStream, now);
      __atomic_store_n(&native_rgb_stats[3], fRgbStream.state, __ATOMIC_RELAXED);
      if (fRgbStream.fails >= kRgbMaxFailsBeforeFallback) fallback = true;
      wakeStateLocked();
      handled = true;
    }
    IOLockUnlock(fLock);
    if (handled) {
      __atomic_fetch_add(&native_rgb_stats[10], 1, __ATOMIC_RELAXED);
      IOLog("MuyuSensors: RGB QSH error event 130 (code=%u); dirty backoff recovery\n", ev.error_code);
      if (fallback) notifyRgbFallback();
      const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
      (void)driveStream(StreamKind::kRgb, sleeping);
    }
    return;
  }

  if (!ev.has_sensor_data || ev.data_count < 1u) return;

  bool match = false;
  int evKind = MUYU_STREAM_EV_DROP;
  uint32_t rgbSeq = 0u;
  MuyuAlsHidService *hid = nullptr;
  IOLockLock(fLock);
  match = fRgbHasSuid && qsh_suid_eq(ev.src_suid, fRgbSuid);
  if (match) {
    evKind = muyu_stream_event(&fRgbStream, now);
    if (evKind != MUYU_STREAM_EV_DROP && __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) == 0u) {
      rgbSeq = ++fRgbRxCount;
      if (fAlsHid) {
        hid = fAlsHid;
        hid->retain();
      }
    }
  }
  IOLockUnlock(fLock);

  if (!match) return;
  if (evKind == MUYU_STREAM_EV_DROP || __atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u) {
    if (hid) hid->release();
    return;
  }

  __atomic_store_n(&native_rgb_stats[8], static_cast<int32_t>(ev.data_count), __ATOMIC_RELAXED);
  __atomic_store_n(&native_rgb_stats[9], static_cast<int32_t>(ev.data_total), __ATOMIC_RELAXED);

  SensorsQshRgbDecoded decoded{};
  const int ok = sensors_colour_decode_qsh_rgb(ev.data_bits, ev.data_count, fRgbLayout, &decoded);

  if (rgbSeq == 1u || (rgbSeq % 20u) == 0u) {
    uint32_t ch[4] = {};
    for (uint32_t k = 0u; k < ev.data_count && k < 4u; ++k) {
      (void)qsh_f32_bits_to_u32(ev.data_bits[k], &ch[k]);
    }
    const uint32_t cctLog = ok ? static_cast<uint32_t>(decoded.kelvin + 0.5) : 0u;
    char diagBuf[128];
    snprintf(diagBuf, sizeof(diagBuf), "cnt=%u/%u ok=%d src=%u cct=%u ch=%u,%u,%u,%u",
             ev.data_count, ev.data_total, ok, decoded.source, cctLog,
             ch[0], ch[1], ch[2], ch[3]);
    setProperty("muyu-sensors-rgb-diag", diagBuf);
    if (rgbSeq == 1u) {
      IOLog("MuyuSensors: RGB first sample (%s)\n", diagBuf);
    }
  }

  if (!ok) {
    __atomic_fetch_add(&native_rgb_stats[10], 1, __ATOMIC_RELAXED);
    if (hid) hid->release();
    return;
  }

  const uint32_t cctU32 = muyu_als_clamp_cct_k(static_cast<uint32_t>(decoded.kelvin + 0.5));
  __atomic_fetch_add(&native_rgb_stats[5], 1, __ATOMIC_RELAXED);
  __atomic_store_n(&native_rgb_stats[6], static_cast<int32_t>(cctU32), __ATOMIC_RELAXED);
  __atomic_store_n(&native_rgb_stats[7], static_cast<int32_t>(decoded.source), __ATOMIC_RELAXED);

  if (hid) {
    hid->setColorAvailable(true);
    hid->onColorSample(decoded, evKind == MUYU_STREAM_EV_FIRST);
    hid->release();
  }
}

void MuyuSensors::qrtrServiceCb(void *ctx, uint32_t service, uint32_t,
                                uint32_t node, uint32_t port, int added) {
  if (ctx) static_cast<MuyuSensors *>(ctx)->handleServiceEvent(service, node, port, added);
}

void MuyuSensors::qrtrAlsRxCb(void *ctx, uint32_t, uint32_t node, uint32_t from,
                              const uint8_t *data, uint32_t length) {
  auto *self = static_cast<MuyuSensors *>(ctx);
  if (self && self->currentSource(node, from)) self->handleAlsRx(data, length);
}

void MuyuSensors::qrtrAccelRxCb(void *ctx, uint32_t, uint32_t node, uint32_t from,
                                const uint8_t *data, uint32_t length) {
  auto *self = static_cast<MuyuSensors *>(ctx);
  if (self && self->currentSource(node, from)) self->handleAccelRx(data, length);
}

void MuyuSensors::qrtrRgbRxCb(void *ctx, uint32_t, uint32_t node, uint32_t from,
                              const uint8_t *data, uint32_t length) {
  auto *self = static_cast<MuyuSensors *>(ctx);
  if (self && self->currentSource(node, from)) self->handleRgbRx(data, length);
}

void MuyuSensors::publishAlsHid() {
  IOLockLock(fLock);
  const bool exists = (fAlsHid != nullptr);
  IOLockUnlock(fLock);
  if (exists) return;

  auto *svc = new MuyuAlsHidService;
  if (!svc) return;
  if (!svc->init(nullptr)) {
    svc->release();
    return;
  }
  svc->configureTrueTone(fTrueToneEnabled);
  if (!svc->attach(this)) {
    svc->release();
    return;
  }
  if (!svc->start(this)) {
    svc->detach(this);
    svc->release();
    return;
  }
  svc->registerService();
  IOLockLock(fLock);
  if (fAlsHid == nullptr && __atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) == 0u) {
    fAlsHid = svc;
    svc = nullptr;
  }
  IOLockUnlock(fLock);
  if (svc) {
    svc->setSuspended(true);
    svc->terminate(kIOServiceSynchronous);
    svc->release();
  }
}

void MuyuSensors::teardownAlsHid() {
  MuyuAlsHidService *svc = nullptr;
  IOLockLock(fLock);
  svc = fAlsHid;
  fAlsHid = nullptr;
  IOLockUnlock(fLock);
  if (!svc) return;
  svc->setSuspended(true);
  svc->terminate(kIOServiceSynchronous);
  svc->release();
}

// Bounded retry waiting for MuyuPower -> muyu_adsp_start() to publish muyu_adsp_sensors_enabled().
// Wakes immediately on stop() via fQuit wakeup; never polls indefinitely.
bool MuyuSensors::waitForAdspSensors() {
  static const uint32_t kDelaysMs[] = {
      500u, 500u, 1000u, 1000u, 1000u, 2000u, 2000u, 2000u, 2000u, 2000u,
      2000u, 2000u, 2000u, 2000u, 2000u, 2000u, 2000u, 2000u, 2000u, 2000u,
      2000u, 2000u, 2000u, 2000u, 2000u, 2000u, 2000u, 2000u, 2000u, 2000u,
  };
  for (unsigned i = 0; i < sizeof(kDelaysMs) / sizeof(kDelaysMs[0]); ++i) {
    if (__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) != 0u) return false;
    if (muyu_adsp_sensors_enabled()) return true;
    uint64_t deadline = 0;
    clock_interval_to_deadline(kDelaysMs[i], kMillisecondScale, &deadline);
    IOLockLock(fLock);
    if (__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) == 0u && !muyu_adsp_sensors_enabled()) {
      (void)IOLockSleepDeadline(fLock, const_cast<void *>(static_cast<const volatile void *>(&fQuit)),
                                deadline, THREAD_UNINT);
    }
    IOLockUnlock(fLock);
  }
  return muyu_adsp_sensors_enabled() != 0;
}

bool MuyuSensors::start(IOService *provider) {
  if (!IOService::start(provider)) return false;

  fLock = IOLockAlloc();
  if (!fLock) {
    IOLog("MuyuSensors: IOLockAlloc failed; failing closed\n");
    return false;
  }

  fMode = bootArgU32("muyu-sensors", MUYU_SENSORS_DEFAULT);
  fClientProc = bootArgU32("muyu-sensors-apss", 0) == 1 ? QSH_CLIENT_PROC_APSS : QSH_CLIENT_PROC_SSC;
  if (fMode) setProperty("muyu-sensors-client", fClientProc == QSH_CLIENT_PROC_APSS ? "apss" : "ssc");
  fTrueToneEnabled = (bootArgU32("muyu-sensors-truetone", MUYU_SENSORS_TRUETONE_DEFAULT) != 0u);
  fRgbLayout = bootArgU32("muyu-sensors-rgb-layout", SENSORS_RGB_LAYOUT_AUTO);
  __atomic_store_n(&native_als_stats[0], static_cast<int32_t>(fMode), __ATOMIC_RELAXED);
  __atomic_store_n(&native_als_stats[2], -1, __ATOMIC_RELAXED);
  __atomic_store_n(&native_als_stats[3], -1, __ATOMIC_RELAXED);
  __atomic_store_n(&native_als_stats[14], 1, __ATOMIC_RELAXED);
  __atomic_store_n(&native_fastrpc_stats[2], 12, __ATOMIC_RELAXED);  // compute_cb12
  __atomic_store_n(&native_fastrpc_stats[15], 1, __ATOMIC_RELAXED);  // ro=1
  __atomic_store_n(&native_rgb_stats[0], fTrueToneEnabled ? 1 : 0, __ATOMIC_RELAXED);

  registerSysctl();

  muyu_guard_init(&fGuard, 3u);
  muyu_orient_init(&fOrient, 350u);
  muyu_als_init(&fAls);
  muyu_stream_defaults(&fStreamCfg);
  muyu_stream_init(&fAlsStream, &fStreamCfg);
  muyu_stream_init(&fAccelStream, &fStreamCfg);
  muyu_stream_init(&fRgbStream, &fStreamCfg);

  setProperty("muyu-sensors-edge", muyu_orient_name(fOrient.current));
  setProperty("muyu-sensors-orient", static_cast<unsigned long long>(fOrient.current), 32);
  setProperty("muyu-sensors-orient-seq", 0ULL, 32);
  setProperty("muyu-sensors-light-target", static_cast<int64_t>(fAls.last_target), 32);
  setProperty("muyu-sensors-truetone", fTrueToneEnabled);

  if (fMode == 0) {
    // Opt-in default: completely inert, zero threads, zero QRTR ports, zero HID service, zero wakeups.
    setProperty("muyu-sensors-state", "disabled");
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
    IOLog("MuyuSensors: failed to start worker thread; failing closed\n");
    muyu_als_latch_fault(&fAls);
    setProperty("muyu-sensors-state", "fault-closed");
    registerService();
    return true;  // Never block boot.
  }
  fWorker = th;
  registerService();
  return true;
}

void MuyuSensors::stop(IOService *provider) {
  __atomic_store_n(&fQuit, 1u, __ATOMIC_RELEASE);
  if (fLock) {
    IOLockLock(fLock);
    IOLockWakeup(fLock, const_cast<void *>(static_cast<const volatile void *>(&fQuit)), false);
    wakeStateLocked();
    while (fWorkerStarted && !fWorkerDone) {
      IOLockSleep(fLock, &fWorkerDone, THREAD_UNINT);
    }
    IOLockUnlock(fLock);
  }
  if (fWorker) {
    thread_deallocate(fWorker);
    fWorker = nullptr;
  }
  if (fMode != 0) {
    // Drain active streams and unhook/unregister BEFORE tearing down fAlsHid.
    muyu_adsp_qrtr_set_service_hook(nullptr, nullptr);
    drainStreamsForSleep();
    (void)muyu_adsp_qrtr_unregister_port(kAlsClientPort);
    (void)muyu_adsp_qrtr_unregister_port(kAccelClientPort);
    if (fRgbPortRegistered) {
      (void)muyu_adsp_qrtr_unregister_port(kRgbClientPort);
      fRgbPortRegistered = false;
    }
    muyu_adsp_sensors_set_power_paused(1);
    teardownAlsHid();
  }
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

IOReturn MuyuSensors::setPowerState(unsigned long powerStateOrdinal, IOService *) {
  const bool sleeping = (powerStateOrdinal == 0);
  const bool wasSleeping = (__atomic_exchange_n(&fSleeping, sleeping ? 1u : 0u, __ATOMIC_ACQ_REL) != 0u);
  if (fMode == 0 || !fLock || sleeping == wasSleeping) return kIOPMAckImplied;

  __atomic_store_n(&native_als_stats[14], sleeping ? 0 : 1, __ATOMIC_RELAXED);
  MuyuAlsHidService *hid = nullptr;
  IOLockLock(fLock);
  if (fAlsHid) {
    hid = fAlsHid;
    hid->retain();
  }
  IOLockUnlock(fLock);

  if (sleeping) {
    // Wait synchronously (bounded up to kSleepWaitMs) for active streams to finish
    // QMI DISABLE cleanly before pausing ADSP transport and acknowledging sleep.
    drainStreamsForSleep();
    if (hid) hid->setSuspended(true);
    muyu_adsp_sensors_set_power_paused(1);
    setProperty("muyu-sensors-state", "suspended");
  } else {
    muyu_adsp_sensors_set_power_paused(0);
    if (hid) {
      hid->setSuspended(false);
      hid->replayOnWake();
    }
    const uint64_t now = nowMsSys();
    bool svcUp = false, alsHas = false, accHas = false, rgbWant = false, rgbHas = false;
    IOLockLock(fLock);
    svcUp = fSvcUp;
    alsHas = fAlsHasSuid;
    accHas = fAccelHasSuid;
    rgbWant = fTrueToneEnabled && fRgbPortRegistered && !fRgbUnavailable;
    rgbHas = fRgbHasSuid;
    muyu_stream_want(&fAlsStream, 1, now);
    muyu_stream_want(&fAccelStream, 1, now);
    if (rgbWant) muyu_stream_want(&fRgbStream, 1, now);
    wakeStateLocked();
    IOLockUnlock(fLock);
    if (svcUp) {
      if (alsHas) (void)driveStream(StreamKind::kAls, false);
      else sendSuidLookup(kAlsClientPort, kAlsDataType);
      if (accHas) (void)driveStream(StreamKind::kAccel, false);
      else sendSuidLookup(kAccelClientPort, kAccelDataType);
      if (rgbWant) {
        if (rgbHas) (void)driveStream(StreamKind::kRgb, false);
        else sendSuidLookup(kRgbClientPort, kRgbDataType);
      }
      setProperty("muyu-sensors-state", "active-awaiting-qrtr");
    }
  }
  if (hid) hid->release();
  // Synchronous completion within kSleepWaitMs; kIOPMAckImplied acknowledges the power change.
  return kIOPMAckImplied;
}

void MuyuSensors::finishWorker() {
  if (fLock) {
    IOLockLock(fLock);
    fWorkerDone = true;
    IOLockWakeup(fLock, &fWorkerDone, false);
    IOLockUnlock(fLock);
  }
}

void MuyuSensors::workerEntry(void *arg, wait_result_t) {
  auto *self = static_cast<MuyuSensors *>(arg);
  self->worker();
  self->finishWorker();
}

void MuyuSensors::worker() {
#ifdef KERNEL
  thread_set_thread_name(current_thread(), "muyu-sensors");
#endif
  IOLockLock(fLock);
  const bool allowed = (muyu_guard_allow(&fGuard) != 0);
  IOLockUnlock(fLock);
  if (!allowed) {
    setProperty("muyu-sensors-state", "guard-tripped");
    return;
  }

  publishAlsHid();

  if (!muyu_adsp_sensors_enabled()) {
    __atomic_store_n(&native_als_stats[1], 0, __ATOMIC_RELAXED);
    setProperty("muyu-sensors-state", "awaiting-adsp-transport");
    if (!waitForAdspSensors()) {
      if (__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) == 0u) {
        IOLog("MuyuSensors: mode=%u timed out waiting for MuyuAdspCore muyu-sensors=1 transport\n", fMode);
      }
      return;
    }
  }
  if (__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) != 0u) return;

  const int rcAls = muyu_adsp_qrtr_register_port(0u, 0u, kAlsClientPort, qrtrAlsRxCb, this);
  const int rcAcc = muyu_adsp_qrtr_register_port(0u, 0u, kAccelClientPort, qrtrAccelRxCb, this);
  if (rcAls != 0 || rcAcc != 0) {
    IOLockLock(fLock);
    muyu_guard_result(&fGuard, 0);
    IOLockUnlock(fLock);
    (void)muyu_adsp_qrtr_unregister_port(kAlsClientPort);
    (void)muyu_adsp_qrtr_unregister_port(kAccelClientPort);
    __atomic_store_n(&native_als_stats[1], -1, __ATOMIC_RELAXED);
    setProperty("muyu-sensors-state", "fault-closed");
    IOLog("MuyuSensors: QRTR port registration failed (als=%d accel=%d)\n", rcAls, rcAcc);
    return;
  }

  if (fTrueToneEnabled) {
    const int rcRgb = muyu_adsp_qrtr_register_port(0u, 0u, kRgbClientPort, qrtrRgbRxCb, this);
    if (rcRgb == 0) {
      fRgbPortRegistered = true;
      __atomic_store_n(&native_rgb_stats[1], 1, __ATOMIC_RELAXED);
    } else {
      fRgbPortRegistered = false;
      __atomic_store_n(&native_rgb_stats[1], 0, __ATOMIC_RELAXED);
      __atomic_store_n(&native_rgb_stats[2], -1, __ATOMIC_RELAXED);
      notifyRgbFallback();
      IOLog("MuyuSensors: QRTR RGB port 0x%x registration failed (%d); continuing lux-only\n",
            kRgbClientPort, rcRgb);
    }
  }

  __atomic_store_n(&native_als_stats[1], 1, __ATOMIC_RELAXED);
  setProperty("muyu-sensors-state", "active-awaiting-qrtr");
  muyu_adsp_qrtr_set_service_hook(qrtrServiceCb, this);

  uint32_t node = 0u, port = 0u;
  if (muyu_adsp_qrtr_find_remote(MUYU_QMI_SVC_SNS_CLIENT, &node, &port) == 0) {
    handleServiceEvent(MUYU_QMI_SVC_SNS_CLIENT, node, port, 1);
  }

  bool hasHid = false;
  IOLockLock(fLock);
  hasHid = (fAlsHid != nullptr);
  IOLockUnlock(fLock);
  IOLog("MuyuSensors: mode=%u active (ALS 0xFF00/0x04 HID=%d, TrueTone rgb=%d port=0x%x, IMU accel port=0x%x, cb12 pd=%u sid=0x%x/0x%x)\n",
        fMode, hasHid ? 1 : 0, (fTrueToneEnabled && fRgbPortRegistered) ? 1 : 0, kRgbClientPort,
        kAccelClientPort, MUYU_SENSORS_PD_TYPE, MUYU_SENSORS_SMMU_SID_A, MUYU_SENSORS_SMMU_SID_B);

  // Bounded post-FastRPC re-query + event-driven AutoStream watchdog/backoff loop.
  // Zero idle wakeups once SUIDs arrive and all active streams are settled (deadline == 0).
  uint32_t seenReq = __atomic_load_n(&gRequerySeq, __ATOMIC_ACQUIRE);
  muyusensors::SuidDiscovery discovery;
  while (__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) == 0u) {
    const uint64_t now = nowMsSys();
    const bool sleeping = (__atomic_load_n(&fSleeping, __ATOMIC_ACQUIRE) != 0u);
    if (!sleeping) {
      driveAllStreams(false);
      if (discovery.needsStatus(now)) syncAdspTelemetry();
    }

    const uint32_t curReq = __atomic_load_n(&gRequerySeq, __ATOMIC_ACQUIRE);
    if (curReq != seenReq) {
      seenReq = curReq;
      requeryAll();
    }

    uint64_t due = 0u;
    IOLockLock(fLock);
    const bool rgbSettled = !fTrueToneEnabled || !fRgbPortRegistered || fRgbHasSuid || fRgbUnavailable;
    const bool gotAll = fAlsHasSuid && fAccelHasSuid && rgbSettled;
    if (!sleeping) {
      if (fAlsHasSuid) {
        const uint64_t d = muyu_stream_deadline(&fAlsStream, now);
        if (d && (!due || d < due)) due = d;
      }
      if (fAccelHasSuid) {
        const uint64_t d = muyu_stream_deadline(&fAccelStream, now);
        if (d && (!due || d < due)) due = d;
      }
      if (fTrueToneEnabled && fRgbPortRegistered && fRgbHasSuid && !fRgbUnavailable) {
        const uint64_t d = muyu_stream_deadline(&fRgbStream, now);
        if (d && (!due || d < due)) due = d;
      }
    }
    const bool serving = __atomic_load_n(&native_fastrpc_stats[0], __ATOMIC_RELAXED) == 7;
    const auto action = discovery.step(now, fServiceEpoch, !sleeping && fSvcUp && !gotAll, serving);
    if (action.lookup) {
      const bool als = !fAlsHasSuid, accel = !fAccelHasSuid;
      const uint32_t epoch = fServiceEpoch;
      IOLockUnlock(fLock);
      if (als) sendSuidLookup(kAlsClientPort, kAlsDataType, epoch);
      if (accel) sendSuidLookup(kAccelClientPort, kAccelDataType, epoch);
      if (!rgbSettled) sendSuidLookup(kRgbClientPort, kRgbDataType, epoch);
      if (als || accel) sendSuidLookup(kAlsClientPort, kRegistryDataType, epoch);
      continue;
    }
    if (action.deadline && (!due || action.deadline < due)) due = action.deadline;
    if (action.expired && !rgbSettled) {
      fRgbUnavailable = true;
      IOLockUnlock(fLock);
      __atomic_store_n(&native_rgb_stats[2], -1, __ATOMIC_RELAXED);
      notifyRgbFallback();
      IOLog("MuyuSensors: QSH \"rgb\" SUID lookup timed out; falling back to lux-only ALS\n");
      continue;
    }
    uint64_t sleepMs = 0u;
    if (due > 0u) {
      sleepMs = (due > now) ? (due - now) : 10u;
      if (sleepMs < 10u) sleepMs = 10u;
    }
    if (__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) == 0u) {
      if (sleepMs == 0u) {
        (void)IOLockSleep(fLock, &fStateWakeSeq, THREAD_UNINT);
      } else {
        uint64_t dl = 0;
        clock_interval_to_deadline(static_cast<uint32_t>(sleepMs > 60000u ? 60000u : sleepMs),
                                   kMillisecondScale, &dl);
        (void)IOLockSleepDeadline(fLock, &fStateWakeSeq, dl, THREAD_UNINT);
      }
    }
    IOLockUnlock(fLock);

    if (__atomic_load_n(&fQuit, __ATOMIC_ACQUIRE) != 0u) break;
  }
}

extern "C" kern_return_t native_kext_start(kmod_info_t *, void *) {
  return KERN_SUCCESS;
}

extern "C" kern_return_t native_kext_stop(kmod_info_t *, void *) {
  return KERN_SUCCESS;
}
