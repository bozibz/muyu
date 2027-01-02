// SPDX-License-Identifier: BSD-2-Clause-Patent
// IEEE 802.11ax (5 GHz HE) wire structures and SERVICE_READY_EXT capability parsing.
// Wire constants and field offsets match Linux drivers/net/wireless/ath/ath12k/{wmi.h,wmi.c,mac.c}
// (erhai-v1.0.2); no Linux code is imported.
#pragma once
#include <stdint.h>

namespace pianowifi {

constexpr uint8_t kHeExtensionId = 255, kHeExtCapId = 35, kHeExtOpId = 36;
constexpr uint8_t kHePhyCap0Bw40_2g = 0x02, kHePhyCap0Bw80 = 0x04, kHePhyCap0Bw160 = 0x08, kHePhyCap0Bw80p80 = 0x10;
constexpr uint32_t kWmiHe80Mode = 18, kWmiHe160Mode = 20;
// MAC_PHY_CAPABILITIES value words, excluding the TLV header. Shared with the per-mode diagnostic.
constexpr unsigned kMacPhyTxMask2g = 12, kMacPhyRxMask2g = 13, kMacPhyTxMask5g = 20, kMacPhyRxMask5g = 21;

// Kiwi reads one byte at +8 including the TLV header, before target-to-host conversion.
inline uint32_t wmiMacPhyTargetPdev(const uint8_t *value) { return value[4]; }

struct HeCaps {
  uint8_t mac[6] = {}, phy[11] = {};
  uint16_t rx[2] = {0xffff, 0xffff}, tx[2] = {0xffff, 0xffff};
  uint8_t ppe[25] = {};  // 7-bit header + up to 8 streams * 4 RUs * 6 bits
  uint8_t ppeBytes = 0;
  bool seen = false;
};

struct HeOperation {
  uint32_t params = 0;  // HE Operation Parameters (24 bits) + BSS Color Info (8 bits)
  uint16_t basic = 0;
  uint8_t vht[3] = {};
  bool seen = false;
};

// Inclusive bounds in MHz measured at the 20 MHz channel centers.
struct PhyFreqRange {
  uint32_t low = 0, high = 0;
  bool covers(uint32_t first, uint64_t last) const {
    return (!low || low <= first) && (!high || high >= last);
  }
};

struct HeRadio {
  HeCaps caps;
  uint32_t hwMode = 0, pdevId = 0, phyId = 0, flags = 0, bands = 0;
  uint32_t txChains = 0, rxChains = 0, maxWidth = 0, vht5 = 0, mcs = 0, nssRatio = 0;
  uint32_t mac5 = 0, mac5Ext = 0, phy5[3] = {};
  PhyFreqRange macRange, halRange;

  bool covers(uint32_t center, uint32_t width) const {
    if (!width || width < 20) return false;
    const uint32_t offset = (width - 20) / 2;
    if (center <= offset) return false;
    const uint32_t first = center - offset;
    const uint64_t last = uint64_t(center) + offset;
    // ath12k_mac_update_ch_list applies HAL bounds only when both low and high are nonzero.
    return macRange.covers(first, last) && (!halRange.low || !halRange.high || halRange.covers(first, last));
  }
};

inline uint16_t heGet16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t heGet32(const uint8_t *p)
{
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

inline unsigned hePpeBytes(uint8_t header)
{
  return (7 + 6 * ((header & 7) + 1) * __builtin_popcount((header >> 3) & 15) + 7) / 8;
}

// 5 GHz wmi_channel_width values from ath12k/wmi.h capable of >=80 MHz: 80(2), 160(3), 80+80(4), 165(7), 160+160(8), 320(9).
inline bool wmiWidthAllows80(uint32_t width)
{
  switch (width) {
  case 2: case 3: case 4: case 7: case 8: case 9: return true;
  default: return false;
  }
}

// Restricts an HE MCS map (2 bits/SS) to `chains` hardware chains.
inline uint16_t wmiHeMcs(uint16_t reported, unsigned chains)
{
  uint16_t map = 0xffff;
  for (unsigned i = 0; i < chains && i < 8; ++i) {
    const unsigned shift = 2 * i, rate = (reported >> shift) & 3;
    if (rate == 3) break;
    map = uint16_t((map & ~(3u << shift)) | (rate << shift));
  }
  return map;
}

// Converts firmware he_ppet5g words (PPET16/PPET8 triples MSB-first) into 802.11ax PPE Thresholds IE bytes
// (matching ath12k_gen_ppe_thresh in ath12k/mac.c:8659-8686).
inline uint32_t wmiHeGenPpe(uint32_t last, uint32_t ruMask, const uint32_t *ppet, uint8_t *out, uint32_t cap)
{
  if (!out || !cap || last >= 8 || !ruMask || ruMask > 15) return 0;
  const uint8_t hdr = uint8_t((last & 7u) | ((ruMask & 15u) << 3));
  const uint32_t need = hePpeBytes(hdr);
  if (need > cap) return 0;
  for (uint32_t i = 0; i < need; ++i) out[i] = 0;
  out[0] = hdr;
  unsigned bit = 7;
  for (unsigned ss = 0; ss <= last; ++ss) {
    const uint32_t data = ppet[ss];
    for (unsigned ru = 0; ru < 4; ++ru) {
      if (!(ruMask & (1u << ru))) continue;
      for (unsigned k = 0; k < 6; ++k, ++bit)
        out[bit >> 3] |= uint8_t(((data >> (ru * 6 + (k / 3) * 3 + 2 - (k % 3))) & 1u) << (bit & 7));
    }
  }
  return need;
}

// Computes maximum 160 MHz NSS from ath12k_wmi_mac_phy_caps_params.nss_ratio (ath12k/mac.c:2369-2395).
inline uint32_t wmiHeWideNss(uint32_t nssRatio, uint32_t chains)
{
  if (!chains) return 0;
  const uint32_t ratio = (nssRatio >> 1) & 15u;  // WMI_NSS_RATIO_INFO_BITPOS GENMASK(4, 1)
  switch (ratio) {
  case 0: return chains >> 1;      // WMI_NSS_RATIO_1BY2_NSS
  case 2: return chains;           // WMI_NSS_RATIO_1_NSS
  default: return 0;               // 3/4 and 2x are not supported on WCN7850 160 MHz
  }
}

// Decodes one WMI_TAG_MAC_PHY_CAPABILITIES TLV into HeRadio (offsets exclude the 4-byte TLV header, ath12k/wmi.h:2751-2789).
inline const char *wmiHeRadioCaps(HeRadio &r, const uint8_t *v, uint32_t bytes)
{
  if (!v || bytes < 28 * 4) return "short_he";
  r.hwMode = heGet32(v + 0 * 4);
  r.pdevId = wmiMacPhyTargetPdev(v);
  r.phyId = heGet32(v + 2 * 4);
  r.flags = heGet32(v + 3 * 4);
  r.bands = heGet32(v + 4 * 4);
  r.maxWidth = heGet32(v + 14 * 4);
  r.vht5 = heGet32(v + 16 * 4);   // ath12k_wmi_mac_phy_caps_params.vht_cap_info_5g
  r.mac5 = heGet32(v + 18 * 4);
  r.mcs = heGet32(v + 19 * 4);
  r.txChains = heGet32(v + kMacPhyTxMask5g * 4);
  r.rxChains = heGet32(v + kMacPhyRxMask5g * 4);
  for (unsigned i = 0; i < 3; ++i) r.phy5[i] = heGet32(v + (25 + i) * 4);
  const bool hasExt = bytes >= 52 * 4;
  if (hasExt) r.mac5Ext = heGet32(v + 51 * 4);
  r.macRange = {bytes >= 57 * 4 ? heGet32(v + 56 * 4) : 0, bytes >= 58 * 4 ? heGet32(v + 57 * 4) : 0};
  const bool hasRatio = bytes >= 59 * 4;
  if (hasRatio) r.nssRatio = heGet32(v + 58 * 4);

  if (!(r.flags & (1u << 5))) return "no_ax_flag";  // WMI_MAC_PHY_CAPABILITY_11AX bit 5
  HeCaps c;
  for (unsigned i = 0; i < 6; ++i) c.mac[i] = i < 4 ? v[18 * 4 + i] : uint8_t(r.mac5Ext >> (8 * (i - 4)));
  for (unsigned i = 0; i < 11; ++i) c.phy[i] = v[25 * 4 + i];
  // Restrict HE MAC caps to features supported by our station data path (no TWT, no fragmented MSDU, no +HTC short BA).
  c.mac[0] &= 0x01u;
  c.mac[1] &= 0x0cu;
  c.mac[2] &= ~0x30u;
  c.mac[3] &= ~0x40u;
  c.phy[0] &= kHePhyCap0Bw80 | kHePhyCap0Bw160;
  if (!(c.phy[0] & kHePhyCap0Bw80) || !wmiWidthAllows80(r.maxWidth)) return "width";

  const unsigned tx = unsigned(__builtin_popcount(r.txChains));
  const unsigned rx = unsigned(__builtin_popcount(r.rxChains));
  if (!tx || !rx || tx > 2 || rx > 2) return "chains";
  c.rx[0] = wmiHeMcs(uint16_t(r.mcs), rx);
  c.tx[0] = wmiHeMcs(uint16_t(r.mcs), tx);
  if (c.rx[0] == 0xffff || c.tx[0] == 0xffff) return "mcs80";

  const uint32_t rxWide = wmiHeWideNss(r.nssRatio, rx);
  const uint32_t txWide = wmiHeWideNss(r.nssRatio, tx);
  const bool bw160Ok = r.maxWidth == 3 || r.maxWidth == 4 || r.maxWidth == 8 || r.maxWidth == 9;
  if (!hasRatio || !rxWide || !txWide || !bw160Ok) c.phy[0] &= ~kHePhyCap0Bw160;
  if (c.phy[0] & kHePhyCap0Bw160) {
    c.rx[1] = wmiHeMcs(uint16_t(r.mcs >> 16), rxWide);
    c.tx[1] = wmiHeMcs(uint16_t(r.mcs >> 16), txWide);
    if (c.rx[1] == 0xffff || c.tx[1] == 0xffff) c.phy[0] &= ~kHePhyCap0Bw160;
  }

  if (c.phy[6] & 0x80u) {
    if (bytes < 40 * 4) return "short_ppe";
    const uint32_t last = heGet32(v + 38 * 4), mask = heGet32(v + 39 * 4);
    if (last >= 8 || !mask || mask > 15 || bytes < (41 + last) * 4) return "ppe";
    uint32_t ppet[8] = {};
    for (unsigned ss = 0; ss <= last; ++ss) ppet[ss] = heGet32(v + (40 + ss) * 4);
    const uint32_t n = wmiHeGenPpe(last, mask, ppet, c.ppe, sizeof c.ppe);
    if (!n) return "ppe";
    c.ppeBytes = uint8_t(n);
  }
  c.seen = true;
  r.caps = c;
  return nullptr;
}

// Decodes 2.4 GHz HE capabilities from one WMI_TAG_MAC_PHY_CAPABILITIES TLV (ath12k/wmi.h:2751-2789).
inline const char *wmiHeRadioCaps2g(HeRadio &r, const uint8_t *v, uint32_t bytes)
{
  if (!v || bytes < 25 * 4) return "short_he_2g";
  r.hwMode = heGet32(v + 0 * 4);
  r.pdevId = wmiMacPhyTargetPdev(v);
  r.phyId = heGet32(v + 2 * 4);
  r.flags = heGet32(v + 3 * 4);
  r.bands = heGet32(v + 4 * 4);
  r.maxWidth = heGet32(v + 6 * 4);
  r.mac5 = heGet32(v + 10 * 4);
  r.mcs = heGet32(v + 11 * 4);
  r.txChains = heGet32(v + kMacPhyTxMask2g * 4);
  r.rxChains = heGet32(v + kMacPhyRxMask2g * 4);
  for (unsigned i = 0; i < 3; ++i) r.phy5[i] = heGet32(v + (22 + i) * 4);
  if (bytes >= 51 * 4) r.mac5Ext = heGet32(v + 50 * 4);
  r.macRange = {};

  if (!(r.flags & (1u << 5))) return "no_ax_flag";
  HeCaps c;
  for (unsigned i = 0; i < 6; ++i) c.mac[i] = i < 4 ? v[10 * 4 + i] : uint8_t(r.mac5Ext >> (8 * (i - 4)));
  for (unsigned i = 0; i < 11; ++i) c.phy[i] = v[22 * 4 + i];
  c.mac[0] &= 0x01u;
  c.mac[1] &= 0x0cu;
  c.mac[2] &= ~0x30u;
  c.mac[3] &= ~0x40u;
  c.phy[0] &= kHePhyCap0Bw40_2g;
  if (r.maxWidth < 1) c.phy[0] &= ~kHePhyCap0Bw40_2g;

  const unsigned tx = unsigned(__builtin_popcount(r.txChains));
  const unsigned rx = unsigned(__builtin_popcount(r.rxChains));
  if (!tx || !rx || tx > 2 || rx > 2) return "chains";
  c.rx[0] = wmiHeMcs(uint16_t(r.mcs), rx);
  c.tx[0] = wmiHeMcs(uint16_t(r.mcs), tx);
  if (c.rx[0] == 0xffff || c.tx[0] == 0xffff) return "mcs2g";

  if (c.phy[6] & 0x80u) {
    if (bytes < 30 * 4) return "short_ppe_2g";
    const uint32_t last = heGet32(v + 28 * 4), mask = heGet32(v + 29 * 4);
    if (last >= 8 || !mask || mask > 15 || bytes < (31 + last) * 4) return "ppe_2g";
    uint32_t ppet[8] = {};
    for (unsigned ss = 0; ss <= last; ++ss) ppet[ss] = heGet32(v + (30 + ss) * 4);
    const uint32_t n = wmiHeGenPpe(last, mask, ppet, c.ppe, sizeof c.ppe);
    if (!n) return "ppe_2g";
    c.ppeBytes = uint8_t(n);
  }
  c.seen = true;
  r.caps = c;
  return nullptr;
}

// Parses IEEE 802.11ax HE Capabilities IE body starting at Extension ID (35).
inline bool heParseCap(HeCaps &out, const uint8_t *p, unsigned n)
{
  if (!p || n < 22 || p[0] != kHeExtCapId) return false;
  const uint8_t width = p[7];
  const unsigned end = 22 + ((width & kHePhyCap0Bw160) ? 4u : 0u) + ((width & kHePhyCap0Bw80p80) ? 4u : 0u);
  if (n < end) return false;
  unsigned ppe = 0;
  if (p[13] & 0x80u) {
    if (n == end || !(p[end] & 0x78u)) return false;
    ppe = hePpeBytes(p[end]);
    if (n - end < ppe) return false;
  }
  HeCaps c;
  for (unsigned i = 0; i < 6; ++i) c.mac[i] = p[1 + i];
  for (unsigned i = 0; i < 11; ++i) c.phy[i] = p[7 + i];
  for (unsigned i = 0; i < ((width & kHePhyCap0Bw160) ? 2u : 1u); ++i) {
    c.rx[i] = heGet16(p + 18 + 4 * i);
    c.tx[i] = heGet16(p + 20 + 4 * i);
  }
  c.ppeBytes = uint8_t(ppe);
  for (unsigned i = 0; i < ppe; ++i) c.ppe[i] = p[end + i];
  c.seen = true;
  out = c;
  return true;
}

// Parses IEEE 802.11ax HE Operation IE body starting at Extension ID (36).
inline bool heParseOp(HeOperation &out, const uint8_t *p, unsigned n)
{
  if (!p || n < 7 || p[0] != kHeExtOpId) return false;
  const uint32_t params = uint32_t(heGet16(p + 1)) | uint32_t(p[3]) << 16 | uint32_t(p[4]) << 24;
  const bool vht = (params & (1u << 14)) != 0;
  const unsigned size = 7 + (vht ? 3u : 0u) + ((params >> 15) & 1u) + ((params & (1u << 17)) ? 5u : 0u);
  if (n < size) return false;
  out.params = params;
  out.basic = heGet16(p + 5);
  if (vht)
    for (unsigned i = 0; i < 3; ++i) out.vht[i] = p[7 + i];
  out.seen = true;
  return true;
}

inline unsigned heIeSize(const HeCaps &c)
{
  return 22 + ((c.phy[0] & kHePhyCap0Bw160) ? 4u : 0u) + c.ppeBytes;
}

// Writes HE Capabilities IE body starting at Extension ID (35). Caller must size buffer via heIeSize(c).
inline void heWriteCap(uint8_t *p, const HeCaps &c)
{
  *p++ = kHeExtCapId;
  for (uint8_t v : c.mac) *p++ = v;
  for (uint8_t v : c.phy) *p++ = v;
  for (unsigned i = 0; i < ((c.phy[0] & kHePhyCap0Bw160) ? 2u : 1u); ++i) {
    *p++ = uint8_t(c.rx[i]);
    *p++ = uint8_t(c.rx[i] >> 8);
    *p++ = uint8_t(c.tx[i]);
    *p++ = uint8_t(c.tx[i] >> 8);
  }
  for (unsigned i = 0; i < c.ppeBytes; ++i) *p++ = c.ppe[i];
}

// Extracts one 6-bit (PPET16, PPET8) pair LSB-first from 802.11ax PPE Thresholds (ath12k_peer_assoc_h_he, mac.c:2739-2750).
inline uint32_t hePpeValue(const uint8_t *p, unsigned bit)
{
  uint32_t value = 0;
  for (unsigned i = 0; i < 6; ++i)
    value |= uint32_t((p[(bit + i) / 8] >> ((bit + i) % 8)) & 1u) << i;
  return value;
}

// Packs 802.11ax PPE Thresholds IE bytes into WMI peer_ppet fields (ath12k/mac.c:2726-2755).
inline void hePpeToWmi(const uint8_t *ppe, uint32_t ppeBytes, uint32_t &outNssM1, uint32_t &outRuMask, uint32_t outPpet[8])
{
  outNssM1 = outRuMask = 0;
  for (unsigned i = 0; i < 8; ++i) outPpet[i] = 0;
  if (!ppe || !ppeBytes) return;
  outNssM1 = ppe[0] & 7u;
  outRuMask = (ppe[0] >> 3) & 15u;
  if (hePpeBytes(ppe[0]) > ppeBytes) return;
  unsigned bit = 7;
  for (unsigned nss = 0; nss <= outNssM1; ++nss) {
    for (unsigned ru = 0; ru < 4; ++ru) {
      if (!(outRuMask & (1u << ru))) continue;
      outPpet[nss] |= hePpeValue(ppe, bit) << (ru * 6);
      bit += 6;
    }
  }
}

struct HeCenters {
  unsigned primary80 = 0, wide = 0;
};

// Computes 5 GHz primary 80 MHz and optional contiguous 160 MHz center frequencies from VHT/HE Operation.
inline HeCenters heCenters(unsigned freq, const uint8_t *op)
{
  if (!op) return {};
  const unsigned width = op[0], seg = op[1], other = op[2];
  if (width < 1 || width > 3 || !seg) return {};
  unsigned center = 5000 + 5 * seg;
  unsigned wide = 0;
  if (width == 2) {
    if (other || (center != 5250 && center != 5570)) return {};
    wide = center;
    center = freq < wide ? wide - 40 : wide + 40;
  } else if (width == 1 && other && (other + 8 == seg || seg + 8 == other)) {
    wide = 5000 + 5 * other;
  }
  const unsigned delta = freq > center ? freq - center : center - freq;
  if (delta != 10 && delta != 30) return {};
  if (center != 5210 && center != 5290 && center != 5530 && center != 5610 && center != 5690 && center != 5775) return {};
  if (wide && wide != 5250 && wide != 5570) wide = 0;
  return {center, wide};
}

// Computes WMI_VDEV_PARAM_SET_HEMU_MODE (0x8002) value for a STA (ath12k_mac_vif_recalc_sta_he_txbf, mac.c:3728-3787).
inline uint32_t heComputeMuMode(const uint8_t ownPhy[11], const uint8_t apPhy[11])
{
  // HE_MODE_DL_OFDMA (BIT 4) | HE_MODE_UL_OFDMA (BIT 5) for non-mesh STA/AP (ath12k/wmi.h:3255-3268).
  uint32_t mode = (1u << 4) | (1u << 5);
  if (ownPhy[4] & 0x01u) {                       // IEEE80211_HE_PHY_CAP4_SU_BEAMFORMEE
    if (apPhy[3] & 0x80u) mode |= (1u << 0);     // HE_MODE_SU_TX_BFEE
    if (apPhy[4] & 0x02u) mode |= (1u << 2);     // HE_MODE_MU_TX_BFEE
  }
  if ((ownPhy[2] & 0x40u) && (apPhy[2] & 0x40u)) mode |= (1u << 6);  // UL_MU_FULL_MU_MIMO -> HE_MODE_UL_MUMIMO
  if (mode & (1u << 2)) mode |= (1u << 0);       // MU_TX_BFEE implies SU_TX_BFEE (mac.c:3778-3780)
  return mode;
}

// Returns the maximum MCS index (0..11) allowed for 1-based stream count `nss` in an HE MCS map, or -1 if unsupported.
inline int heMaxMcsForNss(uint16_t mcsMap, unsigned nss)
{
  if (!nss || nss > 8) return -1;
  const unsigned code = (mcsMap >> ((nss - 1) * 2)) & 3u;
  switch (code) {
  case 0: return 7;
  case 1: return 9;
  case 2: return 11;
  default: return -1;
  }
}

}  // namespace pianowifi
