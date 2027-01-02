// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable C++17 AWDL control-plane state, capability/channel IE builders,
// peer cache, sync-template storage, and Ethernet <-> AWDL payload helpers
// for PianoAirLink. Zero IOKit dependencies; host-testable under ASan+UBSan.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(KERNEL)
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

#include "PianoWifiRadio.h"

// Binary-verified macOS 27.3 (26C5035r) IO80211Controller reply structs.
struct apple80211_version_data {
  uint32_t version;
  uint16_t string_len;
  char string[384];
};
static_assert(offsetof(apple80211_version_data, string) == 6, "26C5035r version string offset");
static_assert(sizeof(apple80211_version_data) == 392, "26C5035r version struct size");

struct apple80211_capability_data {
  uint32_t version;
  uint8_t capabilities[23];
};
static_assert(offsetof(apple80211_capability_data, capabilities) == 4, "26C5035r capabilities offset");
static_assert(sizeof(apple80211_capability_data) == 0x1c, "26C5035r capability struct size");

struct apple80211_power_data {
  uint32_t version;
  uint32_t num_radios;
  uint32_t power_state[4];
};
static_assert(sizeof(apple80211_power_data) == 24, "26C5035r power struct size");

struct apple80211_country_code_data {
  uint32_t version;
  uint8_t cc[3];
};
static_assert(offsetof(apple80211_country_code_data, cc) == 4, "26C5035r country offset");
static_assert(sizeof(apple80211_country_code_data) == 8, "26C5035r country struct size");

namespace piano_airlink {

// Verified 26C5035r constants and protocol limits.
constexpr uint8_t kDefaultAwdlBssid[6] = {0x00u, 0x25u, 0x00u, 0xffu, 0x94u, 0x73u};
constexpr uint32_t kDefaultMaxPeerCache = 8u;     // IO80211P2PDataPathManager expects 1..8
constexpr uint32_t kMaxSyncTemplateBytes = PIANO_WIFI_AWDL_MAX_TEMPLATE;  // 2048 B
constexpr size_t kChanSeqBytes = 0x190u;          // apple80211_awdl_sync_channel_sequence (400 B)
constexpr uint32_t kDefaultPsfIntervalMs = PIANO_WIFI_AWDL_PSF_INTERVAL_TU * 1024u / 1000u;   // 1 TU = 1024 us
constexpr uint32_t kAwdlRole = 6u;                // APPLE80211_VIF_AWDL
constexpr uint32_t kSubfamilyWifi = 3u;           // IFNET_SUBFAMILY_WIFI
constexpr uint32_t kMediaWifiAuto = 0x80u;        // IFM_IEEE80211 | IFM_AUTO
constexpr uint32_t kEthHdrBytes = 14u;
constexpr uint32_t kMaxPayloadBytes = 1500u;      // Forced awdl0 MTU 1500
constexpr uint32_t kMaxEthFrameBytes = kEthHdrBytes + kMaxPayloadBytes;  // 1514 B
constexpr uint32_t kSkywalkFrameMax = 1600u;
constexpr uint32_t kDot11MgmtHdrBytes = 24u;
constexpr uint32_t kAwdlFixedActionBytes = 16u;   // 0x7f + OUI(3) + 0x08 + 0x10 + subtype + rsv + phyTx(4) + tgtTx(4)
constexpr uint32_t kMinAwdlActionBytes = kDot11MgmtHdrBytes + kAwdlFixedActionBytes;  // 40 B
constexpr uint32_t kAwdlSyncParamsTlvBytes = 58u;  // 3 B TLV hdr + 39 B sync/chan hdr + 16 B simple channels
constexpr uint32_t kAwdlElectionV1TlvBytes = 24u;  // 3 B TLV hdr + 21 B election params v1
constexpr uint32_t kAwdlActionCoreBytes =
    kMinAwdlActionBytes + kAwdlSyncParamsTlvBytes + kAwdlElectionV1TlvBytes;  // 122 B
constexpr uint8_t kAwdlSubtypePsf = 0x00u;
constexpr uint8_t kAwdlSubtypeMif = 0x03u;
constexpr uint8_t kBroadcastMac[6] = {0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu};
constexpr size_t kElectionParamsWireBytes = 0x38u;  // 56 B apple80211_awdl_election_params
constexpr size_t kOobRequestWireBytes = 0x38u;      // 56 B apple80211_awdl_oob_request
constexpr uint32_t kActFrmHdrBytes = 0x48u;       // 72 B apple80211_act_frm_hdr
constexpr uint32_t kMaxActionBodyBytes = 2048u;   // Covers AirDrop/Continuity MIF frames (~1.5 KiB)
constexpr uint32_t kBpfTapTypeAction = 12u;       // IO80211VirtualInterface::bpfTapInput action tap

// Capability bit indices (APPLE80211_CAP_*).
constexpr unsigned kCapAes = 2u;                  // capabilities[0] bit 2 (checked by AWDLPeerManager::configure)
constexpr unsigned kCapAesCcm = 3u;
constexpr unsigned kCapWpa2 = 14u;
constexpr unsigned kCapDualBand = 29u;            // capabilities[3] bit 5
constexpr unsigned kCapAwdl = 32u;                // capabilities[4] bit 0
constexpr unsigned kCapScanDoneEvent = 46u;       // capabilities[5] bit 6
constexpr unsigned kCapPeerCountryCode = 47u;     // capabilities[5] bit 7 (peer CC learning)

// 26C5035r apple80211_channels_info (IOC 207) SoA offsets (0x2720 B).
constexpr size_t kChannelsInfoBytes = 0x2720u;
constexpr size_t kChannelsInfoMax = 400u;
constexpr size_t kChanOffVersion = 0x0000u;
constexpr size_t kChanOffCount = 0x000cu;
constexpr size_t kChanOffSpec = 0x000eu;          // uint16_t[400]
constexpr size_t kChanOffNum = 0x032eu;           // uint8_t[400], stride 1
constexpr size_t kChanOffIndoor = 0x04beu;        // uint8_t[400]
constexpr size_t kChanOffRadarDfs = 0x064eu;      // uint8_t[400]
constexpr size_t kChanOffPassive = 0x07deu;       // uint8_t[400]
constexpr size_t kChanOffSupport40 = 0x096eu;     // uint8_t[400]
constexpr size_t kChanOffSupport80 = 0x0afeu;     // uint8_t[400]
constexpr size_t kChanOffPerChan = 0x0c90u;       // uint32_t[400]
constexpr size_t kChanOffBitmap = 0x12d0u;        // uint32_t[400] (bit 0x100 = CLM restricted)
constexpr size_t kChanOffSupport160 = 0x1910u;    // uint8_t[400]
constexpr size_t kChanOffIs6GHz = 0x1aa0u;        // uint8_t[400]

static_assert(kChanOffSpec + kChannelsInfoMax * 2u == kChanOffNum, "chanSpec/chanNum boundary");
static_assert(kChanOffNum + kChannelsInfoMax == kChanOffIndoor, "chanNum/indoor boundary");
static_assert(kChanOffIndoor + kChannelsInfoMax == kChanOffRadarDfs, "indoor/dfs boundary");
static_assert(kChanOffRadarDfs + kChannelsInfoMax == kChanOffPassive, "dfs/passive boundary");
static_assert(kChanOffPassive + kChannelsInfoMax == kChanOffSupport40, "passive/40MHz boundary");
static_assert(kChanOffSupport40 + kChannelsInfoMax == kChanOffSupport80, "40MHz/80MHz boundary");
static_assert(kChanOffIs6GHz + kChannelsInfoMax <= kChannelsInfoBytes, "is6GHz within struct");

// 20 FCC non-DFS channels supported on WCN7850 (2.4 GHz 1..11 + 5 GHz UNII-1 36..48 & UNII-3 149..165).
constexpr uint8_t kActiveChannels[20] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
    36, 40, 44, 48, 149, 153, 157, 161, 165,
};
constexpr uint16_t kActiveChannelCount = sizeof(kActiveChannels);

// Verified 26C5035r AWDL control wire layouts (for host tests and offset verification).
struct AwdlSyncEnabledWire {
  uint32_t version;
  uint32_t reserved;
  uint32_t enabled;
};
static_assert(sizeof(AwdlSyncEnabledWire) == 12u, "IOC 117 layout");
static_assert(offsetof(AwdlSyncEnabledWire, enabled) == 0x08u, "IOC 117 enabled offset");

struct AwdlExtensionParamsWire {
  uint32_t version;
  uint32_t params[4];
};
static_assert(sizeof(AwdlExtensionParamsWire) == 20u, "IOC 118 layout");

struct AwdlElectionIdWire {
  uint32_t version;
  uint32_t election_id;
};
static_assert(sizeof(AwdlElectionIdWire) == 8u, "IOC 122 layout");

struct AwdlBssidWire {
  uint32_t version;
  uint8_t bssid[6];
  uint8_t bssid_old[6];
};
static_assert(sizeof(AwdlBssidWire) == 16u, "IOC 125 layout");
static_assert(offsetof(AwdlBssidWire, bssid) == 0x04u, "IOC 125 bssid offset");
static_assert(offsetof(AwdlBssidWire, bssid_old) == 0x0au, "IOC 125 bssid_old offset");

struct AwdlElectionMetricWire {
  uint32_t version;
  uint32_t metric;
  uint8_t set_flag;
  uint8_t _pad[3];
};
static_assert(sizeof(AwdlElectionMetricWire) == 12u, "IOC 126 layout");
static_assert(offsetof(AwdlElectionMetricWire, set_flag) == 0x08u, "IOC 126 flag offset");

struct AwdlPeerCacheMaxWire {
  uint32_t version;
  uint32_t max_peers;
};
static_assert(sizeof(AwdlPeerCacheMaxWire) == 8u, "IOC 130 layout");

struct AwdlChannelU32Wire {
  uint32_t version;
  uint32_t channel;
};
static_assert(sizeof(AwdlChannelU32Wire) == 8u, "IOC 132/205 layout");

struct AwdlSyncStateWire {
  uint32_t version;
  uint32_t state;
  uint8_t bssid[6];
  uint8_t _pad[2];
  uint32_t flags;
};
static_assert(sizeof(AwdlSyncStateWire) == 20u, "IOC 134 layout");
static_assert(offsetof(AwdlSyncStateWire, bssid) == 0x08u, "IOC 134 bssid offset");
static_assert(offsetof(AwdlSyncStateWire, flags) == 0x10u, "IOC 134 flags offset");

struct AwdlRssiThresholdsWire {
  uint32_t version;
  uint8_t thresholds[16];
};
static_assert(sizeof(AwdlRssiThresholdsWire) == 20u, "IOC 135 layout");

struct AwdlPresenceModeWire {
  uint32_t version;
  uint32_t mode;
};
static_assert(sizeof(AwdlPresenceModeWire) == 8u, "IOC 136 layout");

struct AwdlSyncFrameTemplateWire {
  uint32_t version;
  uint32_t length;
  const uint8_t *payload;
};
static_assert(offsetof(AwdlSyncFrameTemplateWire, length) == 0x04u, "IOC 151 length offset");
static_assert(offsetof(AwdlSyncFrameTemplateWire, payload) == 0x08u, "IOC 151 payload offset");

// IOC 149: apple80211_awdl_oob_request (56 B, verified against 26C5035r sendUnicastMI).
struct AwdlOobRequestWire {
  uint32_t version;
  uint8_t dst_mac[6];
  uint8_t _pad0[30];
  uint16_t payload_len;
  uint8_t _pad1[6];
  const uint8_t *payload;
};
static_assert(sizeof(AwdlOobRequestWire) == kOobRequestWireBytes, "IOC 149 size");
static_assert(offsetof(AwdlOobRequestWire, dst_mac) == 0x04u, "IOC 149 dst_mac offset");
static_assert(offsetof(AwdlOobRequestWire, payload_len) == 0x28u, "IOC 149 payload_len offset");
static_assert(offsetof(AwdlOobRequestWire, payload) == 0x30u, "IOC 149 payload offset");

// IOC 155: apple80211_awdl_election_params (56 B, verified against 26C5035r initFWElectionParams).
struct AwdlElectionParamsWire {
  uint32_t version;
  uint32_t _rsv0;
  uint32_t valid;
  uint32_t _rsv1;
  uint8_t flags;
  uint8_t _pad0;
  uint16_t election_id;
  uint8_t distance;
  uint8_t _pad1;
  uint8_t top_master[6];
  uint32_t top_metric;
  uint32_t self_metric;
  uint8_t _tail[20];
};
static_assert(sizeof(AwdlElectionParamsWire) == kElectionParamsWireBytes, "IOC 155 size");
static_assert(offsetof(AwdlElectionParamsWire, flags) == 0x10u, "IOC 155 flags offset");
static_assert(offsetof(AwdlElectionParamsWire, election_id) == 0x12u, "IOC 155 election_id offset");
static_assert(offsetof(AwdlElectionParamsWire, distance) == 0x14u, "IOC 155 distance offset");
static_assert(offsetof(AwdlElectionParamsWire, top_master) == 0x16u, "IOC 155 top_master offset");
static_assert(offsetof(AwdlElectionParamsWire, top_metric) == 0x1cu, "IOC 155 top_metric offset");
static_assert(offsetof(AwdlElectionParamsWire, self_metric) == 0x20u, "IOC 155 self_metric offset");

struct AwdlAfTxModeWire {
  uint32_t version;
  uint32_t mode;
};
static_assert(sizeof(AwdlAfTxModeWire) == 8u, "IOC 208 layout");

struct AwdlMinRateWire {
  uint32_t version;
  uint8_t min_rate;
  uint8_t _pad[3];
};
static_assert(sizeof(AwdlMinRateWire) == 8u, "IOC 213 layout");

struct AwdlEncryptWire {
  uint32_t version;
  uint32_t type;
};
static_assert(sizeof(AwdlEncryptWire) == 8u, "IOC 220 layout");

struct AwdlCapWire {
  uint16_t version;
  uint16_t length;
  uint8_t awdl_cap;
  uint8_t _pad[3];
};
static_assert(sizeof(AwdlCapWire) == 8u, "IOC 341 layout");

// Safe unaligned load/store helpers (strict-aliasing & UBSan clean).
inline void loadU32(const void *p, size_t off, uint32_t &out)
{
  memcpy(&out, static_cast<const uint8_t *>(p) + off, sizeof(out));
}

inline void loadU16(const void *p, size_t off, uint16_t &out)
{
  memcpy(&out, static_cast<const uint8_t *>(p) + off, sizeof(out));
}

inline void storeU32(void *p, size_t off, uint32_t val)
{
  memcpy(static_cast<uint8_t *>(p) + off, &val, sizeof(val));
}

inline void storeU16(void *p, size_t off, uint16_t val)
{
  memcpy(static_cast<uint8_t *>(p) + off, &val, sizeof(val));
}

inline bool isNonZeroMac(const uint8_t mac[6])
{
  if (!mac) return false;
  uint8_t acc = 0;
  for (size_t i = 0; i < 6u; ++i) acc |= mac[i];
  return acc != 0u;
}

inline bool isValidUnicastMac(const uint8_t mac[6])
{
  return isNonZeroMac(mac) && ((mac[0] & 0x01u) == 0u);
}

inline uint16_t encodeChanSpec(uint8_t ch)
{
  // Broadcom/Apple chanspec: 2.4 GHz 20 MHz = 0x1000 | ch; 5 GHz 20 MHz = 0xd000 | ch.
  return static_cast<uint16_t>((ch <= 14u ? 0x1000u : 0xd000u) | ch);
}

inline bool supportsWide5GHz(uint32_t ch)
{
  // UNII-1 (36-48) and UNII-3 80 MHz block (149-161); ch 165 is 20 MHz only.
  return (ch >= 36u && ch <= 48u) || (ch >= 149u && ch <= 161u);
}

inline uint32_t channelToFreqMhz(uint32_t ch)
{
  if (ch >= 1u && ch <= 13u) return 2407u + ch * 5u;
  if (ch == 14u) return 2484u;
  if (ch >= 36u && ch <= 165u) return 5000u + ch * 5u;
  return 0u;
}

// Allowed Apple80211 commands on PianoAirLinkController (isCommandProhibited returns !isCommandAllowed).
inline bool isCommandAllowed(int cmd)
{
  if (cmd >= 116 && cmd <= 168) return true;
  switch (cmd) {
    case 1: case 4: case 5: case 7: case 8: case 9: case 12: case 13: case 14: case 15: case 16: case 19:
    case 27: case 28: case 43: case 44: case 51:
    case 94: case 96:
    case 205: case 207: case 208: case 213: case 214:
    case 219: case 220: case 225: case 226: case 229:
    case 237: case 246: case 247: case 254: case 262: case 263: case 293:
    case 338: case 341: case 342: case 344: case 359: case 379:
    case 411: case 414: case 418: case 432: case 458:
    case 467: case 503: case 534: case 570: case 607:
      return true;
    default:
      return false;
  }
}

// Controller IOC 43/44: apple80211_version_data (392 B).
inline bool fillVersionData(apple80211_version_data *out, const char *text)
{
  if (!out || !text || !*text) return false;
  size_t len = 0;
  while (len < sizeof(out->string) && text[len] != '\0') ++len;
  if (len == sizeof(out->string)) return false;
  memset(out, 0, sizeof(*out));
  out->version = 1u;
  out->string_len = static_cast<uint16_t>(len);
  memcpy(out->string, text, len + 1u);
  return true;
}

// Controller IOC 12: apple80211_capability_data (0x1c B).
inline bool fillCardCapabilities(apple80211_capability_data *out, bool radioReady)
{
  if (!out || !radioReady) return false;
  memset(out, 0, sizeof(*out));
  out->version = 1u;
  constexpr unsigned kBits[] = {
      kCapAes, kCapAesCcm, kCapWpa2, kCapDualBand, kCapAwdl, kCapScanDoneEvent, kCapPeerCountryCode,
  };
  for (unsigned bit : kBits) {
    out->capabilities[bit / 8u] |= static_cast<uint8_t>(1u << (bit % 8u));
  }
  return true;
}

// Controller IOC 51: apple80211_country_code_data (8 B).
inline bool fillCountryCode(apple80211_country_code_data *out, const char cc[4])
{
  if (!out) return false;
  char c0 = 'U';
  char c1 = 'S';
  if (cc && cc[0] >= 'A' && cc[0] <= 'Z' && cc[1] >= 'A' && cc[1] <= 'Z') {
    c0 = cc[0];
    c1 = cc[1];
  }
  memset(out, 0, sizeof(*out));
  out->version = 1u;
  out->cc[0] = static_cast<uint8_t>(c0);
  out->cc[1] = static_cast<uint8_t>(c1);
  return true;
}

// IOC 154: apple80211_ht_capability (32 B): version(4) + 28 B HT Capabilities IE (ID 0x2d, len 0x1a).
inline bool fillHtCapability(void *out, size_t cap, bool radioReady)
{
  if (!out || cap < 32u || !radioReady) return false;
  uint8_t buf[32]{};
  storeU32(buf, 0x00u, 1u);
  buf[0x04u] = 0x2du;  // HT Capabilities Element ID
  buf[0x05u] = 0x1au;  // Length = 26
  // HT Cap Info (LE16 = 0x01ef): LDPC | 40MHz | SMPS disabled | SGI20 | SGI40 | TxSTBC | RxSTBC 1ss
  buf[0x06u] = 0xefu;
  buf[0x07u] = 0x01u;
  // A-MPDU Params: Max 64K (3) | Min MPDU spacing 4us (5<<2) = 0x17
  buf[0x08u] = 0x17u;
  // Supported MCS Set: 2x2 MIMO MCS 0..15
  buf[0x09u] = 0xffu;
  buf[0x0au] = 0xffu;
  memcpy(out, buf, sizeof(buf));
  return true;
}

// IOC 214: apple80211_vht_capability (18 B): version(4) + 14 B VHT Capabilities IE (ID 0xbf, len 0x0c).
inline bool fillVhtCapability(void *out, size_t cap, bool radioReady)
{
  if (!out || cap < 18u || !radioReady) return false;
  uint8_t buf[18]{};
  storeU32(buf, 0x00u, 1u);
  buf[0x04u] = 0xbfu;  // VHT Capabilities Element ID
  buf[0x05u] = 0x0cu;  // Length = 12
  // VHT Cap Info (LE32 = 0x038071b2): Max MPDU 11454 | RX LDPC | SGI80 | TxSTBC | RxSTBC 1ss | SU BFee
  storeU32(buf, 0x06u, 0x038071b2u);
  // Supported VHT-MCS Map: SS1/SS2 MCS 0..9 (0xfffa)
  storeU16(buf, 0x0au, 0xfffau);
  storeU16(buf, 0x0eu, 0xfffau);
  memcpy(out, buf, sizeof(buf));
  return true;
}

// IOC 458: apple80211_sib_coex_status (8 B): sibCoexActive=0, sibCoexTimeToTST=0.
inline bool fillSibCoexStatus(void *out, size_t cap)
{
  if (!out || cap < 8u) return false;
  memset(out, 0, 8u);
  return true;
}

// IOC 207 / 379: apple80211_channels_info (0x2720 B SoA), stride-1 chanNum at +0x32e.
inline bool fillChannelsInfo(uint8_t *out, size_t cap)
{
  if (!out || cap < kChannelsInfoBytes) return false;
  memset(out, 0, kChannelsInfoBytes);
  storeU32(out, kChanOffVersion, 1u);
  storeU16(out, kChanOffCount, kActiveChannelCount);
  for (size_t i = 0; i < kActiveChannelCount; ++i) {
    const uint8_t ch = kActiveChannels[i];
    storeU16(out, kChanOffSpec + i * sizeof(uint16_t), encodeChanSpec(ch));
    out[kChanOffNum + i] = ch;
    uint32_t chanFlags = (ch <= 14u ? 0x008u : 0x010u) | 0x080u | 0x002u;
    if (supportsWide5GHz(ch)) {
      out[kChanOffSupport40 + i] = 1u;
      out[kChanOffSupport80 + i] = 1u;
      chanFlags |= 0x004u | 0x400u;
    }
    storeU32(out, kChanOffBitmap + i * sizeof(uint32_t), chanFlags);
  }
  return true;
}

// Apple80211 channel flags (26C5035r ChanSpecConvToApple80211Channel).
constexpr uint32_t kAppleChanFlag20MHz = 0x002u;
constexpr uint32_t kAppleChanFlag40MHz = 0x004u;
constexpr uint32_t kAppleChanFlag2GHz = 0x008u;
constexpr uint32_t kAppleChanFlag5GHz = 0x010u;
constexpr uint32_t kAppleChanFlagActive = 0x080u;
constexpr uint32_t kAppleChanFlagExtAbv = 0x200u;
constexpr uint32_t kAppleChanFlag80MHz = 0x400u;
constexpr uint32_t kAppleChanFlag160MHz = 0x800u;

inline uint32_t encodeAppleChannelFlags(uint8_t ch, uint8_t bwMhz, bool ht40Above)
{
  uint32_t flags = (ch <= 14u ? kAppleChanFlag2GHz : kAppleChanFlag5GHz) | kAppleChanFlagActive;
  if (bwMhz >= 160u && ch > 14u) {
    flags |= kAppleChanFlag160MHz;
  } else if (bwMhz >= 80u && supportsWide5GHz(ch)) {
    flags |= kAppleChanFlag80MHz;
  } else if (bwMhz >= 40u) {
    flags |= kAppleChanFlag40MHz | (ht40Above ? kAppleChanFlagExtAbv : 0u);
  } else {
    flags |= kAppleChanFlag20MHz;
  }
  return flags;
}

// IOC 4: apple80211_channel_data (16 B: version(4) + {version(4), channel(4), flags(4)}).
inline bool fillInfraChannelData(void *out, size_t cap, const piano_wifi_sta_state &sta)
{
  if (!out || cap < 16u) return false;
  uint8_t buf[16]{};
  storeU32(buf, 0u, 1u);
  storeU32(buf, 4u, 1u);
  if (sta.associated && sta.channel != 0u) {
    storeU32(buf, 8u, sta.channel);
    storeU32(buf, 12u, encodeAppleChannelFlags(sta.channel, sta.bw_mhz ? sta.bw_mhz : 20u, sta.ht40_above != 0u));
  }
  memcpy(out, buf, sizeof(buf));
  return true;
}

// IOC 15: apple80211_opmode_data (8 B: version(4) + op_mode(4), 1 = STA).
inline bool fillOpModeData(void *out, size_t cap)
{
  if (!out || cap < 8u) return false;
  uint8_t buf[8]{};
  storeU32(buf, 0u, 1u);
  storeU32(buf, 4u, 1u);
  memcpy(out, buf, sizeof(buf));
  return true;
}

// IOC 27 / 254: apple80211_sup_channel_data (version(4) + count(4) + {version, ch, flags}[count]).
constexpr size_t kSupportedChannelsMinBytes = 8u + 12u * kActiveChannelCount;
inline bool fillSupportedChannels(uint8_t *out, size_t cap)
{
  if (!out || cap < kSupportedChannelsMinBytes) return false;
  memset(out, 0, kSupportedChannelsMinBytes);
  storeU32(out, 0u, 1u);
  storeU32(out, 4u, kActiveChannelCount);
  for (size_t i = 0; i < kActiveChannelCount; ++i) {
    const uint8_t ch = kActiveChannels[i];
    const size_t base = 8u + i * 12u;
    storeU32(out, base + 0u, 1u);
    storeU32(out, base + 4u, ch);
    storeU32(out, base + 8u, encodeAppleChannelFlags(ch, supportsWide5GHz(ch) ? 80u : 20u, false));
  }
  return true;
}

// Bounded LRU AWDL peer cache (max 8 entries matching IO80211P2PDataPathManager limit).
struct PeerCache {
  struct Entry {
    uint8_t mac[6]{};
    uint8_t active = 0;
    uint8_t _pad = 0;
    uint32_t lastUsed = 0;
  };

  Entry entries[kDefaultMaxPeerCache]{};
  uint32_t count = 0;
  uint32_t tick = 0;

  void clear()
  {
    for (uint32_t i = 0; i < kDefaultMaxPeerCache; ++i) entries[i] = Entry{};
    count = 0u;
    tick = 0u;
  }

  bool contains(const uint8_t mac[6]) const
  {
    if (!isValidUnicastMac(mac)) return false;
    for (uint32_t i = 0; i < kDefaultMaxPeerCache; ++i) {
      if (entries[i].active && memcmp(entries[i].mac, mac, 6u) == 0) return true;
    }
    return false;
  }

  // Returns true if mac is now cached (either already present or newly inserted, evicting the
  // least-recently-used entry when all 8 slots are occupied). Sets insertedOut = true on new insertion.
  bool add(const uint8_t mac[6], bool *insertedOut = nullptr)
  {
    if (insertedOut) *insertedOut = false;
    if (!isValidUnicastMac(mac)) return false;
    int32_t freeIdx = -1;
    uint32_t lruIdx = 0u;
    uint32_t lruTick = 0xffffffffu;
    for (uint32_t i = 0; i < kDefaultMaxPeerCache; ++i) {
      if (entries[i].active) {
        if (memcmp(entries[i].mac, mac, 6u) == 0) {
          entries[i].lastUsed = ++tick;
          return true;
        }
        if (entries[i].lastUsed <= lruTick) {
          lruTick = entries[i].lastUsed;
          lruIdx = i;
        }
      } else if (freeIdx < 0) {
        freeIdx = static_cast<int32_t>(i);
      }
    }
    const uint32_t slot = (freeIdx >= 0) ? static_cast<uint32_t>(freeIdx) : lruIdx;
    const bool wasActive = entries[slot].active != 0u;
    memcpy(entries[slot].mac, mac, 6u);
    entries[slot].active = 1u;
    entries[slot].lastUsed = ++tick;
    if (!wasActive) ++count;
    if (insertedOut) *insertedOut = true;
    return true;
  }

  bool remove(const uint8_t mac[6])
  {
    if (!isValidUnicastMac(mac)) return false;
    for (uint32_t i = 0; i < kDefaultMaxPeerCache; ++i) {
      if (entries[i].active && memcmp(entries[i].mac, mac, 6u) == 0) {
        entries[i] = Entry{};
        if (count > 0u) --count;
        return true;
      }
    }
    return false;
  }
};

// Complete per-interface AWDL control state (heap-resident inside PianoAirLinkInterface).
struct State {
  uint8_t awdlBssid[6]{};
  uint8_t awdlBssidOld[6]{};
  uint8_t syncStateBssid[6]{};
  uint8_t bssidNz = 0;
  uint8_t minRate = 0;
  uint8_t electionMetricFlag = 0;
  uint8_t rssiThresholds[16]{};
  uint8_t extParams[16]{};

  uint32_t electionId = 0;
  uint32_t electionMetric = 0;
  uint8_t electionFlags = 0;
  uint8_t electionDistance = 0;
  uint8_t electionTopMaster[6]{};
  uint32_t electionTopMetric = 0;
  uint32_t electionSelfMetric = 0;
  bool electionParamsSet = false;
  uint32_t masterChannel = 0;
  uint32_t secondaryMasterChannel = 0;
  uint32_t syncState = 0;
  uint32_t syncStateFlags = 0;
  uint32_t syncEnabled = 0;
  uint32_t presenceMode = 0;
  uint32_t afTxMode = 0;
  uint32_t encryptionType = 0;

  // Retained copy of last valid IOC 151 sync frame template (PSF, subtype 0x00) for s2idle recovery.
  uint8_t syncTemplate[kMaxSyncTemplateBytes]{};
  uint32_t syncTemplateLen = 0;

  // Retained copy of last valid IOC 225 OOB auto request (MIF, subtype 0x03 with DNS-SD ServiceResponse TLVs).
  uint8_t mifDstMac[6]{0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu};
  uint8_t mifTemplate[kMaxSyncTemplateBytes]{};
  uint32_t mifTemplateLen = 0;

  // Retained copy of IOC 128 apple80211_awdl_sync_channel_sequence (0x190 = 400 B).
  uint8_t chanSeq[kChanSeqBytes]{};
  bool chanSeqSet = false;

  // Bounded peer cache (<= 8 peers).
  PeerCache peers{};

  // Sanitized counters.
  uint32_t bssidSet = 0;
  uint32_t eidGet = 0, eidSet = 0;
  uint32_t metricGet = 0, metricSet = 0;
  uint32_t pcMaxGet = 0, pcCtrlSet = 0;
  uint32_t mchGet = 0, mchSet = 0;
  uint32_t smchGet = 0, smchSet = 0;
  uint32_t sstateGet = 0, sstateSet = 0;
  uint32_t rssiGet = 0, rssiSet = 0;
  uint32_t presGet = 0, presSet = 0;
  uint32_t senGet = 0, senSet = 0;
  uint32_t extGet = 0, extSet = 0;
  uint32_t sparamsGet = 0, sparamsSet = 0;
  uint32_t cseqGet = 0, cseqSet = 0;
  uint32_t tplSet = 0, tplInvalid = 0;
  uint32_t eparamsGet = 0, eparamsSet = 0;
  uint32_t ptrSet = 0;
  uint32_t afTxGet = 0, afTxSet = 0;
  uint32_t minRateGet = 0, minRateSet = 0;
  uint32_t encGet = 0, encSet = 0;
  uint32_t capGet = 0;
  uint32_t coexSet = 0;
  uint32_t psfSet = 0;
  uint32_t oobReqSet = 0;
  uint32_t oobAutoSet = 0;
  uint32_t oobAutoInvalid = 0;
  uint32_t advSet = 0;
  uint32_t nullArgs = 0;
};

// IOC 125: apple80211_awdl_bssid (16 B)
inline bool handleSetBssid(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  const auto *b = static_cast<const uint8_t *>(arg);
  memcpy(s.awdlBssid, b + 0x04u, 6u);
  memcpy(s.awdlBssidOld, b + 0x0au, 6u);
  s.bssidNz = isNonZeroMac(s.awdlBssid) ? 1u : 0u;
  ++s.bssidSet;
  return true;
}

// IOC 122: apple80211_awdl_election_id (8 B)
inline bool handleSetElectionId(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x04u, s.electionId);
  ++s.eidSet;
  return true;
}

inline bool handleGetElectionId(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, s.electionId);
  ++s.eidGet;
  return true;
}

// IOC 126: apple80211_awdl_election_metric (12 B)
inline bool handleSetElectionMetric(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x04u, s.electionMetric);
  s.electionMetricFlag = static_cast<const uint8_t *>(arg)[0x08u];
  ++s.metricSet;
  return true;
}

inline bool handleGetElectionMetric(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, s.electionMetric);
  static_cast<uint8_t *>(arg)[0x08u] = s.electionMetricFlag;
  ++s.metricGet;
  return true;
}

// IOC 130: apple80211_peer_cache_maximum_size (8 B)
inline bool handleGetPeerCacheMaxSize(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, kDefaultMaxPeerCache);
  ++s.pcMaxGet;
  return true;
}

// IOC 132: apple80211_awdl_master_channel (8 B)
inline bool handleSetMasterChannel(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x04u, s.masterChannel);
  ++s.mchSet;
  return true;
}

inline bool handleGetMasterChannel(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, s.masterChannel);
  ++s.mchGet;
  return true;
}

// IOC 205: apple80211_awdl_secondary_master_channel (>= 8 B)
inline bool handleSetSecondaryMasterChannel(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x04u, s.secondaryMasterChannel);
  ++s.smchSet;
  return true;
}

inline bool handleGetSecondaryMasterChannel(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, s.secondaryMasterChannel);
  ++s.smchGet;
  return true;
}

// IOC 134: apple80211_awdl_sync_state (20 B)
inline bool handleSetSyncState(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x04u, s.syncState);
  memcpy(s.syncStateBssid, static_cast<const uint8_t *>(arg) + 0x08u, 6u);
  loadU32(arg, 0x10u, s.syncStateFlags);
  ++s.sstateSet;
  return true;
}

inline bool handleGetSyncState(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, s.syncState);
  memcpy(static_cast<uint8_t *>(arg) + 0x08u, s.syncStateBssid, 6u);
  storeU32(arg, 0x10u, s.syncStateFlags);
  ++s.sstateGet;
  return true;
}

// IOC 135: apple80211_awdl_election_rssi_thresholds (20 B)
inline bool handleSetElectionRssiThresholds(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  memcpy(s.rssiThresholds, static_cast<const uint8_t *>(arg) + 0x04u, sizeof(s.rssiThresholds));
  ++s.rssiSet;
  return true;
}

inline bool handleGetElectionRssiThresholds(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  memcpy(static_cast<uint8_t *>(arg) + 0x04u, s.rssiThresholds, sizeof(s.rssiThresholds));
  ++s.rssiGet;
  return true;
}

// IOC 136: apple80211_awdl_presence_mode (8 B)
inline bool handleSetPresenceMode(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x04u, s.presenceMode);
  ++s.presSet;
  return true;
}

inline bool handleGetPresenceMode(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, s.presenceMode);
  ++s.presGet;
  return true;
}

// IOC 117: apple80211_awdl_sync_enabled (12 B)
inline bool handleSetSyncEnabled(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x08u, s.syncEnabled);
  ++s.senSet;
  return true;
}

inline bool handleGetSyncEnabled(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, 0u);
  storeU32(arg, 0x08u, s.syncEnabled);
  ++s.senGet;
  return true;
}

// IOC 118: apple80211_awdl_extension_state_machine_parameter (20 B)
inline bool handleSetExtensionParams(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  memcpy(s.extParams, static_cast<const uint8_t *>(arg) + 0x04u, sizeof(s.extParams));
  ++s.extSet;
  return true;
}

inline bool handleGetExtensionParams(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  memcpy(static_cast<uint8_t *>(arg) + 0x04u, s.extParams, sizeof(s.extParams));
  ++s.extGet;
  return true;
}

// IOC 213: apple80211_awdl_min_rate (8 B)
inline bool handleSetMinRate(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  s.minRate = static_cast<const uint8_t *>(arg)[0x04u];
  ++s.minRateSet;
  return true;
}

inline bool handleGetMinRate(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  static_cast<uint8_t *>(arg)[0x04u] = s.minRate;
  ++s.minRateGet;
  return true;
}

// IOC 341: apple80211_awdl_cap (8 B): version=1, length=8, awdl_cap=0 (no FW offload).
inline bool handleGetSecondaryPayloadCaps(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  memset(arg, 0, 8u);
  storeU16(arg, 0x00u, 1u);
  storeU16(arg, 0x02u, 8u);
  static_cast<uint8_t *>(arg)[0x04u] = 0u;
  ++s.capGet;
  return true;
}

// IOC 208: apple80211_awdl_af_tx_mode (>= 8 B)
inline bool handleSetAfTxMode(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x04u, s.afTxMode);
  ++s.afTxSet;
  return true;
}

inline bool handleGetAfTxMode(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, s.afTxMode);
  ++s.afTxGet;
  return true;
}

// IOC 220: apple80211_encrypt (>= 8 B)
inline bool handleSetEncryptionType(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  loadU32(arg, 0x04u, s.encryptionType);
  ++s.encSet;
  return true;
}

inline bool handleGetEncryptionType(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x04u, s.encryptionType);
  ++s.encGet;
  return true;
}

// IOC 151: apple80211_awdl_sync_frame_template (+0x00 version, +0x04 length, +0x08 const uint8_t *payload).
// Validates payload pointer and bounded length: full 802.11 AWDL Action frames up to kMaxSyncTemplateBytes,
// or raw TLV tails up to kMaxSyncTemplateBytes - kAwdlActionCoreBytes so buildAwdlActionFrame() never drops them.
inline bool handleSetSyncFrameTemplate(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  uint32_t len = 0;
  const uint8_t *ptr = nullptr;
  memcpy(&len, static_cast<const uint8_t *>(arg) + 0x04u, sizeof(len));
  memcpy(&ptr, static_cast<const uint8_t *>(arg) + 0x08u, sizeof(ptr));
#if defined(KERNEL)
  if (reinterpret_cast<uintptr_t>(ptr) < 0xffff000000000000ULL) {
    ++s.tplInvalid;
    return false;
  }
#endif
  if (!ptr || len == 0u || len > kMaxSyncTemplateBytes) {
    ++s.tplInvalid;
    return false;
  }
  const bool isFullFrame =
      len >= kMinAwdlActionBytes && (ptr[0] & 0xfcu) == 0xd0u && ptr[24] == 0x7fu &&
      ptr[25] == 0x00u && ptr[26] == 0x17u && ptr[27] == 0xf2u && ptr[28] == 0x08u;
  const uint32_t maxLen = isFullFrame ? kMaxSyncTemplateBytes : (kMaxSyncTemplateBytes - kAwdlActionCoreBytes);
  if (len > maxLen) {
    ++s.tplInvalid;
    return false;
  }
  memcpy(s.syncTemplate, ptr, len);
  s.syncTemplateLen = len;
  ++s.tplSet;
  return true;
}

// IOC 128: apple80211_awdl_sync_channel_sequence (0x190 = 400 B).
inline bool handleSetChanSeq(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  memcpy(s.chanSeq, arg, kChanSeqBytes);
  s.chanSeqSet = true;
  ++s.cseqSet;
  return true;
}

inline bool handleGetChanSeq(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  if (s.chanSeqSet) {
    memcpy(arg, s.chanSeq, kChanSeqBytes);
  } else {
    memset(arg, 0, kChanSeqBytes);
  }
  storeU32(arg, 0x00u, 1u);
  ++s.cseqGet;
  return true;
}

// IOC 155: apple80211_awdl_election_params (0x38 B, verified against 26C5035r initFWElectionParams).
inline bool handleSetElectionParams(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  const auto *b = static_cast<const uint8_t *>(arg);
  s.electionFlags = b[0x10u];
  uint16_t eid = 0u;
  loadU16(arg, 0x12u, eid);
  s.electionId = eid;
  s.electionDistance = b[0x14u];
  memcpy(s.electionTopMaster, b + 0x16u, 6u);
  loadU32(arg, 0x1cu, s.electionTopMetric);
  loadU32(arg, 0x20u, s.electionSelfMetric);
  s.electionParamsSet = true;
  ++s.eparamsSet;
  return true;
}

inline bool handleGetElectionParams(State &s, void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  memset(arg, 0, kElectionParamsWireBytes);
  storeU32(arg, 0x00u, 1u);
  storeU32(arg, 0x08u, 1u);
  auto *b = static_cast<uint8_t *>(arg);
  b[0x10u] = s.electionFlags;
  storeU16(arg, 0x12u, static_cast<uint16_t>(s.electionId & 0xffffu));
  b[0x14u] = s.electionDistance;
  memcpy(b + 0x16u, s.electionTopMaster, 6u);
  storeU32(arg, 0x1cu, s.electionTopMetric);
  storeU32(arg, 0x20u, s.electionSelfMetric);
  ++s.eparamsGet;
  return true;
}

// IOC 149: apple80211_awdl_oob_request (internal kernel call from IO80211AWDLPeerManager::sendUnicastMI):
//   +0x04 dstMac[6], +0x28 payloadLen(u16), +0x30 const uint8_t *payload.
inline bool handleSetOobRequest(State &s, const void *arg, uint8_t dstMacOut[6],
                                const uint8_t *&payloadOut, uint16_t &payloadLenOut)
{
  payloadOut = nullptr;
  payloadLenOut = 0u;
  if (!arg || !dstMacOut) { ++s.nullArgs; return false; }
  const auto *b = static_cast<const uint8_t *>(arg);
  memcpy(dstMacOut, b + 0x04u, 6u);
  uint16_t len = 0u;
  const uint8_t *ptr = nullptr;
  loadU16(arg, 0x28u, len);
  memcpy(&ptr, b + 0x30u, sizeof(ptr));
  ++s.oobReqSet;
  if (!isNonZeroMac(dstMacOut) || !ptr || len == 0u || len > PIANO_WIFI_AWDL_MAX_ACTION) return false;
#if defined(KERNEL)
  if (reinterpret_cast<uintptr_t>(ptr) < 0xffff000000000000ULL) return false;
#endif
  const bool isFullFrame = len >= kMinAwdlActionBytes && (ptr[0] & 0xfcu) == 0xd0u && ptr[24] == 0x7fu &&
                           ptr[25] == 0x00u && ptr[26] == 0x17u && ptr[27] == 0xf2u && ptr[28] == 0x08u;
  const uint32_t maxLen = isFullFrame ? PIANO_WIFI_AWDL_MAX_ACTION
                                      : (PIANO_WIFI_AWDL_MAX_ACTION - kAwdlActionCoreBytes);
  if (len > maxLen) return false;
  payloadOut = ptr;
  payloadLenOut = len;
  return true;
}

// Select the active operating channel for WCN7850's single-channel AWDL VDEV:
// 1. Parse apple80211_awdl_sync_channel_sequence (IOC 128, 26C5035r verified:
//    +0x05 length [1..32], +0x0c + i*12 + 4 low byte = 802.11 channel number)
//    and pick the most frequent valid 5 GHz channel (>= 36), else most frequent 2.4 GHz channel.
// 2. Otherwise prefer whichever of masterChannel / secondaryMasterChannel is 5 GHz (>= 36),
//    else masterChannel, else secondaryMasterChannel, else default 149.
inline bool isActiveChannel(uint32_t ch)
{
  for (uint8_t valid : kActiveChannels) {
    if (ch == valid) return true;
  }
  return false;
}

inline uint32_t selectOperatingChannel(const State &s)
{
  if (s.chanSeqSet) {
    const uint8_t len = s.chanSeq[0x05u];
    if (len >= 1u && len <= 32u) {
      uint8_t best5Ch = 0u, best5Cnt = 0u;
      uint8_t best2Ch = 0u, best2Cnt = 0u;
      uint8_t seenCh[32]{};
      uint8_t seenCnt[32]{};
      uint8_t uniq = 0u;
      for (uint8_t i = 0u; i < len; ++i) {
        uint32_t raw = 0u;
        loadU32(s.chanSeq, 0x0cu + static_cast<size_t>(i) * 12u + 4u, raw);
        const uint8_t ch = static_cast<uint8_t>(raw & 0xffu);
        if (!isActiveChannel(ch)) continue;
        uint8_t idx = uniq;
        for (uint8_t j = 0u; j < uniq; ++j) {
          if (seenCh[j] == ch) { idx = j; break; }
        }
        if (idx == uniq && uniq < 32u) {
          seenCh[uniq] = ch;
          seenCnt[uniq] = 0u;
          ++uniq;
        }
        if (idx < uniq) {
          ++seenCnt[idx];
          if (ch >= 36u) {
            if (seenCnt[idx] > best5Cnt) { best5Cnt = seenCnt[idx]; best5Ch = ch; }
          } else {
            if (seenCnt[idx] > best2Cnt) { best2Cnt = seenCnt[idx]; best2Ch = ch; }
          }
        }
      }
      if (best5Ch != 0u) return best5Ch;
      if (best2Ch != 0u) return best2Ch;
    }
  }
  if (s.masterChannel >= 36u && isActiveChannel(s.masterChannel)) return s.masterChannel;
  if (s.secondaryMasterChannel >= 36u && isActiveChannel(s.secondaryMasterChannel)) {
    return s.secondaryMasterChannel;
  }
  if (isActiveChannel(s.masterChannel)) return s.masterChannel;
  if (isActiveChannel(s.secondaryMasterChannel)) return s.secondaryMasterChannel;
  return 149u;
}

// Assemble a complete 802.11 Vendor AWDL Action frame (PSF subtype 0x00 or MIF subtype 0x03)
// wrapping the host-built TLV tail from IOC 151 (updateSyncFrameTemplate) or IOC 149 (sendUnicastMI)
// with the 24 B 802.11 header, 16 B AWDL fixed header, TLV 0x04 (SyncParams + 16-slot ChanSeq),
// and TLV 0x05 (ElectionParams v1). Returns total bytes written, or 0 on error.
inline uint32_t buildAwdlActionFrame(const State &s, const uint8_t selfMac[6], const uint8_t dstMac[6],
                                     uint8_t subtype, const uint8_t *tlvTail, uint32_t tlvTailLen,
                                     uint8_t *out, uint32_t outCap)
{
  if (!selfMac || !dstMac || !out || !isNonZeroMac(selfMac) || !isNonZeroMac(dstMac)) return 0u;
  if (tlvTailLen > 0u && !tlvTail) return 0u;

  // Pass through untouched if caller already supplied a complete 802.11 AWDL Action frame.
  if (tlvTailLen >= kMinAwdlActionBytes && (tlvTail[0] & 0xfcu) == 0xd0u && tlvTail[24] == 0x7fu &&
      tlvTail[25] == 0x00u && tlvTail[26] == 0x17u && tlvTail[27] == 0xf2u && tlvTail[28] == 0x08u) {
    if (tlvTailLen > outCap) return 0u;
    memcpy(out, tlvTail, tlvTailLen);
    return tlvTailLen;
  }

  const uint32_t total = kAwdlActionCoreBytes + tlvTailLen;
  if (total > outCap) return 0u;

  memset(out, 0, kAwdlActionCoreBytes);
  const uint8_t *bssid = s.bssidNz ? s.awdlBssid : kDefaultAwdlBssid;

  // 1. 24-byte 802.11 Management Action header (FC=0x00d0, Addr1=dst, Addr2=self, Addr3=AWDL BSSID).
  out[0] = 0xd0u;
  out[1] = 0x00u;
  memcpy(out + 4u, dstMac, 6u);
  memcpy(out + 10u, selfMac, 6u);
  memcpy(out + 16u, bssid, 6u);

  // 2. 16-byte AWDL Action fixed header (PhyTxTime & TargetTxTime stamped live by WifiAwdlBridge).
  uint8_t *ah = out + kDot11MgmtHdrBytes;
  ah[0] = 0x7fu;
  ah[1] = 0x00u;
  ah[2] = 0x17u;
  ah[3] = 0xf2u;
  ah[4] = 0x08u;
  ah[5] = 0x10u;  // AWDL v1.0
  ah[6] = subtype;
  ah[7] = 0x00u;

  // 3. 58-byte TLV 0x04 (Synchronization Parameters + 16-slot simple channel sequence).
  const uint8_t ch = static_cast<uint8_t>(selectOperatingChannel(s));
  const uint8_t *masterAddr = isNonZeroMac(s.syncStateBssid)
                                  ? s.syncStateBssid
                                  : (isNonZeroMac(s.electionTopMaster) ? s.electionTopMaster : selfMac);
  uint8_t *sp = out + kMinAwdlActionBytes;
  sp[0x00u] = 0x04u;
  storeU16(sp, 0x01u, static_cast<uint16_t>(kAwdlSyncParamsTlvBytes - 3u));
  sp[0x03u] = ch;                                // nextAwChannel
  sp[0x06u] = ch;                                // masterChannel
  sp[0x07u] = 0u;                                // guardTime
  storeU16(sp, 0x08u, 16u);                      // awPeriod (16 TU)
  storeU16(sp, 0x0au, PIANO_WIFI_AWDL_PSF_INTERVAL_TU);   // afPeriod
  storeU16(sp, 0x0cu, 0x1800u);                  // awdlFlags
  storeU16(sp, 0x0eu, 16u);                      // awExtLength (checked == 16 by IO80211AWDLPeer)
  storeU16(sp, 0x10u, 16u);                      // awComLength
  sp[0x14u] = 3u;                                // minExtCount
  sp[0x15u] = 3u;                                // maxExtCountMulticast
  sp[0x16u] = 3u;                                // maxExtCountUnicast
  sp[0x17u] = 3u;                                // maxExtCountAF
  memcpy(sp + 0x18u, masterAddr, 6u);            // masterAddress
  const uint8_t pm = static_cast<uint8_t>(s.presenceMode & 0xffu);
  sp[0x1eu] = pm ? pm : 4u;                      // presenceMode (wire byte must be non-zero; 4 = default)
  sp[0x24u] = 15u;                               // chanSeq.count (N - 1 = 16 slots)
  sp[0x25u] = 0u;                                // chanSeq.encoding = 0 (1-byte simple channel)
  sp[0x26u] = 0u;                                // chanSeq.duplicateCount
  sp[0x27u] = 3u;                                // chanSeq.stepCount (4 EAWs)
  storeU16(sp, 0x28u, 0xffffu);                  // chanSeq.fillChannel
  for (unsigned i = 0u; i < 16u; ++i) sp[0x2au + i] = ch;

  // 4. 24-byte TLV 0x05 (Election Parameters v1).
  uint8_t *ep = sp + kAwdlSyncParamsTlvBytes;
  const uint8_t *topMaster = isNonZeroMac(s.electionTopMaster) ? s.electionTopMaster : selfMac;
  const uint32_t selfMet = s.electionParamsSet ? s.electionSelfMetric : (s.electionMetric ? s.electionMetric : 60u);
  const uint32_t topMet = s.electionParamsSet ? s.electionTopMetric : selfMet;
  ep[0x00u] = 0x05u;
  storeU16(ep, 0x01u, static_cast<uint16_t>(kAwdlElectionV1TlvBytes - 3u));
  ep[0x03u] = s.electionFlags;
  storeU16(ep, 0x04u, static_cast<uint16_t>(s.electionId & 0xffffu));
  ep[0x06u] = s.electionDistance;
  memcpy(ep + 0x08u, topMaster, 6u);
  storeU32(ep, 0x0eu, topMet);
  storeU32(ep, 0x12u, selfMet);

  // 5. Append host TLV tail (ServiceParams, ElectionV2, DataPathState, HT/VHT, Version, SyncTree...).
  if (tlvTailLen > 0u) memcpy(out + kAwdlActionCoreBytes, tlvTail, tlvTailLen);
  return total;
}

// Opaque/variable structs: check non-null (and set version=1 on GET) to avoid overreading.
inline bool handleSetSyncParams(State &s, const void *arg) { if (!arg) { ++s.nullArgs; return false; } ++s.sparamsSet; return true; }
inline bool handleGetSyncParams(State &s, void *arg) { if (!arg) { ++s.nullArgs; return false; } storeU32(arg, 0x00u, 1u); ++s.sparamsGet; return true; }
inline bool handleSetPeerTrafficReg(State &s, const void *arg) { if (!arg) { ++s.nullArgs; return false; } ++s.ptrSet; return true; }
inline bool handleSetPeerCacheControl(State &s, const void *arg) { if (!arg) { ++s.nullArgs; return false; } ++s.pcCtrlSet; return true; }
inline bool handleSetP2pCoexProtection(State &s, const void *arg) { if (!arg) { ++s.nullArgs; return false; } ++s.coexSet; return true; }
inline bool handleSetPsfDwell(State &s, const void *arg) { if (!arg) { ++s.nullArgs; return false; } ++s.psfSet; return true; }
// IOC 225: apple80211_awdl_oob_request (periodic broadcast MIF from updatePrimaryPayloadMI):
//   +0x04 dstMac[6] (typically ff:ff:ff:ff:ff:ff), +0x28 payloadLen(u16), +0x30 const uint8_t *payload.
//   payloadLen == 0 clears the stored periodic MIF template.
inline bool handleSetOobAutoRequest(State &s, const void *arg)
{
  if (!arg) { ++s.nullArgs; return false; }
  const auto *b = static_cast<const uint8_t *>(arg);
  uint16_t len = 0u;
  const uint8_t *ptr = nullptr;
  loadU16(arg, 0x28u, len);
  memcpy(&ptr, b + 0x30u, sizeof(ptr));
  if (len == 0u) {
    s.mifTemplateLen = 0u;
    ++s.oobAutoSet;
    return true;
  }
  if (!ptr || len > PIANO_WIFI_AWDL_MAX_ACTION || len > kMaxSyncTemplateBytes) {
    ++s.oobAutoInvalid;
    return false;
  }
#if defined(KERNEL)
  if (reinterpret_cast<uintptr_t>(ptr) < 0xffff000000000000ULL) {
    ++s.oobAutoInvalid;
    return false;
  }
#endif
  const bool isFullFrame = len >= kMinAwdlActionBytes && (ptr[0] & 0xfcu) == 0xd0u && ptr[24] == 0x7fu &&
                           ptr[25] == 0x00u && ptr[26] == 0x17u && ptr[27] == 0xf2u && ptr[28] == 0x08u;
  const uint32_t maxLen = isFullFrame ? PIANO_WIFI_AWDL_MAX_ACTION
                                      : (PIANO_WIFI_AWDL_MAX_ACTION - kAwdlActionCoreBytes);
  if (len > maxLen) {
    ++s.oobAutoInvalid;
    return false;
  }
  if (isNonZeroMac(b + 0x04u)) {
    memcpy(s.mifDstMac, b + 0x04u, 6u);
  } else {
    memcpy(s.mifDstMac, kBroadcastMac, 6u);
  }
  memcpy(s.mifTemplate, ptr, len);
  s.mifTemplateLen = len;
  ++s.oobAutoSet;
  return true;
}
inline bool handleSetAwdlAdvertisers(State &s, const void *arg) { if (!arg) { ++s.nullArgs; return false; } ++s.advSet; return true; }

// Build PianoWifi AWDL radio configuration from current control state.
inline void buildRadioConfig(const State &s, const uint8_t selfMac[6], bool active, piano_wifi_awdl_config &cfg)
{
  memset(&cfg, 0, sizeof(cfg));
  cfg.enabled = (active && s.syncEnabled != 0u) ? 1u : 0u;
  const uint32_t opCh = selectOperatingChannel(s);
  cfg.master_channel = opCh;
  cfg.secondary_channel = (opCh == s.secondaryMasterChannel) ? s.masterChannel : s.secondaryMasterChannel;
  cfg.sync_enabled = s.syncEnabled ? 1u : 0u;
  cfg.presence_mode = s.presenceMode;
  if (selfMac) memcpy(cfg.self_mac, selfMac, 6u);
  if (s.bssidNz) {
    memcpy(cfg.bssid, s.awdlBssid, 6u);
  } else {
    memcpy(cfg.bssid, kDefaultAwdlBssid, 6u);
  }
  cfg.bw_mhz = supportsWide5GHz(opCh) ? 80u : 20u;
}

// Parse Skywalk TX Ethernet II frame [dstMac:6][srcMac:6][etherType_be16][payload].
inline bool parseEthernetTx(const uint8_t *eth, uint32_t ethLen, uint8_t dstMac[6],
                            uint16_t &etherTypeHost, const uint8_t *&payload, uint32_t &payloadLen)
{
  etherTypeHost = 0u;
  payload = nullptr;
  payloadLen = 0u;
  if (!eth || !dstMac || ethLen < kEthHdrBytes || ethLen > kMaxEthFrameBytes) return false;
  memcpy(dstMac, eth, 6u);
  etherTypeHost = static_cast<uint16_t>((static_cast<uint16_t>(eth[12]) << 8) | eth[13]);
  payload = eth + kEthHdrBytes;
  payloadLen = ethLen - kEthHdrBytes;
  return true;
}

// Populate 26C5035r 72-byte apple80211_act_frm_hdr for IO80211VirtualInterface::bpfTapInput(m, 12u, hdr, 0x48).
inline bool fillActFrmHdr(uint8_t out[kActFrmHdrBytes], const uint8_t *frame, uint32_t length,
                          uint32_t channel, int32_t rssiDbm, uint64_t fwTsUs, uint64_t hostTsUs)
{
  if (!out || !frame || length < kMinAwdlActionBytes) return false;
  // Management Action frame (type 0, subtype 0xd -> 0xd0).
  if (frame[0] != 0xd0u) return false;
  memset(out, 0, kActFrmHdrBytes);
  // +0x00: srcMac (802.11 Addr2 at +10), +0x06: dstMac (802.11 Addr1 at +4)
  memcpy(out + 0x00u, frame + 10u, 6u);
  memcpy(out + 0x06u, frame + 4u, 6u);
  // +0x10: channel (u32), +0x18: fw_ts_us (u64), +0x20: host_ts_us (u64), +0x2c: rssi_dbm (i32)
  storeU32(out, 0x10u, channel);
  memcpy(out + 0x18u, &fwTsUs, sizeof(fwTsUs));
  memcpy(out + 0x20u, &hostTsUs, sizeof(hostTsUs));
  memcpy(out + 0x2cu, &rssiDbm, sizeof(rssiDbm));
  return true;
}

// Heap-allocated ring buffer transferring AWDL Action bodies from PianoWifi ladder -> PianoAirLink workLoop.
struct ActionRxSlot {
  uint8_t actHdr[kActFrmHdrBytes]{};
  uint8_t body[kMaxActionBodyBytes]{};
  uint32_t bodyLen = 0;
};

struct ActionRxRing {
  static constexpr uint32_t kSlots = 32u;
  ActionRxSlot slots[kSlots]{};
  ActionRxSlot drainScratch{};  // Heap-resident scratch to avoid 2 KiB kernel stack frames.
  uint32_t head = 0, tail = 0, count = 0;
  uint32_t enqueued = 0, dropped = 0, dropLen = 0, dropFull = 0;

  bool push(const uint8_t *frame, uint32_t length, uint32_t channel, int32_t rssiDbm,
            uint64_t fwTsUs, uint64_t hostTsUs)
  {
    if (!frame || length < kMinAwdlActionBytes || frame[0] != 0xd0u) {
      ++dropped;
      ++dropLen;
      return false;
    }
    const uint32_t bodyLen = length - kDot11MgmtHdrBytes;
    if (bodyLen > kMaxActionBodyBytes) {
      ++dropped;
      ++dropLen;
      return false;
    }
    if (count >= kSlots) {
      ++dropped;
      ++dropFull;
      return false;
    }
    ActionRxSlot &slot = slots[tail];
    if (!fillActFrmHdr(slot.actHdr, frame, length, channel, rssiDbm, fwTsUs, hostTsUs)) {
      ++dropped;
      return false;
    }
    memcpy(slot.body, frame + kDot11MgmtHdrBytes, bodyLen);
    slot.bodyLen = bodyLen;
    tail = (tail + 1u) % kSlots;
    ++count;
    ++enqueued;
    return true;
  }

  bool pop(ActionRxSlot &out)
  {
    if (count == 0u) return false;
    out = slots[head];
    head = (head + 1u) % kSlots;
    --count;
    return true;
  }
};

// Event-driven Skywalk queue and BSD link transitions once awdl0 is BSD-attached.
struct DatapathAction {
  bool enableQueues, disableQueues, reportLinkUp, reportLinkDown;
};

inline DatapathAction planDatapathSync(bool ifaceEnabled, bool radioReady,
                                       bool queuesEnabled, bool linkReportedUp)
{
  if (ifaceEnabled) {
    return {!queuesEnabled, false, radioReady && !linkReportedUp, !radioReady && linkReportedUp};
  }
  return {false, queuesEnabled, false, linkReportedUp};
}

// Bounded exponential backoff retry tracker for transient Skywalk/BSD datapath failures
// (reportLinkStatus(up) and TX completion enqueuePackets).
struct BoundedBackoffRetry {
  uint32_t baseMs = 50u;
  uint32_t maxMs = 800u;
  uint32_t maxAttempts = 8u;
  uint32_t attempts = 0u;
  bool pending = false;

  void reset()
  {
    attempts = 0u;
    pending = false;
  }

  void onTimerFired() { pending = false; }

  // Compute next backoff delay on transient failure. Returns false if a retry timer is already
  // armed or the bounded attempt budget has been exhausted.
  bool schedule(uint32_t &delayMsOut)
  {
    delayMsOut = 0u;
    if (pending || attempts >= maxAttempts) return false;
    uint32_t delay = baseMs > maxMs ? maxMs : baseMs;
    const uint32_t shift = attempts < 16u ? attempts : 16u;
    for (uint32_t i = 0u; i < shift && delay < maxMs; ++i) {
      delay = (delay > (maxMs / 2u)) ? maxMs : (delay * 2u);
    }
    ++attempts;
    pending = true;
    delayMsOut = delay;
    return true;
  }

  bool exhausted() const { return !pending && attempts >= maxAttempts; }
};

// Sanitized state summary string (never emits raw MAC or BSSID bytes).
inline size_t formatSummary(const State &s, char *out, size_t cap)
{
  if (!out || cap == 0u) return 0u;
  const int n = snprintf(
      out, cap,
      "bssid_nz=%u mch=%u smch=%u sen=%u sstate=%u pres=%u tpl=%u(len=%u) mif=%u(len=%u) oob=%u peers=%u null=%u",
      unsigned(s.bssidNz), s.masterChannel, s.secondaryMasterChannel, s.syncEnabled,
      s.syncState, s.presenceMode, s.tplSet, s.syncTemplateLen, s.oobAutoSet, s.mifTemplateLen,
      s.oobReqSet, s.peers.count, s.nullArgs);
  return n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1u) : 0u;
}

}  // namespace piano_airlink
