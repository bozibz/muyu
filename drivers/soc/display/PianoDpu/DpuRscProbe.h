// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opt-in, read-only survey while the internal display is scanning.
// muyu FDT sde_rscc@af20000, OS4.0.4.0 dispcc-pineapple.ko and msm_drm.ko.
#pragma once
#include "DpuColdIo.h"

namespace pianodpu {
namespace rscprobe {

constexpr uint64_t kWrapper = 0x0af30000ull;
constexpr uint32_t kWrapperBytes = 0x3fd4u;
constexpr uint32_t kAhb = 0xc00cu, kVsync = 0xc008u;
constexpr uint32_t kDrv[] = {
    0x000, 0x00c, 0x020, 0x024, 0x028, 0x02c,
    0x404, 0x408, 0x4bc, 0x4c0, 0xc14, 0xc18, 0xc1c, 0xc20, 0xc24, 0xc28, 0xc2c,
    0xc30, 0xc34, 0xc38, 0xc40, 0xc4c, 0xc50, 0xc54, 0xc5c, 0xc68, 0xc6c, 0xc70, 0xc78,
    0x1000, 0x1004, 0x1008, 0x100c, 0x1080, 0x1100, 0x1180, 0x1c20, 0x1c2c, 0x1d70, 0x1d7c
};
constexpr uint32_t kWrap[] = {0, 4, 8, 0xc, 0x24, 0x40, 0x44, 0x48, 0x1040, 0x1044};
constexpr uint32_t kProgramStart = 0x550, kProgramWords = 17;
static_assert(0x1d7c + 4 <= coldio::kDispRscMapBytes && 0x1044 + 4 <= kWrapperBytes, "RSC limits");

struct Snapshot {
  uint32_t clocks[5] = {};
  uint32_t drv[sizeof kDrv / sizeof kDrv[0]] = {};
  uint32_t program[kProgramWords] = {};
  uint32_t wrapper[sizeof kWrap / sizeof kWrap[0]] = {};
};

// No callback to enable clocks, change solver state, or trigger a TCS.
template <typename Load, typename Wrap>
const char *capture(Load read, Wrap wrapper, Snapshot &s)
{
  s = Snapshot{};
  auto &c = s.clocks;
  c[0] = read(kGcc + kGccDispAhb);
  if (!branchOn(c[0]) && !branchHwGated(c[0])) return "gcc-off";
  c[1] = read(kDispCc + kCcMdssGdsc);
  c[2] = read(kDispCc + cold::kCcMdssGdscCfg);
  c[3] = read(kDispCc + kAhb);
  c[4] = read(kDispCc + kVsync);
  if (c[1] == ~0u || c[2] == ~0u || (c[1] & cold::kGdscCollapse) ||
      !(c[2] & cold::kGdscCfgUp) || (c[2] & cold::kGdscCfgDown)) return "mdss-off";
  for (unsigned i = 3; i < 5; ++i) {
    if (!(c[i] & kCbcrEnable) || (!branchOn(c[i]) && !branchHwGated(c[i]))) return "branch-off";
  }
  for (unsigned i = 0; i < sizeof kDrv / sizeof kDrv[0]; ++i) {
    s.drv[i] = read(cold::kDispRsc + kDrv[i]);
    if (i == 0 && ((s.drv[0] >> 16) & 255u) != 3u) return "unexpected-id";
    if (i == 1 && s.drv[1] != 0x80000002u) return "unexpected-layout";
    if (i == 6 && s.drv[i]) return "sequencer-busy";
  }
  for (unsigned i = 0; i < kProgramWords; ++i)
    s.program[i] = read(cold::kDispRsc + kProgramStart + i * 4u);
  for (unsigned i = 0; i < sizeof kWrap / sizeof kWrap[0]; ++i) {
    s.wrapper[i] = wrapper(kWrap[i]);
    if (i == 0 && s.wrapper[i] == ~0u) return "wrapper-unavailable";
  }
  return "captured";
}

}  // namespace rscprobe
}  // namespace pianodpu
