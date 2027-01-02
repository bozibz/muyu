// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable policy helpers for the D1 USB-NCM wired lab link (169.254.77.2/24 on tablet, 169.254.77.1/24 on Mac).
// Reuses UsbHostSurvey.h role decisions, PortRole.h RoleSwitch debouncing, UsbDescriptors.h fixed MACs, and Ncm.h framing bounds.
// No kernel headers, no I/O, no locks, no allocation.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "Ncm.h"
#include "PortRole.h"
#include "UsbDescriptors.h"
#include "UsbHostSurvey.h"

namespace pianousbhost::ncmlab {

constexpr const char *kLabMacIp = "169.254.77.1";
constexpr const char *kLabTabletIp = "169.254.77.2";
constexpr const char *kLabNetmask = "255.255.255.0";
constexpr const char *kLabTabletCidr = "169.254.77.2/24";
constexpr const char *kLabMacCidr = "169.254.77.1/24";
constexpr const char *kLabDeviceMacStr = "025049414E02";  // matches pianousb::kNetDeviceMac
constexpr const char *kLabHostMacStr = "025049414E03";    // matches pianousb::kNetHostMac / UsbDescriptors.h kStrings[8]
constexpr uint32_t kLabMacIpv4 = 0xa9fe4d01u;     // 169.254.77.1
constexpr uint32_t kLabTabletIpv4 = 0xa9fe4d02u;  // 169.254.77.2
constexpr uint32_t kLabMaskIpv4 = 0xffffff00u;    // /24
constexpr uint16_t kLabSshPort = 22u;

// Boot-arg `piano-usb-ncm=0|1|auto` (and runtime sysctl `kern.piano_usb_ncm`: 0=off, 1=forceOn, 2=auto).
// Validated SM8635 daily default when neither `piano-usb-ncm` nor legacy `piano-usb-net` is provided is
// `forceOn` (1); explicit `piano-usb-ncm=0` or `piano-usb-net=0` overrides it back to `off`.
enum class NcmMode : uint8_t {
  off = 0,
  forceOn = 1,
  autoRole = 2,
};

constexpr NcmMode defaultNcmMode() { return NcmMode::forceOn; }

constexpr char toLowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : c; }

inline bool streqNoCase(const char *a, const char *b)
{
  if (!a || !b) return false;
  while (*a && *b) {
    if (toLowerAscii(*a) != toLowerAscii(*b)) return false;
    ++a;
    ++b;
  }
  return *a == '\0' && *b == '\0';
}

constexpr const char *ncmModeName(NcmMode m)
{
  switch (m) {
    case NcmMode::forceOn: return "1";
    case NcmMode::autoRole: return "auto";
    case NcmMode::off:
    default: return "0";
  }
}

constexpr NcmMode ncmModeFromInt(uint32_t v)
{
  if (v == 1u) return NcmMode::forceOn;
  if (v == 2u) return NcmMode::autoRole;
  return NcmMode::off;
}

constexpr bool ncmEnabledInGadget(NcmMode m) { return m != NcmMode::off; }

inline NcmMode parseNcmMode(const char *value, bool hasLegacyNet = false, uint32_t legacyNet = 0)
{
  if (!value || value[0] == '\0') {
    if (hasLegacyNet) return legacyNet == 1u ? NcmMode::forceOn : NcmMode::off;
    return defaultNcmMode();
  }
  if (streqNoCase(value, "auto") || streqNoCase(value, "2")) return NcmMode::autoRole;
  if (streqNoCase(value, "1") || streqNoCase(value, "on") || streqNoCase(value, "true")) return NcmMode::forceOn;
  if (streqNoCase(value, "0") || streqNoCase(value, "off") || streqNoCase(value, "false")) return NcmMode::off;
  return NcmMode::off;
}

struct NcmRoleInput {
  NcmMode mode = NcmMode::off;
  bool ucsiValid = false;
  bool ucsiConnected = false;
  uint8_t ucsiPartner = kUcsiNone;
  bool typecValid = false;
  TypecView typec;
};

struct NcmRoleDecision {
  Role role = Role::device;
  bool gadgetNcmActive = false;
  const char *why = "";
};

// Note on USB Type-C / UCSI direction terminology:
//   - Partner is DFP (Mac host)      -> tablet is UFP -> Role::device (CDC-NCM gadget active).
//   - Partner is UFP (flash/dock)    -> tablet is DFP -> Role::host   (gadget/NCM inactive).
//   - Disconnected / debug accessory -> Role::device armed so plugging a Mac brings up NCM immediately.
inline NcmRoleDecision decideNcmRole(const NcmRoleInput &in)
{
  if (in.mode == NcmMode::forceOn) {
    return {Role::device, true, "forced device/NCM by piano-usb-ncm=1"};
  }
  RoleInput ri;
  ri.ucsiValid = in.ucsiValid;
  ri.ucsiConnected = in.ucsiConnected;
  ri.ucsiPartner = in.ucsiPartner;
  ri.typecValid = in.typecValid;
  ri.typec = in.typec;
  const RoleDecision base = decideRole(ri);
  if (in.mode == NcmMode::off) {
    return {base.role, false, base.why};
  }
  // autoRole: enable CDC-NCM whenever the controller is in device mode.
  return {base.role, base.role == Role::device, base.why};
}

// Wraps PortRole.h RoleSwitch with NcmMode override semantics so both boot-arg and runtime sysctl
// changes behave deterministically:
//   - forceOn:  never switches to host; if currently host, immediately returns SwitchAction::toDevice.
//   - autoRole: allows host handoff when handoffEnabled is true (1 s debounce to host, instant return).
//   - off:      NCM disabled; delegates host handoff normally when handoffEnabled is true.
struct NcmRoleMachine {
  RoleSwitch sw;
  NcmMode mode = NcmMode::off;
  bool handoffEnabled = false;
  bool gadgetNcmActive = false;
  const char *lastWhy = "";

  SwitchAction step(const NcmRoleInput &in, uint64_t nowMs)
  {
    mode = in.mode;
    const NcmRoleDecision d = decideNcmRole(in);
    lastWhy = d.why;
    gadgetNcmActive = d.gadgetNcmActive;
    const bool connected = in.ucsiValid ? in.ucsiConnected : (in.typecValid && in.typec.attached);
    sw.enabled = handoffEnabled && (in.mode != NcmMode::forceOn);
    if (in.mode == NcmMode::forceOn && sw.current == Role::host) {
      sw.wanted = Role::device;
      sw.wantedSince = nowMs;
      return SwitchAction::toDevice;
    }
    return sw.step(d.role, connected, nowMs);
  }

  void done(SwitchAction a, bool ok) { sw.done(a, ok); }
  void defer(uint64_t untilMs) { sw.defer(untilMs); }
  uint64_t deadline() const { return sw.deadline(); }
};

// ----------------------------------------------------------------------------------------------- IPv4 / NCM helpers
constexpr bool sameLabSubnet(uint32_t a, uint32_t b)
{
  return (a & kLabMaskIpv4) == (b & kLabMaskIpv4);
}

constexpr bool isLabLinkLocal(uint32_t ip)
{
  return sameLabSubnet(ip, kLabTabletIpv4) && (ip & 0xffu) != 0u && (ip & 0xffu) != 255u;
}

constexpr bool isValidNcmFrameLength(uint32_t len)
{
  return len >= pianousb::ncm::kMinFrame && len <= pianousb::ncm::kMaxFrame;
}

constexpr bool isLocallyAdministeredUnicastMac(const uint8_t mac[6])
{
  return (mac[0] & 0x03u) == 0x02u;
}

inline bool isValidNcmMacPair(const uint8_t devMac[6], const uint8_t hostMac[6])
{
  if (!devMac || !hostMac) return false;
  if (!isLocallyAdministeredUnicastMac(devMac) || !isLocallyAdministeredUnicastMac(hostMac)) return false;
  bool differ = false;
  for (unsigned i = 0; i < 6; ++i) {
    if (devMac[i] != hostMac[i]) differ = true;
  }
  return differ;
}

inline bool parseIpv4(const char *s, uint32_t &out)
{
  if (!s || !*s) return false;
  uint32_t addr = 0;
  for (int part = 0; part < 4; ++part) {
    if (*s < '0' || *s > '9') return false;
    uint32_t val = 0;
    int digits = 0;
    while (*s >= '0' && *s <= '9') {
      val = val * 10u + uint32_t(*s - '0');
      ++digits;
      ++s;
      if (digits > 3 || val > 255u) return false;
    }
    addr = (addr << 8) | val;
    if (part < 3) {
      if (*s != '.') return false;
      ++s;
    }
  }
  if (*s != '\0') return false;
  out = addr;
  return true;
}

inline bool formatIpv4(uint32_t ip, char *buf, size_t cap)
{
  if (!buf || cap < 16) return false;
  size_t pos = 0;
  for (int part = 0; part < 4; ++part) {
    const uint32_t oct = (ip >> (24 - 8 * part)) & 0xffu;
    if (oct >= 100u) buf[pos++] = char('0' + oct / 100u);
    if (oct >= 10u) buf[pos++] = char('0' + (oct / 10u) % 10u);
    buf[pos++] = char('0' + oct % 10u);
    if (part < 3) buf[pos++] = '.';
  }
  buf[pos] = '\0';
  return true;
}

// Builds a minimal IPv4/Ethernet header check (returns EtherType, 0 if truncated).
inline uint16_t ethertypeOf(const uint8_t *frame, uint32_t len)
{
  if (!frame || len < pianousb::ncm::kMinFrame) return 0;
  return uint16_t(uint16_t(frame[12]) << 8 | frame[13]);
}

// Extracts IPv4 src/dst (host byte order) from an untagged Ethernet II IPv4 frame.
inline bool extractIpv4Endpoints(const uint8_t *frame, uint32_t len, uint32_t &srcOut, uint32_t &dstOut)
{
  if (!frame || len < 34u) return false;
  if (ethertypeOf(frame, len) != 0x0800u) return false;
  if ((frame[14] >> 4) != 4u || (frame[14] & 0x0fu) < 5u) return false;
  srcOut = uint32_t(frame[26]) << 24 | uint32_t(frame[27]) << 16 | uint32_t(frame[28]) << 8 | frame[29];
  dstOut = uint32_t(frame[30]) << 24 | uint32_t(frame[31]) << 16 | uint32_t(frame[32]) << 8 | frame[33];
  return true;
}

}  // namespace pianousbhost::ncmlab
