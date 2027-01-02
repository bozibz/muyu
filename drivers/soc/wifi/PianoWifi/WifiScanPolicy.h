// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable scan freshness, link-settle suppression, and per-channel rescan throttling
// policy for PianoWifi. Adapted from UniXNU-sheng package/WifiScanPolicy.h and
// package/WifiScanResult.h (upstream commit b33607a).
//
// Policy summary:
// - Held BSS entries not heard for kScanHeldMaxAgeMs (60 s) are considered stale and
//   should not be handed out to system scan clients; the joined BSS uses age 0 while up.
// - While joining, and for kScanLinkSettleMs (15 s) after link up, scan requests are
//   answered from held entries so off-channel dwells cannot drop handshake/DHCP frames.
// - On a settled link, a scan request whose channels were all scanned on the air within
//   kScanRescanCooldownMs (20 s) is answered from held entries; otherwise it goes on air.
// - Pure C++ types only (no OS headers, no allocation, no locks).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianowifi {

inline constexpr uint32_t kScanHeldMaxAgeMs = 60000u;
inline constexpr uint32_t kScanLinkSettleMs = 15000u;
inline constexpr uint32_t kScanRescanCooldownMs = 20000u;
inline constexpr uint32_t kScanUnassocCooldownMs = 8000u;
inline constexpr size_t kScanAirChannelSlots = 64u;

// Apple80211 26C5035r scan record geometry for timestamp/IE clamping helpers.
inline constexpr uint32_t kScanResultRecordBytes = 0x8e8u;
inline constexpr uint32_t kScanResultElementsOffset = 0x8cu;
inline constexpr uint32_t kScanResultElementsMaxBytes = 2048u;
inline constexpr uint32_t kScanResultTimestampOffset = 0x8d0u;

enum class ScanLinkState : uint8_t {
  None = 0,
  Joining = 1,
  Up = 2,
};

// Tracks when each channel was last scanned on the air (ms on a monotonic clock > 0).
// A timestamp of 0 means "never scanned".
struct ScanAirHistory {
  uint64_t everyMs = 0;  // last full-band scan (request named no channels)
  uint32_t mhz[kScanAirChannelSlots] = {};
  uint64_t atMs[kScanAirChannelSlots] = {};
};

inline bool scanHeldStale(uint32_t ageMs)
{
  return ageMs > kScanHeldMaxAgeMs;
}

// Map driver association flags to ScanLinkState.
inline ScanLinkState scanLinkStateOf(bool associated, bool authorized, bool joining = false)
{
  if (associated && authorized) return ScanLinkState::Up;
  if (associated || joining) return ScanLinkState::Joining;
  return ScanLinkState::None;
}

// Elapsed time since link became up (0 while not Up or on backwards clock).
inline uint64_t scanLinkElapsedMs(ScanLinkState link, uint64_t linkUpAtMs, uint64_t nowMs)
{
  if (link != ScanLinkState::Up || linkUpAtMs == 0 || nowMs < linkUpAtMs) return 0ull;
  return nowMs - linkUpAtMs;
}

// True when a non-empty held scan list is still fresh (age <= kScanHeldMaxAgeMs),
// or when the currently joined BSS is present (joined BSS uses age 0 while up).
// Clamps elapsed ms to UINT32_MAX before scanHeldStale() to avoid 49-day wraparound.
inline bool scanHeldFresh(uint64_t refreshedMs, uint64_t nowMs, uint32_t entryCount, bool joinedBss = false)
{
  if (joinedBss) return true;
  if (!entryCount || refreshedMs == 0 || nowMs < refreshedMs) return false;
  const uint64_t age = nowMs - refreshedMs;
  return !scanHeldStale(age > UINT32_MAX ? UINT32_MAX : uint32_t(age));
}

// Convert a held BSS age (ms) into the continuous-clock timestamp expected by CoreWiFi.
// Clamps at 0 if nowNs < ageMs * 1e6.
inline uint64_t scanResultTimestampNs(uint64_t nowNs, uint32_t ageMs)
{
  const uint64_t ageNs = uint64_t(ageMs) * 1000000ull;
  return nowNs > ageNs ? nowNs - ageNs : 0ull;
}

// Maximum IE bytes that fit in a scan-result request buffer of requestBytes.
inline uint16_t scanResultElementsRoom(uint32_t requestBytes)
{
  if (requestBytes <= kScanResultElementsOffset) return 0;
  const uint32_t room = requestBytes - kScanResultElementsOffset;
  return uint16_t(room < kScanResultElementsMaxBytes ? room : kScanResultElementsMaxBytes);
}

// Record that a scan of the given frequencies (count == 0: every channel) went on air at nowMs.
// When all kScanAirChannelSlots are occupied, the oldest entry is evicted.
inline void scanAirMark(ScanAirHistory &air, const uint32_t *mhz, size_t count, uint64_t nowMs)
{
  if (!count) {
    air.everyMs = nowMs;
    return;
  }
  if (!mhz) return;
  for (size_t i = 0; i < count; ++i) {
    size_t place = 0;
    for (size_t slot = 0; slot < kScanAirChannelSlots; ++slot) {
      if (air.mhz[slot] == mhz[i]) {
        place = slot;
        break;
      }
      if (air.atMs[slot] < air.atMs[place]) place = slot;
    }
    air.mhz[place] = mhz[i];
    air.atMs[place] = nowMs;
  }
}

inline bool scanAirRecent(uint64_t atMs, uint64_t nowMs, uint32_t cooldownMs = kScanRescanCooldownMs)
{
  return atMs != 0 && nowMs >= atMs && (nowMs - atMs) < cooldownMs;
}

// Decide whether a scan request should go on the air or be served from held results.
// linkMs: elapsed time since link became up. held: whether non-stale held results exist.
// mhz/count: requested channel frequencies (count == 0: every channel).
// In unassociated state (ScanLinkState::None), apply a bounded kScanUnassocCooldownMs (8 s)
// cooldown to stop airportd back-to-back scan storms while keeping join discovery responsive.
inline bool scanShouldGoOnAir(const ScanAirHistory &air, ScanLinkState link, uint64_t linkMs, bool held,
                              const uint32_t *mhz, size_t count, uint64_t nowMs)
{
  if (link == ScanLinkState::None) {
    if (scanAirRecent(air.everyMs, nowMs, kScanUnassocCooldownMs)) return false;
    if (!count || !mhz) return true;
    for (size_t i = 0; i < count; ++i) {
      size_t slot = 0;
      while (slot < kScanAirChannelSlots && air.mhz[slot] != mhz[i]) ++slot;
      if (slot == kScanAirChannelSlots || !scanAirRecent(air.atMs[slot], nowMs, kScanUnassocCooldownMs)) return true;
    }
    return false;
  }
  if (!held) return true;
  if (link == ScanLinkState::Joining || linkMs < kScanLinkSettleMs) return false;
  if (scanAirRecent(air.everyMs, nowMs)) return false;
  if (!count) return true;
  if (!mhz) return true;
  for (size_t i = 0; i < count; ++i) {
    size_t slot = 0;
    while (slot < kScanAirChannelSlots && air.mhz[slot] != mhz[i]) ++slot;
    if (slot == kScanAirChannelSlots || !scanAirRecent(air.atMs[slot], nowMs)) return true;
  }
  return false;
}

}  // namespace pianowifi
