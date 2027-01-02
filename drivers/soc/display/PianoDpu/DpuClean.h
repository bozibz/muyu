// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianodpu::flip {

constexpr uint32_t kSurfaceWriteCombined = 0x400;   // IOSurface's requested mode
constexpr uint32_t kMapCacheMask = 0x700;
constexpr uint32_t kMapDefaultCache = 0x000;
constexpr uint32_t kMapWriteCombine = 0x400;
constexpr uint32_t kSurfaceWriteCombinedIndex = 4;  // raw getCacheMode() index when unshifted

template <class BootArg>
uint32_t readCleanSkip(uint32_t flipLevel, BootArg bootArg)
{
  if (flipLevel != 4) return 0;
  const uint32_t policy = bootArg("piano-dpu-clean-skip", 1);
  return (policy == 1 || policy == 2) ? policy : 0;
}

enum class CleanReason : unsigned {
  eligible,
  forced,
  handoff,
  unknownMode,
  mode,
  attributes,
  backing,
  initialClean,
  count
};

inline const char *cleanReasonName(CleanReason reason)
{
  constexpr const char *names[] = {"eligible", "forced", "handoff", "unknown-mode", "mode", "attrs", "backing", "init-clean"};
  static_assert(sizeof names / sizeof names[0] == unsigned(CleanReason::count));
  return names[unsigned(reason)];
}

struct CleanPages {
  unsigned wc = 0, other = 0, unknown = 0;
  bool allWriteCombined() const { return wc && !other && !unknown; }
};

// Inspect the entire wired allocation, including pages outside this flip's pixel range.
template<class Page, class Attribute>
CleanPages cachePages(unsigned count, Page page, Attribute attribute, unsigned mask, unsigned writeCombined)
{
  CleanPages result;
  for (unsigned i = 0; i < count; ++i) {
    unsigned value = 0;
    if (!attribute(page(i), value)) ++result.unknown;
    else if ((value & mask) == writeCombined) ++result.wc;
    else ++result.other;
  }
  return result;
}

inline CleanReason cleanMetadataEligibility(uint32_t cacheMode, uint32_t mapAttr, uint32_t skipPolicy)
{
  if (skipPolicy == 0) return CleanReason::forced;

  const uint32_t maskedMap = mapAttr & kMapCacheMask;
  if (maskedMap != kMapDefaultCache && maskedMap != kMapWriteCombine) {
    return CleanReason::mode;
  }

  const bool explicitWc =
      (maskedMap == kMapWriteCombine) ||
      (cacheMode == kSurfaceWriteCombined) ||
      (cacheMode == kSurfaceWriteCombinedIndex);

  if (explicitWc) return CleanReason::eligible;

  if (skipPolicy >= 2 && cacheMode == 0 && maskedMap == kMapDefaultCache) {
    return CleanReason::eligible;
  }

  return (!cacheMode && !maskedMap) ? CleanReason::unknownMode : CleanReason::mode;
}

inline CleanReason cleanEligibility(uint32_t cacheMode, uint32_t mapAttr, uint32_t skipPolicy, const CleanPages &pages)
{
  const CleanReason meta = cleanMetadataEligibility(cacheMode, mapAttr, skipPolicy);
  if (meta != CleanReason::eligible) return meta;
  return pages.allWriteCombined() ? CleanReason::eligible : CleanReason::attributes;
}

inline CleanReason cleanEligibility(uint32_t mode, const CleanPages &pages)
{
  return cleanEligibility(mode, 0u, 1u, pages);
}

constexpr unsigned kCleanSpotCheckPages = 4u;

// Build a bounded, deterministic rotating sample covering head, tail, and interior pages
// so steady-state flips verify live pmap attributes in O(1) without trusting static mode alone.
inline unsigned fillSpotCheckPtes(const uint64_t *ptes, unsigned pageCount, uint32_t &cursor,
                                  uint64_t out[kCleanSpotCheckPages])
{
  if (!ptes || !pageCount) return 0;
  if (pageCount <= kCleanSpotCheckPages) {
    for (unsigned i = 0; i < pageCount; ++i) out[i] = ptes[i];
    return pageCount;
  }
  out[0] = ptes[0];
  out[1] = ptes[pageCount - 1];
  const unsigned interior = pageCount - 2u;
  const unsigned stride = interior / 2u ? interior / 2u : 1u;
  const unsigned a = 1u + (cursor % interior);
  const unsigned b = 1u + ((cursor + stride) % interior);
  out[2] = ptes[a];
  out[3] = ptes[b];
  cursor = (cursor + 1u) % interior;
  return kCleanSpotCheckPages;
}

// One epoch per retained, wired slot. A whole-backing clean covers any later valid subrange.
struct CleanEpoch {
  bool initialized = false;
  uint32_t sampleCursor = 0;

  enum class Action { initialized, skipped, fallback, refused };
  struct Result {
    Action action;
    CleanReason reason;
  };

  template<class Clean, class Verify, class Barrier>
  Result prepare(CleanReason reason, Clean clean, Verify verify, Barrier barrier)
  {
    if (reason == CleanReason::eligible) {
      if (initialized) {
        barrier();
        return {Action::skipped, reason};
      }
      if (clean(true)) {
        reason = verify();
        if (reason == CleanReason::eligible) {
          initialized = true;
          return {Action::initialized, reason};
        }
      } else {
        reason = CleanReason::initialClean;
      }
    }
    initialized = false;
    sampleCursor = 0;
    return {clean(false) ? Action::fallback : Action::refused, reason};
  }
};

}  // namespace pianodpu::flip
