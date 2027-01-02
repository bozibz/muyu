// SPDX-License-Identifier: MIT
// Downstream USB hub port resume helper, ported from Snapdragon-Hackintosh X1EHubResume.hpp (MIT).
// A root port in U0 does not imply a downstream hub port is awake: on Qualcomm DWC3 hosts without Apple Type-C PM,
// downstream ports on USB2/USB3 hubs can remain suspended (USB2 status 0x0107, USB3 PLS=U3 0x0263) while macOS tries
// to read the child device's initial descriptor. This helper wakes only valid suspended child ports on buses 0..3.
#pragma once
#include <stdint.h>

namespace pianohubresume {

// Minimal 8-byte StandardUSB::DeviceRequest layout matching IOUSBHostFamily ABI (avoids KDK IOUSBHostDevice.h dependency).
struct PortRequest {
  uint8_t bmRequestType;
  uint8_t bRequest;
  uint16_t wValue;
  uint16_t wIndex;
  uint16_t wLength;
};
static_assert(sizeof(PortRequest) == 8, "StandardUSB::DeviceRequest must be 8 bytes");

// Reject disconnects, resets, over-current, and any pending status change bits.
constexpr bool suspended(bool ss, uint16_t status, uint16_t change)
{
  return !change && (ss ? (status & 0x3ffu) == 0x263u : (status & 0x11fu) == 0x107u);
}

constexpr bool active(bool ss, uint16_t status)
{
  return ss ? (status & 0x3ffu) == 0x203u : (status & 0x11fu) == 0x103u;
}

// Direct child of a root-attached hub on bus 0..3 (muyu PianoUsbHostNub uses bus-number = 0; X1E uses 1..3).
constexpr bool child(uint32_t root, uint32_t loc, uint32_t port, bool ss)
{
  return (root >> 24) <= 3u && port >= 1u && port <= 15u &&
         (root & 0xffffffu) == (ss ? 0x200000u : 0x100000u) && loc == (root | (port << 16));
}

constexpr bool validHubClass(uint32_t devClass, uint32_t curCfg, uint32_t bcdUsb, uint32_t proto, bool &isSs)
{
  if (devClass != 9u || curCfg != 1u) return false;
  if (bcdUsb >= 0x200u && bcdUsb < 0x300u && proto <= 2u) {
    isSs = false;
    return true;
  }
  if (bcdUsb >= 0x300u && bcdUsb < 0x400u && proto == 3u) {
    isSs = true;
    return true;
  }
  return false;
}

struct WakeResult {
  bool attempted = false;
  bool woke = false;
  uint16_t before = 0;
  uint16_t change = 0;
  uint16_t after = 0;
  int32_t rc = 0;
};

// Portable wake sequence (shared by kext and host tests):
//   doReq(PortRequest &req, void *buf, uint32_t &transferred, uint32_t timeoutMs) -> int32_t (0 = success)
//   stillValid() -> bool
//   sleepMs(uint32_t ms) -> void
template <class DoRequest, class StillValid, class SleepMs>
WakeResult wakePort(bool ss, uint32_t port, DoRequest &&doReq, StillValid &&stillValid, SleepMs &&sleepMs)
{
  WakeResult r;
  if (port < 1u || port > 15u || !stillValid()) return r;
  const uint16_t index = static_cast<uint16_t>(port);
  PortRequest get{0xa3u, 0u, 0u, index, 4u};
  uint8_t bytes[4] = {};
  uint32_t n = 0;
  r.rc = doReq(get, bytes, n, 100u);
  r.before = uint16_t(bytes[0]) | uint16_t(uint16_t(bytes[1]) << 8);
  r.change = uint16_t(bytes[2]) | uint16_t(uint16_t(bytes[3]) << 8);
  r.after = r.before;
  if (r.rc != 0 || n != 4u || !suspended(ss, r.before, r.change) || !stillValid()) return r;

  r.attempted = true;
  // USB 3 SET_FEATURE(PORT_LINK_STATE, U0), USB 2 CLEAR_FEATURE(PORT_SUSPEND).
  PortRequest resume{0x23u, uint8_t(ss ? 3u : 1u), uint16_t(ss ? 5u : 2u), index, 0u};
  n = 0;
  r.rc = doReq(resume, nullptr, n, 100u);
  if (r.rc != 0) return r;

  sleepMs(ss ? 2u : 25u);
  for (unsigned i = 0; i < 4u; ++i) {
    if (!stillValid()) break;
    n = 0;
    r.rc = doReq(get, bytes, n, 100u);
    if (r.rc != 0 || n != 4u) break;
    r.after = uint16_t(bytes[0]) | uint16_t(uint16_t(bytes[1]) << 8);
    if (active(ss, r.after) || !(r.after & 1u) || (r.after & 0x18u)) break;
    if (i < 3u) sleepMs(4u);
  }
  r.woke = active(ss, r.after);
  return r;
}

#ifdef KERNEL
}  // namespace pianohubresume

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <string.h>

extern "C" IOReturn piano_iousbhostdevice_deviceRequest(
    IOService *hub, IOService *client, pianohubresume::PortRequest &request, void *buffer, uint32_t &transferred,
    uint32_t timeout) __asm__("__ZN15IOUSBHostDevice13deviceRequestEP9IOServiceRN11StandardUSB13DeviceRequestEPvRjj");

namespace pianohubresume {

inline uint32_t usbNumberProp(IOService *obj, const char *key)
{
  if (!obj) return 0u;
  OSObject *val = obj->copyProperty(key);
  OSNumber *num = OSDynamicCast(OSNumber, val);
  const uint32_t result = num ? num->unsigned32BitValue() : 0u;
  OSSafeReleaseNULL(val);
  return result;
}

inline uint32_t portNumberProp(IOService *port)
{
  if (!port) return 0u;
  OSObject *obj = port->copyProperty("usb-port-number");
  OSData *data = OSDynamicCast(OSData, obj);
  uint32_t p = 0u;
  if (data && data->getLength() == sizeof(p) && data->getBytesNoCopy())
    memcpy(&p, data->getBytesNoCopy(), sizeof(p));
  else if (OSNumber *num = OSDynamicCast(OSNumber, obj))
    p = num->unsigned32BitValue();
  OSSafeReleaseNULL(obj);
  return p;
}

inline bool wakePortService(IOService *port)
{
  if (!port || port->isInactive()) return false;
  IOService *driver = port->getProvider();
  if (!driver || driver->isInactive()) return false;
  IOService *hub = driver->getProvider();
  if (!hub || hub->isInactive() || !hub->metaCast("IOUSBHostDevice")) return false;
  bool ss = false;
  if (!validHubClass(usbNumberProp(hub, "bDeviceClass"), usbNumberProp(hub, "kUSBCurrentConfiguration"),
                     usbNumberProp(hub, "bcdUSB"), usbNumberProp(hub, "bDeviceProtocol"), ss))
    return false;
  struct Hold {
    IOService *node;
    explicit Hold(IOService *s) : node(s) { node->retain(); }
    ~Hold() { node->release(); }
  } keepPort(port), keepDriver(driver), keepHub(hub);

  const uint32_t p = portNumberProp(port);
  if (!child(usbNumberProp(hub, "locationID"), usbNumberProp(port, "locationID"), p, ss)) return false;

  const WakeResult res = wakePort(
      ss, p,
      [&](PortRequest &req, void *buf, uint32_t &transferred, uint32_t timeoutMs) -> int32_t {
        return int32_t(piano_iousbhostdevice_deviceRequest(hub, hub, req, buf, transferred, timeoutMs));
      },
      [&]() -> bool {
        return !port->isInactive() && !hub->isInactive() && port->getProvider() == driver &&
               driver->getProvider() == hub;
      },
      [](uint32_t ms) { IOSleep(ms); });

  static uint32_t reports = 0u;
  if (res.attempted && __atomic_fetch_add(&reports, 1u, __ATOMIC_RELAXED) < 48u) {
    IOLog("PianoHubResume: ss=%u p=%u before=%x change=%x wake=%u after=%x rc=%x\n", unsigned(ss), p,
          unsigned(res.before), unsigned(res.change), unsigned(res.attempted), unsigned(res.after),
          unsigned(res.rc));
  }
  return res.woke;
}

// Sweep downstream hub ports under an active xHCI controller: wake any port whose child IOUSBHostDevice is
// still waiting for its initial descriptor (no idVendor yet), plus once per newly observed hub port location.
struct SweepState {
  static constexpr unsigned kMaxSeen = 32u;
  uint32_t seenLoc[kMaxSeen] = {};
  unsigned seenCount = 0u;

  void reset() { seenCount = 0u; }

  bool markSeen(uint32_t loc)
  {
    for (unsigned i = 0; i < seenCount; ++i)
      if (seenLoc[i] == loc) return false;
    if (seenCount < kMaxSeen) seenLoc[seenCount++] = loc;
    return true;
  }
};

inline void sweepHostHubs(IOService *xhci, SweepState &state)
{
  if (!xhci || xhci->isInactive()) return;
  IORegistryIterator *it = IORegistryIterator::iterateOver(xhci, gIOServicePlane, kIORegistryIterateRecursively);
  if (!it) return;
  while (IORegistryEntry *entry = it->getNextObject()) {
    IOService *svc = OSDynamicCast(IOService, entry);
    if (!svc || svc->isInactive()) continue;
    if (svc->metaCast("IOUSBHostDevice") && !svc->getProperty("idVendor")) {
      (void)wakePortService(svc->getProvider());
      continue;
    }
    if (svc->metaCast("AppleUSBHostPort")) {
      const uint32_t loc = usbNumberProp(svc, "locationID");
      if (loc && (loc & 0x0f0000u) != 0u && state.markSeen(loc)) (void)wakePortService(svc);
    }
  }
  it->release();
}
#endif

}  // namespace pianohubresume
