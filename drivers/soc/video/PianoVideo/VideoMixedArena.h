// SPDX-License-Identifier: BSD-2-Clause-Patent
// Multi-tier wired arena tracking and SMMU tier unmapping for 12 GB muyu 4K sessions.
#pragma once
#include <stdint.h>
#include "VideoGeometry.h"
#include "VideoSmmu.h"

namespace pianovideo {
namespace arena {

enum class Tier : uint8_t { Fixed = 0, Scratch0 = 1, Scratch1 = 2, Dpb = 3, Raw = 4 };
constexpr unsigned kTierCount = 5u;

struct TierRegion {
  uint32_t iovaBase = 0;
  uint32_t bytes = 0;
  uint32_t pageCount = 0;
  bool wired = false;
  bool mapped = false;
  bool released = false;
};

struct MixedArenaState {
  TierRegion tiers[kTierCount] = {};
  uint64_t wiredBytes = 0;
  uint64_t peakWiredBytes = 0;
  uint64_t hardCapBytes = geometry::kMuyuSessionHardCapBytes;
  uint32_t releaseCount = 0;
  bool active = false;

  bool init(const geometry::Plan &plan, uint32_t baseIova = session::kArenaBase)
  {
    *this = MixedArenaState{};
    if (!plan.valid || baseIova < session::kArenaBase) return false;
    hardCapBytes = plan.budgetBytes ? plan.budgetBytes : geometry::kMuyuSessionHardCapBytes;
    const uint32_t sizes[kTierCount] = {plan.fixedBytes, plan.scratch0Bytes, plan.scratch1Bytes, plan.dpbBytes, plan.rawBytes};
    // Match Layout::init: inline RAW belongs to the main allocation before
    // Scratch0. Lazy RAW can only be appended after the original slice.
    const Tier order[kTierCount] = {Tier::Fixed, Tier::Scratch1, Tier::Dpb,
                                    plan.directOutput ? Tier::Scratch0 : Tier::Raw,
                                    plan.directOutput ? Tier::Raw : Tier::Scratch0};
    uint32_t cursor = baseIova;
    const uint64_t arenaLimit = uint64_t(session::kArenaBase) + uint64_t(session::kMaxArenaBytes);
    for (auto tier : order) {
      const unsigned t = unsigned(tier);
      if (sizes[t] > UINT32_MAX - kVideoIommuGranuleMask) return false;
      const uint32_t aligned = session::alignUp(sizes[t], kVideoIommuGranule);
      if (uint64_t(cursor) + aligned > arenaLimit) return false;
      tiers[t].iovaBase = cursor;
      tiers[t].bytes = aligned;
      tiers[t].pageCount = aligned / kVideoIommuGranule;
      cursor += aligned;
    }
    active = true;
    return true;
  }

  bool reserveTier(Tier tier, uint32_t bytes)
  {
    const unsigned idx = unsigned(tier);
    if (idx >= kTierCount) return false;
    if (tiers[idx].wired) return true;
    const uint32_t need = bytes ? bytes : tiers[idx].bytes;
    if (wiredBytes + need > hardCapBytes) return false;
    tiers[idx].bytes = need;
    tiers[idx].pageCount = session::alignUp(need, kVideoIommuGranule) / kVideoIommuGranule;
    tiers[idx].wired = true;
    tiers[idx].released = false;
    wiredBytes += need;
    if (wiredBytes > peakWiredBytes) peakWiredBytes = wiredBytes;
    return true;
  }

  bool releaseTier(Tier tier)
  {
    const unsigned idx = unsigned(tier);
    if (idx >= kTierCount) return false;
    if (!tiers[idx].wired || tiers[idx].released) return false;
    if (wiredBytes >= tiers[idx].bytes) wiredBytes -= tiers[idx].bytes;
    else wiredBytes = 0;
    tiers[idx].wired = false;
    tiers[idx].mapped = false;
    tiers[idx].released = true;
    ++releaseCount;
    return true;
  }

  bool canFallbackRaw(uint32_t rawBytes) const
  {
    if (!active || !rawBytes) return false;
    if (tiers[unsigned(Tier::Raw)].wired) return true;
    return wiredBytes + rawBytes <= hardCapBytes;
  }

  unsigned fallbackCount(const session::Layout &layout, unsigned limit) const
  {
    // Reclaiming Scratch0 returns memory, but does not extend the IOVA slice.
    for (unsigned n = limit; n >= 2u; --n)
      if (canFallbackRaw(layout.fallbackRawBytes(n))) return n;
    return 0;
  }
};

// Unmap [iovaBase, iovaBase + pageCount * 4096) in L3 back to fault (0) when releasing a tier such as Scratch0.
inline bool unmapTierPages(vsmmu::Tables &t, uint32_t iovaBase, unsigned pageCount)
{
  const uint64_t arenaLimit = uint64_t(session::kArenaBase) + uint64_t(session::kMaxArenaBytes);
  if (!t.cpu || !pageCount || (iovaBase & kVideoIommuGranuleMask) != 0 || iovaBase < session::kArenaBase ||
      uint64_t(iovaBase) + uint64_t(pageCount) * kVideoIommuGranule > arenaLimit)
    return false;
  for (unsigned i = 0; i < pageCount; ++i) {
    const uint32_t iova = iovaBase + i * kVideoIommuGranule;
    const unsigned l1i = iova >> 30;
    const unsigned l2i = (iova >> 21) & 511u;
    const unsigned l3i = (iova >> kVideoIommuGranuleShift) & 511u;
    if ((t.cpu[l1i] & 3u) != vsmmu::kDescTable) continue;
    const int l2Idx = vsmmu::findTablePage(t, t.cpu[l1i]);
    if (l2Idx < 0) return false;
    const uint64_t *l2 = t.cpu + unsigned(l2Idx) * 512u;
    if ((l2[l2i] & 3u) != vsmmu::kDescTable) continue;
    const int l3Idx = vsmmu::findTablePage(t, l2[l2i]);
    if (l3Idx < 0) return false;
    uint64_t *l3 = t.cpu + unsigned(l3Idx) * 512u;
    l3[l3i] = 0;
  }
  return true;
}

}  // namespace arena
}  // namespace pianovideo
