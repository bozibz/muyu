// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable Apple80211 link-metadata mapping and lightweight drop/retry diagnostic counters.
// Adapted from UniXNU-sheng package/WifiLink.h (upstream commit b33607a) and
// Ath12kWifi src/nw_drop_reasons.c / commit 61c3fac (upstream commit aa9a1b02).
//
// Kept separate from WifiLink.h so the WMI/HTT link state machine stays untouched and
// free of unrelated metadata churn. Pure C++ types only; no allocation, no OS headers.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianowifi {

// Structured PHY/bandwidth inputs matching Ath12kWifi nw_abi.h enums.
enum class LinkPhyMode : uint8_t {
  Unknown = 0,
  Mode11a = 1,
  Mode11b = 2,
  Mode11g = 3,
  Mode11n = 4,
  Mode11ac = 5,
  Mode11ax = 6,
  Mode11be = 7,
};

enum class LinkBandwidth : uint8_t {
  Bw20 = 0,
  Bw40 = 1,
  Bw80 = 2,
  Bw160 = 3,
  Bw320 = 4,
};

// Apple80211 PHY mode bitmask (confirmed on macOS 27.3 / 26C5035r).
inline constexpr uint32_t kApple80211ModeAuto = 0x01u;
inline constexpr uint32_t kApple80211Mode11a = 0x02u;
inline constexpr uint32_t kApple80211Mode11b = 0x04u;
inline constexpr uint32_t kApple80211Mode11g = 0x08u;
inline constexpr uint32_t kApple80211Mode11n = 0x10u;
inline constexpr uint32_t kApple80211Mode11ac = 0x80u;
inline constexpr uint32_t kApple80211Mode11ax = 0x100u;
inline constexpr uint32_t kApple80211Mode11be = 0x200u;

inline constexpr uint32_t kApple80211SupportedModes =
    kApple80211ModeAuto | kApple80211Mode11a | kApple80211Mode11b | kApple80211Mode11g |
    kApple80211Mode11n | kApple80211Mode11ac | kApple80211Mode11ax | kApple80211Mode11be;

// Apple80211 channel flags.
inline constexpr uint32_t kApple80211ChanFlag20Mhz = 0x0002u;
inline constexpr uint32_t kApple80211ChanFlag40Mhz = 0x0004u;
inline constexpr uint32_t kApple80211ChanFlag2Ghz = 0x0008u;
inline constexpr uint32_t kApple80211ChanFlag5Ghz = 0x0010u;
inline constexpr uint32_t kApple80211ChanFlagActive = 0x0080u;
inline constexpr uint32_t kApple80211ChanFlag80Mhz = 0x0400u;
inline constexpr uint32_t kApple80211ChanFlag160Mhz = 0x0800u;
inline constexpr uint32_t kApple80211ChanFlag6Ghz = 0x2000u;

inline uint32_t linkApplePhyMode(LinkPhyMode phyMode, uint32_t freqMhz)
{
  switch (phyMode) {
  case LinkPhyMode::Mode11a: return kApple80211Mode11a;
  case LinkPhyMode::Mode11b: return kApple80211Mode11b;
  case LinkPhyMode::Mode11g: return kApple80211Mode11g;
  case LinkPhyMode::Mode11n: return kApple80211Mode11n;
  case LinkPhyMode::Mode11ac: return kApple80211Mode11ac;
  case LinkPhyMode::Mode11ax: return kApple80211Mode11ax;
  case LinkPhyMode::Mode11be: return kApple80211Mode11be;
  default: return freqMhz >= 4900u ? kApple80211Mode11a : kApple80211Mode11g;
  }
}

inline uint32_t linkChannelNumber(uint32_t mhz)
{
  if (mhz >= 5955u && mhz <= 7115u && ((mhz - 5950u) % 5u) == 0u) return (mhz - 5950u) / 5u;
  if (mhz == 5935u) return 2u;
  if (mhz >= 4900u && mhz < 5925u && ((mhz - 5000u) % 5u) == 0u) return (mhz - 5000u) / 5u;
  if (mhz == 2484u) return 14u;
  if (mhz >= 2412u && mhz <= 2472u && ((mhz - 2407u) % 5u) == 0u) return (mhz - 2407u) / 5u;
  return 0u;
}

inline uint32_t linkChannelFlags(uint32_t mhz, LinkBandwidth bw)
{
  const uint32_t band = mhz >= 5925u ? kApple80211ChanFlag6Ghz
                      : mhz >= 4900u ? kApple80211ChanFlag5Ghz
                                     : kApple80211ChanFlag2Ghz;
  uint32_t width = kApple80211ChanFlag20Mhz;
  switch (bw) {
  case LinkBandwidth::Bw40: width = kApple80211ChanFlag40Mhz; break;
  case LinkBandwidth::Bw80: width = kApple80211ChanFlag80Mhz; break;
  case LinkBandwidth::Bw160:
  case LinkBandwidth::Bw320: width = kApple80211ChanFlag160Mhz; break;
  default: width = kApple80211ChanFlag20Mhz; break;
  }
  return band | width;
}

// Standard 2.4 GHz (ch 1-13) and 5 GHz UNII-1/2A/2C/3 supported channel list.
inline size_t linkSupportedFrequencies(const uint16_t **out)
{
  static constexpr uint16_t kFreqs[] = {
      // 2.4 GHz: ch 1-13
      2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
      // 5 GHz UNII-1: ch 36-48
      5180, 5200, 5220, 5240,
      // 5 GHz UNII-2A: ch 52-64
      5260, 5280, 5300, 5320,
      // 5 GHz UNII-2C: ch 100-144
      5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700, 5720,
      // 5 GHz UNII-3: ch 149-165
      5745, 5765, 5785, 5805, 5825,
  };
  if (out) *out = kFreqs;
  return sizeof(kFreqs) / sizeof(kFreqs[0]);
}

// Diagnostic drop/retry reason taxonomy inspired by Ath12kWifi nw_drop_reasons.c.
// Values are safe to emit in redacted kernel logs (counters only, never peer data).
enum class WifiDropReason : uint8_t {
  NoBuffer = 0,
  InvalidHeader = 1,
  DecryptFailed = 2,
  MicFailed = 3,
  Duplicate = 4,
  BaOutOfOrder = 5,
  RateLimited = 6,
  BtCoexDeferred = 7,
  AuthTimeout = 8,
  AssocTimeout = 9,
  SaeWrongKey = 10,
  ScanStale = 11,
  Count = 12,
};

inline const char *wifiDropReasonName(WifiDropReason reason)
{
  switch (reason) {
  case WifiDropReason::NoBuffer: return "no_buffer";
  case WifiDropReason::InvalidHeader: return "invalid_header";
  case WifiDropReason::DecryptFailed: return "decrypt_failed";
  case WifiDropReason::MicFailed: return "mic_failed";
  case WifiDropReason::Duplicate: return "duplicate";
  case WifiDropReason::BaOutOfOrder: return "ba_out_of_order";
  case WifiDropReason::RateLimited: return "rate_limited";
  case WifiDropReason::BtCoexDeferred: return "bt_coex_deferred";
  case WifiDropReason::AuthTimeout: return "auth_timeout";
  case WifiDropReason::AssocTimeout: return "assoc_timeout";
  case WifiDropReason::SaeWrongKey: return "sae_wrong_key";
  case WifiDropReason::ScanStale: return "scan_stale";
  default: return "unknown";
  }
}

struct WifiDropCounters {
  uint64_t counts[static_cast<size_t>(WifiDropReason::Count)] = {};

  void record(WifiDropReason reason, uint64_t n = 1)
  {
    const size_t idx = static_cast<size_t>(reason);
    if (idx < static_cast<size_t>(WifiDropReason::Count)) counts[idx] += n;
  }

  uint64_t get(WifiDropReason reason) const
  {
    const size_t idx = static_cast<size_t>(reason);
    return idx < static_cast<size_t>(WifiDropReason::Count) ? counts[idx] : 0u;
  }

  uint64_t total() const
  {
    uint64_t sum = 0;
    for (size_t i = 0; i < static_cast<size_t>(WifiDropReason::Count); ++i) sum += counts[i];
    return sum;
  }

  void reset()
  {
    for (size_t i = 0; i < static_cast<size_t>(WifiDropReason::Count); ++i) counts[i] = 0;
  }
};

}  // namespace pianowifi
