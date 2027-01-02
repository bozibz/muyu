// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure standalone policy helpers for SM8635 (muyu): coherent DMA when SMMU is stage-1 WB,
// QMP PIPE clock kept on by default (utmiAsPipe = false), boot-time host settle delay,
// continuous standalone host session lifecycle, QMP Type-C orientation mux planning,
// and Type-C MODE_CFG save/restore + hot-plug transition state machines.
#pragma once
#include <stdint.h>
#include "UsbHostSurvey.h"

namespace pianousbhost::standalone {

constexpr uint8_t kHostDrpMode = 0x00;

/// True when the USB SMMU domain uses stage-1 write-back mappings matching dma-coherent hardware.
constexpr bool useCoherentDma(uint32_t smmuMode) { return smmuMode == 2; }

/// Standalone SM8635 already powers and clocks the QMP USB3 PHY; avoid toggling UTMI-as-PIPE by default.
constexpr bool defaultUtmiAsPipe(bool standalone) { return !standalone; }

/// Standalone SM8635 defaults to PianoXhciHost (path A2) and QMP Type-C lane-mux synchronization.
constexpr bool defaultUseA2(bool standalone) { return standalone; }
constexpr bool defaultQmpMux(bool standalone) { return standalone; }

/// With xhci-abi.py route-ir0 routing all TRBs to interrupter 0 (SPI 133) and PianoXhciHost slot 395 draining
/// isochronous completions, secondary interrupter 1/2 polling is disabled by default (opt-in via piano-usbhost-ir12=1).
constexpr bool defaultIr12Poll(bool standalone)
{
  (void)standalone;
  return false;
}

/// Stage 4a/4b/4c bisect on SM8635 (muyu) proved direct EE0 SPMI writes to SCHG_TYPE_C@2b00 (APID 601)
/// trigger a hard reset because ADSP pmic_glink owns PM7550BA Type-C policy; keep direct DRP off by default.
constexpr bool defaultHostDrp(bool standalone)
{
  (void)standalone;
  return false;
}

/// Masked bit-6 update for eUSB2 repeater FORCE_EN_5 (0xe8) and FORCE_VAL_5 (0xed), preserving bits [7,5:0].
constexpr uint8_t repeaterForceByte(uint8_t current, bool host)
{
  return host ? uint8_t(current | kRepForce19p2) : uint8_t(current & uint8_t(~kRepForce19p2));
}

/// Standalone SM8635 defaults to USB Host level 6 (opt-out via piano-usbhost=0).
constexpr uint32_t defaultHostLevel(bool standalone) { return standalone ? 6u : 0u; }

/// Defer standalone host takeover briefly so NativeUfs early boot settles first.
constexpr uint32_t defaultHostDelay(bool standalone, uint32_t level)
{
  return (standalone && level >= 5) ? 5u : 0u;
}

/// Level 6 standalone hands control directly to PianoXhciHost without spending extra DMA/time on the H5 probe.
constexpr bool defaultHostProbe(bool standalone, uint32_t level)
{
  return !(standalone && level == 6u);
}

/// True when level 6 standalone host mode runs continuously until shutdown/panic (`back == 0`).
constexpr bool isContinuousStandalone(bool standalone, uint32_t level, uint32_t backSeconds)
{
  return standalone && level == 6 && backSeconds == 0;
}

/// Permit host switch either in continuous standalone mode or while a bounded deadline is active.
constexpr bool hostSwitchAllowed(bool continuous, uint64_t deadlineMs, uint64_t nowMs)
{
  return continuous || (deadlineMs != 0 && nowMs < deadlineMs);
}

/// True while an Apple xHCI session loop should continue polling and watching Type-C state.
constexpr bool sessionContinue(bool continuous, bool stopRequested, uint64_t endMs, uint64_t nowMs)
{
  if (stopRequested) return false;
  return continuous ? true : (nowMs < endMs);
}

/// Planned update to QMP DP_COM_TYPEC_CTRL (0x088e8010) to align SuperSpeed lanes with PMIC CC polarity.
struct QmpMuxPlan {
  bool shouldWrite = false;
  uint32_t nextWord = 0;
  unsigned targetOrientation = 0;
};

constexpr QmpMuxPlan planQmpOrientationMux(bool enabled, bool phyClockOn, uint32_t currentWord, bool attached,
                                           unsigned pmicCc)
{
  QmpMuxPlan plan;
  if (!enabled || !phyClockOn || !attached || (pmicCc != 1u && pmicCc != 2u)) return plan;
  const uint32_t curByte = currentWord & 0xffu;
  const unsigned curOrient = (curByte & kTypecPortSelectMux) ? ((curByte & kTypecPortSelectVal) ? 2u : 1u) : 0u;
  if (curOrient == pmicCc) return plan;
  plan.shouldWrite = true;
  plan.targetOrientation = pmicCc;
  plan.nextWord = (curByte & ~(kTypecPortSelectMux | kTypecPortSelectVal)) | kTypecPortSelectMux |
                  (pmicCc == 2u ? kTypecPortSelectVal : 0u);
  return plan;
}

/// Tracks the original PMIC TYPE_C_MODE_CFG value across temporary host DRP transitions.
struct ModeRestore {
  bool saved = false;
  uint8_t value = 0;
};

inline void beginSave(ModeRestore &state, bool readOk, uint8_t cur)
{
  if (readOk && !state.saved) {
    state.value = cur;
    state.saved = true;
  }
}

inline bool takeRestore(ModeRestore &state, uint8_t &out)
{
  if (!state.saved) return false;
  out = state.value;
  state.saved = false;
  return true;
}

/// Type-C hot-plug transition events reported by standalone port monitoring.
enum class PortEvent : uint8_t { none, initial, detached, attachedSink, attachedHostDevice, attachedOther, changed };

constexpr const char *portEventName(PortEvent e)
{
  switch (e) {
    case PortEvent::none: return "none";
    case PortEvent::initial: return "initial";
    case PortEvent::detached: return "detached";
    case PortEvent::attachedSink: return "attached-sink";
    case PortEvent::attachedHostDevice: return "attached-host-device";
    case PortEvent::attachedOther: return "attached-other";
    case PortEvent::changed: return "changed";
  }
  return "unknown";
}

struct PortSnapshot {
  bool valid = false;
  bool attached = false, sourceMode = false, vbus = false, vbusError = false;
  unsigned cc = 0;
  Partner partner = Partner::none;
  uint8_t mode = 0, vconn = 0, dcdcOtg = 0;
};

struct PortTracker {
  PortSnapshot last;
  uint32_t transitions = 0;
  uint32_t hostAttaches = 0;

  static constexpr bool isHostDevice(const PortSnapshot &s)
  {
    return s.attached && s.sourceMode && (s.partner == Partner::usbDevice || s.partner == Partner::poweredCableDevice);
  }

  PortEvent update(const TypecView &v, uint8_t mode, uint8_t vconn, uint8_t dcdcOtg)
  {
    PortSnapshot cur;
    cur.valid = true;
    cur.attached = v.attached;
    cur.sourceMode = v.sourceMode;
    cur.vbus = v.vbus;
    cur.vbusError = v.vbusError;
    cur.cc = v.cc;
    cur.partner = v.partner;
    cur.mode = mode;
    cur.vconn = vconn;
    cur.dcdcOtg = dcdcOtg;

    if (!last.valid) {
      last = cur;
      if (isHostDevice(cur)) ++hostAttaches;
      return PortEvent::initial;
    }

    const bool same = last.attached == cur.attached && last.sourceMode == cur.sourceMode && last.vbus == cur.vbus &&
                      last.vbusError == cur.vbusError && last.cc == cur.cc && last.partner == cur.partner &&
                      last.mode == cur.mode && last.vconn == cur.vconn && last.dcdcOtg == cur.dcdcOtg;
    if (same) return PortEvent::none;

    const bool wasAttached = last.attached;
    const bool wasHostDev = isHostDevice(last);
    const bool nowHostDev = isHostDevice(cur);
    last = cur;
    ++transitions;

    if (!cur.attached) return wasAttached ? PortEvent::detached : PortEvent::changed;
    if (nowHostDev) {
      if (!wasHostDev) ++hostAttaches;
      return PortEvent::attachedHostDevice;
    }
    if (!cur.sourceMode) return PortEvent::attachedSink;
    return PortEvent::attachedOther;
  }
};

/// Quiesce DWC3 (device RUN_STOP or host USBCMD.RS) before programming SID 0x40 SMMU context/route.
template <class Read, class Write, class DelayUs>
bool quiesceDwc3ForSmmu(Read rd, Write wr, DelayUs delayUs, const char **why = nullptr)
{
  const uint32_t gctl = rd(kXhci + kGctl);
  const uint32_t gsts = rd(kXhci + kGsts);
  const uint32_t mode = prtcap(gctl);
  const uint32_t curmod = gsts & kGstsCurmodMask;
  if (mode == kPrtcapDevice || (mode != kPrtcapHost && curmod == 0u)) {
    wr(kXhci + kDctl, rd(kXhci + kDctl) & ~(kDctlRunStop | kDctlUlstChngReqMask));
    unsigned waited = 0;
    while (!(rd(kXhci + kDsts) & kDstsDevCtrlHlt) && waited++ < 1000u) delayUs(100);
    if (!(rd(kXhci + kDsts) & kDstsDevCtrlHlt)) {
      if (why) *why = "device halt failed";
      return false;
    }
    return true;
  }
  if (mode == kPrtcapHost || curmod == 1u) {
    const uint32_t capLen = rd(kXhci + kCapLength) & 0xffu;
    if (capLen < 0x20u || capLen + kOpUsbSts + 4u > kXhciBytes) {
      if (why) *why = "invalid xHCI CAPLENGTH";
      return false;
    }
    const uint32_t usbsts = rd(kXhci + capLen + kOpUsbSts);
    if (!(usbsts & kUsbStsHalted)) {
      wr(kXhci + capLen + kOpUsbCmd, rd(kXhci + capLen + kOpUsbCmd) & ~kUsbCmdRun);
      unsigned waited = 0;
      while (!(rd(kXhci + capLen + kOpUsbSts) & kUsbStsHalted) && waited++ < 1000u) delayUs(100);
      if (!(rd(kXhci + capLen + kOpUsbSts) & kUsbStsHalted)) {
        if (why) *why = "host halt failed";
        return false;
      }
    }
    return true;
  }
  return true;
}

/// Resolves standalone ADSP boot-arg mode and Type-C orientation across UCSI, PAN, and PMIC witnesses.
constexpr uint32_t defaultAdspMode(bool standalone, uint32_t level)
{
  return (standalone && level == 6u) ? 2u : 0u;
}
constexpr bool shouldRunAdspSurvey(bool standalone, uint32_t adspMode) { return standalone && adspMode == 1u; }
constexpr bool shouldStartAdspGlink(bool standalone, uint32_t adspMode) { return standalone && adspMode >= 2u; }

constexpr unsigned resolveStandaloneOrientation(bool glinkConnected, unsigned ucsiOrient, unsigned panOrient,
                                              bool pmicAttached, unsigned pmicCc)
{
  if (glinkConnected && (ucsiOrient == 1u || ucsiOrient == 2u)) return ucsiOrient;
  if (panOrient == 1u || panOrient == 2u) return panOrient;
  if (pmicAttached && (pmicCc == 1u || pmicCc == 2u)) return pmicCc;
  return 0u;
}

constexpr uint32_t kIr12IoPollUs = 200u;
constexpr uint32_t kIr12ActivePollUs = 1000u;
constexpr uint32_t kIr12IdlePollUs = 20000u;
constexpr uint32_t kIr12ActivePollMs = 1u;
constexpr uint32_t kIr12IdlePollMs = 20u;
constexpr unsigned kIr12MaxBurstDeliveries = 64u;
constexpr uint64_t kIr12IoWindowMs = 100u;
constexpr uint64_t kIr12HotWindowMs = 500u;

/// Wait interval (us) for secondary xHCI interrupter polling:
///   - 0 us during a bounded delivery burst (< 64);
///   - 200 us during active I/O (within 100 ms of a completion or ir0 boost) or after hitting the burst cap;
///   - 1000 us while a port is connected or within the 500 ms plug hot-window;
///   - 20000 us when unplugged and idle.
constexpr uint32_t ir12PollWaitUs(bool portConnected, bool delivered, unsigned burstCount, bool ioHot, bool plugHot)
{
  if (delivered && burstCount < kIr12MaxBurstDeliveries) return 0u;
  if (delivered || ioHot) return kIr12IoPollUs;
  return (portConnected || plugHot) ? kIr12ActivePollUs : kIr12IdlePollUs;
}

/// Wait interval (ms) for secondary xHCI interrupter polling: 0 ms during a bounded burst,
/// 1 ms while a port is connected (or during a recent activity hot-window / burst cap), and 20 ms when idle.
constexpr uint32_t ir12PollWaitMs(bool portConnected, bool delivered, unsigned burstCount, bool hotWindow = false)
{
  if (delivered && burstCount < kIr12MaxBurstDeliveries) return 0u;
  if (delivered) return kIr12ActivePollMs;
  return (portConnected || hotWindow) ? kIr12ActivePollMs : kIr12IdlePollMs;
}

}  // namespace pianousbhost::standalone
