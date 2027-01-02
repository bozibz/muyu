// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. The same V3 bank, with independent backed session pages and invalid guards.
#pragma once
#include "VideoOps.h"
#include "VideoBuffers.h"
#include "VideoSmmu.h"
namespace pianovideo
{
namespace session
{
inline bool buildArena(vsmmu::Tables &t, const Layout &layout, const uint64_t *pages)
{
  const unsigned l3Count = layout.arenaBytes / (2u * 1024u * 1024u);
  const unsigned needL2Hi = (l3Count > 510u) ? 1u : 0u;
  if (layout.baseIova != kArenaBase || !layout.arenaBytes || layout.arenaBytes > kMaxArenaBytes ||
      (layout.arenaBytes & 0x1fffffu) != 0 || !l3Count || l3Count > 1022u ||
      t.pageCount < 4u + l3Count + needL2Hi || layout.arenaPages != layout.arenaBytes / kVideoIommuGranule)
    return false;
  uint64_t *l2 = t.cpu + 512;
  const unsigned loCount = needL2Hi ? 510u : l3Count;
  for (unsigned i = 0; i < loCount; ++i)
    l2[((kArenaBase >> 21) & 511u) + i] = vsmmu::tableDesc(t.pagePa(4u + i));
  if (needL2Hi) {
    const unsigned l2HiPage = 4u + l3Count;
    t.cpu[3] = vsmmu::tableDesc(t.pagePa(l2HiPage));
    uint64_t *l2Hi = t.cpu + l2HiPage * 512u;
    for (unsigned i = 510u; i < l3Count; ++i)
      l2Hi[i - 510u] = vsmmu::tableDesc(t.pagePa(4u + i));
  }
  for (unsigned i = 0; i < layout.arenaPages; ++i) {
    if (!layout.mapped(i))
      continue;
    if (!isXnuDramPage(pages[i]))
      return false;
    t.cpu[4u * 512u + i] = vsmmu::pageDesc(pages[i]);
  }
  for (unsigned i = 0; i < layout.arenaPages; ++i)
    if (vsmmu::walk(t, kArenaBase + kVideoIommuGranule * i) != (layout.mapped(i) ? pages[i] : 0))
      return false;
  return vsmmu::walk(t, kArenaBase + layout.arenaBytes) == 0;
}

// Multi-session slice mapper: maps only layout.mapped(i) pages in [layout.baseIova, layout.baseIova + layout.arenaBytes).
// Guard pages and neighboring sessions' slices remain untouched.
inline bool mapArenaSlice(vsmmu::Tables &t, unsigned &nextPage, const Layout &layout, const uint64_t *pages,
                          bool *commitStarted = nullptr)
{
  if (commitStarted) *commitStarted = false;
  if (!t.cpu || !pages || !layout.arenaBytes || (layout.baseIova & 0x1fffffu) != 0 ||
      layout.baseIova < kArenaBase ||
      uint64_t(layout.baseIova) + uint64_t(layout.arenaBytes) > uint64_t(kArenaBase) + uint64_t(kMaxArenaBytes) ||
      layout.arenaPages != layout.arenaBytes / kVideoIommuGranule)
    return false;

  // Phase 1: validate all mapped pages and table-page budget before mutating descriptors or nextPage.
  unsigned neededTables = 0;
  bool needL2Alloc[4] = {};
  uint64_t l3Seen[2][8] = {};
  for (unsigned i = 0; i < layout.arenaPages; ++i) {
    if (!layout.mapped(i)) continue;
    if (!isXnuDramPage(pages[i])) return false;
    const uint32_t iova = layout.baseIova + i * kVideoIommuGranule;
    const unsigned l1i = iova >> 30;
    const unsigned l2i = (iova >> 21) & 511u;
    if (l1i < 2u || l1i > 3u) return false;
    const bool hasL2 = (t.cpu[l1i] & 3u) == vsmmu::kDescTable;
    if (!hasL2 && !needL2Alloc[l1i]) {
      needL2Alloc[l1i] = true;
      ++neededTables;
    }
    const unsigned l1Off = l1i - 2u;
    const uint64_t l2Bit = 1ull << (l2i & 63u);
    if (!(l3Seen[l1Off][l2i >> 6] & l2Bit)) {
      l3Seen[l1Off][l2i >> 6] |= l2Bit;
      if (!hasL2) {
        ++neededTables;
      } else {
        const int l2Idx = vsmmu::findTablePage(t, t.cpu[l1i]);
        if (l2Idx < 0) return false;
        const uint64_t *l2 = t.cpu + unsigned(l2Idx) * 512u;
        if ((l2[l2i] & 3u) != vsmmu::kDescTable) ++neededTables;
        else if (vsmmu::findTablePage(t, l2[l2i]) < 0) return false;
      }
    }
  }
  if (nextPage > t.pageCount || neededTables > t.pageCount - nextPage) return false;

  // Phase 2: commit L2/L3 tables and leaves; guaranteed not to fail partway from hole or table exhaustion.
  if (commitStarted) *commitStarted = true;
  for (unsigned i = 0; i < layout.arenaPages; ++i) {
    if (!layout.mapped(i)) continue;
    const uint32_t iova = layout.baseIova + i * kVideoIommuGranule;
    const unsigned l1i = iova >> 30;
    const unsigned l2i = (iova >> 21) & 511u;
    const unsigned l3i = (iova >> kVideoIommuGranuleShift) & 511u;
    if (l1i < 2u || l1i > 3u) return false;
    if ((t.cpu[l1i] & 3u) != vsmmu::kDescTable) {
      if (nextPage >= t.pageCount) return false;
      const unsigned l2Page = nextPage++;
      for (unsigned k = 0; k < 512u; ++k) t.cpu[l2Page * 512u + k] = 0;
      t.cpu[l1i] = vsmmu::tableDesc(t.pagePa(l2Page));
    }
    const int l2Idx = vsmmu::findTablePage(t, t.cpu[l1i]);
    if (l2Idx < 0) return false;
    uint64_t *l2 = t.cpu + unsigned(l2Idx) * 512u;
    if ((l2[l2i] & 3u) != vsmmu::kDescTable) {
      if (nextPage >= t.pageCount) return false;
      const unsigned l3Page = nextPage++;
      for (unsigned k = 0; k < 512u; ++k) t.cpu[l3Page * 512u + k] = 0;
      l2[l2i] = vsmmu::tableDesc(t.pagePa(l3Page));
    }
    const int l3Idx = vsmmu::findTablePage(t, l2[l2i]);
    if (l3Idx < 0) return false;
    uint64_t *l3 = t.cpu + unsigned(l3Idx) * 512u;
    l3[l3i] = vsmmu::pageDesc(pages[i]);
  }
  for (unsigned i = 0; i < layout.arenaPages; ++i) {
    const uint64_t want = layout.mapped(i) ? pages[i] : 0ull;
    if (vsmmu::walk(t, layout.baseIova + kVideoIommuGranule * i) != want) return false;
  }
  return true;
}

// The fallback allocation contains guard pages, but only the frame payloads
// belong in the device map. Publish the extra RAW slots after the bank sync.
template <class Sync>
inline int mapFallbackRaw(vsmmu::Tables &t, unsigned &nextPage, Layout &layout,
                          unsigned count, const uint64_t *pages, unsigned pageCount, Sync sync)
{
  const uint32_t bytes = layout.fallbackRawBytes(count);
  if (!bytes || !pages || pageCount != bytes / kVideoIommuGranule) return kErrArgument;
  const uint32_t start = layout.baseIova + layout.bytes;
  const unsigned stride = pageCount / count;
  const unsigned payload = alignUp(layout.rawCap, kVideoIommuGranule) / kVideoIommuGranule;
  auto rollback = [&]() {
    const bool cleared = vsmmu::restoreL3Leaves(t, start, pageCount, nullptr);
    return sync(start, pageCount) && cleared;
  };
  for (unsigned i = 0; i < count; ++i) {
    const unsigned off = i * stride;
    if (!vsmmu::rewriteL3Leaves(t, nextPage, start + off * kVideoIommuGranule, pages + off, payload))
      return rollback() ? kErrNoMemory : kErrSmmu;
  }
  if (!sync(start, pageCount) || !layout.appendFallbackRaw(count)) {
    (void)rollback();
    return kErrSmmu;
  }
  return kOk;
}

inline bool unmapArenaSlice(vsmmu::Tables &t, const Layout &layout)
{
  if (!t.cpu || !layout.arenaBytes || (layout.baseIova & 0x1fffffu) != 0 ||
      layout.baseIova < kArenaBase ||
      uint64_t(layout.baseIova) + uint64_t(layout.arenaBytes) > uint64_t(kArenaBase) + uint64_t(kMaxArenaBytes) ||
      layout.arenaPages != layout.arenaBytes / kVideoIommuGranule)
    return false;
  for (unsigned i = 0; i < layout.arenaPages; ++i) {
    const uint32_t iova = layout.baseIova + i * kVideoIommuGranule;
    const unsigned l1i = iova >> 30;
    const unsigned l2i = (iova >> 21) & 511u;
    const unsigned l3i = (iova >> kVideoIommuGranuleShift) & 511u;
    if (l1i < 2u || l1i > 3u || (t.cpu[l1i] & 3u) != vsmmu::kDescTable) continue;
    const int l2Idx = vsmmu::findTablePage(t, t.cpu[l1i]);
    if (l2Idx < 0) return false;
    const uint64_t *l2 = t.cpu + unsigned(l2Idx) * 512u;
    if ((l2[l2i] & 3u) != vsmmu::kDescTable) continue;
    const int l3Idx = vsmmu::findTablePage(t, l2[l2i]);
    if (l3Idx < 0) return false;
    uint64_t *l3 = t.cpu + unsigned(l3Idx) * 512u;
    l3[l3i] = 0ull;
  }
  return true;
}
struct SliceAdmission {
  int result;
  bool needsDetach;
};

// An admission failure after publishing descriptors is a retirement, too.
// The caller owns the exclusive aperture until rollback or full bank detach.
// Always clean the cleared descriptors and synchronize, even if the first
// sync timed out or a partial unmap could not reach every table page.
template <class Publish, class Attach>
inline SliceAdmission admitArenaSlice(vsmmu::Tables &t, unsigned &nextPage, const Layout &layout,
                                       const uint64_t *pages, Publish publish, Attach attach)
{
  bool started = false;
  const bool mapped = mapArenaSlice(t, nextPage, layout, pages, &started);
  if (!started) return {kErrSmmu, false};
  int rc = kErrSmmu;
  if (mapped && publish()) {
    if (attach()) return {kOk, false};
    rc = kErrNoMemory;
  }
  const bool cleared = unmapArenaSlice(t, layout);
  if (!publish() || !cleared) return {kErrSmmu, true};
  return {rc, false};
}
} // namespace session
} // namespace pianovideo
