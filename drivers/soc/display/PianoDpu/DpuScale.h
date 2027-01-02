// SPDX-License-Identifier: BSD-2-Clause-Patent
// QSEED register facts: Linux msm/dpu1 at 658c139dd9f3f51acd019545febb65f7a7956be2
// (dpu_hw_util.c, dpu_hw_sspp.c, catalog/dpu_12_0_sm8750.h) and split-pipe phase/preload/
// pixel-extension continuity ported from yzddmr6/onepluspad-2pro-macos 99dd20d (adapted to
// the clean-room BSD-2-Clause-Patent bilinear QSEED4 path; no vendor LUT bytes copied).
#pragma once
#include <stdint.h>

namespace pianodpu {
namespace scale {

constexpr uint32_t kUnit = 1u << 21;
constexpr uint32_t kMaxPhaseStep = (1u << 24) - 1;
constexpr uint32_t kQseed4Sm8635Version = 0x3003;  // DPU 10.0.1 (SM8635 cliffs, live winZ22-16k vig0/vig1)
constexpr uint32_t kQseed4Version = 0x3004;        // DPU 12.0 (SM8750)
inline bool isSupportedQseed4Version(uint32_t ver)
{
  return ver == kQseed4Sm8635Version || ver == kQseed4Version;
}
constexpr uint32_t kPreloadH4V2 = (2u << 24) | (4u << 16) | (2u << 8) | 4u;
// Bilinear 2-tap filter support term and Q21 initial-phase rounding bias (matches 99dd20d phase arithmetic
// without importing separable vendor coefficient LUT tables).
constexpr uint32_t kHalfSupportH = 1;
constexpr uint32_t kHalfSupportV = 1;
constexpr int64_t kInitPhaseRound = 0x4000;
constexpr uint32_t kOpModeBilinearOpaque = (1u << 31) | (3u << 16) | (1u << 14) | 1u;

inline int64_t floorShift(int64_t v, unsigned shift)
{
  const int64_t mask = (int64_t(1) << shift) - 1;
  return v >= 0 ? (v >> shift) : -(((-v) + mask) >> shift);
}

struct Axis {
  uint32_t first = 0, count = 0, step = 0, phase = 0, req = 0, preload = 0;
  uint8_t leftFtch = 0, rightFtch = 0;
};

// One global phase progression across source-split pipes (ported from onepluspad-2pro-macos 99dd20d):
// SSPP_SRC_XY/SRC_SIZE keep the pipe's own ROI [first, first + count), SSPP_SW_PIX_EXT overfetches
// neighbor pixels strictly within the source crop with zero repeat fields, and preload plus the U0.21
// initial phase encode the pipe's starting sample coordinate so split pipes sample on one exact grid.
inline bool axis(uint32_t source, uint32_t panel, uint32_t begin, uint32_t count, Axis &a,
                 uint32_t halfSupport = kHalfSupportH)
{
  if (!source || !panel || !count || begin >= panel || count > panel - begin || source > 8192)
    return false;
  a.first = uint32_t(uint64_t(begin) * source / panel);
  const uint32_t end = uint32_t(uint64_t(begin + count) * source / panel);
  a.count = end - a.first;
  const uint64_t step = (uint64_t(source) << 21) / panel;
  if (!a.count || !step || step > kMaxPhaseStep)
    return false;
  a.step = uint32_t(step);
  const int64_t baseInit = floorShift(int64_t(a.step) - int64_t(kUnit), 1) + kInitPhaseRound;
  const int64_t rawIp = baseInit + int64_t(begin) * a.step - (int64_t(a.first) << 21);
  const int64_t numExtLeft = int64_t(halfSupport) - floorShift(rawIp, 21);
  const int64_t diffR = rawIp + int64_t(count - 1) * a.step - (int64_t(a.count - 1) << 21);
  const int64_t numExtRight = floorShift(diffR, 21) + int64_t(halfSupport) + 1;
  if (numExtLeft < 0 || numExtRight < 0)
    return false;
  const int64_t availRight = int64_t(source) - int64_t(a.first) - int64_t(a.count);
  const int64_t left = numExtLeft < int64_t(a.first) ? numExtLeft : int64_t(a.first);
  const int64_t right = numExtRight < availRight ? numExtRight : availRight;
  const int64_t preload = left - numExtLeft + 2 * int64_t(halfSupport + 1);
  if (left < 0 || left > 255 || right < 0 || right > 255 || preload < 0 || preload > 255)
    return false;
  a.phase = uint32_t(uint64_t(rawIp) & (kUnit - 1));
  a.leftFtch = uint8_t(left);
  a.rightFtch = uint8_t(right);
  a.req = a.count + uint32_t(left) + uint32_t(right);
  a.preload = uint32_t(preload);
  return true;
}

// Only these registers are changed. The exact boot state is restored, including
// previously disabled scaler configuration. Never touch version or coefficient RAM.
constexpr uint32_t kRegs[] = {
  0x000, 0x008, 0x038, 0x100, 0x104, 0x108, 0x110, 0x114, 0x118, 0x120, 0x124, 0x128,
  0xa04, 0xa10, 0xa14, 0xa18, 0xa1c, 0xa20, 0xa40, 0xa44, 0xa48, 0xa90, 0xa94, 0xa98, 0xa9c,
};
constexpr unsigned kCount = sizeof(kRegs) / sizeof(kRegs[0]);

struct Saved {
  uint32_t value[kCount] = {};
  uint32_t x = 0, y = 0, w = 0, h = 0;
  bool valid = false;
};

template <class Hw>
bool capture(Hw &hw, uint64_t b, Saved &s, uint32_t panelW, uint32_t panelH,
             bool useExplicitOrigin = false, uint32_t originX = 0, uint32_t originY = 0)
{
  if (!isSupportedQseed4Version(hw.rd(b + 0xa00)))
    return false;
  for (unsigned i = 0; i < kCount; ++i)
    s.value[i] = hw.rd(b + kRegs[i]);
  const uint32_t src = s.value[0], xy = s.value[1], out = hw.rd(b + 0xc);
  s.x = useExplicitOrigin ? originX : (xy & 0xffff);
  s.y = useExplicitOrigin ? originY : (xy >> 16);
  s.w = src & 0xffff;
  s.h = src >> 16;
  s.valid = src == out && s.x + s.w <= panelW && s.y + s.h <= panelH && !(s.value[12] & 1);
  return s.valid;
}

template <class Hw>
void restore(Hw &hw, uint64_t b, const Saved &s)
{
  if (!s.valid)
    return;
  for (unsigned i = 0; i < kCount; ++i)
    hw.wr(b + kRegs[i], s.value[i]);
}

inline bool supported(const Saved &s, uint32_t sw, uint32_t sh, uint32_t pw, uint32_t ph)
{
  Axis x, y;
  return s.valid && axis(sw, pw, s.x, s.w, x, kHalfSupportH) && axis(sh, ph, s.y, s.h, y, kHalfSupportV);
}

template <class Hw>
void program(Hw &hw, uint64_t b, const Saved &s, uint32_t sw, uint32_t sh,
             uint32_t pw, uint32_t ph, uint32_t sx, uint32_t sy)
{
  Axis x, y;
  if (!axis(sw, pw, s.x, s.w, x, kHalfSupportH) || !axis(sh, ph, s.y, s.h, y, kHalfSupportV))
    return;
  const uint32_t size = (y.count << 16) | x.count;
  const uint32_t reqSize = (y.req << 16) | x.req;
  const uint32_t lrExt = (uint32_t(x.rightFtch) << 24) | (uint32_t(x.leftFtch) << 8);
  const uint32_t tbExt = (uint32_t(y.rightFtch) << 24) | (uint32_t(y.leftFtch) << 8);
  const uint32_t preload = (y.preload << 24) | (x.preload << 16) | (y.preload << 8) | x.preload;
  hw.wr(b + 0x000, size);
  hw.wr(b + 0x008, ((sy + y.first) << 16) | (sx + x.first));
  hw.wr(b + 0x038, s.value[2] | (1u << 31));  // explicit pixel-extension region
  for (unsigned c = 0; c < 3; ++c) {
    const uint32_t ext = 0x100 + c * 0x10;
    hw.wr(b + ext, lrExt);
    hw.wr(b + ext + 4, tbExt);
    hw.wr(b + ext + 8, reqSize);
  }
  hw.wr(b + 0xa10, x.step);
  hw.wr(b + 0xa14, y.step);
  hw.wr(b + 0xa18, x.step);
  hw.wr(b + 0xa1c, y.step);
  hw.wr(b + 0xa20, preload);
  hw.wr(b + 0xa40, reqSize);
  hw.wr(b + 0xa44, reqSize);
  hw.wr(b + 0xa48, (s.h << 16) | s.w);
  hw.wr(b + 0xa90, x.phase);
  hw.wr(b + 0xa94, y.phase);
  hw.wr(b + 0xa98, x.phase);
  hw.wr(b + 0xa9c, y.phase);
  hw.wr(b + 0xa04, kOpModeBilinearOpaque);  // RGB8, bilinear, blend, scaler enabled; base is opaque
}

} // namespace scale
} // namespace pianodpu
