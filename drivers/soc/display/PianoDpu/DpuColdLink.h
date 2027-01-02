// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu: bonded DSI link register image computed from panel mode alone (CSOT O81, SM8635 cliffs).
// Clean-room math derived from live muyu FDT (qcom,mdss_dsi_o81_42_02_0b_dualdsi_dsc_vid, qcom,dsi-phy-v5.2 4nm)
// and board constants (ErhaiDpuBoard.h: kDsc*, kSlice*, kPanel*).
#pragma once
#include <stdint.h>
#include "DpuHw.h"

namespace pianodpu {
namespace cold {

// CSOT O81 (muyu-live-fdt.dtb): two bonded links of four lanes, 30 bpp (qcom,mdss-dsi-bpp = <0x1e>, 10 bpc).
constexpr unsigned kLinks = 2u, kLanes = 4u, kO81Bpp = 30u;
constexpr uint64_t kO81TargetBitRateHz = 1189190000ULL;   // qcom,mdss-dsi-panel-clockrate = <0x46e19970>
constexpr uint64_t kPllRefHz = 19200000ULL, kPllMinHz = 600000000ULL, kPllMaxHz = 5000000000ULL;
constexpr unsigned kPllFracBits = 18u;
constexpr uint32_t kDsiCompressedPixelStream = 0x0bu;
// SM8635 uses 4nm DSI PHY v5.2 (dsi_pll_4nm); PLL analog words are not yet hardware-verified for cold rebuild.
constexpr bool kDsiPhyV52PllWordsVerified = false;

constexpr uint64_t multFrac(uint64_t x, uint64_t n, uint64_t d) { return x / d * n + x % d * n / d; }
constexpr unsigned divRoundUp(unsigned a, unsigned b) { return (a + b - 1u) / b; }

struct LinkTiming {
  unsigned active, hfp, hsync, hbp, htotal;
  unsigned vactive, vfp, vsync, vbp, vtotal;
  unsigned bytesPerLine, dataWidth;
};
inline LinkTiming linkTiming(const Mode &m)
{
  LinkTiming t{};
  t.bytesPerLine = kSlicesPerLink * kSliceWidth * kDscBpp / 8u;
  t.active = divRoundUp(t.bytesPerLine * 8u, kDscBpc * 3u);
  t.hfp = m.hfp / kLinks;
  t.hsync = m.hsync / kLinks;
  t.hbp = m.hbp / kLinks;
  t.htotal = t.active + t.hfp + t.hsync + t.hbp;
  t.vactive = kPanelHeight;
  t.vfp = m.vfp;
  t.vsync = m.vsync;
  t.vbp = m.vbp;
  t.vtotal = modeVtotal(m);
  t.dataWidth = divRoundUp(t.bytesPerLine, 6u);
  return t;
}

struct Rates {
  uint64_t modeKhz;
  uint64_t pclkHz;
  uint64_t byteHz;
  uint64_t bitHz;
};
inline Rates rates(const Mode &m)
{
  Rates r{};
  const uint64_t htotal = modeHtotal(m), vtotal = modeVtotal(m);
  r.modeKhz = htotal * vtotal * m.hz / 1000u;
  const uint64_t newHdisplay = uint64_t(divRoundUp(kPanelWidth / kLinks * kDscBpp, kDscBpc * 3u)) * kLinks;
  r.pclkHz = multFrac(r.modeKhz * 1000u, htotal - kPanelWidth + newHdisplay, htotal) / kLinks;
  r.byteHz = multFrac(r.pclkHz, kO81Bpp, 8u * kLanes);
  r.bitHz = r.byteHz * 8u;
  return r;
}

struct Pll {
  uint64_t vcoHz;
  uint32_t decimal, fraction;
  uint32_t clockInverters;
  uint32_t vcoConfig1;
  uint32_t analogFive1;
  bool below1500;
  uint32_t outdivReg, bitDiv;
  uint32_t pixDivBit, pixDivByTwo;
};
constexpr uint64_t pllRate(uint32_t decimal, uint32_t fraction)
{
  return decimal * (kPllRefHz * 2u) + (kPllRefHz * 2u * fraction >> kPllFracBits);
}
inline bool pll(uint64_t bitHz, uint64_t pclkHz, Pll *out)
{
  if (!out || bitHz < kPllMinHz || bitHz > kPllMaxHz || !pclkHz) return false;
  Pll p{};
  p.vcoHz = bitHz;
  const uint64_t q = (bitHz << kPllFracBits) / (kPllRefHz * 2u);
  p.decimal = uint32_t(q >> kPllFracBits);
  p.fraction = uint32_t(q & ((1u << kPllFracBits) - 1u));
  // Analog calibration words require live 4nm PHY v5.2 readback (left 0 until kDsiPhyV52PllWordsVerified).
  p.clockInverters = 0u;
  p.vcoConfig1 = 0u;
  p.analogFive1 = 0u;
  p.below1500 = bitHz <= 1500000000ULL;
  p.outdivReg = 0u;
  p.bitDiv = 1u;
  p.pixDivBit = uint32_t((bitHz + pclkHz / 2u) / pclkHz);
  p.pixDivByTwo = uint32_t((bitHz / 2u + pclkHz / 2u) / pclkHz);
  if (p.decimal > 0xffu || !p.pixDivByTwo || p.pixDivBit > 15u) return false;
  *out = p;
  return true;
}

struct DsiWords { uint32_t activeH, activeV, total, activeHsync, vsyncVpos, compression; };
struct IntfWords { uint32_t hsyncCtl, vsyncPeriod, vsyncWidth, dispVStart, dispVEnd, dispHctl, dataHctl; };
struct DscWords { uint32_t mainConf, picSize, sliceSize; };
struct Image {
  LinkTiming timing;
  Rates rate;
  Pll pll;
  DsiWords dsi;
  IntfWords intf;
  DscWords dsc;
};

inline bool image(const Mode &m, Image *out)
{
  if (!out) return false;
  Image im{};
  im.timing = linkTiming(m);
  im.rate = rates(m);
  if (!pll(im.rate.bitHz, im.rate.pclkHz, &im.pll)) return false;
  const LinkTiming &t = im.timing;
  const unsigned haStart = t.hsync + t.hbp, haEnd = haStart + t.active, vaStart = t.vsync + t.vbp, vaEnd = vaStart + t.vactive;
  im.dsi.activeH = haEnd << 16 | haStart;
  im.dsi.activeV = vaEnd << 16 | vaStart;
  im.dsi.total = (t.vtotal - 1u) << 16 | (t.htotal - 1u);
  im.dsi.activeHsync = t.hsync << 16;
  im.dsi.vsyncVpos = t.vsync << 16;
  im.dsi.compression = t.bytesPerLine << 16 | kDsiCompressedPixelStream << 8 | (t.bytesPerLine % 3u) << 4 | 1u;
  const uint32_t hp = t.htotal, start = t.hsync + t.hbp;
  im.intf.hsyncCtl = hp << 16 | t.hsync;
  im.intf.vsyncPeriod = t.vtotal * hp;
  im.intf.vsyncWidth = t.vsync * hp;
  im.intf.dispVStart = (t.vsync + t.vbp) * hp;
  im.intf.dispVEnd = (t.vtotal - t.vfp) * hp - 1u;
  im.intf.dispHctl = (hp - t.hfp - 1u) << 16 | start;
  im.intf.dataHctl = (start + t.dataWidth - 1u) << 16 | start;
  im.dsc.mainConf = kDscMinor << 28 | (kDscBpp << 4) << 10 | uint32_t(kDscBlockPrediction) << 20 | (1u << 4) |
                    ((kDscBpc + 1u) << 6) | kDscBpc;
  im.dsc.picSize = kPanelHeight << 16 | (kPanelWidth / kLinks);
  im.dsc.sliceSize = kSliceHeight << 16 | kSliceWidth;
  *out = im;
  return true;
}

constexpr unsigned kWords = 16u;
inline uint32_t differences(const Image &im, const DsiWords &dsi, const IntfWords &intf, const DscWords &dsc)
{
  const uint32_t want[kWords] = {im.dsi.activeH, im.dsi.activeV, im.dsi.total, im.dsi.activeHsync, im.dsi.vsyncVpos,
                                 im.dsi.compression, im.intf.hsyncCtl, im.intf.vsyncPeriod, im.intf.vsyncWidth, im.intf.dispVStart,
                                 im.intf.dispVEnd, im.intf.dispHctl, im.intf.dataHctl, im.dsc.mainConf, im.dsc.picSize,
                                 im.dsc.sliceSize};
  const uint32_t have[kWords] = {dsi.activeH, dsi.activeV, dsi.total, dsi.activeHsync, dsi.vsyncVpos, dsi.compression,
                                 intf.hsyncCtl, intf.vsyncPeriod, intf.vsyncWidth, intf.dispVStart, intf.dispVEnd, intf.dispHctl,
                                 intf.dataHctl, dsc.mainConf, dsc.picSize, dsc.sliceSize};
  uint32_t mask = 0u;
  for (unsigned i = 0; i < kWords; ++i)
    if (want[i] != have[i]) mask |= 1u << i;
  return mask;
}

}  // namespace cold
}  // namespace pianodpu
