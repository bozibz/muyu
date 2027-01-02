// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 6, the firmware's own message interface (WMI): its codec, the five messages this level sends, the four events
// it reads, and the scan list it builds — all as portable pieces the owner steps (host tests: tests/wmi_host.cpp against a
// firmware model). New code for this repository; the command and event identifiers, every tag, the order of the fields inside a
// structure and the resource configuration this chip's firmware wants are wire facts of WifiHw.h, read from the Ubuntu kernel of
// for those facts only — no code, comment or table of it is here.
//
// The shape: a command is a 4-byte header (the identifier in its low 24 bits) and then TLVs; an event is the same header and
// then TLVs. A TLV is one 32-bit word — length in its low half, tag in its high half — and its value, padded to a whole number
// of words. A structure inside a TLV is its members in order, each a 32-bit word (a MAC address is six bytes and two of padding),
// and the structure's own first word is its TLV header. An array of structures is a TLV of tag "array of structures" whose value
// is the structures, each with its own header.
//
// The exchange of this level, after the host transport's handshake (WifiHtc.h):
//   601 the firmware's service-ready event   <- what the chip can do: its radio chains, its bands, how many memory regions it
//                                               wants (none on this chip family) and its service bitmap
//   602 the host's initialisation            -> the resource configuration (83 words for Kiwi), an
//                                               empty memory-chunk array, and no hardware mode (this chip has a single one)
//   603 the firmware's ready event           <- the chip's MAC address and its status: the interface is usable from here on
//   604 a station virtual device             -> one vdev, so that a scan has something to run on (never started: a scan does
//                                               not need a started vdev on this chip family)
//   605 a passive scan                       -> the channel list of WifiHw.h, dwell times, passive flags
//   606 the scan's events and its results    <- started, then one management frame per beacon or probe answer (the frame itself,
//                                               its channel and its signal strength), then completed
//   607 the teardown                         -> the scan stopped if it still runs, the vdev deleted
#pragma once
#include <stdint.h>
#include "WifiHw.h"
#include "WifiHe.h"

namespace pianowifi {

// ------------------------------------------------------------------------------------------------------------- the codec
struct WmiWriter {
  uint8_t *buffer = nullptr;
  uint32_t capacity = 0, length = 0;
  bool overflow = false;
};

inline void wmiBegin(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t command)
{
  w = WmiWriter{buffer, capacity, 0, false};
  if (!buffer || capacity < kWmiCmdHeaderBytes) {
    w.overflow = true;
    return;
  }
  const uint32_t header = command & kWmiCmdIdMask;
  for (unsigned i = 0; i < 4; ++i) buffer[i] = uint8_t(header >> (8 * i));
  w.length = kWmiCmdHeaderBytes;
}

inline uint32_t wmiEnd(const WmiWriter &w) { return w.overflow ? 0 : w.length; }

// A TLV of `bytes` (the value's length): the value, zeroed, or null when it would not fit. The length the header carries is
// the padded one, which is what the firmware's own host writes and what lets a reader that walks by the header's length land
// on the next TLV (a value that is not a whole number of words is padded with zeros).
inline uint8_t *wmiTlv(WmiWriter &w, uint32_t tag, uint32_t bytes)
{
  if (w.overflow) return nullptr;
  const uint32_t padded = (bytes + 3u) & ~3u;
  if (padded > kWmiTlvLenMask || padded + kWmiTlvHeaderBytes > w.capacity - w.length) {
    w.overflow = true;
    return nullptr;
  }
  uint8_t *at = w.buffer + w.length;
  const uint32_t header = (padded & kWmiTlvLenMask) | (tag & 0xffffu) << kWmiTlvTagShift;
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(header >> (8 * i));
  for (uint32_t i = 0; i < padded; ++i) at[kWmiTlvHeaderBytes + i] = 0;
  w.length += kWmiTlvHeaderBytes + padded;
  return at + kWmiTlvHeaderBytes;
}

// A structure's own TLV: its header counts only the words after it, which is how the firmware reads the structures that carry
// one (the initialisation command, the resource configuration, a virtual device, a scan).
inline uint8_t *wmiStruct(WmiWriter &w, uint32_t tag, uint32_t words)
{
  return wmiTlv(w, tag, words * 4);
}

inline void wmiPut(uint8_t *at, uint32_t word, uint32_t value)
{
  if (!at) return;
  for (unsigned i = 0; i < 4; ++i) at[word * 4 + i] = uint8_t(value >> (8 * i));
}

inline uint32_t wmiGet(const uint8_t *at, uint32_t word)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[word * 4 + i]) << (8 * i);
  return v;
}

struct WmiTlvRef {
  uint32_t tag = 0, length = 0;
  const uint8_t *value = nullptr;
};

// The TLVs of an event's payload, one call each. False when there is nothing left or the next header lies about its length.
// The walk advances by exactly the length the header carries, as the firmware's own host does: a firmware that does not pad a
// value is then still read correctly, and one that does pad it counts the padding in the length.
inline bool wmiNext(const uint8_t *&at, uint32_t &left, WmiTlvRef &out)
{
  if (!at || left < kWmiTlvHeaderBytes) return false;
  const uint32_t header = wmiGet(at, 0);
  const uint32_t length = header & kWmiTlvLenMask;
  if (length + kWmiTlvHeaderBytes > left) return false;
  out.tag = header >> kWmiTlvTagShift;
  out.length = length;
  out.value = at + kWmiTlvHeaderBytes;
  at += kWmiTlvHeaderBytes + length;
  left -= kWmiTlvHeaderBytes + length;
  return true;
}

// The first TLV of a tag in an event's payload (the payload is what follows the 4-byte header).
inline const uint8_t *wmiFind(const uint8_t *payload, uint32_t length, uint32_t tag, uint32_t *size)
{
  const uint8_t *at = payload;
  uint32_t left = length;
  WmiTlvRef tlv;
  while (wmiNext(at, left, tlv))
    if (tlv.tag == tag) {
      if (size) *size = tlv.length;
      return tlv.value;
    }
  return nullptr;
}

inline uint32_t wmiEventId(const uint8_t *message, uint32_t length)
{
  return length < kWmiCmdHeaderBytes ? 0 : wmiGet(message, 0) & kWmiCmdIdMask;
}

// ------------------------------------------------------------------------------------------ 601: the service-ready event
struct WmiBandToMac {
  uint32_t pdevId = 0, startFreq = 0, endFreq = 0;
};

struct WmiHwModeRow {
  uint32_t id = 0, phyMap = 0, config = 0;
};

struct WmiMacPhyRow {
  uint32_t words = 0;
  uint32_t hwMode = 0, pdevId = 0, phyId = 0, bands = 0;
  uint32_t txChains2g = 0, rxChains2g = 0, txChains5g = 0, rxChains5g = 0;
  uint32_t low5 = 0, high5 = 0;
};

enum class WmiSupport : uint8_t { Unknown, Absent, Present };

inline const char *wmiSupportName(WmiSupport support)
{
  return support == WmiSupport::Present ? "yes" : support == WmiSupport::Absent ? "no" : "unknown";
}

struct WmiServiceReady {
  bool seen = false;
  uint32_t fwBuild = 0, phyCapability = 0, rfChains = 0, htCaps = 0, vhtCaps = 0, sysCaps = 0, memRequests = 0,
           scanChannels = 0, boardId = 0, supportedMacs = 0, dbsHwModes = 0, chainMask = 0, defaultHwMode = 0;
  uint32_t fwAbi[6] = {};
  uint32_t serviceBitmap[4] = {};
  bool bitmapSeen = false, heBitmapSeen = false, he = false, db2dbm = false;
  WmiSupport svcUsePdevId = WmiSupport::Unknown;
  WmiSupport svcReadyExt = WmiSupport::Unknown, svcReadyExt2 = WmiSupport::Unknown;
  bool svcAvailSeen = false, svcRegCcExt = false, svcPeerMetaV1 = false, svcWdsNull = false, ext2Parsed = false;
  WmiSupport svcHwModeOffload = WmiSupport::Unknown;
  WmiSupport svcNssChain = WmiSupport::Unknown, svcAggrFlag = WmiSupport::Unknown;
  uint32_t peerMetaVer = 0, extBytes = 0, ext2Bytes = 0;
  HeRadio heRadio, heRadio2g;
  uint32_t hwMode = 0, phyMap = 0, hwModeConfig = 0;
  WmiBandToMac bandToMac[4] = {};
  uint32_t bandToMacCount = 0;
  WmiHwModeRow hwModeRows[12] = {};
  uint32_t hwModeRowCount = 0;
  WmiMacPhyRow macPhyRows[16] = {};
  uint32_t macPhyRowCount = 0;
  const char *extParseErr = nullptr;
  uint32_t regCap1 = 0, regCap2 = 0, regModes = 0;
  bool regCapsSeen = false;
};

// The fields this level needs, read by their place in the structure (a firmware that sends a shorter one is not a failure: what
// is missing stays zero and the log says so).
inline bool wmiParseServiceReady(WmiServiceReady &out, const uint8_t *payload, uint32_t length)
{
  out.svcUsePdevId = out.svcReadyExt = WmiSupport::Unknown;
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagServiceReadyEvent, &size);
  if (!ev || size < 4 * 20) return false;
  out.seen = true;
  out.fwBuild = wmiGet(ev, 0);
  for (unsigned i = 0; i < 6; ++i) out.fwAbi[i] = wmiGet(ev, 1 + i);
  out.phyCapability = wmiGet(ev, 7);
  out.rfChains = wmiGet(ev, 9);
  out.htCaps = wmiGet(ev, 10);
  out.vhtCaps = wmiGet(ev, 11);
  out.sysCaps = wmiGet(ev, 15);
  out.memRequests = wmiGet(ev, 18);
  out.scanChannels = wmiGet(ev, 19);
  if (size >= 4 * 21) out.boardId = wmiGet(ev, 20);
  if (size >= 4 * 27) out.supportedMacs = wmiGet(ev, 26);
  if (size >= 4 * 29) out.dbsHwModes = wmiGet(ev, 28);
  if (size >= 4 * 30) out.chainMask = wmiGet(ev, 29);
  if (size >= 4 * 31) out.defaultHwMode = wmiGet(ev, 30);
  uint32_t bitmapSize = 0;
  const uint8_t *bitmap = wmiFind(payload, length, kWmiTagArrayUint32, &bitmapSize);
  // WMI_SERVICE_READY encodes 4 bits per 32-bit word (ath12k_wmi_service_bitmap_copy, wmi.c:679).
  out.heBitmapSeen = bitmap && bitmapSize >= 32 * 4;
  out.he = out.heBitmapSeen && (wmiGet(bitmap, kWmiSvc11ax / 4) & (1u << (kWmiSvc11ax % 4)));
  auto baseService = [&](uint32_t bit) {
    if (!bitmap || bitmapSize / 4 <= bit / 4) return WmiSupport::Unknown;
    return (wmiGet(bitmap, bit / 4) & (1u << (bit % 4))) ? WmiSupport::Present : WmiSupport::Absent;
  };
  out.svcUsePdevId = baseService(kWmiSvcUsePdevId);
  out.svcReadyExt = baseService(kWmiSvcReadyExt);
  out.bitmapSeen = bitmap && bitmapSize >= sizeof out.serviceBitmap;
  for (unsigned i = 0; i < 4; ++i) out.serviceBitmap[i] = out.bitmapSeen ? wmiGet(bitmap, i) : 0;
  return true;
}

inline bool wmiParseServiceAvailable(WmiServiceReady &out, const uint8_t *payload, uint32_t length)
{
  out.svcAvailSeen = false;
  out.svcHwModeOffload = WmiSupport::Unknown;
  unsigned fixedCount = 0, arrayCount = 0;
  out.svcReadyExt2 = out.svcNssChain = out.svcAggrFlag = WmiSupport::Unknown;
  out.db2dbm = false;
  out.svcRegCcExt = false;
  out.svcPeerMetaV1 = false;
  out.svcWdsNull = false;
  const uint8_t *p = payload;
  uint32_t left = length;
  WmiTlvRef t;
  while (wmiNext(p, left, t)) {
    if (t.tag == kWmiTagServiceAvailableEvent) {
      ++fixedCount;
      if (t.length >= 20) {
        // Four 32-bit words for services 128..255 follow the fixed event's first word.
        auto extService = [&](uint32_t bit) {
          const unsigned off = bit - kWmiSvcMaxBase;
          return (wmiGet(t.value, 1 + off / 32) & (1u << (off % 32))) ? WmiSupport::Present : WmiSupport::Absent;
        };
        out.svcNssChain = extService(kWmiSvcNssChain);
        out.db2dbm = extService(kWmiSvcDb2Dbm) == WmiSupport::Present;
        out.svcReadyExt2 = extService(kWmiSvcReadyExt2);
        out.svcAvailSeen = true;
      }
    } else if (t.tag == kWmiTagArrayUint32) {
      ++arrayCount;
      const uint32_t words = t.length / 4;
      auto hasExt2 = [&](uint32_t bit) -> bool {
        if (bit < kWmiSvcMaxExt) return false;
        const uint32_t off = bit - kWmiSvcMaxExt;
        return off / 32 < words && ((wmiGet(t.value, off / 32) >> (off % 32)) & 1u) != 0;
      };
      if (!(t.length & 3u) && (kWmiSvcHwModeOffload - kWmiSvcMaxExt) / 32 < words)
        out.svcHwModeOffload = hasExt2(kWmiSvcHwModeOffload) ? WmiSupport::Present : WmiSupport::Absent;
      if (hasExt2(kWmiSvcRegCcExt)) out.svcRegCcExt = true;
      if (hasExt2(kWmiSvcPeerMetadataV1aV1b)) out.svcPeerMetaV1 = true;
      if (hasExt2(kWmiSvcWdsNullFrame)) out.svcWdsNull = true;
      if ((kWmiSvcAggrFlag - kWmiSvcMaxExt) / 32 < words)
        out.svcAggrFlag = hasExt2(kWmiSvcAggrFlag) ? WmiSupport::Present : WmiSupport::Absent;
      out.svcAvailSeen = true;
    }
  }
  // A missing or ambiguous bitmap cannot authorize a host-initiated mode change.
  if (left || fixedCount != 1 || arrayCount != 1 || out.svcReadyExt2 == WmiSupport::Unknown)
    out.svcHwModeOffload = WmiSupport::Unknown;
  return out.svcAvailSeen;
}

inline bool wmiParseServiceReadyExt2(WmiServiceReady &out, const uint8_t *payload, uint32_t length)
{
  const uint8_t *ev = nullptr;
  uint32_t left = length;
  WmiTlvRef tlv;
  while (wmiNext(payload, left, tlv)) {
    if (tlv.tag != kWmiTagServiceReadyExt2Event) continue;
    if (ev || tlv.length < 8 * 4 || (tlv.length & 3u)) return false;
    ev = tlv.value;
  }
  if (!ev || left) return false;
  out.ext2Bytes = length;
  out.peerMetaVer = wmiGet(ev, 7) & 3u;
  out.ext2Parsed = true;
  return true;
}

// Parses WMI_SERVICE_READY_EXT_EVENT topology, band-to-MAC ranges, 5 GHz MAC/PHY HE capabilities and matching HAL reg bounds
// (ath12k_wmi_svc_rdy_ext_parse, wmi.c:4889-5042). Returns nullptr on valid HE radio or a short diagnostic token.
inline const char *wmiParseServiceReadyExt(WmiServiceReady &out, const uint8_t *payload, uint32_t length)
{
  out.heRadio = {};
  out.heRadio2g = {};
  out.hwMode = out.phyMap = out.hwModeConfig = 0;
  out.regCap1 = out.regCap2 = out.regModes = 0;
  out.regCapsSeen = false;
  out.bandToMacCount = 0;
  out.hwModeRowCount = 0;
  out.macPhyRowCount = 0;
  out.extBytes = length;
  out.extParseErr = nullptr;

  WmiTlvRef fixed, modesTlv, regTlv, arrays[3];
  uint32_t arrayCount = 0;
  const uint8_t *p = payload;
  uint32_t left = length;
  WmiTlvRef t;
  while (wmiNext(p, left, t)) {
    if (t.tag == kWmiTagArrayStruct) {
      if (arrayCount < 3) arrays[arrayCount] = t;
      ++arrayCount;
    } else if (t.tag == kWmiTagServiceReadyExtEvent) {
      if (fixed.value) return "duplicate_header";
      fixed = t;
    } else if (t.tag == kWmiTagSocMacPhyHwModeCaps) {
      if (modesTlv.value) return "duplicate_header";
      modesTlv = t;
    } else if (t.tag == kWmiTagSocHalRegCapabilities) {
      if (regTlv.value) return "duplicate_header";
      regTlv = t;
    }
  }
  if (left || !fixed.value || fixed.length < 8 || (fixed.length & 3u)) return "bad_ext";
  if (!modesTlv.value || !regTlv.value || arrayCount < 3) return "no_topology";
  if (modesTlv.length < 8 || regTlv.length < 4 || ((modesTlv.length | regTlv.length) & 3u)) return "bad_topology";

  const uint32_t modes = wmiGet(modesTlv.value, 0);
  const uint32_t phys = wmiGet(regTlv.value, 0);
  if (!phys || phys > 32) return "physical_count";

  // Stock qca_cld3_kiwi_v2.ko init_deinit_populate_hw_mode_capability (.rodata+0x1dc938):
  // Stock applies this priority only for preference 12. This selects a capability row for parsing,
  // not the active radio mode. Preference 11 skips selection in the stock path.
  constexpr unsigned kRank[] = {6, 2, 5, 4, 1, 3, 7, 0, 8, 9, 10, 11};
  unsigned best = sizeof kRank / sizeof kRank[0];
  uint32_t modeRows = 0, totalMacs = 0, knownModes = 0;
  const uint8_t *ap = arrays[0].value;
  uint32_t al = arrays[0].length;
  WmiTlvRef row;
  while (wmiNext(ap, al, row)) {
    if (row.tag != kWmiTagHwModeCapabilities || (row.length & 3u) || row.length < 12) return "mode_row";
    ++modeRows;
    const uint32_t map = wmiGet(row.value, 1);
    if (!map) return "empty_phy_map";
    totalMacs += unsigned(__builtin_popcount(map));
    const uint32_t id = wmiGet(row.value, 0);
    const uint32_t cfg = wmiGet(row.value, 2);
    if (out.hwModeRowCount < 12) out.hwModeRows[out.hwModeRowCount++] = WmiHwModeRow{id, map, cfg};
    if (id < sizeof kRank / sizeof kRank[0]) {
      if (knownModes & (1u << id)) return "duplicate_mode";
      knownModes |= 1u << id;
      if (kRank[id] < best) {
        best = kRank[id];
        out.hwMode = id;
        out.phyMap = map;
        out.hwModeConfig = cfg;
      }
    }
  }
  if (al || modeRows != modes || !out.phyMap) return "mode_count";

  struct MacRow {
    uint32_t pdevId = 0, phyId = 0, bands = 0;
  };
  MacRow macs[4] = {};
  uint32_t macCount = 0;
  WmiTlvRef candidate, candidate2g, reg2g;
  PhyFreqRange candidateRange;
  uint32_t macRows = 0, seenPhys = 0, bestPhy = 0, bestPhy2g = 0;
  ap = arrays[1].value;
  al = arrays[1].length;
  while (wmiNext(ap, al, row)) {
    if (row.tag != kWmiTagMacPhyCapabilities || (row.length & 3u) || row.length < 5 * 4) return "mac_row";
    ++macRows;
    const uint32_t pdevId = wmiMacPhyTargetPdev(row.value);
    if (out.macPhyRowCount < 16) {
      WmiMacPhyRow mr;
      mr.words = row.length / 4;
      mr.hwMode = wmiGet(row.value, 0);
      mr.pdevId = pdevId;
      mr.phyId = wmiGet(row.value, 2);
      mr.bands = wmiGet(row.value, 4);
      if (mr.words > kMacPhyTxMask2g) mr.txChains2g = wmiGet(row.value, kMacPhyTxMask2g);
      if (mr.words > kMacPhyRxMask2g) mr.rxChains2g = wmiGet(row.value, kMacPhyRxMask2g);
      if (mr.words > kMacPhyTxMask5g) mr.txChains5g = wmiGet(row.value, kMacPhyTxMask5g);
      if (mr.words > kMacPhyRxMask5g) mr.rxChains5g = wmiGet(row.value, kMacPhyRxMask5g);
      if (mr.words > 56) mr.low5 = wmiGet(row.value, 56);
      if (mr.words > 57) mr.high5 = wmiGet(row.value, 57);
      out.macPhyRows[out.macPhyRowCount++] = mr;
    }
    if (wmiGet(row.value, 0) != out.hwMode) continue;
    const uint32_t id = wmiGet(row.value, 2);
    if (id >= phys || !(out.phyMap & (1u << id)) || (seenPhys & (1u << id))) return "mac_phy_id";
    seenPhys |= 1u << id;
    const uint32_t bands = wmiGet(row.value, 4);
    if (macCount < 4) macs[macCount++] = MacRow{pdevId, id, bands};
    if ((bands & 1u) && (!candidate2g.value || id > bestPhy2g)) {
      bestPhy2g = id;
      candidate2g = row;
    }
    if (!(bands & 2u)) continue;  // WMI_HOST_WLAN_5GHZ_CAP = BIT(1)
    const PhyFreqRange range{row.length >= 57 * 4 ? wmiGet(row.value, 56) : 0,
                             row.length >= 58 * 4 ? wmiGet(row.value, 57) : 0};
    if (range.high && range.low > range.high) return "mac_range";
    // Exclude 6 GHz-only physical MACs sharing the 5 GHz band flag.
    if (range.low > 5920 || (range.high && range.high < 4900)) continue;
    if (!candidate.value || id > bestPhy) {
      bestPhy = id;
      candidate = row;
      candidateRange = range;
    }
  }
  if (al || macRows != totalMacs || seenPhys != out.phyMap) return "mac_count";

  WmiTlvRef reg;
  uint32_t regRows = 0, regSeen = 0;
  ap = arrays[2].value;
  al = arrays[2].length;
  while (wmiNext(ap, al, row)) {
    if (row.tag != kWmiTagHalRegCapabilitiesExt || (row.length & 3u) || row.length < 10 * 4) return "reg_row";
    ++regRows;
    const uint32_t id = wmiGet(row.value, 0);
    if (id >= phys || (regSeen & (1u << id))) return "reg_phy_id";
    regSeen |= 1u << id;
    const uint32_t low2 = wmiGet(row.value, 6), high2 = wmiGet(row.value, 7);
    const uint32_t low5 = wmiGet(row.value, 8), high5 = wmiGet(row.value, 9);
    for (uint32_t k = 0; k < macCount; ++k) {
      if (macs[k].phyId != id) continue;
      uint32_t sf = 0, ef = 0;
      switch (macs[k].bands & 3u) {
      case 1u: sf = low2; ef = high2; break;
      case 2u: sf = low5; ef = high5; break;
      case 3u: sf = low2; ef = high5; break;
      default: break;
      }
      out.bandToMac[k] = WmiBandToMac{macs[k].pdevId, sf, ef};
    }
    if (candidate.value && id == bestPhy) reg = row;
    if (candidate2g.value && id == bestPhy2g) reg2g = row;
  }
  if (al || regRows != phys) return "reg_count";
  out.bandToMacCount = macCount;
  if (!candidate.value) return "no_5g";
  if (!reg.value) return "no_matching_reg";

  out.regCap1 = wmiGet(reg.value, 3);
  out.regCap2 = wmiGet(reg.value, 4);
  out.regModes = wmiGet(reg.value, 5);
  out.regCapsSeen = true;
  const char *err = wmiHeRadioCaps(out.heRadio, candidate.value, candidate.length);
  out.heRadio.macRange = candidateRange;
  out.heRadio.halRange = {wmiGet(reg.value, 8), wmiGet(reg.value, 9)};
  if (candidate2g.value && reg2g.value) {
    if (wmiHeRadioCaps2g(out.heRadio2g, candidate2g.value, candidate2g.length)) out.heRadio2g = {};
    else out.heRadio2g.halRange = {wmiGet(reg2g.value, 6), wmiGet(reg2g.value, 7)};
  }
  return err;
}

// ------------------------------------------------------------------------------------- 602: the host's initialisation
// The resource configuration is written as a whole: every word of this chip's entry that has a value, and zero for the rest (a
// firmware of another build may read further into the structure, and a zero is what its own host would send there).
inline void wmiBuildResourceConfig(uint8_t *cfg, uint32_t chainMask, uint32_t peerMetaVer = 0,
                                   uint32_t hostSvcFlags = kWmiCfgHostSvcFlagsBase, uint32_t extraFlags2 = 0,
                                   uint32_t w53 = kWmiCfgUsePdevId, uint32_t w54 = 0, uint32_t extraFlag1 = 0,
                                   uint32_t w56 = kWmiCfgPeerMapUnmapVersion)
{
  if (!cfg) return;
  const uint32_t chains = chainMask ? chainMask : 3u;
  wmiPut(cfg, 0, kWmiCfgNumVdevs);
  wmiPut(cfg, 1, kWmiCfgNumPeers);
  wmiPut(cfg, 2, kWmiCfgNumOffloadPeers);
  wmiPut(cfg, 3, kWmiCfgNumOffloadReorderBuffs);
  wmiPut(cfg, 4, kWmiCfgNumPeerKeys);
  wmiPut(cfg, 5, kWmiCfgNumTids);
  wmiPut(cfg, 6, kWmiCfgAstSkidLimit);
  wmiPut(cfg, 7, chains);
  wmiPut(cfg, 8, chains);
  wmiPut(cfg, 9, kWmiCfgRxTimeoutLoPri);
  wmiPut(cfg, 10, kWmiCfgRxTimeoutLoPri);
  wmiPut(cfg, 11, kWmiCfgRxTimeoutLoPri);
  wmiPut(cfg, 12, kWmiCfgRxTimeoutHiPri);
  wmiPut(cfg, 13, kWmiCfgDecapModeEthernet);
  wmiPut(cfg, 14, kWmiCfgScanMaxPending);
  wmiPut(cfg, 15, kWmiCfgBmissOffloadMaxVdev);
  wmiPut(cfg, 16, kWmiCfgRoamOffloadMaxVdev);
  wmiPut(cfg, 17, kWmiCfgRoamOffloadMaxApProfiles);
  wmiPut(cfg, 21, kWmiCfgTxDbgLogSize);
  wmiPut(cfg, 26, kWmiCfgVowConfig);
  wmiPut(cfg, 27, kWmiCfgGtkOffloadMaxVdev);
  wmiPut(cfg, 28, kWmiCfgNumMsduDesc);
  wmiPut(cfg, 29, kWmiCfgMaxFragEntries);
  wmiPut(cfg, 30, kWmiCfgNumTdlsVdevs);
  wmiPut(cfg, 31, kWmiCfgNumTdlsConnTableEntries);
  wmiPut(cfg, 32, kWmiCfgBeaconTxOffloadMaxVdev);
  wmiPut(cfg, 33, kWmiCfgNumMulticastFilterEntries);
  wmiPut(cfg, 34, kWmiCfgNumWowFilters);
  wmiPut(cfg, 35, kWmiCfgNumKeepAlivePattern);
  wmiPut(cfg, 37, kWmiCfgMaxTdlsSleepSta);
  wmiPut(cfg, 38, kWmiCfgMaxTdlsBufferSta);
  wmiPut(cfg, 40, kWmiCfgNumOcbVdevs);
  wmiPut(cfg, 41, kWmiCfgNumOcbChannels);
  wmiPut(cfg, 42, kWmiCfgNumOcbSchedules);
  wmiPut(cfg, 43, kWmiCfgFlag1 | extraFlag1);
  wmiPut(cfg, 53, w53);
  wmiPut(cfg, 54, w54);
  wmiPut(cfg, 56, w56);
  wmiPut(cfg, 59, kWmiCfgMaxBssidRxFilters);
  wmiPut(cfg, 62, kWmiCfgNumMaxStaVdevs);
  wmiPut(cfg, 67, kWmiCfgFlags2 | ((peerMetaVer & 3u) << kWmiCfgFlags2PeerMetaShift) | extraFlags2);
  wmiPut(cfg, 68, hostSvcFlags);
  wmiPut(cfg, 69, kWmiCfgMaxRnrNeighbours);
  wmiPut(cfg, 80, kWmiCfgNumMaxActiveVdevs);
  wmiPut(cfg, 81, kWmiCfgNumMaxMloLinkPerBss);
}

// Opt-in exact 83-word wmi_resource_config captured live from rooted stock Android (Mission con_mode=0, cfg[13]=2 ETHERNET).
inline void wmiBuildResourceConfigStockLive(uint8_t *cfg, uint32_t chainMask)
{
  if (!cfg) return;
  const uint32_t chains = chainMask ? chainMask : 3u;
  static constexpr uint32_t kStockLive[kWmiResourceConfigWords] = {
      5,          0x11, 3,    3, 2,    0x22, 0x10, 3,          3,    100,  // 0..9
      100,        100,  40,   2, 8,    4,    3,    8,          0,    0,    // 10..19
      0,          0x400, 0,   0, 0,    0,    0,    3,          0x420, 2,   // 20..29
      2,          8,    3,    0x20, 6, 6,    0,    1,          1,    0,    // 30..39
      1,          2,    2,    0x80080600u, 0, 0, 0, 0,          0,    0,    // 40..49
      0,          0,    0,    1, 7,    0x10, 0x32, 0,          2,    0x20, // 50..59
      0,          0xffffffffu, 4, 5, 0, 0,   0,    0x40e0,     0x407b, 0x10, // 60..69
      0,          0,    8,    1, 0,    0,    0,    0,          0,    0,    // 70..79
      4,          2,    0,                                                 // 80..82
  };
  for (uint32_t i = 0; i < kWmiResourceConfigWords; ++i) wmiPut(cfg, i, kStockLive[i]);
  wmiPut(cfg, 7, chains);
  wmiPut(cfg, 8, chains);
}

// A ranked row describes a capability candidate. Mode 11 suppresses both the mode TLVs and legacy setup.
inline bool wmiSkipLegacyPdevSetup(const WmiServiceReady &caps)
{
  return caps.ext2Parsed || (caps.bandToMacCount && caps.hwMode != 0);
}

inline bool wmiInitIncludesMode(const WmiServiceReady &caps)
{
  return !caps.ext2Parsed && caps.bandToMacCount && caps.hwMode > 0 && caps.hwMode < 11;
}

// Kiwi policy_mgr_get_matching_hw_mode_index returns the packed MAC_PHY ID, not the table ordinal.
// Only the Boot 59 DBS topology has been audited. In particular, do not truncate the SBS ID 8.
constexpr uint32_t kKiwiDbsMode = 5;
inline bool wmiHasKiwiDbs(const WmiServiceReady &c)
{
  return c.ext2Parsed && !c.extParseErr && c.svcReadyExt2 == WmiSupport::Present &&
         c.svcHwModeOffload == WmiSupport::Absent &&
         c.hwMode == kKiwiDbsMode && c.hwModeConfig == 5 && c.phyMap == 3 &&
         c.bandToMacCount == 2 && c.bandToMac[0].pdevId == 1 && c.bandToMac[1].pdevId == 2;
}

// Kiwi evt_attr_list 0x4010: fixed 20 B including header, then an array of VDEV mappings.
// This probe runs before VDEV_CREATE, so only an absent or empty array is meaningful.
inline bool wmiKiwiDbsResponse(const uint8_t *payload, uint32_t length, uint32_t &status, uint32_t &mode)
{
  WmiTlvRef fixed, array;
  if (!wmiNext(payload, length, fixed) || fixed.tag != kWmiTagPdevSetHwModeResp || fixed.length != 16 ||
      wmiGet(fixed.value, 0) != kWmiPdevIdSoc || wmiGet(fixed.value, 3) != 0)
    return false;
  if (length) {
    if (!wmiNext(payload, length, array) || array.tag != kWmiTagArrayStruct || array.length || length) return false;
  }
  status = wmiGet(fixed.value, 1);
  mode = wmiGet(fixed.value, 2);
  return true;
}

// The initialisation command matching mobile `qcacld-3.0` (`init_cmd_send_tlv` / `wmi_copy_resource_config`):
// echoes the firmware's `host_abi_vers`, 83-word (`0x14c` bytes) `wmi_resource_config`, empty `host_mem_chunks`,
// and omits `0x203`/`0x24b` on the port's EXT2 path.
// Stock omits these TLVs for preference 11. Neither omission establishes the active radio mode.
inline uint32_t wmiBuildInit(WmiWriter &w, uint8_t *buffer, uint32_t capacity, const WmiServiceReady &caps,
                             uint32_t chainMask, uint32_t w53 = kWmiCfgUsePdevId, uint32_t w54 = 0u,
                             uint32_t initExt = 0u)
{
  wmiBegin(w, buffer, capacity, kWmiCmdInit);
  uint8_t *fixed = wmiStruct(w, kWmiTagInitCmd, 7);
  if (fixed) {
    if (caps.fwAbi[0] || caps.fwAbi[2])
      for (unsigned i = 0; i < 6; ++i) wmiPut(fixed, i, caps.fwAbi[i]);
    wmiPut(fixed, 6, 0);
  }
  const uint32_t peerMetaVer = caps.svcPeerMetaV1 ? kWmiPeerMetaV1a : (caps.peerMetaVer & 3u);
  uint32_t extraFlag1 = 0u;
  if (initExt & kWmiInitExtFlag1PeerMap) extraFlag1 |= kWmiCfgFlag1PeerMapV2 | kWmiCfgFlag1PeerUnmapResp;
  if (initExt & kWmiInitExtFlag1Full) extraFlag1 |= kWmiCfgFlag1KiwiExt;
  const uint32_t w56 = (initExt & kWmiInitExtW56) ? kWmiCfgW56KiwiStock : kWmiCfgPeerMapUnmapVersion;
  const uint32_t hostSvcFlags = kWmiCfgHostSvcFlagsBase | (caps.svcRegCcExt ? kWmiCfgHostSvcRegCcExt : 0u) |
                                ((initExt & kWmiInitExtHostSvc) ? kWmiCfgHostSvcKiwiExt : 0u);
  uint8_t *cfg = wmiStruct(w, kWmiTagResourceConfig, kWmiResourceConfigWords);
  // init_deinit_chainmask_config replaces both early defaults from SERVICE_READY before EXT/EXT2.
  if (initExt & kWmiInitExtStockLive)
    wmiBuildResourceConfigStockLive(cfg, chainMask);
  else
    wmiBuildResourceConfig(cfg, chainMask, peerMetaVer, hostSvcFlags, 0u, w53, w54, extraFlag1, w56);
  (void)wmiTlv(w, kWmiTagArrayStruct, 0);             // no memory chunks
  if (wmiInitIncludesMode(caps)) {
    uint8_t *hwm = wmiStruct(w, kWmiTagPdevSetHwModeCmd, 3);
    if (hwm) {
      wmiPut(hwm, 0, kWmiPdevIdSoc);
      wmiPut(hwm, 1, caps.hwMode);
      wmiPut(hwm, 2, caps.bandToMacCount);
    }
    uint8_t *bands = wmiTlv(w, kWmiTagArrayStruct, caps.bandToMacCount * 16u);
    if (bands) {
      for (uint32_t i = 0; i < caps.bandToMacCount; ++i) {
        uint8_t *entry = bands + i * 16u;
        const uint32_t header = (3u * 4u) | (uint32_t(kWmiTagPdevBandToMac) << kWmiTlvTagShift);
        for (unsigned b = 0; b < 4; ++b) entry[b] = uint8_t(header >> (8 * b));
        wmiPut(entry + 4, 0, caps.bandToMac[i].pdevId);
        wmiPut(entry + 4, 1, caps.bandToMac[i].startFreq);
        wmiPut(entry + 4, 2, caps.bandToMac[i].endFreq);
      }
    }
  }
  return wmiEnd(w);
}

inline uint32_t wmiBuildInit(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t chainMask)
{
  const WmiServiceReady empty;
  return wmiBuildInit(w, buffer, capacity, empty, chainMask);
}

// ------------------------------------------------------------------------------------------------- 603: the ready event
struct WmiReady {
  bool seen = false;
  uint8_t mac[6] = {};
  uint8_t extraMac[6] = {};      // the first of the addresses the array behind the event carries, when there is one
  bool extraMacSeen = false;
  uint32_t status = 0, dscpTables = 0, extraMacs = 0, totalPeers = 0, maxAstIndex = 0;
};

// An address is usable for a virtual device when it is neither all zeros nor a group address (bit 0 of its first byte).
inline bool wmiMacUsable(const uint8_t *mac)
{
  if (!mac || (mac[0] & 1)) return false;
  for (unsigned i = 0; i < 6; ++i)
    if (mac[i]) return true;
  return false;
}

inline bool wmiParseReady(WmiReady &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagReadyEvent, &size);
  if (!ev || size < 4 * 13) return false;
  out.seen = true;
  for (unsigned i = 0; i < 6; ++i) out.mac[i] = ev[24 + i];
  out.status = wmiGet(ev, 8);
  out.dscpTables = wmiGet(ev, 9);
  out.extraMacs = wmiGet(ev, 10);
  out.totalPeers = wmiGet(ev, 11);
  if (size >= 4 * 14) out.maxAstIndex = wmiGet(ev, 13);
  // Behind the event the firmware may carry an array of addresses (as many as word 10 says). This chip's own host only uses
  // them when it has more than one radio, but on this unit the event's own address is all zeros and one such address is
  // announced, so it is read here and used when it is usable (P22, docs §10.27).
  if (out.extraMacs) {
    uint32_t arraySize = 0;
    const uint8_t *array = wmiFind(payload, length, kWmiTagArrayFixedStruct, &arraySize);
    if (array && arraySize >= 8) {
      for (unsigned i = 0; i < 6; ++i) out.extraMac[i] = array[i];
      out.extraMacSeen = wmiMacUsable(out.extraMac);
    }
  }
  return true;
}

// ------------------------------------------------------------------------------- 604: a station virtual device, and its end
// Kiwi's STA profile limits each band separately, with the same count for TX and RX within a band.
struct WmiVdevNss {
  uint32_t twoG = 2, fiveG = 2;
  uint32_t forBand(bool band5) const { return (band5 ? fiveG : twoG) <= 1 ? 1u : 2u; }
};

// The fixed structure is eleven words, followed by one stream entry per band.
inline uint32_t wmiBuildVdevCreateTyped(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t vdevId, uint32_t type,
                                        uint32_t subtype, const uint8_t *mac, uint32_t pdevId, WmiVdevNss nss)
{
  wmiBegin(w, buffer, capacity, kWmiCmdVdevCreate);
  uint8_t *cmd = wmiStruct(w, kWmiTagVdevCreateCmd, 11);
  if (cmd) {
    wmiPut(cmd, 0, vdevId);
    wmiPut(cmd, 1, type);
    wmiPut(cmd, 2, subtype);
    for (unsigned i = 0; i < 6; ++i) cmd[3 * 4 + i] = mac ? mac[i] : 0;
    wmiPut(cmd, 5, kWmiBandCount);
    wmiPut(cmd, 6, pdevId);
    wmiPut(cmd, 9, 0);                            // the statistics identifier is not valid
    wmiPut(cmd, 10, kWmiVdevStatsIdInvalid);
  }
  // One stream entry per band inside an array of structures; each entry carries its own TLV header, as a structure in an array
  // of structures does.
  uint8_t *array = wmiTlv(w, kWmiTagArrayStruct, kWmiBandCount * 4 * 4);
  if (array)
    for (uint32_t band = 0; band < kWmiBandCount; ++band) {
      uint8_t *entry = array + band * 16;
      const uint32_t header = 3 * 4 | (uint32_t(kWmiTagVdevTxrxStreams) & 0xffffu) << kWmiTlvTagShift;
      for (unsigned i = 0; i < 4; ++i) entry[i] = uint8_t(header >> (8 * i));
      wmiPut(entry + 4, 0, band);
      wmiPut(entry + 4, 1, nss.forBand(band == 1));
      wmiPut(entry + 4, 2, nss.forBand(band == 1));
    }
  (void)wmiTlv(w, kWmiTagArrayStruct, 0);   // trailing MLO links array (empty for non-MLO vdev_create_add_mlo_params)
  return wmiEnd(w);
}

inline uint32_t wmiBuildVdevCreate(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t vdevId, const uint8_t *mac,
                                   uint32_t pdevId, WmiVdevNss nss)
{
  return wmiBuildVdevCreateTyped(w, buffer, capacity, vdevId, kWmiVdevTypeStation, kWmiVdevSubtypeNone, mac, pdevId, nss);
}

inline uint32_t wmiBuildVdevDelete(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t vdevId)
{
  wmiBegin(w, buffer, capacity, kWmiCmdVdevDelete);
  uint8_t *cmd = wmiStruct(w, kWmiTagVdevDeleteCmd, 1);
  if (cmd) wmiPut(cmd, 0, vdevId);
  return wmiEnd(w);
}

struct WmiParamPair {
  uint32_t id = 0, value = 0;
};

// Stock Kiwi WMI 0x1d01f (send_multi_pdev_vdev_set_param_cmd_tlv): fixed 2-word header + array of (tag 0x430, id, val).
inline uint32_t wmiBuildMultiSetParam(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t isVdev, uint32_t id,
                                      const WmiParamPair *pairs, uint32_t count)
{
  if (count && !pairs) return 0;
  wmiBegin(w, buffer, capacity, kWmiCmdPdevVdevMultiSetParam);
  uint8_t *cmd = wmiStruct(w, kWmiTagMultiPdevVdevSetParamCmd, 2);
  if (cmd) {
    wmiPut(cmd, 0, isVdev);
    wmiPut(cmd, 1, id);
  }
  uint8_t *arr = wmiTlv(w, kWmiTagArrayStruct, count * 12u);
  if (arr) {
    const uint32_t entryHdr = 8u | ((uint32_t(kWmiTagMultiParamEntry) & 0xffffu) << kWmiTlvTagShift);
    for (uint32_t i = 0; i < count; ++i) {
      uint8_t *entry = arr + i * 12u;
      wmiPut(entry, 0, entryHdr);
      wmiPut(entry, 1, pairs[i].id);
      wmiPut(entry, 2, pairs[i].value);
    }
  }
  return wmiEnd(w);
}

// Stock Kiwi WMI 0x401f (send_pdev_set_dual_mac_config_cmd_tlv).
inline uint32_t wmiBuildDualMacConfig(WmiWriter &w, uint8_t *buffer, uint32_t capacity, uint32_t pdevId, uint32_t scanCfg,
                                      uint32_t fwModeCfg)
{
  wmiBegin(w, buffer, capacity, kWmiCmdPdevSetDualMacConfig);
  uint8_t *cmd = wmiStruct(w, kWmiTagPdevSetDualMacConfigCmd, 3);
  if (cmd) {
    wmiPut(cmd, 0, pdevId);
    wmiPut(cmd, 1, scanCfg);
    wmiPut(cmd, 2, fwModeCfg);
  }
  return wmiEnd(w);
}

// ------------------------------------------------------------------------------------------------ 605: a passive scan
// Basic and extended rates for a 2.4 GHz probe, in 500 kb/s units.
inline constexpr uint8_t kProbeIes24[] = {kDot11ElementRates, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24,
                                          kDot11ElementExtRates, 4, 0x30, 0x48, 0x60, 0x6c};
// A name an active scan's probes carry, as the start-scan command lays it out: its length, then 32 bytes.
struct WmiScanName {
  uint32_t length = 0;
  uint8_t bytes[kSsidMax] = {};
};
struct WmiScanRequest {
  uint32_t scanId = kWmiScanId, requestorId = kWmiScanRequestorId, vdevId = 0;
  uint32_t channels[kAssocChannelCount] = {};   // the static table's 22, or every channel of the regulatory list (P23b)
  uint32_t channelCount = 0;
  bool passive = true;
  uint32_t dwellActiveMs = kWmiScanDwellActiveMs, dwellPassiveMs = kWmiScanDwellPassiveMs;
  uint32_t maxScanTimeMs = kWmiScanMaxTimeMs;
  // An active scan's directed probes (level 7, networks that hide their name): either a multi-SSID list
  // (`ssids`/`ssidCount`) or a single inline `ssid`/`ssidLength`.
  const WmiScanName *ssids = nullptr;
  uint32_t ssidCount = 0;
  uint8_t ssid[kSsidMax] = {};
  uint32_t ssidLength = 0;
  uint8_t bssid[6] = {};
  bool hasBssid = false;
  const uint8_t *extraIe = nullptr;
  uint32_t extraIeLength = 0;
};

// The channel list this level scans: the 2.4 GHz band, then the 5 GHz band's channels that need no radar detection.
inline void wmiScanChannels(WmiScanRequest &request, bool with5GHz)
{
  request.channelCount = 0;
  for (uint32_t f : kScanChannels24) request.channels[request.channelCount++] = f;
  if (!with5GHz) return;
  for (uint32_t f : kScanChannels5) request.channels[request.channelCount++] = f;
}

// The start-scan command: the fixed structure (34 words, of which this level sets the identifiers, the dwell times and the
// flags), then the channel list as an array of 32-bit frequencies, then two empty arrays (no identifier to look for, no address
// to look for) and one empty array of extra elements — all four are written even when empty, as the firmware reads them by
// position.
inline uint32_t wmiBuildStartScan(WmiWriter &w, uint8_t *buffer, uint32_t capacity, const WmiScanRequest &request)
{
  wmiBegin(w, buffer, capacity, kWmiCmdStartScan);
  uint8_t *cmd = wmiStruct(w, kWmiTagStartScanCmd, kWmiStartScanWords);
  if (cmd) {
    wmiPut(cmd, 0, request.scanId);
    wmiPut(cmd, 1, request.requestorId);
    wmiPut(cmd, 2, request.vdevId);
    wmiPut(cmd, 3, kWmiScanPriorityZero);
    wmiPut(cmd, 4, kWmiScanEvStarted | kWmiScanEvCompleted | kWmiScanEvBssChannel | kWmiScanEvForeignChannel |
                       kWmiScanEvDequeued);
    wmiPut(cmd, 5, request.dwellActiveMs);
    wmiPut(cmd, 6, request.dwellPassiveMs);
    wmiPut(cmd, 7, kWmiScanMinRestMs);
    wmiPut(cmd, 8, kWmiScanMaxRestMs);
    wmiPut(cmd, 12, request.maxScanTimeMs);
    wmiPut(cmd, 13, kWmiScanProbeDelayMs);
    wmiPut(cmd, 14, (request.passive ? kWmiScanFlagPassive : 0u) | kWmiScanFlagChanStatEvent);
    wmiPut(cmd, 16, request.channelCount);
    wmiPut(cmd, 17, 1);                        // one address to look for, the broadcast one below (this firmware's own host
                                               // always sends it, so that a later active scan's probes carry it)
    const uint32_t nameCount = (request.ssids && request.ssidCount) ? request.ssidCount : (request.ssidLength ? 1u : 0u);
    wmiPut(cmd, 18, nameCount);                // networks asked for by name (directed probes), or none
    wmiPut(cmd, 19, request.extraIe ? request.extraIeLength : 0u);   // the elements added to a probe (their real length)
    wmiPut(cmd, 20, 0);                        // and no probe repeats
    wmiPut(cmd, 35, kWmiScanDwellActive2GhzMs);   // none of its own for the 2.4 GHz band: it takes the general one
    wmiPut(cmd, 36, kWmiScanDwell6GhzMs);         // and the 6 GHz band's two, which this scan never reaches
    wmiPut(cmd, 37, kWmiScanDwell6GhzMs);
  }
  uint8_t *channels = wmiTlv(w, kWmiTagArrayUint32, request.channelCount * 4);
  if (channels)
    for (uint32_t i = 0; i < request.channelCount; ++i) wmiPut(channels, i, request.channels[i]);
  // the names to look for: none, multi-SSID array, or single inline {length word, 32 bytes}
  const uint32_t nameCount = (request.ssids && request.ssidCount) ? request.ssidCount : (request.ssidLength ? 1u : 0u);
  uint8_t *names = wmiTlv(w, kWmiTagArrayFixedStruct, nameCount * (4u + kSsidMax));
  if (names && nameCount) {
    if (request.ssids && request.ssidCount) {
      for (uint32_t k = 0; k < request.ssidCount; ++k) {
        const WmiScanName &n = request.ssids[k];
        uint8_t *at = names + k * (4u + kSsidMax);
        const uint32_t len = n.length <= kSsidMax ? n.length : kSsidMax;
        wmiPut(at, 0, len);
        for (uint32_t i = 0; i < len; ++i) at[4 + i] = n.bytes[i];
      }
    } else if (request.ssidLength) {
      const uint32_t len = request.ssidLength <= kSsidMax ? request.ssidLength : kSsidMax;
      wmiPut(names, 0, len);
      for (uint32_t i = 0; i < len; ++i) names[4 + i] = request.ssid[i];
    }
  }
  uint8_t *bssid = wmiTlv(w, kWmiTagArrayFixedStruct, 8);   // one address entry: six bytes and two of padding
  if (bssid) {
    if (request.hasBssid) {
      for (unsigned i = 0; i < 6; ++i) bssid[i] = request.bssid[i];
      bssid[6] = 0;
      bssid[7] = 0;
    } else {
      for (unsigned i = 0; i < 6; ++i) bssid[i] = 0xff;
    }
  }
  // the elements to add to a probe: none, or the request's (padded to a whole word; the fixed structure has their length)
  const uint32_t ieBytes = request.extraIe ? request.extraIeLength : 0u;
  uint8_t *ies = wmiTlv(w, kWmiTagArrayByte, ieBytes);
  if (ies)
    for (uint32_t i = 0; i < ieBytes; ++i) ies[i] = request.extraIe[i];
  (void)wmiTlv(w, kWmiTagArrayStruct, 0);
  (void)wmiTlv(w, kWmiTagArrayByte, 0);
  (void)wmiTlv(w, kWmiTagArrayFixedStruct, 0);
  (void)wmiTlv(w, kWmiTagArrayFixedStruct, 0);
  return wmiEnd(w);
}

inline uint32_t wmiBuildStopScan(WmiWriter &w, uint8_t *buffer, uint32_t capacity, const WmiScanRequest &request)
{
  wmiBegin(w, buffer, capacity, kWmiCmdStopScan);
  uint8_t *cmd = wmiStruct(w, kWmiTagStopScanCmd, 5);
  if (cmd) {
    // The firmware matches the scan by its identifier and the "this one" kind; the requestor and the virtual device are zero
    // in what its own host sends, and the same bytes go out here.
    wmiPut(cmd, 0, 0);
    wmiPut(cmd, 1, request.scanId);
    wmiPut(cmd, 2, kWmiStopScanOne);
    wmiPut(cmd, 3, 0);
    wmiPut(cmd, 4, kWmiPdevIdSoc);
  }
  return wmiEnd(w);
}

// ----------------------------------------------------------------------------- 606: the scan's events and its results
struct WmiScanEvent {
  uint32_t type = 0, reason = 0, freq = 0, requestorId = 0, scanId = 0, vdevId = 0, tsfTimestamp = 0;
};

inline bool wmiParseScanEvent(WmiScanEvent &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *ev = wmiFind(payload, length, kWmiTagScanEvent, &size);
  if (!ev || size < 4 * 6) return false;
  out.type = wmiGet(ev, 0);
  out.reason = wmiGet(ev, 1);
  out.freq = wmiGet(ev, 2);
  out.requestorId = wmiGet(ev, 3);
  out.scanId = wmiGet(ev, 4);
  out.vdevId = wmiGet(ev, 5);
  out.tsfTimestamp = size >= 4 * 7 ? wmiGet(ev, 6) : 0;
  return true;
}

inline bool scanCompleted(const WmiScanEvent &event)
{
  return (event.type & kWmiScanEvCompleted) && !(event.type & (kWmiScanEvDequeued | kWmiScanEvStartFailed)) &&
         event.reason == kWmiScanReasonCompleted;
}

// Classification of a WMI scan event against an in-flight background scan.
struct BgScanEventOutcome {
  bool matched = false;     // scanId is kBgScanId or kBgScanId + 1
  bool refused = false;     // kWmiScanEvStartFailed for the active scan
  bool done = false;        // completed, dequeued, or start-failed for the active scan
  bool shouldWake = false;  // wake the ladder/waitForTx thread immediately
};

inline BgScanEventOutcome wmiClassifyBgScanEvent(const WmiScanEvent &ev, bool inFlight, uint32_t activeScanId)
{
  BgScanEventOutcome out;
  if (ev.scanId != kBgScanId && ev.scanId != kBgScanId + 1u) return out;
  out.matched = true;
  if (!inFlight || ev.scanId != activeScanId) return out;
  if (ev.type & (kWmiScanEvCompleted | kWmiScanEvDequeued | kWmiScanEvStartFailed)) {
    out.refused = !scanCompleted(ev);
    out.done = true;
    out.shouldWake = true;
  }
  return out;
}

inline const char *wmiScanReasonName(uint32_t reason)
{
  switch (reason) {
  case kWmiScanReasonCompleted: return "completed";
  case kWmiScanReasonCancelled: return "cancelled";
  case kWmiScanReasonPreempted: return "preempted";
  case kWmiScanReasonTimedOut: return "timed out";
  default: return "an internal failure of the firmware";
  }
}

// One network the scan found. The identifier and the address are kept so that the macOS side can list them; neither is ever
// part of a committed file, and the driver's own log masks the address unless it is asked not
// to (piano-wifi-bssid=1).
// What a join needs of a network's elements (level 7, WifiSta.h): its RSN element read into suites (the 00-0F-AC types as bits;
// a suite of another organisation sets the "other" bit), whether it also speaks WPA1 or HT, its rates as it announces them.
struct ScanSecurity {
  bool rsn = false, wpa1 = false;
  uint8_t groupCipher = 0;          // the 00-0F-AC type, 0 when none or another organisation's
  uint8_t groupMgmtCipher = 0;      // 00-0F-AC group management cipher type (0 omitted -> default BIP-CMAC-128, 0xff foreign)
  uint32_t pairwise = 0, akm = 0;   // bit N: 00-0F-AC type N; bit 31: a suite of another organisation
  uint16_t rsnCaps = 0;
  uint8_t rsnxeCap = 0;             // first octet of RSNXE capabilities (bit 5 = SAE H2E)
  bool truncated = false;           // the element ended inside a field: nothing after that field is believed
};

struct ScanEntry {
  uint8_t bssid[6] = {};
  char ssid[kSsidMax + 1] = {};
  uint8_t ssidRaw[kSsidMax] = {};   // the name's bytes as they came (a join compares these; ssid[] is the printable form)
  uint8_t ssidLength = 0;
  bool hidden = false;
  uint32_t freq = 0;
  uint8_t channel = 0;
  int32_t rssi = 0;
  uint32_t beacons = 0, probes = 0;
  uint16_t capability = 0;
  uint32_t heardFreq = 0;           // where the radio was tuned when it heard the frame (a strong neighbour leaks into the
                                    // channels next to its own: boot 10a heard a channel 40 access point while on 5260 MHz)
  bool offChannel = false;          // heardFreq is not the frequency of the channel the network names
  uint8_t htPrimary = 0;            // the HT operation element's primary channel, 0 when none
  uint16_t beaconInterval = 0;      // in TU, from the frame's fixed fields
  uint8_t dtimPeriod = 0;           // from the TIM element (beacons only), 0 when none was seen
  uint8_t rates[16] = {};           // the supported and extended rates, as the frame carries them (bit 7: basic)
  uint8_t rateCount = 0;
  bool ht = false;
  ScanSecurity security;
  uint8_t rsnElement[128] = {};     // the RSN element whole (identifier, length, body) for level 8's 802.1X port; 0 bytes when
  uint8_t rsnElementLength = 0;     // there is none or it is longer than this (the handshake's check then has nothing to compare)
  uint8_t rsnxe[16] = {};           // whole RSNXE (id 244, len, body) when present
  uint8_t rsnxeLength = 0;
  bool rsnxeMalformed = false;
  // HT, VHT and WMM (level 7's piano-wifi-phy, boot 10r): the elements' bodies as the frame carried them (the HT operation's
  // first two bytes, the VHT operation's first three), and whether the network speaks WMM (QoS: HT needs it)
  uint8_t htCap[26] = {}, htOp[2] = {}, vhtCap[12] = {}, vhtOp[3] = {};
  bool htCapSeen = false, htOpSeen = false, vhtCapSeen = false, vhtOpSeen = false, wmm = false;
  HeCaps he;
  HeOperation heOp;
  char country[3] = {};             // passive 802.11d alpha2 from Country IE (element 7), NUL-terminated
  uint32_t heardRound = 0;          // the list's round when a frame of the network last came (scanExpire)
};

struct ScanList {
  // The entries are the owner's: the kext allocates them once at its start (its static data is placed in the few gaps the
  // kernel collection's own data leaves, which every native kext shares), up to kScanEntriesMax of them. None: nothing kept.
  ScanEntry *entries = nullptr;
  uint32_t capacity = 0;
  uint32_t count = 0;
  // 2026-11-23 (scanExpire): the full scan rounds since the list began, and the frames the current round put in
  uint32_t round = 0, roundFrames = 0;
  // 2026-11-23 (T-18, office): the network the station is on (never evicted from a full list), and how many entries a full
  // list gave up for a newer network
  uint8_t keepBssid[6] = {};
  bool keepSet = false;
  uint32_t evicted = 0;
  // dropped: no room left in the list. badFrames: the firmware's own checks failed on the frame.
  uint32_t frames = 0, beacons = 0, probes = 0, ignored = 0, dropped = 0, badFrames = 0;
};

struct WmiMgmtRx {
  uint32_t channel = 0, snr = 0, rate = 0, phyMode = 0, bytes = 0, status = 0, flags = 0, freq = 0;
  uint32_t tsfDelta = 0, pdevId = 0;
  uint64_t rxTsf = 0;
  bool hasTsf = false;
  int32_t rssi = 0;          // the header's own word, kept for the log
  int32_t signalDbm = 0;     // the signal-to-noise ratio plus the noise floor: what a list shows
  const uint8_t *frame = nullptr;
};

// The management frame of a scan result: its header and then the frame itself.
inline bool wmiParseMgmtRx(WmiMgmtRx &out, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0;
  const uint8_t *hdr = wmiFind(payload, length, kWmiTagMgmtRxHeader, &size);
  if (!hdr || size < 4 * 12) return false;
  out.channel = wmiGet(hdr, 0);
  out.snr = wmiGet(hdr, 1);
  out.rate = wmiGet(hdr, 2);
  out.phyMode = wmiGet(hdr, 3);
  out.bytes = wmiGet(hdr, 4);
  out.status = wmiGet(hdr, 5);
  out.flags = wmiGet(hdr, 10);
  out.rssi = int32_t(wmiGet(hdr, 11));
  out.tsfDelta = size >= 4 * 13 ? wmiGet(hdr, 12) : 0;
  if (size >= 4 * 15) {
    out.rxTsf = uint64_t(wmiGet(hdr, 13)) | (uint64_t(wmiGet(hdr, 14)) << 32);
    out.hasTsf = true;
  } else {
    out.rxTsf = 0;
    out.hasTsf = false;
  }
  out.pdevId = size >= 4 * 16 ? wmiGet(hdr, 15) : 0;
  out.freq = size >= 4 * 17 ? wmiGet(hdr, 16) : 0;
  out.signalDbm = int32_t(out.snr) + kNoiseFloorDbm;
  uint32_t frameBytes = 0;
  const uint8_t *frame = wmiFind(payload, length, kWmiTagArrayByte, &frameBytes);
  if (!frame || !out.bytes || out.bytes > frameBytes) return false;
  out.frame = frame;
  return true;
}

// The identifier and the address out of a beacon or a probe answer: the frame's third address is the network's, and its body
// carries the elements, of which element 0 is the name and element 3 the channel. An element that runs past the frame ends the
// walk (a frame from the air is never trusted for its own length).
// A channel number's centre frequency: 1-13 and 14 on 2.4 GHz, 32-177 on 5 GHz (which band a number is in is plain from the
// number on these two bands). `heard` decides only for a 6 GHz frame (a number that is not a 2.4/5 GHz one), whose frequency
// is then the header's. 0 when the number is no channel of ours.
inline uint32_t dot11ChannelFreq(uint32_t channel, uint32_t heard)
{
  if (heard >= 5925) {
    if (channel == 2) return 5935;
    if (channel >= 1 && channel <= 233) return 5950 + 5 * channel;
    return heard;
  }
  if (channel >= 1 && channel <= 13) return 2407 + 5 * channel;
  if (channel == 14) return 2484;
  if (channel >= 32 && channel <= 177) return 5000 + 5 * channel;
  return 0;
}

// The RSN element's body (version, group suite, pairwise suites, key-management suites, capabilities), from the air: every
// count is checked against what is left, and a field cut short ends the read with `truncated` (what came before stands).
inline void wmiParseRsn(ScanSecurity &out, const uint8_t *body, uint32_t bytes)
{
  out.rsn = true;
  uint32_t at = 2;   // the version
  auto suite = [&](uint32_t from, uint8_t &type) {
    const bool ours = body[from] == 0x00 && body[from + 1] == 0x0f && body[from + 2] == 0xac;
    type = ours ? body[from + 3] : 0;
    return ours;
  };
  if (bytes < at + 4) {
    // An element of the version alone means the defaults: CCMP both ways and PSK (802.11's own rule for an omitted field).
    out.groupCipher = kRsnCipherCcmp;
    out.pairwise = 1u << kRsnCipherCcmp;
    out.akm = 1u << kRsnAkmPsk;
    out.truncated = bytes < at;
    return;
  }
  uint8_t type = 0;
  if (suite(at, type)) out.groupCipher = type;
  at += 4;
  for (unsigned list = 0; list < 2; ++list) {
    uint32_t &bits = list ? out.akm : out.pairwise;
    if (bytes < at + 2) {
      if (!bits) bits = list ? (1u << kRsnAkmPsk) : (1u << kRsnCipherCcmp);
      if (bytes != at) out.truncated = true;
      return;
    }
    const uint32_t count = uint32_t(body[at] | body[at + 1] << 8);
    at += 2;
    if (count > 16 || bytes < at + 4 * count) {
      out.truncated = true;
      return;
    }
    for (uint32_t i = 0; i < count; ++i, at += 4) {
      if (suite(at, type) && type < 31) bits |= 1u << type;
      else bits |= 1u << 31;
    }
  }
  if (bytes > at) {
    if (bytes < at + 2) {
      out.truncated = true;
      return;
    }
    out.rsnCaps = uint16_t(body[at] | body[at + 1] << 8);
    at += 2;
    if (bytes > at) {
      if (bytes < at + 2) {
        out.truncated = true;
        return;
      }
      const uint32_t pmkidCount = uint32_t(body[at] | body[at + 1] << 8);
      at += 2;
      if (pmkidCount > 16 || bytes < at + 16 * pmkidCount) {
        out.truncated = true;
        return;
      }
      at += 16 * pmkidCount;
      if (bytes > at) {
        if (bytes < at + 4) {
          out.truncated = true;
          return;
        }
        uint8_t mgmtType = 0;
        out.groupMgmtCipher = (suite(at, mgmtType) && mgmtType != 0) ? mgmtType : 0xffu;
      }
    }
  }
}

inline bool wmiParseBeacon(ScanEntry &out, const uint8_t *frame, uint32_t length, bool &isProbe)
{
  if (!frame || length < kDot11HeaderBytes + kDot11BeaconFixedBytes) return false;
  const uint32_t control = frame[0];
  if ((control & kDot11FcTypeMask) != kDot11FcTypeManagement) return false;
  const uint32_t subtype = control & kDot11FcSubtypeMask;
  if (subtype != kDot11SubtypeBeacon && subtype != kDot11SubtypeProbeResponse) return false;
  isProbe = subtype == kDot11SubtypeProbeResponse;
  for (unsigned i = 0; i < 6; ++i) out.bssid[i] = frame[16 + i];   // the third address
  out.beaconInterval = uint16_t(frame[kDot11HeaderBytes + 8] | frame[kDot11HeaderBytes + 9] << 8);
  out.capability = uint16_t(frame[kDot11HeaderBytes + 10] | frame[kDot11HeaderBytes + 11] << 8);
  uint32_t at = kDot11HeaderBytes + kDot11BeaconFixedBytes;
  while (at + 2 <= length) {
    const uint32_t id = frame[at], bytes = frame[at + 1];
    if (at + 2 + bytes > length) {
      if (id == kDot11ElementRsnxe) {
        out.rsnxeLength = 0;
        out.rsnxeMalformed = true;
        out.security.rsnxeCap = 0;
      }
      break;
    }
    const uint8_t *body = frame + at + 2;
    if (id == kDot11ElementSsid && bytes <= kSsidMax) {
      out.ssidLength = uint8_t(bytes);
      for (uint32_t i = 0; i < bytes; ++i) {
        const uint8_t c = body[i];
        out.ssidRaw[i] = c;
        out.ssid[i] = (c >= 0x20 && c < 0x7f) ? char(c) : '?';   // printable only: a name is logged, never a byte string
      }
      out.ssid[bytes] = 0;
      // A hidden network sends an empty name or a name of zero bytes of its real length.
      bool zeros = bytes > 0;
      for (uint32_t i = 0; i < bytes; ++i) zeros = zeros && body[i] == 0;
      out.hidden = bytes == 0 || zeros;
    } else if (id == kDot11ElementDsParams && bytes == 1) {
      out.channel = body[0];
    } else if (id == kDot11ElementCountry && bytes >= 2) {
      const uint8_t c0 = body[0], c1 = body[1];
      if (c0 >= 'A' && c0 <= 'Z' && c1 >= 'A' && c1 <= 'Z' && !(c0 == 'X' && c1 == 'X')) {
        out.country[0] = char(c0);
        out.country[1] = char(c1);
        out.country[2] = 0;
      }
    } else if ((id == kDot11ElementRates || id == kDot11ElementExtRates) && bytes) {
      for (uint32_t i = 0; i < bytes && out.rateCount < sizeof out.rates; ++i) out.rates[out.rateCount++] = body[i];
    } else if (id == kDot11ElementTim && bytes >= 2) {
      out.dtimPeriod = body[1];
    } else if (id == kDot11ElementRsn && bytes >= 2) {
      wmiParseRsn(out.security, body, bytes);
      if (2 + bytes <= sizeof out.rsnElement) {
        for (uint32_t i = 0; i < 2 + bytes; ++i) out.rsnElement[i] = frame[at + i];
        out.rsnElementLength = uint8_t(2 + bytes);
      }
    } else if (id == kDot11ElementRsnxe) {
      // IEEE 802.11-2020 §9.4.2.241: low 4 bits of octet 0 encode (field length - 1).
      if (out.rsnxeLength || out.rsnxeMalformed || bytes < 1 || 2 + bytes > sizeof out.rsnxe ||
          uint32_t(body[0] & 0x0fu) + 1u != bytes) {
        out.rsnxeLength = 0;
        out.rsnxeMalformed = true;
        out.security.rsnxeCap = 0;
      } else {
        out.security.rsnxeCap = body[0];
        for (uint32_t i = 0; i < 2 + bytes; ++i) out.rsnxe[i] = frame[at + i];
        out.rsnxeLength = uint8_t(2 + bytes);
      }
    } else if (id == kDot11ElementHtCap) {
      out.ht = true;
      if (bytes >= kDot11HtCapBytes) {
        for (uint32_t i = 0; i < kDot11HtCapBytes; ++i) out.htCap[i] = body[i];
        out.htCapSeen = true;
      }
    } else if (id == kDot11ElementHtOperation && bytes >= 1) {
      out.htPrimary = body[0];
      if (bytes >= 2) {
        out.htOp[0] = body[0];
        out.htOp[1] = body[1];
        out.htOpSeen = true;
      }
    } else if (id == kDot11ElementVhtCap && bytes >= kDot11VhtCapBytes) {
      for (uint32_t i = 0; i < kDot11VhtCapBytes; ++i) out.vhtCap[i] = body[i];
      out.vhtCapSeen = true;
    } else if (id == kDot11ElementVhtOperation && bytes >= 3) {
      for (uint32_t i = 0; i < 3; ++i) out.vhtOp[i] = body[i];
      out.vhtOpSeen = true;
    } else if (id == kHeExtensionId && bytes) {
      if (body[0] == kHeExtCapId) heParseCap(out.he, body, bytes);
      else if (body[0] == kHeExtOpId) heParseOp(out.heOp, body, bytes);
    } else if (id == kDot11ElementVendor && bytes >= 4 && body[0] == 0x00 && body[1] == 0x50 && body[2] == 0xf2 &&
               body[3] == 0x01) {
      out.security.wpa1 = true;
    } else if (id == kDot11ElementVendor && bytes >= 5 && body[0] == 0x00 && body[1] == 0x50 && body[2] == 0xf2 &&
               body[3] == 0x02 && body[4] <= 1) {
      out.wmm = true;   // WMM's information (0) or parameter (1) element
    }
    at += 2 + bytes;
  }
  return true;
}

// A frame into the list: a network already there is updated (the strongest signal and the counters), a new one is added while
// there is room. Returns the entry, or null when the list is full, the frame did not pass the firmware's own checks, or it is
// not a scan result.
// A list with storage of its own (the host tests'; the kext's storage is an allocation of its own).
template <uint32_t N = kScanEntriesMax>
struct ScanListWith : ScanList {
  ScanEntry storage[N];
  ScanListWith()
  {
    entries = storage;
    capacity = N;
  }
  ScanListWith(const ScanListWith &) = delete;
};

inline ScanEntry *scanAdd(ScanList &list, const WmiMgmtRx &rx)
{
  ++list.frames;
  if (rx.status & kWmiRxStatusBad) {   // a frame whose check failed may carry any bytes at all: nothing of it is believed
    ++list.badFrames;
    return nullptr;
  }
  ScanEntry found;
  bool isProbe = false;
  if (!wmiParseBeacon(found, rx.frame, rx.bytes, isProbe)) {
    ++list.ignored;
    return nullptr;
  }
  // The network's own channel is what its frame says (the DS parameter set, else the HT operation's primary channel), and
  // its frequency is that channel's: the header's frequency is only where the radio was tuned when it heard the frame, which
  // for a strong neighbour can be another channel altogether (boot 10a, 2026-11-13: an access point of channel 40 heard at
  // 5260 MHz, joined on 5260, and its authentication never acknowledged). The header's channel number and frequency are
  // used only when the frame names no channel.
  found.heardFreq = rx.freq;
  if (!found.channel && found.htPrimary) found.channel = found.htPrimary;
  if (!found.channel && rx.channel && rx.channel <= 233) found.channel = uint8_t(rx.channel);
  const uint32_t named = dot11ChannelFreq(found.channel, rx.freq);
  found.freq = named ? named : rx.freq;
  found.offChannel = named && rx.freq && rx.freq != named;
  found.rssi = rx.signalDbm;
  found.heardRound = list.round;
  ++list.roundFrames;
  if (isProbe) ++list.probes;
  else ++list.beacons;
  for (uint32_t i = 0; i < list.count; ++i) {
    ScanEntry &have = list.entries[i];
    bool same = true;
    for (unsigned k = 0; k < 6; ++k) same = same && have.bssid[k] == found.bssid[k];
    if (!same) continue;
    // If an access point reuses the same BSSID for a different non-hidden SSID,
    // replace the entry wholesale so stale SSID, security, RSN, DTIM, and PHY
    // elements cannot leak across the reconfigured BSS.
    if (have.ssidLength && !have.hidden && found.ssidLength && !found.hidden) {
      bool sameSsid = have.ssidLength == found.ssidLength;
      for (unsigned k = 0; sameSsid && k < found.ssidLength; ++k) sameSsid = have.ssidRaw[k] == found.ssidRaw[k];
      if (!sameSsid) {
        have = found;
        have.beacons = isProbe ? 0 : 1;
        have.probes = isProbe ? 1 : 0;
        return &have;
      }
    }
    // T-18 (office, many access points of one network): the signal is this round's strongest, not the best ever heard: a
    // far access point heard strong an hour ago must not win the rejoin over the one next to the tablet now
    if (have.heardRound != list.round || found.rssi > have.rssi) have.rssi = found.rssi;
    if (found.ssidLength && !found.hidden && (!have.ssidLength || have.hidden)) {
      have.ssidLength = found.ssidLength;
      for (unsigned k = 0; k <= kSsidMax; ++k) have.ssid[k] = found.ssid[k];
      for (unsigned k = 0; k < kSsidMax; ++k) have.ssidRaw[k] = found.ssidRaw[k];
      have.hidden = false;
    }
    if (found.channel) have.channel = found.channel;
    if (found.freq) have.freq = found.freq;
    if (found.heardFreq) have.heardFreq = found.heardFreq;
    have.offChannel = found.offChannel;
    if (found.htPrimary) have.htPrimary = found.htPrimary;
    // The newest frame's elements stand (a probe answer carries no TIM, so the DTIM period is kept from a beacon).
    if (found.beaconInterval) have.beaconInterval = found.beaconInterval;
    if (found.dtimPeriod) have.dtimPeriod = found.dtimPeriod;
    if (found.rateCount) {
      have.rateCount = found.rateCount;
      for (unsigned k = 0; k < sizeof have.rates; ++k) have.rates[k] = found.rates[k];
    }
    have.capability = found.capability;
    have.ht = have.ht || found.ht;
    if (found.security.rsn || found.security.wpa1) have.security = found.security;
    if (found.rsnElementLength) {
      have.rsnElementLength = found.rsnElementLength;
      for (unsigned k = 0; k < sizeof have.rsnElement; ++k) have.rsnElement[k] = found.rsnElement[k];
      have.rsnxeMalformed = found.rsnxeMalformed;
      have.rsnxeLength = found.rsnxeMalformed ? 0 : found.rsnxeLength;
      have.security.rsnxeCap = have.rsnxeLength ? found.security.rsnxeCap : 0;
      for (unsigned k = 0; k < sizeof have.rsnxe; ++k)
        have.rsnxe[k] = have.rsnxeLength ? found.rsnxe[k] : 0;
    } else if (found.rsnxeMalformed) {
      have.rsnxeLength = 0;
      have.rsnxeMalformed = true;
      have.security.rsnxeCap = 0;
      for (unsigned k = 0; k < sizeof have.rsnxe; ++k) have.rsnxe[k] = 0;
    } else if (found.rsnxeLength) {
      have.rsnxeMalformed = false;
      have.rsnxeLength = found.rsnxeLength;
      have.security.rsnxeCap = found.security.rsnxeCap;
      for (unsigned k = 0; k < sizeof have.rsnxe; ++k) have.rsnxe[k] = found.rsnxe[k];
    }
    if (found.htCapSeen) {
      for (unsigned k = 0; k < sizeof have.htCap; ++k) have.htCap[k] = found.htCap[k];
      have.htCapSeen = true;
    }
    if (found.htOpSeen) {
      have.htOp[0] = found.htOp[0];
      have.htOp[1] = found.htOp[1];
      have.htOpSeen = true;
    }
    if (found.vhtCapSeen) {
      for (unsigned k = 0; k < sizeof have.vhtCap; ++k) have.vhtCap[k] = found.vhtCap[k];
      have.vhtCapSeen = true;
    }
    if (found.vhtOpSeen) {
      for (unsigned k = 0; k < sizeof have.vhtOp; ++k) have.vhtOp[k] = found.vhtOp[k];
      have.vhtOpSeen = true;
    }
    if (found.he.seen) have.he = found.he;
    if (found.heOp.seen) have.heOp = found.heOp;
    have.wmm = have.wmm || found.wmm;
    have.heardRound = found.heardRound;
    if (isProbe) ++have.probes;
    else ++have.beacons;
    return &have;
  }
  ScanEntry *slot = nullptr;
  if (list.count >= list.capacity) {
    // T-18 (office: more than 32 networks in the air): a full list gives up its stalest entry (heard in the oldest round,
    // then the weakest) for a network heard now, when that entry was not heard in this round or is weaker than the new one;
    // the network the station is on is never given up, and always gets a place (on a list full of stronger networks
    // heard now, it takes the weakest one's). Before, a full list dropped every newer network for good, so the access point
    // next to the tablet could be missing from every rejoin.
    bool joined = list.keepSet;
    for (unsigned k = 0; joined && k < 6; ++k) joined = found.bssid[k] == list.keepBssid[k];
    ScanEntry *victim = nullptr;
    for (uint32_t i = 0; i < list.count; ++i) {
      ScanEntry &e = list.entries[i];
      bool keep = list.keepSet;
      for (unsigned k = 0; keep && k < 6; ++k) keep = e.bssid[k] == list.keepBssid[k];
      if (keep) continue;
      if (!victim || e.heardRound < victim->heardRound || (e.heardRound == victim->heardRound && e.rssi < victim->rssi)) victim = &e;
    }
    if (!victim || (!joined && victim->heardRound >= list.round && victim->rssi >= found.rssi)) {
      ++list.dropped;
      return nullptr;
    }
    ++list.evicted;
    slot = victim;
  } else {
    slot = &list.entries[list.count++];
  }
  ScanEntry &entry = *slot;
  entry = found;
  entry.beacons = isProbe ? 0 : 1;
  entry.probes = isProbe ? 1 : 0;
  return &entry;
}

// 2026-11-23: the list forgets. Before it, a network stayed in the list,
// and in every SCAN_RESULT airportd read (stamped with the time of the read), long after it was gone: a hotspot switched off
// was offered to auto-join again and again, every join of it failed, and the list's 32 places filled for good. A full scan
// begins a round (scanRoundBegin); at its end scanExpire removes every entry not heard in the last `keep` rounds (two:
// wpa_supplicant's bss_expiration_scan_count), and `suspect` (the access point an association just lost by itself) as soon as
// one round has not heard it. A round that heard no frame at all removes nothing (a deaf radio is not an empty sky), and
// `keepBssid` (the network the station is on) is never removed. Returns how many entries went.
inline void scanRoundBegin(ScanList &list)
{
  ++list.round;
  // erhai 8e42b0e: a cancelled round can leave this number on its entries; decrement so a directed
  // probe between full scans can still replace the discarded peak.
  for (uint32_t i = 0; i < list.count; ++i)
    if (list.entries[i].heardRound == list.round) --list.entries[i].heardRound;
  list.roundFrames = 0;
}

inline void scanRoundAbort(ScanList &list)
{
  if (!list.round) return;
  --list.round;
  list.roundFrames = 0;
}

// UniXNU/Ath12kWifi 24e29df (clean-room): learn regulatory alpha2 passively from the strongest
// scanned BSS carrying a valid non-"XX" 802.11d Country IE instead of running 11D offload scans.
inline bool wmiLearnCountryFromScan(const ScanList &list, char outAlpha2[3])
{
  if (!outAlpha2) return false;
  outAlpha2[0] = outAlpha2[1] = outAlpha2[2] = 0;
  int32_t best = -200;
  bool found = false;
  for (uint32_t i = 0; i < list.count; ++i) {
    const ScanEntry &e = list.entries[i];
    if (e.country[0] < 'A' || e.country[0] > 'Z' || e.country[1] < 'A' || e.country[1] > 'Z') continue;
    if (e.country[0] == 'X' && e.country[1] == 'X') continue;
    if (!found || e.rssi > best) {
      best = e.rssi;
      outAlpha2[0] = e.country[0];
      outAlpha2[1] = e.country[1];
      outAlpha2[2] = 0;
      found = true;
    }
  }
  return found;
}

inline bool wmiFreqIs24Ghz(uint32_t freqMhz)
{
  return freqMhz >= 2400u && freqMhz < 2500u;
}

inline bool wmiScanHas24Ghz(const WmiScanRequest &request)
{
  for (uint32_t i = 0; i < request.channelCount; ++i) {
    if (wmiFreqIs24Ghz(request.channels[i])) return true;
  }
  return false;
}

inline bool wmiNeedsBt24GhzCoex(bool scanActive, const WmiScanRequest &scanReq, bool staActive, uint32_t staFreqMhz)
{
  if (staActive && wmiFreqIs24Ghz(staFreqMhz)) return true;
  if (scanActive && wmiScanHas24Ghz(scanReq)) return true;
  return false;
}

// Enforce passive 802.11d fast-scan dwell limits when 11D offload is disabled (no 4.88 s per-scan stall).
inline void wmiEnsureFastScanDwell(WmiScanRequest &request)
{
  if (!kWmiUse11dOffload) {
    if (request.dwellActiveMs > kWmiScanDwellActiveMs) request.dwellActiveMs = kWmiScanDwellActiveMs;
    if (request.dwellPassiveMs > kWmiScanDwellPassiveMs) request.dwellPassiveMs = kWmiScanDwellPassiveMs;
  }
}

inline uint32_t scanExpire(ScanList &list, uint32_t keep, const uint8_t *suspect, const uint8_t *keepBssid)
{
  if (!list.round || !list.roundFrames || !keep) return 0;
  auto same = [](const uint8_t *a, const uint8_t *b) {
    if (!a || !b) return false;
    for (unsigned k = 0; k < 6; ++k)
      if (a[k] != b[k]) return false;
    return true;
  };
  uint32_t kept = 0, removed = 0;
  for (uint32_t i = 0; i < list.count; ++i) {
    const ScanEntry &e = list.entries[i];
    // an entry stamped by an earlier list (a restart's seeded network) counts as heard now
    const uint32_t missed = e.heardRound <= list.round ? list.round - e.heardRound : 0;
    const bool gone = !same(e.bssid, keepBssid) && (missed >= keep || (missed >= 1 && same(e.bssid, suspect)));
    if (gone) {
      ++removed;
      continue;
    }
    if (kept != i) list.entries[kept] = e;
    ++kept;
  }
  list.count = kept;   // every reader stops at count; scanAdd writes a new entry whole
  return removed;
}

// The address of a network as a line may carry it: masked to its first three bytes unless the owner asked for all of it, so
// that a log pasted into a document cannot carry the owner's environment (section 11).
inline void scanFormatBssid(const ScanEntry &entry, bool full, char *out, uint32_t capacity)
{
  static const char *const hex = "0123456789abcdef";
  if (!out || capacity < 18) return;
  uint32_t n = 0;
  for (unsigned i = 0; i < 6 && n + 3 < capacity; ++i) {
    if (i) out[n++] = ':';
    if (full || i < 3) {
      out[n++] = hex[entry.bssid[i] >> 4];
      out[n++] = hex[entry.bssid[i] & 0xf];
    } else {
      out[n++] = '*';
      out[n++] = '*';
    }
  }
  out[n] = 0;
}

}  // namespace pianowifi
