// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable AWDL 802.11 / Apple-SNAP framing, QCC2072 hardware-metadata RX classification,
// and deterministic 16-slot multi-VDEV peer lifecycle tracking (zero IOKit dependencies).
#pragma once
#include <stdint.h>
#include "WifiDp.h"
#include "WifiHw.h"

namespace pianowifi {

constexpr uint8_t kAwdlDefaultBssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
constexpr uint8_t kAwdlAppleSnap[8] = {0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00};
constexpr uint8_t kRfc1042SnapPrefix[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
constexpr uint8_t kAwdlActionCategoryVendor = 0x7f;
constexpr uint8_t kAwdlActionType = 0x08;
constexpr uint8_t kAwdlActionVersion = 0x10;
constexpr uint8_t kAwdlActionSubtypePsf = 0x00;
constexpr uint8_t kAwdlActionSubtypeMif = 0x03;
constexpr uint32_t kAwdlDataHdrBytes = 8;
constexpr uint32_t kAwdlSnapAndDataBytes = sizeof(kAwdlAppleSnap) + kAwdlDataHdrBytes;  // 16
constexpr uint32_t kAwdlNativeWifiHdrBytes = 24;
constexpr uint32_t kAwdlMaxPayloadBytes = 1500;
constexpr uint32_t kAwdlMaxAmsduSubframes = 16;
constexpr uint32_t kAwdlMaxNativeWifiFrameBytes =
    kAwdlNativeWifiHdrBytes + kAwdlSnapAndDataBytes + kAwdlMaxPayloadBytes;  // 1540

inline bool macEquals(const uint8_t *a, const uint8_t *b)
{
  for (unsigned i = 0; i < 6; ++i)
    if (a[i] != b[i]) return false;
  return true;
}

inline void macCopy(uint8_t *dst, const uint8_t *src)
{
  for (unsigned i = 0; i < 6; ++i) dst[i] = src[i];
}

inline bool macIsMulticast(const uint8_t *mac) { return (mac[0] & 0x01u) != 0; }

// Build a Native-WiFi (HAL_TCL_ENCAP_TYPE_NATIVE_WIFI) 802.11 Data frame carrying an Apple AWDL
// data payload: [24B 802.11 FC=0x0008 ToDS=0,FromDS=0][8B Apple SNAP][8B awdl_data][payload].
// Returns total frame length on success, or 0 on invalid arguments / insufficient capacity.
inline uint32_t awdlBuildNativeWifiData(uint8_t *out, uint32_t capacity, const uint8_t dstMac[6], const uint8_t srcMac[6],
                                        const uint8_t bssid[6], uint16_t awdlSeq, uint16_t etherType,
                                        const uint8_t *payload, uint32_t payloadLen)
{
  if (!out || !dstMac || !srcMac || !bssid) return 0;
  if (payloadLen > kAwdlMaxPayloadBytes || (payloadLen > 0 && !payload)) return 0;
  const uint32_t total = kAwdlNativeWifiHdrBytes + kAwdlSnapAndDataBytes + payloadLen;
  if (total > capacity || total > kDpTxBufferBytes) return 0;
  // 24-byte 802.11 Data header: Type=Data(2), Subtype=0, ToDS=0, FromDS=0, Protected=0.
  out[0] = 0x08u;
  out[1] = 0x00u;
  out[2] = 0x00u;
  out[3] = 0x00u;
  macCopy(out + 4, dstMac);
  macCopy(out + 10, srcMac);
  macCopy(out + 16, bssid);
  const uint16_t seqCtrl = uint16_t((awdlSeq & 0x0fffu) << 4);
  out[22] = uint8_t(seqCtrl & 0xffu);
  out[23] = uint8_t((seqCtrl >> 8) & 0xffu);
  // 8-byte Apple LLC/SNAP (OUI 00:17:f2, PID 0x0800).
  for (unsigned i = 0; i < sizeof(kAwdlAppleSnap); ++i) out[24 + i] = kAwdlAppleSnap[i];
  // 8-byte AWDL data header: [0x03, 0x04, seq_lo, seq_hi, 0x00, 0x00, eth_hi, eth_lo].
  uint8_t *awdl = out + 32;
  awdl[0] = 0x03u;
  awdl[1] = 0x04u;
  awdl[2] = uint8_t(awdlSeq & 0xffu);
  awdl[3] = uint8_t((awdlSeq >> 8) & 0xffu);
  awdl[4] = 0x00u;
  awdl[5] = 0x00u;
  awdl[6] = uint8_t((etherType >> 8) & 0xffu);
  awdl[7] = uint8_t(etherType & 0xffu);
  if (payloadLen) __builtin_memcpy(out + 40, payload, payloadLen);
  return total;
}

struct AwdlRxFilter {
  bool enabled = false;
  uint8_t selfMac[6] = {};
  uint8_t bssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
};

struct AwdlRxData {
  uint8_t dstMac[6] = {};
  uint8_t srcMac[6] = {};
  uint16_t awdlSeq = 0;
  uint16_t etherType = 0;
  const uint8_t *payload = nullptr;
  uint32_t payloadLen = 0;
  bool strippedRfc1042 = false;
  bool fromAmsdu = false;
};

namespace awdldetail {
inline bool hasAppleSnapAndAwdlHdr(const uint8_t *p, uint32_t len)
{
  if (len < kAwdlSnapAndDataBytes) return false;
  for (unsigned i = 0; i < sizeof(kAwdlAppleSnap); ++i)
    if (p[i] != kAwdlAppleSnap[i]) return false;
  return p[8] == 0x03u && p[9] == 0x04u;
}

inline bool unwrapAwdlBody(const uint8_t *body, uint32_t rem, const uint8_t dstMac[6], const uint8_t srcMac[6],
                           bool fromAmsdu, AwdlRxData &out)
{
  out = AwdlRxData{};
  if (rem >= 8u + kAwdlSnapAndDataBytes) {
    bool isRfc1042 = true;
    for (unsigned i = 0; i < sizeof(kRfc1042SnapPrefix); ++i)
      if (body[i] != kRfc1042SnapPrefix[i]) {
        isRfc1042 = false;
        break;
      }
    if (isRfc1042) {
      const uint32_t encLen = (uint32_t(body[6]) << 8) | body[7];
      if (encLen > 1500u && encLen == rem - 8u && hasAppleSnapAndAwdlHdr(body + 8u, rem - 8u)) {
        body += 8u;
        rem -= 8u;
        out.strippedRfc1042 = true;
      }
    }
  }
  if (!hasAppleSnapAndAwdlHdr(body, rem)) return false;
  const uint32_t payloadLen = rem - kAwdlSnapAndDataBytes;
  if (payloadLen > kAwdlMaxPayloadBytes) return false;
  macCopy(out.dstMac, dstMac);
  macCopy(out.srcMac, srcMac);
  out.awdlSeq = uint16_t(body[10]) | (uint16_t(body[11]) << 8);
  out.etherType = (uint16_t(body[14]) << 8) | body[15];
  out.payload = body + kAwdlSnapAndDataBytes;
  out.payloadLen = payloadLen;
  out.fromAmsdu = fromAmsdu;
  return true;
}
}  // namespace awdldetail

// Classify and unwrap an incoming QCC2072 DP RX buffer as an AWDL data frame using hardware
// descriptor metadata first, so STA (FromDS=1 / encrypted) traffic is strictly disjoint from AWDL.
// Handles:
//  - kRxDecap8023 (N <= 1484): [DA:6][SA:6][len<=1500][Apple SNAP:8][awdl_data:8][payload]
//  - kRxDecapEthernet (N = 1485..1500 A-MSDU length > 1500 treated as DIX):
//    [DA:6][SA:6][len==rem (>1500)][Apple SNAP:8][awdl_data:8][payload]
//  - kRxDecapNativeWifi: [24B (+2B QoS) 802.11 hdr] + optional conditional 8B RFC 1042 SNAP
//    (aa aa 03 00 00 00 <hi> <lo>, stripped ONLY when (hi<<8|lo) > 1500 && == remaining_after_rfc1042
//    and immediately followed by Apple SNAP + awdl_data 03 04).
inline bool awdlClassifyRxData(const DpRxMeta &meta, const uint8_t *frame, uint32_t length, const AwdlRxFilter &filter,
                               AwdlRxData &out)
{
  out = AwdlRxData{};
  if (!filter.enabled || !frame) return false;

  if (meta.decap == kRxDecap8023 || meta.decap == kRxDecapEthernet) {
    if (!meta.addrValid || meta.toDs || meta.fromDs || meta.encrypted) return false;
    if (!macEquals(meta.addr3, filter.bssid)) return false;
    if (!macEquals(meta.addr1, filter.selfMac) && !macIsMulticast(meta.addr1)) return false;
    if (length < 14u + kAwdlSnapAndDataBytes) return false;
    if (!macEquals(frame, filter.selfMac) && !macIsMulticast(frame)) return false;
    const uint32_t lenOrType = (uint32_t(frame[12]) << 8) | frame[13];
    const uint32_t rem = length - 14u;
    const uint8_t *body = frame + 14u;
    if (!awdldetail::hasAppleSnapAndAwdlHdr(body, rem)) return false;
    if (meta.decap == kRxDecapEthernet) {
      // Only accept DIX decap for >1500B A-MSDU subframe lengths matching exact remaining bytes.
      if (lenOrType <= 1500u || lenOrType != rem) return false;
    } else {
      if (lenOrType < kAwdlSnapAndDataBytes || lenOrType > rem) return false;
    }
    const uint32_t payloadLen = lenOrType - kAwdlSnapAndDataBytes;
    if (payloadLen > kAwdlMaxPayloadBytes) return false;
    macCopy(out.dstMac, frame);
    macCopy(out.srcMac, frame + 6);
    out.awdlSeq = uint16_t(body[10]) | (uint16_t(body[11]) << 8);
    out.etherType = (uint16_t(body[14]) << 8) | body[15];
    out.payload = body + kAwdlSnapAndDataBytes;
    out.payloadLen = payloadLen;
    return true;
  }

  if (meta.decap == kRxDecapNativeWifi || meta.decap == kRxDecapRaw) {
    if (meta.addrValid && (meta.toDs || meta.fromDs || meta.encrypted)) return false;
    if (length < kAwdlNativeWifiHdrBytes + kAwdlSnapAndDataBytes) return false;
    // Verify non-null, unfragmented 802.11 Data frame (ToDS=0, FromDS=0, Protected=0) directly in the header
    // (RXDMA-released WBM2SW3 buffers may carry raw/native-wifi headers without mpdu_start addrValid).
    if ((frame[0] & 0x0cu) != 0x08u) return false;
    if ((frame[0] & 0x40u) != 0x00u) return false;  // Reject Null / QoS-Null Data subtypes (0x48, 0xc8)
    if ((frame[1] & 0x47u) != 0x00u) return false;  // Reject ToDS(0x01), FromDS(0x02), MoreFrags(0x04), Protected(0x40)
    if ((frame[22] & 0x0fu) != 0x00u) return false; // Reject fragmented MPDU (frag number != 0)
    if (!macEquals(frame + 16, filter.bssid)) return false;
    if (!macEquals(frame + 4, filter.selfMac) && !macIsMulticast(frame + 4)) return false;
    uint32_t hdrLen = (frame[0] & 0x80u) ? 26u : 24u;
    if ((frame[0] & 0x80u) && (frame[1] & 0x80u)) hdrLen += 4u;  // QoS +HTC Control (Order bit)
    if (length < hdrLen + kAwdlSnapAndDataBytes) return false;
    const uint8_t *body = frame + hdrLen;
    uint32_t rem = length - hdrLen;
    if (meta.decap == kRxDecapRaw) {
      // Raw 802.11 frames always carry a trailing 4-byte FCS; require enough bytes for SNAP+AWDL+FCS.
      if (rem < kAwdlSnapAndDataBytes + 4u) return false;
      rem -= 4u;
    }
    if ((frame[0] & 0x80u) && (frame[24] & 0x80u)) return false;  // A-MSDU handled by awdlForEachRxData()
    return awdldetail::unwrapAwdlBody(body, rem, frame + 4, frame + 10, false, out);
  }

  return false;
}

// Classify and deliver all AWDL MSDUs contained in an incoming DP RX frame, including 802.11 QoS A-MSDU
// MPDUs (QoS Control bit 7 = A-MSDU Present, single-buffer or multi-buffer coalesced in kRxDecapRaw /
// kRxDecapNativeWifi). Returns true if at least one AWDL MSDU was matched (and must not reach en0).
template <class Emit>
inline bool awdlForEachRxData(const DpRxMeta &meta, const uint8_t *frame, uint32_t length, const AwdlRxFilter &filter,
                              Emit &&emit)
{
  if (!filter.enabled || !frame) return false;
  if ((meta.decap == kRxDecapNativeWifi || meta.decap == kRxDecapRaw) && length >= 26u && (frame[0] & 0x80u) &&
      (frame[24] & 0x80u)) {
    if (meta.addrValid && (meta.toDs || meta.fromDs || meta.encrypted)) return false;
    if ((frame[0] & 0x0cu) != 0x08u || (frame[0] & 0x40u) != 0x00u) return false;
    if ((frame[1] & 0x47u) != 0x00u || (frame[22] & 0x0fu) != 0x00u) return false;
    if (!macEquals(frame + 16, filter.bssid)) return false;
    if (!macEquals(frame + 4, filter.selfMac) && !macIsMulticast(frame + 4)) return false;
    uint32_t hdrLen = 26u;
    if (frame[1] & 0x80u) hdrLen += 4u;  // QoS +HTC Control (Order bit)
    const uint32_t fcsBytes = (meta.decap == kRxDecapRaw) ? 4u : 0u;
    if (length < hdrLen + 14u + kAwdlSnapAndDataBytes + fcsBytes) return false;
    const uint8_t *body = frame + hdrLen;
    const uint32_t rem = length - hdrLen - fcsBytes;
    uint32_t off = 0;
    uint32_t matched = 0;
    for (uint32_t sub = 0; sub < kAwdlMaxAmsduSubframes && off + 14u <= rem; ++sub) {
      const uint8_t *sf = body + off;
      const uint32_t subLen = (uint32_t(sf[12]) << 8) | sf[13];
      if (subLen < kAwdlSnapAndDataBytes || off + 14u + subLen > rem) break;
      const uint8_t *subDa = sf;
      const uint8_t *subSa = sf + 6u;
      if (macEquals(subDa, filter.selfMac) || macIsMulticast(subDa)) {
        AwdlRxData view;
        if (awdldetail::unwrapAwdlBody(sf + 14u, subLen, subDa, subSa, true, view)) {
          ++matched;
          emit(view);
        }
      }
      const uint32_t totalSub = 14u + subLen;
      if (off + totalSub == rem) break;
      const uint32_t padded = (totalSub + 3u) & ~3u;
      if (off + padded > rem) break;
      off += padded;
    }
    return matched > 0u;
  }

  AwdlRxData view;
  if (!awdlClassifyRxData(meta, frame, length, filter, view)) return false;
  emit(view);
  return true;
}

struct AwdlActionFrame {
  uint8_t dstMac[6] = {};
  uint8_t srcMac[6] = {};
  uint8_t bssid[6] = {};
  uint8_t version = 0;
  uint8_t subtype = 0;
  uint32_t phyTxTime = 0;
  uint32_t targetTxTime = 0;
  const uint8_t *tlvs = nullptr;
  uint32_t tlvLen = 0;
};

// Parse an 802.11 Vendor-Specific AWDL Action frame (FC=0x00d0, Category=0x7f, OUI=00:17:f2, Type=0x08).
inline bool awdlParseActionFrame(const uint8_t *frame, uint32_t length, AwdlActionFrame &out)
{
  out = AwdlActionFrame{};
  // 24B 802.11 mgmt hdr + 16B AWDL fixed action header (cat + OUI[3] + type + ver + subtype + rsv + phyTx[4] + targetTx[4]).
  if (!frame || length < 40u) return false;
  if ((frame[0] & 0xfcu) != 0xd0u) return false;  // Mgmt Action
  if (frame[24] != kAwdlActionCategoryVendor) return false;
  if (frame[25] != 0x00u || frame[26] != 0x17u || frame[27] != 0xf2u || frame[28] != kAwdlActionType) return false;
  macCopy(out.dstMac, frame + 4);
  macCopy(out.srcMac, frame + 10);
  macCopy(out.bssid, frame + 16);
  out.version = frame[29];
  out.subtype = frame[30];
  out.phyTxTime = uint32_t(frame[32]) | (uint32_t(frame[33]) << 8) | (uint32_t(frame[34]) << 16) |
                  (uint32_t(frame[35]) << 24);
  out.targetTxTime = uint32_t(frame[36]) | (uint32_t(frame[37]) << 8) | (uint32_t(frame[38]) << 16) |
                     (uint32_t(frame[39]) << 24);
  out.tlvs = frame + 40u;
  out.tlvLen = length - 40u;
  return true;
}

// Deterministic 16-slot multi-VDEV peer registry (matches QCC2072 kWmiCfgNumPeers = 16).
// Enforces no duplicate MACs on the single pdev and requires BOTH HTT_PEER_UNMAP and
// WMI_PEER_DELETE_RESP (plus txInFlight == 0) before releasing a peer slot for reuse.
enum class PeerState : uint8_t { Free = 0, Creating = 1, Active = 2, Flushing = 3, Deleting = 4 };

struct PeerSlot {
  PeerState state = PeerState::Free;
  uint8_t vdevId = 0;
  uint8_t mac[6] = {};
  uint16_t peerId = 0xffffu;
  uint16_t hwPeerId = 0;
  uint16_t astHash = 0;
  uint32_t txInFlight = 0;
  bool hasSearch = false;
  bool unmapSeen = false;
  bool deleteRespSeen = false;
};

struct WifiPeerTable {
  static constexpr uint32_t kMaxPeers = kWmiCfgNumPeers;
  PeerSlot slots[kMaxPeers];

  void reset()
  {
    for (uint32_t i = 0; i < kMaxPeers; ++i) slots[i] = PeerSlot{};
  }

  uint32_t usedCount() const
  {
    uint32_t n = 0;
    for (uint32_t i = 0; i < kMaxPeers; ++i)
      if (slots[i].state != PeerState::Free) ++n;
    return n;
  }

  uint32_t vdevCount(uint32_t vdevId) const
  {
    uint32_t n = 0;
    for (uint32_t i = 0; i < kMaxPeers; ++i)
      if (slots[i].state != PeerState::Free && slots[i].vdevId == vdevId) ++n;
    return n;
  }

  int findByMac(const uint8_t mac[6]) const
  {
    for (uint32_t i = 0; i < kMaxPeers; ++i)
      if (slots[i].state != PeerState::Free && macEquals(slots[i].mac, mac)) return int(i);
    return -1;
  }

  int findByVdevMac(uint32_t vdevId, const uint8_t mac[6]) const
  {
    for (uint32_t i = 0; i < kMaxPeers; ++i)
      if (slots[i].state != PeerState::Free && slots[i].vdevId == vdevId && macEquals(slots[i].mac, mac))
        return int(i);
    return -1;
  }

  int findByPeerId(uint16_t peerId) const
  {
    if (peerId == 0xffffu) return -1;
    for (uint32_t i = 0; i < kMaxPeers; ++i)
      if (slots[i].state != PeerState::Free && slots[i].peerId == peerId) return int(i);
    return -1;
  }

  // Reserve a slot before sending WMI_PEER_CREATE. Rejects duplicate MACs across the single pdev.
  int beginCreate(uint32_t vdevId, const uint8_t mac[6])
  {
    if (vdevId >= kWmiCfgNumVdevs || !mac || findByMac(mac) >= 0) return -1;
    for (uint32_t i = 0; i < kMaxPeers; ++i) {
      if (slots[i].state == PeerState::Free) {
        slots[i] = PeerSlot{};
        slots[i].state = PeerState::Creating;
        slots[i].vdevId = uint8_t(vdevId);
        macCopy(slots[i].mac, mac);
        return int(i);
      }
    }
    return -1;
  }

  // Record HTT_T2H_PEER_MAP / MAP2 / MAP3 confirmation.
  bool onPeerMap(uint32_t vdevId, const uint8_t mac[6], uint16_t peerId, uint16_t hwPeerId, uint16_t astHash,
                 bool hasSearch)
  {
    const int idx = findByVdevMac(vdevId, mac);
    if (idx < 0) return false;
    PeerSlot &s = slots[idx];
    const bool hadNoPeerId = (s.peerId == 0xffffu);
    s.peerId = peerId;
    s.hwPeerId = hwPeerId;
    s.astHash = astHash;
    s.hasSearch = hasSearch;
    if (s.state == PeerState::Creating) s.state = PeerState::Active;
    else if (s.state == PeerState::Deleting && hadNoPeerId) s.unmapSeen = false;
    return true;
  }

  bool canSubmitTx(int idx) const
  {
    return idx >= 0 && uint32_t(idx) < kMaxPeers && slots[idx].state == PeerState::Active;
  }

  void onTxSubmit(uint16_t peerId)
  {
    const int idx = findByPeerId(peerId);
    if (idx >= 0) ++slots[idx].txInFlight;
  }

  void onTxComplete(uint16_t peerId)
  {
    const int idx = findByPeerId(peerId);
    if (idx >= 0 && slots[idx].txInFlight > 0) --slots[idx].txInFlight;
  }

  // Step 1 of deterministic teardown: quiesce TX and request WMI_PEER_FLUSH_TIDS.
  bool beginFlush(uint32_t vdevId, const uint8_t mac[6])
  {
    const int idx = findByVdevMac(vdevId, mac);
    if (idx < 0) return false;
    if (slots[idx].state == PeerState::Active || slots[idx].state == PeerState::Creating) {
      slots[idx].state = PeerState::Flushing;
      return true;
    }
    return false;
  }

  bool readyForDelete(int idx) const
  {
    return idx >= 0 && uint32_t(idx) < kMaxPeers && slots[idx].state == PeerState::Flushing &&
           slots[idx].txInFlight == 0;
  }

  // Step 2: send WMI_PEER_DELETE once txInFlight == 0.
  bool beginDelete(int idx)
  {
    if (!readyForDelete(idx)) return false;
    slots[idx].state = PeerState::Deleting;
    // If peer never received HTT_PEER_MAP (failed mid-create), no unmap will arrive.
    if (slots[idx].peerId == 0xffffu) slots[idx].unmapSeen = true;
    return true;
  }

  void tryFinishDelete(int idx)
  {
    if (idx < 0 || uint32_t(idx) >= kMaxPeers) return;
    PeerSlot &s = slots[idx];
    if (s.state == PeerState::Deleting && s.unmapSeen && s.deleteRespSeen) s = PeerSlot{};
  }

  // Record HTT_T2H_PEER_UNMAP / UNMAP2. Returns true if the peer completed teardown and freed its slot.
  bool onPeerUnmap(uint16_t peerId, const uint8_t mac[6])
  {
    int idx = findByPeerId(peerId);
    if (idx < 0 && mac) idx = findByMac(mac);
    if (idx < 0) return false;
    slots[idx].unmapSeen = true;
    tryFinishDelete(idx);
    return slots[idx].state == PeerState::Free;
  }

  // Record WMI_PEER_DELETE_RESP. Returns true if the peer completed teardown and freed its slot.
  bool onPeerDeleteResp(uint32_t vdevId, const uint8_t mac[6])
  {
    const int idx = findByVdevMac(vdevId, mac);
    if (idx < 0) return false;
    slots[idx].deleteRespSeen = true;
    tryFinishDelete(idx);
    return slots[idx].state == PeerState::Free;
  }
};

}  // namespace pianowifi
