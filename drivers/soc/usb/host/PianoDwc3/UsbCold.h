// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "UsbHostSurvey.h"

namespace pianousbhost {
namespace detail {
template<class H> bool setBits(H &h, uint64_t pa, unsigned mask, unsigned value)
{
  const auto old = h.rd(pa);
  if (old == ~0u) return false;
  h.wr(pa, (old & ~mask) | value);
  return true;
}

template<class H> bool waitBitsEq(H &h, uint64_t pa, unsigned mask, unsigned value)
{
  for (unsigned i = 0; i < 200; ++i) {
    const auto word = h.rd(pa);
    if (word == ~0u) return false;
    if ((word & mask) == value) return true;
    h.delayUs(10);
  }
  return false;
}

template<class H> bool updateRcg(H &h, uint32_t cmd, uint32_t cfg)
{
  using namespace pianohw;
  return waitBitsEq(h, kGcc + cmd, kRcgUpdate, 0) && setBits(h, kGcc + cmd + 4, kRcgCfgMask, cfg) &&
         setBits(h, kGcc + cmd, kRcgUpdate, kRcgUpdate) && waitBitsEq(h, kGcc + cmd, kRcgUpdate, 0) &&
         waitBitsEq(h, kGcc + cmd + 4, kRcgCfgMask, cfg);
}

template<class H> bool deviceHaltedForPhy(H &h, const char **why)
{
  using namespace pianohw;
  if (h.rd(kEudEnable) != 0) {
    if (why) *why = "eud-active";
    return false;
  }
  if (!h.glueClocked()) {
    if (why) *why = "glue-unclocked";
    return false;
  }
  if (prtcap(h.rd(kDwc3 + kGctl)) != kPrtcapDevice) {
    if (why) *why = "not-device-role";
    return false;
  }
  if (h.rd(kDwc3 + kGsts) & kGstsCurmodMask) {
    if (why) *why = "curmod-not-device";
    return false;
  }
  if ((h.rd(kDwc3 + kDctl) & kDctlRunStop) || !(h.rd(kDwc3 + kDsts) & kDstsDevCtrlHlt)) {
    if (why) *why = "device-not-halted";
    return false;
  }
  return true;
}
}  // namespace detail

// Ensure the UTMI mock clock (TCXO/1 = 19.2 MHz, no PLL required) and TCSR USB2
// reference clock are enabled while the controller is halted in device mode and
// EUD is inactive. Safe no-op when both are already running (warm fastboot).
template<class H> bool ensureDeviceUtmiClocks(H &h, const char **why = nullptr)
{
  using namespace pianohw;
  if (!detail::deviceHaltedForPhy(h, why)) return false;
  const uint32_t mock = h.rd(kGcc + kGccUsb30MockUtmi);
  if (mock == ~0u) {
    if (why) *why = "mock-utmi-unreadable";
    return false;
  }
  if (!branchOn(mock) || !(mock & kCbcrClkEnable)) {
    if (!branchOn(mock) && !detail::updateRcg(h, kGccUsb30MockUtmiRcg, kRcgMockUtmiCfg)) {
      if (why) *why = "mock-utmi-rcg";
      return false;
    }
    if (!detail::setBits(h, kGcc + kGccUsb30MockUtmi, 1, 1) ||
        !detail::waitBitsEq(h, kGcc + kGccUsb30MockUtmi, kCbcrClkOff | 1, 1)) {
      if (why) *why = "mock-utmi-branch";
      return false;
    }
  }
  const uint32_t tcsr = h.rd(kTcsrUsb2ClkRef);
  if (tcsr == ~0u) {
    if (why) *why = "tcsr-usb2-unreadable";
    return false;
  }
  if (!(tcsr & 1u) && (!detail::setBits(h, kTcsrUsb2ClkRef, 1, 1) || !detail::waitBitsEq(h, kTcsrUsb2ClkRef, 1, 1))) {
    if (why) *why = "tcsr-usb2-enable";
    return false;
  }
  return true;
}

// Local eUSB2 HS PHY bringup (QUSB2 BCR reset + SM8635 SNPS eUSB2 init table).
// Requires rails, PM7550BA repeater, glue clocks, EUD off, and halted device role.
template<class H> bool coldEusb2Phy(H &h, const char **why = nullptr)
{
  using namespace pianohw;
  if (!ensureDeviceUtmiClocks(h, why)) return false;
  const auto reset = kGcc + kGccQusb2PhyBcr;
  if (!detail::setBits(h, reset, 1, 1)) {
    if (why) *why = "qusb2-bcr-assert";
    return false;
  }
  h.delayUs(100);
  if (!detail::setBits(h, reset, 1, 0) || !detail::waitBitsEq(h, reset, 1, 0)) {
    if (why) *why = "qusb2-bcr-deassert";
    return false;
  }
  h.delayUs(100);
  // phy-msm-snps-eusb2, xo_board 76.8 MHz / 2 (RPMH_CXO_PAD_CLK).
  // Apply the stock parameter override at 0x58 before releasing POR.
  constexpr struct { uint16_t off; uint8_t mask, bits; } seq[] = {
    {0x94,2,2},{0x50,2,2},{0x54,9,9},{0x130,4,4},{0x98,0x40,0},{0xb8,1,1},
    {0x54,0x70,0x40},{0x5c,0xff,0xc8},{0x60,0xff,0},{0x58,0xfe,2},
    {0x68,0xff,0x21},{0x6c,0xdf,0x50},{0x70,7,0},{0x64,0x10,0x10},{0x58,0xff,0},
    {0x64,12,12},{0x3c,1,1},{0x54,6,2},{0x50,2,0},{0x64,8,0}
  };
  for (auto w : seq) {
    if (!h.glueClocked() || !detail::setBits(h, kEusb + w.off, w.mask, w.bits) || !h.glueClocked()) {
      if (why) *why = "eusb2-write";
      return false;
    }
    const auto v = h.rd(kEusb + w.off);
    if (v == ~0u || (v & w.mask) != w.bits) {
      if (why) *why = "eusb2-verify";
      return false;
    }
  }
  return true;
}

// Local clocks only. The rails, PM7550BA repeater and GPLL0 must be supplied.
// Never reset a running core or take an EUD session away from firmware.
template<class H> bool coldDevice(H &h)
{
  using namespace pianohw;
  if (h.glueClocked() || h.rd(kEudEnable) != 0) return false;
  const auto pll = h.rd(kGcc + kGccGpll0Mode);
  if (pll == ~0u || !(pll & kPllLockDet)) return false;
  const auto domain = kGcc + kGccUsb30Gdsc;
  if (!detail::setBits(h, domain, kGdscSwCollapse, 0) ||
      !detail::waitBitsEq(h, domain, kGdscPwrOn | kGdscSwCollapse, kGdscPwrOn)) return false;
  if (!detail::updateRcg(h, kGccUsb30MasterRcg, kRcgMasterCfg) ||
      !detail::updateRcg(h, kGccUsb30MockUtmiRcg, kRcgMockUtmiCfg)) return false;
  const unsigned branches[] = {kGccUsb30Master, kGccUsb30Sleep, kGccUsb30MockUtmi, kGccCfgNocUsb3Axi, kGccAggreUsb3Axi};
  for (auto branch : branches)
    if (!detail::setBits(h, kGcc + branch, 1, 1) || !detail::waitBitsEq(h, kGcc + branch, kCbcrClkOff | 1, 1)) return false;
  return coldEusb2Phy(h);
}
}
