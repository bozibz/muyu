// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable policy for delaying and coalescing APPLE80211_M_SCAN_CACHE_UPDATED (15)
// after APPLE80211_M_SCAN_DONE (10) so airportd/CoreWLAN commit scan records before
// observers re-query the scan cache (ref: sqlsec eaa3489, WifiScanCacheNotify.h).
#pragma once
#include <stdint.h>

namespace pianowifi::a80211 {

constexpr uint32_t kScanCacheNotifyDelayMs = 50u;

struct ScanCacheNotifyState {
  bool pending = false;
  uint64_t fireAtMs = 0;
  uint32_t scheduledCount = 0;
  uint32_t coalescedCount = 0;
  uint32_t emittedCount = 0;
  uint32_t cancelledCount = 0;
};

inline void scanCacheNotifyInit(ScanCacheNotifyState &st)
{
  st = ScanCacheNotifyState{};
}

// Called after APPLE80211_M_SCAN_DONE is posted. Returns true when a delayed
// kEvScanCacheUpdated notification should be armed/re-armed by `delayMs`.
inline bool scanCacheNotifyOnScanDone(ScanCacheNotifyState &st, bool powered, bool cachedOnly, uint64_t nowMs,
                                      uint32_t *delayMs)
{
  if (!powered || cachedOnly) return false;
  if (st.pending) ++st.coalescedCount;
  else ++st.scheduledCount;
  st.pending = true;
  st.fireAtMs = nowMs + kScanCacheNotifyDelayMs;
  if (delayMs) *delayMs = kScanCacheNotifyDelayMs;
  return true;
}

// Called when the delayed timer fires. Returns true iff kEvScanCacheUpdated should be emitted.
inline bool scanCacheNotifyOnFire(ScanCacheNotifyState &st, bool powered)
{
  if (!st.pending) return false;
  st.pending = false;
  if (!powered) return false;
  ++st.emittedCount;
  return true;
}

// Called on radio power-off or driver stop. Returns true when a pending notification was cancelled.
inline bool scanCacheNotifyOnPowerOff(ScanCacheNotifyState &st)
{
  if (!st.pending) return false;
  st.pending = false;
  ++st.cancelledCount;
  return true;
}

}  // namespace pianowifi::a80211
