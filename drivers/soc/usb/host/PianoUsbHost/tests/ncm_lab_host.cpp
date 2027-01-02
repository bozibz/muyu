// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for NcmLab.h: piano-usb-ncm=0/1/auto parsing, UCSI role-switching state machine
// (DFP/UFP/disconnect/audio/manual override/PMIC fallback), link-local IPv4 helpers, and NTB16 round-trip.
#include "NcmLab.h"
#include "Ncm.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianousbhost;
using namespace pianousbhost::ncmlab;
using pianousb::kNetDeviceMac;
using pianousb::kNetHostMac;
using pianousb::ncm::NtbWriter;
using pianousb::ncm::parseNtb16;

static int failures;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);        \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

static void modeParsingTests()
{
  // Validated SM8635 daily default when neither boot-arg is present.
  CHECK(defaultNcmMode() == NcmMode::forceOn);
  CHECK(parseNcmMode(nullptr) == NcmMode::forceOn);
  CHECK(parseNcmMode("") == NcmMode::forceOn);
  // Explicit legacy piano-usb-net overrides the default when piano-usb-ncm is absent.
  CHECK(parseNcmMode(nullptr, true, 1) == NcmMode::forceOn);
  CHECK(parseNcmMode("", true, 1) == NcmMode::forceOn);
  CHECK(parseNcmMode(nullptr, true, 0) == NcmMode::off);
  CHECK(parseNcmMode("", true, 0) == NcmMode::off);
  // Explicit piano-usb-ncm overrides legacy flag.
  CHECK(parseNcmMode("0", true, 1) == NcmMode::off);
  CHECK(parseNcmMode("off", true, 1) == NcmMode::off);
  CHECK(parseNcmMode("FALSE", true, 1) == NcmMode::off);
  CHECK(parseNcmMode("1", false, 0) == NcmMode::forceOn);
  CHECK(parseNcmMode("on", false, 0) == NcmMode::forceOn);
  CHECK(parseNcmMode("TRUE", false, 0) == NcmMode::forceOn);
  CHECK(parseNcmMode("auto", false, 0) == NcmMode::autoRole);
  CHECK(parseNcmMode("AUTO", true, 0) == NcmMode::autoRole);
  CHECK(parseNcmMode("2", false, 0) == NcmMode::autoRole);
  CHECK(parseNcmMode("bogus", true, 1) == NcmMode::off);

  CHECK(ncmModeFromInt(0) == NcmMode::off);
  CHECK(ncmModeFromInt(1) == NcmMode::forceOn);
  CHECK(ncmModeFromInt(2) == NcmMode::autoRole);
  CHECK(ncmModeFromInt(9) == NcmMode::off);

  CHECK(std::strcmp(ncmModeName(NcmMode::off), "0") == 0);
  CHECK(std::strcmp(ncmModeName(NcmMode::forceOn), "1") == 0);
  CHECK(std::strcmp(ncmModeName(NcmMode::autoRole), "auto") == 0);

  CHECK(!ncmEnabledInGadget(NcmMode::off));
  CHECK(ncmEnabledInGadget(NcmMode::forceOn));
  CHECK(ncmEnabledInGadget(NcmMode::autoRole));
}

static void roleDecisionTests()
{
  // auto: Mac host (partner = DFP; tablet = UFP) -> device + NCM active.
  {
    NcmRoleInput in;
    in.mode = NcmMode::autoRole;
    in.ucsiValid = true;
    in.ucsiConnected = true;
    in.ucsiPartner = kUcsiDfp;
    const auto d = decideNcmRole(in);
    CHECK(d.role == Role::device);
    CHECK(d.gadgetNcmActive);
  }
  // auto: Flash drive (partner = UFP; tablet = DFP) -> host + NCM inactive.
  {
    NcmRoleInput in;
    in.mode = NcmMode::autoRole;
    in.ucsiValid = true;
    in.ucsiConnected = true;
    in.ucsiPartner = kUcsiUfp;
    const auto d = decideNcmRole(in);
    CHECK(d.role == Role::host);
    CHECK(!d.gadgetNcmActive);
  }
  // auto: Dock behind powered cable (kUcsiCableUfp) -> host + NCM inactive.
  {
    NcmRoleInput in;
    in.mode = NcmMode::autoRole;
    in.ucsiValid = true;
    in.ucsiConnected = true;
    in.ucsiPartner = kUcsiCableUfp;
    const auto d = decideNcmRole(in);
    CHECK(d.role == Role::host);
    CHECK(!d.gadgetNcmActive);
  }
  // auto: Disconnected -> device armed with NCM active.
  {
    NcmRoleInput in;
    in.mode = NcmMode::autoRole;
    in.ucsiValid = true;
    in.ucsiConnected = false;
    const auto d = decideNcmRole(in);
    CHECK(d.role == Role::device);
    CHECK(d.gadgetNcmActive);
  }
  // auto: Debug accessory -> device + NCM active.
  {
    NcmRoleInput in;
    in.mode = NcmMode::autoRole;
    in.ucsiValid = true;
    in.ucsiConnected = true;
    in.ucsiPartner = kUcsiDebug;
    const auto d = decideNcmRole(in);
    CHECK(d.role == Role::device);
    CHECK(d.gadgetNcmActive);
  }
  // auto: Audio accessory -> none + NCM inactive.
  {
    NcmRoleInput in;
    in.mode = NcmMode::autoRole;
    in.ucsiValid = true;
    in.ucsiConnected = true;
    in.ucsiPartner = kUcsiAudio;
    const auto d = decideNcmRole(in);
    CHECK(d.role == Role::none);
    CHECK(!d.gadgetNcmActive);
  }
  // auto: UCSI invalid -> PMIC Type-C fallback.
  {
    NcmRoleInput in;
    in.mode = NcmMode::autoRole;
    in.ucsiValid = false;
    in.typecValid = true;
    in.typec.attached = true;
    in.typec.partner = Partner::usbDevice;
    CHECK(decideNcmRole(in).role == Role::host);
    CHECK(!decideNcmRole(in).gadgetNcmActive);
    in.typec.partner = Partner::source;
    CHECK(decideNcmRole(in).role == Role::device);
    CHECK(decideNcmRole(in).gadgetNcmActive);
  }
  // forceOn: always device + NCM active, even with UFP flash drive attached.
  {
    NcmRoleInput in;
    in.mode = NcmMode::forceOn;
    in.ucsiValid = true;
    in.ucsiConnected = true;
    in.ucsiPartner = kUcsiUfp;
    const auto d = decideNcmRole(in);
    CHECK(d.role == Role::device);
    CHECK(d.gadgetNcmActive);
  }
  // off: NCM inactive in both roles.
  {
    NcmRoleInput in;
    in.mode = NcmMode::off;
    in.ucsiValid = true;
    in.ucsiConnected = true;
    in.ucsiPartner = kUcsiDfp;
    CHECK(decideNcmRole(in).role == Role::device);
    CHECK(!decideNcmRole(in).gadgetNcmActive);
    in.ucsiPartner = kUcsiUfp;
    CHECK(decideNcmRole(in).role == Role::host);
    CHECK(!decideNcmRole(in).gadgetNcmActive);
  }
}

static void roleMachineTests()
{
  NcmRoleMachine m;
  m.handoffEnabled = true;
  m.sw.debounceMs = 1000;

  NcmRoleInput in;
  in.mode = NcmMode::autoRole;
  in.ucsiValid = true;

  // Boot disconnected -> stays device, NCM armed.
  in.ucsiConnected = false;
  CHECK(m.step(in, 0) == SwitchAction::none);
  CHECK(m.sw.current == Role::device && m.gadgetNcmActive);

  // Plug into Mac host (partner = DFP) -> stays device, NCM active.
  in.ucsiConnected = true;
  in.ucsiPartner = kUcsiDfp;
  CHECK(m.step(in, 100) == SwitchAction::none);
  CHECK(m.sw.current == Role::device && m.gadgetNcmActive);

  // Unplug -> stays device, NCM armed.
  in.ucsiConnected = false;
  in.ucsiPartner = kUcsiNone;
  CHECK(m.step(in, 200) == SwitchAction::none);
  CHECK(m.sw.current == Role::device && m.gadgetNcmActive);

  // Plug USB flash drive (partner = UFP) -> debounces 1 s before switching to host.
  in.ucsiConnected = true;
  in.ucsiPartner = kUcsiUfp;
  CHECK(m.step(in, 1000) == SwitchAction::none);
  CHECK(m.deadline() == 2000);
  CHECK(m.step(in, 1999) == SwitchAction::none);
  CHECK(m.step(in, 2000) == SwitchAction::toHost);
  CHECK(!m.gadgetNcmActive);
  m.done(SwitchAction::toHost, true);
  CHECK(m.sw.current == Role::host);

  // Runtime override piano-usb-ncm=1 while in host mode -> immediate return to device/NCM.
  in.mode = NcmMode::forceOn;
  CHECK(m.step(in, 2500) == SwitchAction::toDevice);
  CHECK(m.gadgetNcmActive);
  m.done(SwitchAction::toDevice, true);
  CHECK(m.sw.current == Role::device);
  // Remains pinned in device even though UFP flash drive is still attached.
  CHECK(m.step(in, 5000) == SwitchAction::none);
  CHECK(m.sw.current == Role::device && m.gadgetNcmActive);

  // Re-enable auto -> debounces back to host.
  in.mode = NcmMode::autoRole;
  CHECK(m.step(in, 6000) == SwitchAction::none);
  CHECK(m.step(in, 7000) == SwitchAction::toHost);
  m.done(SwitchAction::toHost, true);
  CHECK(m.sw.current == Role::host);

  // Unplug flash drive -> immediate return to device (no debounce delay).
  in.ucsiConnected = false;
  in.ucsiPartner = kUcsiNone;
  CHECK(m.step(in, 7001) == SwitchAction::toDevice);
  CHECK(m.gadgetNcmActive);
  m.done(SwitchAction::toDevice, true);
  CHECK(m.sw.current == Role::device);

  // Failed host attempt latches until partner disconnects.
  in.ucsiConnected = true;
  in.ucsiPartner = kUcsiUfp;
  CHECK(m.step(in, 8000) == SwitchAction::none);
  CHECK(m.step(in, 9000) == SwitchAction::toHost);
  m.done(SwitchAction::toHost, false);
  CHECK(m.sw.current == Role::device && m.sw.failedThisConnection);
  CHECK(m.step(in, 15000) == SwitchAction::none);
  // Disconnect clears latch.
  in.ucsiConnected = false;
  in.ucsiPartner = kUcsiNone;
  CHECK(m.step(in, 15100) == SwitchAction::none);
  CHECK(!m.sw.failedThisConnection);
}

static void ipAndFramingTests()
{
  uint32_t ip = 0;
  CHECK(parseIpv4(kLabMacIp, ip) && ip == kLabMacIpv4);
  CHECK(parseIpv4(kLabTabletIp, ip) && ip == kLabTabletIpv4);
  CHECK(sameLabSubnet(kLabMacIpv4, kLabTabletIpv4));
  CHECK(isLabLinkLocal(kLabMacIpv4));
  CHECK(isLabLinkLocal(kLabTabletIpv4));
  CHECK(isLabLinkLocal(0xa9fe4dfeu));
  CHECK(!isLabLinkLocal(0xa9fe4d00u));  // network address
  CHECK(!isLabLinkLocal(0xa9fe4dffu));  // broadcast
  CHECK(!isLabLinkLocal(0xa9fe4e01u));  // different /24
  CHECK(!isLabLinkLocal(0xc000022bu));  // 192.0.2.43 (RFC 5737 test Wi-Fi)

  CHECK(!parseIpv4(nullptr, ip));
  CHECK(!parseIpv4("", ip));
  CHECK(!parseIpv4("169.254.77", ip));
  CHECK(!parseIpv4("169.254.77.256", ip));
  CHECK(!parseIpv4("169.254.77.2x", ip));
  CHECK(!parseIpv4("169.254.77.2.1", ip));
  CHECK(!parseIpv4("169.254.0001.2", ip));

  char buf[32];
  CHECK(formatIpv4(kLabTabletIpv4, buf, sizeof buf));
  CHECK(std::strcmp(buf, "169.254.77.2") == 0);
  CHECK(formatIpv4(kLabMacIpv4, buf, sizeof buf));
  CHECK(std::strcmp(buf, "169.254.77.1") == 0);
  CHECK(!formatIpv4(kLabTabletIpv4, buf, 10));

  CHECK(isValidNcmMacPair(kNetDeviceMac, kNetHostMac));
  CHECK(!isValidNcmMacPair(kNetDeviceMac, kNetDeviceMac));
  const uint8_t multicastMac[6] = {0x03, 0x50, 0x49, 0x41, 0x4e, 0x02};
  CHECK(!isValidNcmMacPair(multicastMac, kNetHostMac));
  const uint8_t globalMac[6] = {0x00, 0x50, 0x49, 0x41, 0x4e, 0x02};
  CHECK(!isValidNcmMacPair(globalMac, kNetHostMac));

  CHECK(!isValidNcmFrameLength(13));
  CHECK(isValidNcmFrameLength(14));
  CHECK(isValidNcmFrameLength(1514));
  CHECK(!isValidNcmFrameLength(1515));

  // Build an Ethernet II + IPv4 frame (169.254.77.2 -> 169.254.77.1) and round-trip via NtbWriter + parseNtb16.
  std::vector<uint8_t> eth(60, 0);
  std::memcpy(&eth[0], kNetHostMac, 6);
  std::memcpy(&eth[6], kNetDeviceMac, 6);
  eth[12] = 0x08;
  eth[13] = 0x00;  // IPv4
  eth[14] = 0x45;  // version 4, IHL 5
  eth[26] = 169; eth[27] = 254; eth[28] = 77; eth[29] = 2;
  eth[30] = 169; eth[31] = 254; eth[32] = 77; eth[33] = 1;

  uint32_t src = 0, dst = 0;
  CHECK(ethertypeOf(eth.data(), uint32_t(eth.size())) == 0x0800u);
  CHECK(extractIpv4Endpoints(eth.data(), uint32_t(eth.size()), src, dst));
  CHECK(src == kLabTabletIpv4 && dst == kLabMacIpv4);
  CHECK(sameLabSubnet(src, dst));

  uint8_t ntb[2048];
  NtbWriter w;
  w.begin(ntb, sizeof ntb);
  CHECK(w.room() >= eth.size());
  std::memcpy(ntb + w.offset(), eth.data(), eth.size());
  w.add(uint32_t(eth.size()));
  const uint32_t total = w.finish(1);
  CHECK(total > eth.size());

  bool gotFrame = false;
  const auto res = parseNtb16(ntb, total, [&](uint32_t at, uint32_t len) {
    CHECK(len == eth.size());
    CHECK(std::memcmp(ntb + at, eth.data(), len) == 0);
    uint32_t s = 0, d = 0;
    CHECK(extractIpv4Endpoints(ntb + at, len, s, d));
    CHECK(s == kLabTabletIpv4 && d == kLabMacIpv4);
    gotFrame = true;
  });
  CHECK(!res.error && res.bad == 0 && res.datagrams == 1 && gotFrame);
}

int main()
{
  modeParsingTests();
  roleDecisionTests();
  roleMachineTests();
  ipAndFramingTests();
  std::printf("ncm_lab: %s: %d failure(s)\n", failures ? "FAILED" : "ok", failures);
  return failures ? 1 : 0;
}
