// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable fast wake / disconnect rejoin cache and directed single-channel probe
// policy for PianoWifi level 7/8.
//
// On wake or non-user disconnect, caches the last associated (SSID, BSSID,
// channel_mhz, security). The next rejoin issues a single-channel directed active
// probe (~150 ms) to that cached target first. If the target AP responds on that
// round, rejoin proceeds immediately without a multi-second full-band scan; if it
// does not respond, or the cache is invalid/cleared (explicit disconnect, forget,
// power off, profile change, roam/probe failure), rejoin falls back automatically
// to the full-band scan.
//
// Clean-room implementation using only pure C++ types (no OS headers, no
// allocation, no locks). Callers never log SSID or BSSID bytes.
#pragma once
#include <stdint.h>
#include "WifiWmi.h"

namespace pianowifi {

inline constexpr uint32_t kFastRejoinProbeMs = 150u;
inline constexpr uint32_t kFastRejoinScanId = 0xa030u;   // clear of level 6 (0xa000), l7 (0xa010), bg (0xa020)

struct FastRejoinCache {
  bool valid = false;
  uint8_t ssid[kSsidMax] = {};
  uint8_t ssidLength = 0;
  uint8_t bssid[6] = {};
  uint32_t channelMhz = 0;
  uint8_t security = 0;
};

inline bool fastRejoinBssidUsable(const uint8_t *bssid)
{
  if (!bssid) return false;
  bool anyNonZero = false, allFf = true;
  for (unsigned i = 0; i < 6; ++i) {
    if (bssid[i] != 0) anyNonZero = true;
    if (bssid[i] != 0xff) allFf = false;
  }
  return anyNonZero && !allFf && ((bssid[0] & 1u) == 0u);   // unicast, non-zero, non-broadcast
}

inline void fastRejoinCacheClear(FastRejoinCache &c)
{
  volatile uint8_t *s = c.ssid;
  volatile uint8_t *b = c.bssid;
  for (unsigned i = 0; i < kSsidMax; ++i) s[i] = 0;
  for (unsigned i = 0; i < 6; ++i) b[i] = 0;
  c.ssidLength = 0;
  c.channelMhz = 0;
  c.security = 0;
  c.valid = false;
}

inline bool fastRejoinCacheSave(FastRejoinCache &c, const uint8_t *ssid, uint8_t ssidLength,
                                const uint8_t *bssid, uint32_t channelMhz, uint8_t security)
{
  if (!ssid || !ssidLength || ssidLength > kSsidMax || !fastRejoinBssidUsable(bssid) ||
      channelMhz < 2412u || channelMhz > 7125u || security > 2u) {
    fastRejoinCacheClear(c);
    return false;
  }
  for (unsigned i = 0; i < kSsidMax; ++i) c.ssid[i] = i < ssidLength ? ssid[i] : 0;
  c.ssidLength = ssidLength;
  for (unsigned i = 0; i < 6; ++i) c.bssid[i] = bssid[i];
  c.channelMhz = channelMhz;
  c.security = security;
  c.valid = true;
  return true;
}

inline bool fastRejoinCacheMatchesProfile(const FastRejoinCache &c, const uint8_t *ssid, uint8_t ssidLength,
                                          uint8_t security, const uint8_t *bssidPref, bool bssidGiven)
{
  if (!c.valid || !ssid || !c.ssidLength || c.ssidLength != ssidLength || c.security != security) return false;
  for (unsigned i = 0; i < ssidLength; ++i)
    if (c.ssid[i] != ssid[i]) return false;
  if (bssidGiven) {
    if (!bssidPref) return false;
    for (unsigned i = 0; i < 6; ++i)
      if (c.bssid[i] != bssidPref[i]) return false;
  }
  return fastRejoinBssidUsable(c.bssid) && c.channelMhz >= 2412u && c.channelMhz <= 7125u;
}

inline bool fastRejoinChannelActiveAllowed(const ChanList *chanList, uint32_t channelMhz)
{
  if (!chanList || !chanList->count) return true;
  for (uint32_t i = 0; i < chanList->count; ++i) {
    const ChanListEntry &e = chanList->entry[i];
    if (e.freq == channelMhz) return (e.info & kWmiChanInfoPassive) == 0u;
  }
  return false;   // channel absent from regulatory list: refuse directed probe, fall back to full scan
}

// Build a directed single-channel active probe request for the cached AP.
// Returns false if the cache is invalid or the cached channel forbids active probing.
inline bool fastRejoinPlanDirectedProbe(const FastRejoinCache &c, uint32_t scanId, uint32_t vdevId,
                                        WmiScanRequest &req, const ChanList *chanList = nullptr)
{
  if (!c.valid || !c.ssidLength || c.ssidLength > kSsidMax || !fastRejoinBssidUsable(c.bssid) ||
      c.channelMhz < 2412u || c.channelMhz > 7125u)
    return false;
  if (!fastRejoinChannelActiveAllowed(chanList, c.channelMhz)) return false;
  req = WmiScanRequest{};
  req.scanId = scanId;
  req.requestorId = kWmiScanRequestorId;
  req.vdevId = vdevId;
  req.channels[0] = c.channelMhz;
  req.channelCount = 1;
  req.passive = false;
  req.dwellActiveMs = kFastRejoinProbeMs;
  req.dwellPassiveMs = kFastRejoinProbeMs;
  req.maxScanTimeMs = kFastRejoinProbeMs;
  req.ssidLength = c.ssidLength;
  for (uint32_t i = 0; i < c.ssidLength && i < kSsidMax; ++i) req.ssid[i] = c.ssid[i];
  req.hasBssid = true;
  for (unsigned i = 0; i < 6; ++i) req.bssid[i] = c.bssid[i];
  const bool five = c.channelMhz >= 4900u;
  // Use the standard OFDM/CCK rate IE bytes matching planScan().
  static constexpr uint8_t kFastProbeIes5[] = {kDot11ElementRates, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
  req.extraIe = five ? kFastProbeIes5 : kProbeIes24;
  req.extraIeLength = five ? uint32_t(sizeof kFastProbeIes5) : uint32_t(sizeof kProbeIes24);
  return true;
}

// Check whether the cached target AP responded during the directed probe round (heardRound >= minRound).
inline bool fastRejoinTargetHeard(const ScanList &scan, const FastRejoinCache &c, uint32_t minRound = 0)
{
  if (!c.valid || !scan.entries) return false;
  for (uint32_t i = 0; i < scan.count; ++i) {
    const ScanEntry &e = scan.entries[i];
    if (e.heardRound < minRound) continue;
    if (e.freq != c.channelMhz) continue;
    if (e.ssidLength != c.ssidLength) continue;
    bool bssidOk = true;
    for (unsigned j = 0; j < 6; ++j)
      if (e.bssid[j] != c.bssid[j]) { bssidOk = false; break; }
    if (!bssidOk) continue;
    bool ssidOk = true;
    for (unsigned j = 0; j < c.ssidLength; ++j)
      if (e.ssidRaw[j] != c.ssid[j]) { ssidOk = false; break; }
    if (ssidOk) return true;
  }
  return false;
}

}  // namespace pianowifi
