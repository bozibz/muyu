// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi, the firmware's data interface (HTT) as far as the receive buffers need it (P23): the
// version exchange, the receive rings in host memory with their buffers, the ring set-up messages that announce them, and the
// turn that keeps the rings the hardware consumes from running dry. All as portable pieces the owner steps (host tests:
// tests/wmi_host.cpp, against a firmware model that reads the rings back). New code for this repository; the message types,
// the field layouts, the ring identifiers and kinds and the entry formats are wire facts of WifiHw.h, read from the Ubuntu
// kernel of §3 for those facts only — no code, comment or table of it is here.
//
// Why the rings exist before anything is received: on this chip family the receive DMA takes its buffers from rings the host
// fills — a host-to-firmware ring of empty buffers, from which the firmware fills one buffer ring per radio — so a radio
// with no host buffers hears every beacon of a scan and keeps none of them (the 2026-11-13 02:05 boot: a full scan, every
// channel visited, no management frame at all).
//
// The rings (all in the 32-bit window; every pointer in host memory, because they belong to the radio's own units):
//   refill        host -> firmware, empty data buffers of 2 KiB: the host writes the head, the firmware the tail
//   radio 0, 1    firmware -> receive DMA, empty: the firmware fills them from the refill ring
//   errors        receive DMA -> host: the host moves its tail up to the hardware's head every turn (nothing of
//                 it is read at this level)
//   status 0, 1   host -> receive DMA, 63 buffers each: the hardware writes its per-PPDU status into them; every buffer it
//                 has taken is given back on the next turn (nothing of it is read at this level either)
// Nothing here allocates, maps or sleeps.
#pragma once
#include <stdint.h>
#include "WifiHw.h"
#include "WifiMhi.h"

namespace pianowifi {

struct HttRing {
  uint8_t *va = nullptr;
  uint64_t bus = 0;
  uint32_t entries = 0, entryWords = 0;
  uint32_t htt = 0, kind = 0, radio = 0;      // what the set-up message says: its identifier, kind and radio field
  uint32_t w11 = 0, w12 = 0;                  // stock Kiwi HTT 0x0b interrupt/low-threshold words
  volatile uint32_t *head = nullptr, *tail = nullptr;
  uint64_t headBus = 0, tailBus = 0;
  uint32_t ours = 0;                          // the slot this host writes next (a ring it produces into) or reads next
  bool planned = false, announced = false;
};

constexpr unsigned kHttRings = 7;             // default 7 rings: refill0, then per-MAC (mac_buf, err_dst, mon_status) x 2
constexpr unsigned kHttMaxRings = 11;         // optional stock extra rings: +refill1, +tx_mon_buf, +tx_mon_dst x 2
enum HttRingIndex : unsigned {
  kHttRefill = 0,
  kHttMacBuf0 = 1,
  kHttErrDst0 = 2,
  kHttStatus0 = 3,
  kHttMacBuf1 = 4,
  kHttErrDst1 = 5,
  kHttStatus1 = 6,
  kHttRefill1 = 7,
  kHttTxMonBuf = 8,
  kHttTxMonDst0 = 9,
  kHttTxMonDst1 = 10,
  kHttErrDst = kHttErrDst0,
};
inline constexpr unsigned httMacBufIndex(uint32_t radio) { return radio == 0 ? kHttMacBuf0 : kHttMacBuf1; }
inline constexpr unsigned httErrDstIndex(uint32_t radio) { return radio == 0 ? kHttErrDst0 : kHttErrDst1; }
inline constexpr unsigned httStatusIndex(uint32_t radio) { return radio == 0 ? kHttStatus0 : kHttStatus1; }
inline constexpr unsigned httTxMonDstIndex(uint32_t radio) { return radio == 0 ? kHttTxMonDst0 : kHttTxMonDst1; }

// A peer the firmware's data interface named (level 7 waits for its own): the device, the peer identifier the data path
// carries, the hardware peer, and the address — kept for the join's own comparison, never logged.
// The second and third forms also carry the address search entry the transmit descriptor names (its index, the hardware
// peer, and its hash); the first carries none (hasSearch false: the transmit side then names index 0, as this chip's host does).
struct HttPeerMap {
  uint32_t type = 0, vdevId = 0, peerId = 0, hwPeerId = 0, astHash = 0;
  uint8_t mac[6] = {};
  bool unmapped = false, hasSearch = false;
};
constexpr unsigned kHttPeerMapsKept = 16;

struct HttRx {
  HttRing ring[kHttMaxRings];
  HttPeerMap peer[kHttPeerMapsKept];   // the last kHttPeerMapsKept peer maps/unmaps, newest at (peerEvents - 1) % kHttPeerMapsKept
  uint32_t peerEvents = 0, peerUnmaps = 0;
  // the buffers: the refill ring's, then each status ring's
  uint64_t refillBus[kRxRefillEntries] = {};
  uint8_t *refillVa[kRxRefillEntries] = {};   // level 8 reads the received frames out of them
  uint16_t refillSlot[kRxRefillEntries] = {}; // buffer cookie -> the slot of its last post
  static_assert(kRxRefillEntries - 1 <= UINT16_MAX && kRxRefillEntries - 1 <= kRxBufCookieMask);
  uint16_t returned[kRxRefillEntries] = {};
  bool held[kRxRefillEntries] = {};
  uint32_t returnFirst = 0, returnCount = 0;
  uint64_t statusBus[kRxRadios][kRxMonStatusEntries] = {};
  uint32_t statusSlotBuffer[kRxRadios][kRxMonStatusEntries] = {};   // status ring slot -> which of its buffers sits there
  uint32_t rbm = kRxBufRbmFw;
  bool errDstOwnedByDp = false;   // AWDL receives: the non-monitor destination ring is the data path's (dpAwdlRx)
  // what the firmware said, and the counters for the log
  bool versionSeen = false;
  uint32_t versionMajor = 0, versionMinor = 0;
  uint32_t ppduFormats = 0, ppduShort = 0, ppduValid = 0;
  uint8_t ppduLinkBits = 0, ppduLinkOffset = 0;
  uint32_t t2hMessages = 0, t2hTypes[8] = {}, t2hTypeCount = 0, peerMaps = 0;
  uint32_t refillPosted = 0, refillTaken = 0, refillDupSkipped = 0, statusRecycled = 0, errorsSeen = 0,
           macBufFilled[kRxRadios] = {};
  uint32_t announced = 0;
};

// Linux ath12k/hal.c SRNG pointer barriers on ARM64: dma_rmb() after reading head/tail, dma_wmb() before writing LMAC
// SRNG head, dma_mb() before writing LMAC DST tail, and mb() (dsb sy) before non-LMAC DST MMIO tail writes.
inline void dmaRmb()
{
#if defined(__aarch64__)
  __asm__ volatile("dmb oshld" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}
inline void dmaWmb()
{
#if defined(__aarch64__)
  __asm__ volatile("dmb oshst" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}
inline void dmaMb()
{
#if defined(__aarch64__)
  __asm__ volatile("dmb osh" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
inline void mb()
{
#if defined(__aarch64__)
  __asm__ volatile("dsb sy" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

namespace httdetail {

inline void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
inline uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
inline uint32_t load(volatile uint32_t *p)
{
  if (!p) return 0;
  const uint32_t v = *p;
  dmaRmb();
  return v;
}
inline void store(volatile uint32_t *p, uint32_t v)
{
  if (p) *p = v;
}

// A buffer's entry: its address and the manager it returns to, and a cookie that names it.
inline void putBuffer(uint8_t *entry, uint64_t bus, uint32_t rbm, uint32_t cookie)
{
  put32(entry, uint32_t(bus & 0xffffffffu));
  put32(entry + 4, uint32_t((bus >> 32) & kRxBufAddrHiMask) | (rbm & 0xfu) << kRxBufRbmShift |
                       (cookie & kRxBufCookieMask) << kRxBufCookieShift);
}

inline bool planRing(HttRing &r, Arena &arena, uint32_t entries, uint32_t entryWords, uint32_t htt, uint32_t kind,
                     uint32_t radio, uint32_t w11, uint32_t w12, uint8_t *pointers, uint64_t pointersBus, uint32_t &pointerIndex)
{
  uint64_t bus = 0;
  uint8_t *va = arenaAlloc(arena, entries * entryWords * 4, &bus);
  if (!va) return false;
  r.va = va;
  r.bus = bus;
  r.entries = entries;
  r.entryWords = entryWords;
  r.htt = htt;
  r.kind = kind;
  r.radio = radio;
  r.w11 = w11;
  r.w12 = w12;
  r.head = reinterpret_cast<volatile uint32_t *>(pointers + 4 * pointerIndex);
  r.headBus = pointersBus + 4 * pointerIndex;
  ++pointerIndex;
  r.tail = reinterpret_cast<volatile uint32_t *>(pointers + 4 * pointerIndex);
  r.tailBus = pointersBus + 4 * pointerIndex;
  ++pointerIndex;
  store(r.head, 0);
  store(r.tail, 0);
  r.ours = 0;
  r.planned = true;
  return true;
}

inline uint32_t slotOf(const HttRing &r, uint32_t words) { return r.entryWords ? (words / r.entryWords) % r.entries : 0; }

}  // namespace httdetail

// A ring's head or tail slot as the hardware last wrote it (0xffff: the ring is not planned).
inline uint32_t httRingSlot(const HttRing &r, bool head)
{
  return (r.planned && r.entryWords) ? httdetail::slotOf(r, httdetail::load(head ? r.head : r.tail)) : 0xffffu;
}

inline constexpr uint32_t httMonStatusCookie(uint32_t radio, uint32_t index)
{
  return kRxMonStatusCookieBase + radio * kRxMonStatusEntries + index;
}

// The rings and their buffers out of the window. False when it has no room (nothing the chip knows of has been changed then).
// With planStockExtra, also plans stock Android refill1 (rid=6), TX_MON_BUF (rid=9) and TX_MON_DST (rid=10) ring descriptors.
inline bool httPlan(HttRx &rx, Arena &arena, bool rbmSw1, bool planStockExtra = false)
{
  using namespace httdetail;
  renew(rx);
  rx.rbm = rbmSw1 ? kRxBufRbmSw1 : kRxBufRbmFw;
  const uint32_t pointerSlots = planStockExtra ? kHttMaxRings : kHttRings;
  uint64_t pointersBus = 0;
  uint8_t *pointers = arenaAlloc(arena, 4 * 2 * pointerSlots, &pointersBus);
  if (!pointers) return false;
  uint32_t index = 0;
  // The refill ring belongs to radio 0 with no offset (a host-to-firmware ring); the receive DMA's rings carry the radio's
  // number plus one, planned in stock dp_soc_attach_target_wifi3 order: refill0, then per-MAC (mac_buf, err_dst, mon_status).
  if (!planRing(rx.ring[kHttRefill], arena, kRxRefillEntries, kRxBufEntryWords, kHttRingHost1ToFwRxbuf, kHttSwToSw, 0,
                kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf, pointers, pointersBus, index))
    return false;
  for (uint32_t radio = 0; radio < kRxRadios; ++radio) {
    if (!planRing(rx.ring[httMacBufIndex(radio)], arena, kRxMacBufEntries, kRxBufEntryWords, kHttRingRxdmaHostBuf, kHttSwToHw,
                  radio + 1, kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf, pointers, pointersBus, index))
      return false;
    if (!planRing(rx.ring[httErrDstIndex(radio)], arena, kRxErrDstEntries, kRxDmaDstEntryWords, kHttRingRxdmaNonMonitorDest,
                  kHttHwToSw, radio + 1, kHttSrngW11RxdmaErr, kHttSrngW12RxdmaErr, pointers, pointersBus, index))
      return false;
    if (!planRing(rx.ring[httStatusIndex(radio)], arena, kRxMonStatusEntries, kRxBufEntryWords, kHttRingRxdmaMonitorStatus,
                  kHttSwToHw, radio + 1, kHttSrngW11MonStatus, kHttSrngW12MonStatus, pointers, pointersBus, index))
      return false;
  }
  if (planStockExtra) {
    if (!planRing(rx.ring[kHttRefill1], arena, kRxRefillEntries, kRxBufEntryWords, kHttRingHost2ToFwRxbuf, kHttSwToSw, 0,
                  kHttSrngW11RxdmaBuf, kHttSrngW12RxdmaBuf, pointers, pointersBus, index))
      return false;
    if (!planRing(rx.ring[kHttTxMonBuf], arena, kTxMonBufEntries, kTxMonEntryWords, kHttRingTxMonBuf, kHttSwToHw, 1,
                  kHttSrngW11TxMonBuf, kHttSrngW12TxMonBuf, pointers, pointersBus, index))
      return false;
    for (uint32_t radio = 0; radio < kRxRadios; ++radio) {
      if (!planRing(rx.ring[httTxMonDstIndex(radio)], arena, kTxMonDstEntries, kTxMonEntryWords, kHttRingTxMonDst,
                    kHttHwToSw, radio + 1, kHttSrngW11TxMonDst, kHttSrngW12TxMonDst, pointers, pointersBus, index))
        return false;
    }
  }
  // Refill buffers: 2 KiB each (128-byte aligned by size); monitor-status buffers: stock Kiwi 0x580 (1408 B), 128-byte aligned.
  for (uint32_t i = 0; i + 1 < kRxRefillEntries; ++i)
    if (!(rx.refillVa[i] = arenaAlloc(arena, kRxBufferBytes, &rx.refillBus[i]))) return false;
  for (uint32_t radio = 0; radio < kRxRadios; ++radio)
    for (uint32_t i = 0; i + 1 < kRxMonStatusEntries; ++i)
      if (!arenaAllocAligned(arena, kRxMonStatusBufferBytes, 128u, &rx.statusBus[radio][i])) return false;
  return true;
}

// Every buffer into its ring and the head pointers written — before the rings are announced, as the chip's own host has them
// full when the firmware first looks. A ring always keeps one entry free (the two pointers alone tell full from empty).
inline void httFill(HttRx &rx)
{
  using namespace httdetail;
  HttRing &refill = rx.ring[kHttRefill];
  for (uint32_t i = 0; i + 1 < refill.entries; ++i) {
    putBuffer(refill.va + i * refill.entryWords * 4, rx.refillBus[i], rx.rbm, i);
    rx.refillSlot[i] = uint16_t(i);
    ++rx.refillPosted;
  }
  refill.ours = refill.entries - 1;
  dmaWmb();
  store(refill.head, refill.ours * refill.entryWords);
  for (uint32_t radio = 0; radio < kRxRadios; ++radio) {
    HttRing &status = rx.ring[httStatusIndex(radio)];
    for (uint32_t i = 0; i + 1 < status.entries; ++i) {
      // Stock Kiwi mon_status uses RBM=SW3 (8) and SPT-backed cookies (< 65536) so HWCC converts cleanly without PPT OOB.
      putBuffer(status.va + i * status.entryWords * 4, rx.statusBus[radio][i], kRxBufRbmSw3, httMonStatusCookie(radio, i));
      rx.statusSlotBuffer[radio][i] = i;
    }
    status.ours = status.entries - 1;
    dmaWmb();
    store(status.head, status.ours * status.entryWords);
  }
}

// Reject unrepresentable rings before writing any part of the message.
// With stock56Msi, emits the 56-byte (14-word) stock Android wire format and populates w8..w10 MSI target/vector
// on ERR_DST (rid=7), TX_MON_DST (rid=10), and MON_STATUS (rid=1) when msiBus != 0.
inline uint32_t httBuildSrngSetup(uint8_t *at, uint32_t capacity, const HttRing &r, bool withThresholds = true,
                                  bool stock56Msi = false, uint64_t msiBus = 0, uint32_t msiDataBase = 0)
{
  using namespace httdetail;
  uint32_t bytes = kHttSrngSetupWords * 4;
  if (stock56Msi) bytes = kHttSrngSetupWords56 * 4;
  if (!at || capacity < bytes || !r.planned || r.radio > 0xffu || r.htt > 0xffu || r.kind > kHttSwToSw ||
      !r.entryWords || r.entryWords > 0xffu || !r.entries || uint64_t(r.entries) * r.entryWords > 0xffffu) return 0;
  for (uint32_t i = 0; i < bytes; ++i) at[i] = 0;
  put32(at + 0, kHttMsgSrngSetup | r.radio << 8 | r.htt << 16 | r.kind << 24);
  put32(at + 4, uint32_t(r.bus & 0xffffffffu));
  put32(at + 8, uint32_t(r.bus >> 32));
  put32(at + 12, (r.entries * r.entryWords) | r.entryWords << 16 |
                     (r.kind == kHttSwToHw ? kHttSrngLoopCountDisable : 0u));
  put32(at + 16, uint32_t(r.headBus & 0xffffffffu));
  put32(at + 20, uint32_t(r.headBus >> 32));
  put32(at + 24, uint32_t(r.tailBus & 0xffffffffu));
  put32(at + 28, uint32_t(r.tailBus >> 32));
  // MSI address and data (W8..W10): none unless stock56Msi enables them on ERR_DST / TX_MON_DST / MON_STATUS.
  if (stock56Msi && msiBus &&
      (r.htt == kHttRingRxdmaNonMonitorDest || r.htt == kHttRingTxMonDst || r.htt == kHttRingRxdmaMonitorStatus)) {
    const uint32_t vec =
        r.htt == kHttRingRxdmaMonitorStatus ? kHttMsiVecMonStatus : kHttMsiVecErrDst;
    put32(at + 32, uint32_t(msiBus & 0xffffffffu));
    put32(at + 36, uint32_t(msiBus >> 32));
    put32(at + 40, (msiDataBase & ~0x1fu) | vec);
  }
  if (withThresholds) {
    put32(at + 44, r.w11);
    put32(at + 48, r.w12);
  }
  return bytes;
}

// Stock Android 4-byte HTT H2T message 0x25 / 0x125 (sent after VDEV attach).
inline uint32_t httBuildVdevMsg25(uint8_t *at, uint32_t capacity, uint8_t vdevId = 0)
{
  using namespace httdetail;
  if (!at || capacity < 4u) return 0;
  put32(at, kHttH2tVdevStatsCfg | (uint32_t(vdevId) << 8));
  return 4;
}

// Kiwi's htt_soc_attach_target sends only the message type. The existing Level 8
// transmit path requests TCL metadata v2 explicitly.
inline uint32_t httBuildVersionReq(uint8_t *at, uint32_t capacity, bool requestTclV2 = false)
{
  using namespace httdetail;
  if (!at || capacity < (requestTclV2 ? 8u : 4u)) return 0;
  put32(at, kHttMsgVersionReq);
  if (!requestTclV2) return 4;
  put32(at + 4, kHttOptionTclMetadataVersion | kHttOptionTclMetadataLength << 8 | kHttTclMetadataV2 << 16);
  return 8;
}

// Offline/diagnostic HTT_H2T_MSG_TYPE_PPDU_STATS_CFG (0x11, 4 B): bit 8 = SOC stats, 15:9 = pdev_id mask, 31:16 = TLV mask.
inline uint32_t httBuildPpduStatsCfg(uint8_t *at, uint32_t capacity, uint32_t pdevMask, uint32_t tlvMask)
{
  using namespace httdetail;
  if (!at || capacity < 4u || !pdevMask || pdevMask > 0x7fu) return 0;
  put32(at, kHttMsgPpduStatsCfg | ((pdevMask & 0x7fu) << 9) | ((tlvMask & 0xffffu) << 16));
  return 4;
}

// Stock Android little-endian wire words for the 40-byte Toeplitz FST key (w9 masked to 27 bits in httBuildRxFlowFstSetup).
inline constexpr uint32_t kHttDefaultFstKey[10] = {
    0xda565a6du, 0xc20e5b25u, 0x3d256741u, 0xb08fa343u, 0xcb2bcad0u,
    0x8d30abaeu, 0x7fe6500bu, 0x71123e5cu, 0x4ab53289u, 0x3c1e2805u,
};

// Stock Kiwi HTT_H2T_MSG_TYPE_RX_FLOW_FST_SETUP (0x12, 56 B, dp_htt_rx_flow_fst_setup).
inline uint32_t httBuildRxFlowFstSetup(uint8_t *buf, uint32_t cap, uint8_t pdevId, uint32_t cmemLo, uint32_t addrHi,
                                       const uint32_t keyWords[10])
{
  using namespace httdetail;
  if (!buf || cap < kHttRxFlowFstBytes || !keyWords) return 0;
  for (uint32_t i = 0; i < kHttRxFlowFstBytes; ++i) buf[i] = 0;
  put32(buf + 0, kHttH2tRxFlowFstSetup | (uint32_t(pdevId) << 8));
  put32(buf + 4, (kHttFstMaxEntries & 0xfffffu) | ((kHttFstMaxSearch & 0xffu) << 20) | ((kHttFstBaseTypeCmem & 0x3u) << 28));
  put32(buf + 8, cmemLo);
  put32(buf + 12, addrHi);
  for (unsigned i = 0; i < 9; ++i) put32(buf + 16 + i * 4, keyWords[i]);
  put32(buf + 52, keyWords[9] & 0x07ffffffu);
  return kHttRxFlowFstBytes;
}

// Stock Kiwi HTT_H2T_MSG_TYPE_RX_FISA_CFG (0x15, 12 B, dp_htt_rx_fisa_config).
inline uint32_t httBuildRxFisaConfig(uint8_t *buf, uint32_t cap, uint32_t word1 = kHttFisaEnableMask,
                                     uint32_t word2 = kHttFisaTimeout)
{
  using namespace httdetail;
  if (!buf || cap < kHttRxFisaBytes) return 0;
  put32(buf + 0, kHttH2tRxFisaConfig);
  put32(buf + 4, word1);
  put32(buf + 8, word2);
  return kHttRxFisaBytes;
}

// Record the version, PPDU format and peer mappings without retaining the receive buffer.
inline void httReceive(HttRx &rx, const uint8_t *payload, uint32_t length)
{
  using namespace httdetail;
  if (!payload || length < 4) return;
  ++rx.t2hMessages;
  const uint32_t word0 = get32(payload);
  const uint32_t type = word0 & 0xffu;
  bool known = false;
  for (uint32_t i = 0; i < rx.t2hTypeCount; ++i) known = known || rx.t2hTypes[i] == type;
  if (!known && rx.t2hTypeCount < sizeof rx.t2hTypes / sizeof rx.t2hTypes[0]) rx.t2hTypes[rx.t2hTypeCount++] = type;
  if (type == kHttT2hVersionConf) {
    rx.versionSeen = true;
    rx.versionMinor = (word0 >> 8) & 0xffu;
    rx.versionMajor = (word0 >> 16) & 0xffu;
  } else if (type == kHttT2hPpduIdFormat) {
    if (length < 12) {
      ++rx.ppduShort;
      return;
    }
    ++rx.ppduFormats;
    const uint32_t format = get32(payload + 8);
    if (format & (1u << 16)) {
      ++rx.ppduValid;
      rx.ppduLinkBits = uint8_t((format >> 17) & 31u);
      rx.ppduLinkOffset = uint8_t((format >> 22) & 31u);
    }
  } else if (type == kHttT2hPeerMap || type == kHttT2hPeerMap2 || type == kHttT2hPeerMap3 || type == kHttT2hPeerUnmap ||
             type == kHttT2hPeerUnmap2) {
    if (length < 12) return;
    const bool unmap = type == kHttT2hPeerUnmap || type == kHttT2hPeerUnmap2;
    HttPeerMap &p = rx.peer[rx.peerEvents % kHttPeerMapsKept];
    renew(p);
    p.type = type;
    p.unmapped = unmap;
    p.vdevId = (word0 >> 8) & 0xffu;
    p.peerId = (word0 >> 16) & 0xffffu;
    const uint32_t lo = get32(payload + 4), word2 = get32(payload + 8);
    for (unsigned i = 0; i < 4; ++i) p.mac[i] = uint8_t(lo >> (8 * i));
    p.mac[4] = uint8_t(word2 & 0xffu);
    p.mac[5] = uint8_t((word2 >> 8) & 0xffu);
    if (!unmap) {
      const uint32_t word3 = length >= 16 ? get32(payload + 12) : 0;
      if (type == kHttT2hPeerMap3) {
        p.hwPeerId = word3 & 0xffffu;
        p.astHash = word3 >> 16;
      } else {
        p.hwPeerId = (word2 >> 16) & 0xffffu;
        p.astHash = type == kHttT2hPeerMap2 ? (word3 & 0xffffu) : 0;
      }
      p.hasSearch = type != kHttT2hPeerMap && length >= 16;
      ++rx.peerMaps;
    } else {
      ++rx.peerUnmaps;
    }
    ++rx.peerEvents;
  }
}

// Level 8: the refill ring kept full. A buffer that came back to the host (out of the reorder unit's ring or a release ring,
// WifiDp.h) goes into the refill ring again; the firmware hands it on to a radio's buffer ring. One entry always stays free
// (the two pointers alone tell full from empty).
inline uint32_t httRefillFree(const HttRx &rx)
{
  using namespace httdetail;
  const HttRing &r = rx.ring[kHttRefill];
  if (!r.planned || !r.entries) return 0;
  const uint32_t tail = r.announced ? slotOf(r, load(r.tail)) : 0;
  const uint32_t used = (r.ours + r.entries - tail) % r.entries;
  return r.entries - 1 - used;
}

// True when buffer cookie is already sitting unconsumed in the refill ring between tail and ours.
inline bool httRefillIsQueuedAtTail(const HttRx &rx, uint32_t buffer, uint32_t tail)
{
  using namespace httdetail;
  const HttRing &r = rx.ring[kHttRefill];
  if (buffer >= kRxRefillEntries - 1 || !r.planned || !r.entries || !r.va) return false;
  const uint32_t slot = rx.refillSlot[buffer];
  if (slot >= r.entries) return false;
  const bool queued = tail <= r.ours ? (tail <= slot && slot < r.ours) : (slot >= tail || slot < r.ours);
  if (!queued) return false;
  const uint32_t info = get32(r.va + slot * r.entryWords * 4 + 4);
  return ((info >> kRxBufCookieShift) & kRxBufCookieMask) == buffer;
}

// Buffer `buffer` (its cookie) into the refill ring again. A duplicate completion
// cannot queue a second copy while the first post is still waiting for firmware.
inline bool httRefillPost(HttRx &rx, uint32_t buffer)
{
  using namespace httdetail;
  HttRing &r = rx.ring[kHttRefill];
  if (buffer >= kRxRefillEntries - 1 || !r.planned || !r.entries) return false;
  const uint32_t tail = r.announced ? slotOf(r, load(r.tail)) : 0;
  const uint32_t next = (r.ours + 1) % r.entries;
  if (next == tail) return false;
  if (httRefillIsQueuedAtTail(rx, buffer, tail)) {
    ++rx.refillDupSkipped;
    return false;
  }
  if (rx.errDstOwnedByDp && rx.refillVa[buffer]) {
    put32(rx.refillVa[buffer] + kRxDescInfo14, 0u);
    put32(rx.refillVa[buffer] + kRxDescMpduInfo4, 0u);
  }
  putBuffer(r.va + r.ours * r.entryWords * 4, rx.refillBus[buffer], rx.rbm, buffer);
  rx.refillSlot[buffer] = uint16_t(r.ours);
  r.ours = next;
  dmaMb();
  store(r.head, r.ours * r.entryWords);
  ++rx.refillPosted;
  return true;
}

// Retain completed DMA buffers until the firmware has refill ring room, matching
// ath12k/dp_rx.c ath12k_dp_rx_bufs_replenish() / rx_desc_free_list.
inline bool httRefillReturn(HttRx &rx, uint32_t cookie, uint64_t bus)
{
  if (cookie >= kRxRefillEntries - 1 || !bus || bus != rx.refillBus[cookie] || rx.held[cookie]) return false;
  rx.held[cookie] = true;
  rx.returned[(rx.returnFirst + rx.returnCount++) % kRxRefillEntries] = uint16_t(cookie);
  return true;
}

// Sample firmware refill tail once and publish the entire batch with one DMA write barrier.
inline uint32_t httRefillFlush(HttRx &rx, bool *deferred = nullptr)
{
  using namespace httdetail;
  if (deferred) *deferred = false;
  if (!rx.returnCount) return 0;
  HttRing &r = rx.ring[kHttRefill];
  if (!r.planned || !r.entries) return 0;
  const uint32_t free = httRefillFree(rx);
  if (deferred && rx.returnCount > free) *deferred = true;
  const uint32_t count = rx.returnCount < free ? rx.returnCount : free;
  for (uint32_t i = 0; i < count; ++i) {
    const uint16_t cookie = rx.returned[rx.returnFirst];
    rx.returnFirst = (rx.returnFirst + 1) % kRxRefillEntries;
    rx.held[cookie] = false;
    if (rx.errDstOwnedByDp && rx.refillVa[cookie]) {
      put32(rx.refillVa[cookie] + kRxDescInfo14, 0u);
      put32(rx.refillVa[cookie] + kRxDescMpduInfo4, 0u);
    }
    putBuffer(r.va + r.ours * r.entryWords * 4, rx.refillBus[cookie], rx.rbm, cookie);
    rx.refillSlot[cookie] = uint16_t(r.ours);
    r.ours = (r.ours + 1) % r.entries;
  }
  if (count) {
    // Order prior RX buffer reads and refill descriptor writes before advancing the firmware-visible head.
    dmaMb();
    store(r.head, r.ours * r.entryWords);
    rx.refillPosted += count;
    rx.returnCount -= count;
  }
  return count;
}

// The newest peer map for an address and a device, or null.
inline const HttPeerMap *httPeerMapOf(const HttRx &rx, uint32_t vdevId, const uint8_t *mac)
{
  const uint32_t kept = rx.peerEvents < kHttPeerMapsKept ? rx.peerEvents : kHttPeerMapsKept;
  for (uint32_t i = 0; i < kept; ++i) {
    const HttPeerMap &p = rx.peer[(rx.peerEvents - 1 - i) % kHttPeerMapsKept];
    bool same = p.vdevId == vdevId || p.unmapped;   // an unmap names no device
    for (unsigned k = 0; k < 6 && same; ++k) same = p.mac[k] == mac[k];
    if (same) return p.unmapped ? nullptr : &p;
  }
  return nullptr;
}

// One turn: the refill ring's tail read (what the firmware has taken so far), each status ring's buffers the hardware took
// given back, the error ring's tail moved up to the hardware's head, and each radio's buffer ring's fill noted. Nothing of
// what the hardware wrote is read: at this level the rings exist so that the radio can receive at all.
inline void httTurn(HttRx &rx)
{
  using namespace httdetail;
  HttRing &refill = rx.ring[kHttRefill];
  if (refill.announced) {
    const uint32_t tail = slotOf(refill, load(refill.tail));
    rx.refillTaken = tail;   // how far the firmware has read (it wraps only after the whole ring)
  }
  for (uint32_t radio = 0; radio < kRxRadios; ++radio) {
    HttRing &status = rx.ring[httStatusIndex(radio)];
    if (!status.announced) continue;
    const uint32_t tail = slotOf(status, load(status.tail));
    // The free slots run from our head up to one before the hardware's tail; every buffer the hardware took between its old
    // and its new tail goes back in, in the order it was taken.
    uint32_t moved = 0;
    while ((status.ours + 1) % status.entries != tail) {
      // the oldest slot the hardware has taken is the one right after our head
      const uint32_t takenSlot = (status.ours + 1) % status.entries;
      const uint32_t buffer = rx.statusSlotBuffer[radio][takenSlot];
      putBuffer(status.va + status.ours * status.entryWords * 4, rx.statusBus[radio][buffer % (kRxMonStatusEntries - 1)],
                kRxBufRbmSw3, httMonStatusCookie(radio, buffer % (kRxMonStatusEntries - 1)));
      rx.statusSlotBuffer[radio][status.ours] = buffer;
      status.ours = (status.ours + 1) % status.entries;
      ++moved;
      if (moved == status.entries) break;
    }
    if (moved) {
      dmaWmb();
      store(status.head, status.ours * status.entryWords);
      rx.statusRecycled += moved;
    }
  }
  for (uint32_t radio = 0; radio < kRxRadios; ++radio) {
    HttRing &errors = rx.ring[httErrDstIndex(radio)];
    if (!errors.announced || (radio == 0u && rx.errDstOwnedByDp)) continue;
    const uint32_t head = slotOf(errors, load(errors.head));
    if (head != errors.ours) {
      rx.errorsSeen += (head + errors.entries - errors.ours) % errors.entries;
      errors.ours = head;
      dmaMb();
      store(errors.tail, errors.ours * errors.entryWords);
    }
  }
  for (uint32_t radio = 0; radio < kRxRadios; ++radio) {
    const HttRing &mac = rx.ring[httMacBufIndex(radio)];
    if (mac.announced) rx.macBufFilled[radio] = slotOf(mac, load(mac.head));
  }
}

}  // namespace pianowifi
