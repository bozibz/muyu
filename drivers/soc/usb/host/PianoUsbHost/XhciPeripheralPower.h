// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple IOUSBHostFamily / AppleUSBXHCI nub power budgeting, peripheral enumeration readiness (hubs, HID, USB Audio DAC,
// USB3 MSC/NVMe), IRQ latency vs GIC SPI 133 policy, SMMU 0x40 DMA validation, and 427-slot A2 vtable ABI invariants
// (ported from Snapdragon8Elite-Hackintosh PianoUsbHost/XhciPeripheralPower.h). Pure freestanding C++ for both
// PianoUsbHost/PianoXhciHost and host tests.
#pragma once
#ifndef PIANO_XHCI_PERIPHERAL_POWER_H
#define PIANO_XHCI_PERIPHERAL_POWER_H
#include <stddef.h>
#include <stdint.h>

namespace pianousbhost {

// ------------------------------------------------------------------------------------ Apple nub power budget policy
// Sources powering downstream USB devices attached to the single Type-C port:
//   otgReverseBoost   : tablet reverse 5V OTG boost (vbus == 1, hardware capped 500/900/1500 mA)
//   selfPoweredDock   : dock / monitor supplies external PD VBUS while we host (vbus == 0, externalPower or Rp >= 1.5 A)
//   busPoweredSinkHost: UFP dock / sink-host fallback without confirmed PD wall supply (vbus == 0, sinkHost)
//   diagnostic        : level-6 probe/diagnostic mode without negotiated VBUS witness
enum class UsbPowerSource : uint8_t {
  otgReverseBoost = 0,
  selfPoweredDock = 1,
  busPoweredSinkHost = 2,
  diagnostic = 3,
};

struct UsbPowerInputs {
  int vbusDirection = 1;         // +1 source (OTG reverse boost), 0 sink (dock powers bus), -1 unknown
  bool sinkHost = false;         // PD/dock host while sinking VBUS
  bool superSpeedActive = true;  // QMP SuperSpeed active (false = UTMI HS-only)
  uint16_t pdPartnerSourceMa = 0;// Type-C Rp / PD contract current (e.g. 500, 900, 1500, 3000)
  uint16_t sc8541LimitMa = 1500; // Hardware OTG 5V boost limit ([500..1500] mA)
  bool externalPowerPresent = false;
  bool diagnostic = false;
};

struct NubPowerProfile {
  UsbPowerSource source = UsbPowerSource::otgReverseBoost;
  uint32_t currentAvailableMa = 900;      // "AAPL,current-available" (32-bit OSNumber)
  uint32_t currentExtraMa = 600;          // "AAPL,current-extra" (32-bit OSNumber)
  uint32_t maxCurrentPerPortMa = 1500;    // "AAPL,max-port-current" (32-bit OSNumber)
  uint32_t sleepCurrentAvailableMa = 0;   // "AAPL,current-available-in-sleep" / "AAPL,current-in-sleep"
  uint32_t sleepMaxPortCurrentMa = 0;     // "AAPL,max-port-current-in-sleep"
  bool builtIn = false;                   // "built-in" 1-byte OSData {0} for removable Type-C root port
  bool disableU1Init = true;              // "u1-init-disable" (proven on QcomDwc3/SM8550+ hubs & DACs)
  bool disableU2Init = true;              // "u2-init-disable" (prevents aggressive U2 sleep drops)

  constexpr uint32_t totalPoolMa() const { return currentAvailableMa + currentExtraMa; }
  constexpr bool admitsDrawMa(uint32_t requestedMa) const
  {
    const uint32_t pool = totalPoolMa();
    return requestedMa <= maxCurrentPerPortMa && requestedMa <= pool;
  }
};

constexpr uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi)
{
  return v < lo ? lo : (v > hi ? hi : v);
}

constexpr NubPowerProfile selectNubPowerProfile(const UsbPowerInputs &in)
{
  NubPowerProfile out;
  out.sleepCurrentAvailableMa = 0;   // OTG/host loan retires cleanly on sleep via LoanEnd::suspend
  out.sleepMaxPortCurrentMa = 0;
  out.builtIn = false;               // external Type-C port, never soldered fixed internal hub
  out.disableU1Init = true;
  out.disableU2Init = true;

  if (in.diagnostic || in.vbusDirection < 0) {
    out.source = UsbPowerSource::diagnostic;
    out.currentAvailableMa = in.superSpeedActive ? 900u : 500u;
    out.currentExtraMa = 0u;
    out.maxCurrentPerPortMa = out.currentAvailableMa;
    return out;
  }

  if (in.vbusDirection == 1) {
    // Reverse 5V boost OTG source: support standard 500/900/1500 mA tiers safely under boost budget.
    out.source = UsbPowerSource::otgReverseBoost;
    const uint32_t cap = clampU32(in.sc8541LimitMa, 500u, 1500u);
    const uint32_t baseWanted = in.superSpeedActive ? 900u : 500u;
    out.currentAvailableMa = baseWanted <= cap ? baseWanted : cap;
    out.currentExtraMa = cap - out.currentAvailableMa;
    out.maxCurrentPerPortMa = cap;
    return out;
  }

  // vbusDirection == 0: we sink VBUS (USB-C PD dock / hub / monitor supplying bus power).
  if (in.externalPowerPresent || in.pdPartnerSourceMa >= 1500u) {
    out.source = UsbPowerSource::selfPoweredDock;
    const uint32_t ceiling = in.pdPartnerSourceMa >= 3000u ? 3000u : 2100u;
    out.currentAvailableMa = in.superSpeedActive ? 1500u : 900u;
    out.currentExtraMa = ceiling - out.currentAvailableMa;
    out.maxCurrentPerPortMa = ceiling;
    return out;
  }

  out.source = UsbPowerSource::busPoweredSinkHost;
  out.currentAvailableMa = in.superSpeedActive ? 900u : 500u;
  out.currentExtraMa = in.sinkHost ? (1500u - out.currentAvailableMa) : 0u;
  out.maxCurrentPerPortMa = in.sinkHost ? 1500u : out.currentAvailableMa;
  return out;
}

// ----------------------------------------------------------------------------- Peripheral & dock enumeration modeling
enum class PeripheralKind : uint8_t {
  hidKeyboardMouse = 0,
  usb2AudioDac = 1,
  usb3MassStorage = 2,
  usb3NvmeEnclosure = 3,
  usbHubSelfPowered = 4,
  usbHubBusPowered = 5,
};

struct PeripheralRequest {
  PeripheralKind kind = PeripheralKind::hidKeyboardMouse;
  uint16_t bMaxPowerMa = 100;    // bMaxPower decoded in mA (USB2: *2 mA, USB3: *8 mA)
  bool requiresSuperSpeed = false;
  bool requiresIsoch = false;
  bool selfPowered = false;
};

struct PeripheralAdmission {
  bool admitted = false;
  bool needsPoweredDock = false;
  bool needsSuperSpeed = false;
  bool irqSafeForIsoch = true;
  uint32_t remainingPoolMa = 0;
  const char *reason = "ok";
};

constexpr PeripheralAdmission evaluatePeripheralAdmission(const NubPowerProfile &power,
                                                          uint32_t alreadyAllocatedMa,
                                                          bool superSpeedLinkUp,
                                                          bool spi133Active,
                                                          const PeripheralRequest &req)
{
  PeripheralAdmission a;
  if (req.requiresSuperSpeed && !superSpeedLinkUp) {
    a.needsSuperSpeed = true;
    a.reason = "super-speed link unavailable (running on UTMI USB2)";
    a.remainingPoolMa = power.totalPoolMa() > alreadyAllocatedMa ? (power.totalPoolMa() - alreadyAllocatedMa) : 0u;
    return a;
  }
  a.irqSafeForIsoch = !req.requiresIsoch || spi133Active;
  const uint32_t addedDraw = req.selfPowered ? 100u : uint32_t(req.bMaxPowerMa);
  const uint32_t pool = power.totalPoolMa();
  const uint32_t nextTotal = alreadyAllocatedMa + addedDraw;
  if (addedDraw > power.maxCurrentPerPortMa || nextTotal > pool) {
    a.needsPoweredDock = (power.source == UsbPowerSource::otgReverseBoost);
    a.remainingPoolMa = pool > alreadyAllocatedMa ? (pool - alreadyAllocatedMa) : 0u;
    a.reason = "requested bus current exceeds nub AAPL power pool";
    return a;
  }
  a.admitted = true;
  a.remainingPoolMa = pool - nextTotal;
  return a;
}

// ------------------------------------------------------------------------------- NubIrqGate SPI 133 vs 1 kHz poll tradeoffs
struct IrqDeliveryAnalysis {
  bool spi133Attached = false;
  bool polled1Khz = false;
  bool stormTripped = false;
  uint32_t worstCaseLatencyUs = 1000;
  uint32_t maxCompletionsPerSec = 1000;
  bool isochAudioSafe = false;
  bool bulkThroughputOptimal = false;
};

constexpr IrqDeliveryAnalysis analyzeIrqDelivery(bool lineUp, bool lineTripped, bool polledFallback)
{
  IrqDeliveryAnalysis out;
  out.stormTripped = lineTripped;
  out.spi133Attached = lineUp && !lineTripped && !polledFallback;
  out.polled1Khz = polledFallback || !out.spi133Attached;
  if (out.spi133Attached) {
    out.worstCaseLatencyUs = 25u;      // GICv3 level SPI 133 direct primary filter + workloop wake
    out.maxCompletionsPerSec = 100000u;
    out.isochAudioSafe = true;         // keeps up with 125 us USB2 HS / 1 ms FS isochronous frames
    out.bulkThroughputOptimal = true;  // immediate ERDP/EINT completions for USB3 UASP/BOT MSC
  } else {
    out.worstCaseLatencyUs = 1000u;    // 1 ms IOSleep(1) poll loop: spans 8 HS microframes
    out.maxCompletionsPerSec = 1000u;
    out.isochAudioSafe = false;        // microframe buffer underrun risk on USB2 HS Audio DACs
    out.bulkThroughputOptimal = false; // caps synchronous IOPS to 1000 doorbells/sec
  }
  return out;
}

// ----------------------------------------------------------------------- SMMU 0x40 64-bit DMA & TRB / DCBAA bounds check
namespace dma_bounds {
constexpr uint64_t kSmmuIdentityBase = 0x0000000080000000ull;    // 2 GiB (SmmuIdentity.h)
constexpr uint64_t kSmmuIdentityLimit = 0x0000001000000000ull;   // 64 GiB (T0SZ=28, 1 GiB blocks 2..63)
constexpr uint64_t kDcbaaAlign = 64u;
constexpr uint64_t kErstbaAlign = 64u;
constexpr uint64_t kRingTrbAlign = 16u;
}   // namespace dma_bounds

constexpr bool isAligned64(uint64_t addr, uint64_t align)
{
  return align != 0 && (addr & (align - 1u)) == 0;
}

constexpr bool inSmmuIdentityWindow(uint64_t addr, uint64_t bytes)
{
  if (bytes == 0 || addr < dma_bounds::kSmmuIdentityBase) return false;
  if (addr >= dma_bounds::kSmmuIdentityLimit) return false;
  return bytes <= (dma_bounds::kSmmuIdentityLimit - addr);
}

constexpr bool requiresHiLo64Write(uint64_t addr) { return (addr >> 32) != 0; }

struct XhciDmaRingAudit {
  bool dcbaapOk = false;
  bool erstbaOk = false;
  bool erdpOk = false;
  bool crcrOk = false;
  bool above4G = false;
  bool allValid() const { return dcbaapOk && erstbaOk && erdpOk && crcrOk; }
};

constexpr XhciDmaRingAudit auditXhciDmaPointers(uint64_t dcbaap, uint64_t erstba, uint64_t erdp, uint64_t crcr)
{
  XhciDmaRingAudit r;
  r.dcbaapOk = dcbaap != 0 && isAligned64(dcbaap, dma_bounds::kDcbaaAlign) && inSmmuIdentityWindow(dcbaap, 4096u);
  r.erstbaOk = erstba != 0 && isAligned64(erstba, dma_bounds::kErstbaAlign) && inSmmuIdentityWindow(erstba, 64u);
  const uint64_t erdpAddr = erdp & ~0xfull;
  r.erdpOk = erdpAddr != 0 && isAligned64(erdpAddr, dma_bounds::kRingTrbAlign) && inSmmuIdentityWindow(erdpAddr, 16u);
  const uint64_t crcrAddr = crcr & ~0x3full;
  r.crcrOk = crcrAddr == 0 || (isAligned64(crcrAddr, dma_bounds::kDcbaaAlign) && inSmmuIdentityWindow(crcrAddr, 64u));
  r.above4G = requiresHiLo64Write(dcbaap) || requiresHiLo64Write(erstba) || requiresHiLo64Write(erdpAddr) || requiresHiLo64Write(crcrAddr);
  return r;
}

// ----------------------------------------------------------------------------- 427-slot PianoXhciHost A2 vtable invariant
struct XhciA2AbiContract {
  static constexpr uint32_t kTotalVtableSlots = 427u;
  static constexpr uint32_t kSlotDesiredPower = 292u;
  static constexpr uint32_t kSlotRead64 = 419u;
  static constexpr uint32_t kSlotWrite64 = 421u;
  static constexpr uint32_t kExpectedOverrideCount = 3u;
  static constexpr uint32_t kExpectedInstanceBytes = 3976u;   // 0xf88 on 26C5035r Mac17,x AppleUSBXHCI
  static constexpr uint32_t kMaxIoLogBytes = 220u;

  static constexpr bool checkVtableInvariants(uint32_t totalSlots, uint32_t overrideCount, uint32_t instanceBytes,
                                              uint32_t addedFields, uint32_t s0, uint32_t s1, uint32_t s2)
  {
    return totalSlots == kTotalVtableSlots && overrideCount == kExpectedOverrideCount &&
           instanceBytes == kExpectedInstanceBytes && addedFields == 0u &&
           s0 == kSlotDesiredPower && s1 == kSlotRead64 && s2 == kSlotWrite64;
  }

  static constexpr bool ioLogWithinLimit(size_t bytesWithoutNull) { return bytesWithoutNull < kMaxIoLogBytes; }
};

}   // namespace pianousbhost
#endif   // PIANO_XHCI_PERIPHERAL_POWER_H
