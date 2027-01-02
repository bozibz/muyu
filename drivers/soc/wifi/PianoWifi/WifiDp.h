// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 8, the data path: the rings the host programs itself and the frames that go through them — a portable piece
// the owner steps from the ladder's thread (host tests: tests/dp_host.cpp, against a model of the chip's rings). New code for
// this repository; the registers, ring identifiers, descriptor layouts and bit positions are WifiHw.h's (§13.6), facts of the
// Ubuntu tree of for WCN7860 (QCC2072's HAL), read for those facts only — no code, comment or table of
// it is here.
//
// The rings (all in the 32-bit window; each the copy engine's register layout, programmed through the chip window):
//   transmit      TCL data ring 1 (host -> TCL), its completions on WBM2SW0: a frame of en0 (802.3) goes out as one
//                 descriptor naming a transmit buffer of ours; its completion gives the buffer back
//   receive       REO2SW1 through REO2SW4 share one poll budget. Hash steering still targets REO2SW1.
//                 REO2SW0: the reorder unit's exceptions (counted and passed over); WBM2SW3, the receive error ring: receive
//                 buffers the hardware released (given back); the WBM idle link ring and its link descriptors (the lists the
//                 receive DMA and the reorder unit build). WBM2SW1 is left alone: this chip's own host never programs it (the
//                 buffers' manager "software ring 1" names them as the host's, the releases come on ring 3), and a ring the
//                 firmware may own is not ours to reprogram.
//   refill        the data interface's refill ring (WifiHtt.h): every receive buffer that comes back is posted again, so the
//                 radio never runs dry (before level 8 the 511 buffers were handed out once)
// Received frames are 802.3 (the device's receive decapsulation is Ethernet since level 7's parameters): the frame starts at
// the receive descriptor's end plus its L3 padding. An EAPOL frame (type 0x888e) goes to the owner's 802.1X path, every other
// frame to en0. Nothing here allocates, maps or sleeps.
#pragma once
#include <stdint.h>
#include "PianoWifiNet.h"
#include "WifiCe.h"
#include "WifiHtt.h"
#include "WifiHw.h"
#include "WifiMhi.h"
#include "WifiSmmuWindow.h"

namespace pianowifi {

// WCN7850/QCC2072-derived data-path ring sizes from Linux ath12k (erhai-v1.0.2, ATH12K_QMI_MEMORY_MODE_DEFAULT per wifi7/pci.c:168):
// DP_TCL_DATA_RING_SIZE=512 (dp.h:205, dp.c:464), DP_REO_DST_RING_SIZE=2048 (dp.h:209, dp_rx.c:314),
// DP_REO_EXCEPTION_RING_SIZE=128 (dp.h:211, dp.c:498), WBM2SW3 rx_release_ring_size=16384 (core.c:56, dp.c:489-491),
// WBM idle link=32768 (dp.c:709-734, dp.h:188-194, hal.h:45-48: 2730+227+4681+10922=18560 rounded up to power of 2;
// direct ring since 32768*8=256 KiB < 2 MiB threshold at dp.c:788-793). TX copies frames into DMA-window buffers rather than
// WBM2SW0 hardware SRNG TX completion ring uses 1024 entries (power-of-two hardware ring, distinct from WMI num_msdu_desc).
constexpr uint32_t kDpTclEntries = 512, kDpTxCompEntries = 1024u, kDpReoEntries = 2048, kDpReoExcEntries = 128,
                   kDpRelEntries = 16384, kDpIdleEntries = 32768;
constexpr uint32_t kDpSw2WbmEntries = 64, kDpReoReinjectEntries = 32, kDpReoCmdEntries = 256, kDpReoStatusEntries = 2048;
constexpr uint32_t kDpTcl4Entries = 1024, kDpFullReoExtraRings = 4;
constexpr uint32_t kDpTxBuffers = kDpTxCompEntries - 1, kDpTxBufferBytes = 2048;
// Linux ath12k/pci.c netif_napi_add (NAPI_POLL_WEIGHT=64) and wifi7/dp_rx.c:785.
constexpr uint32_t kDpRxBudget = 64;
constexpr uint32_t kDpReoErrQueueAddrZero = 0;   // the reorder unit's error 0: no queue descriptor for the frame's TID
constexpr uint32_t kDpLinkDescBytes = 128;
// An MSDU link descriptor (the exception ring's entries name these): a 4-byte header, the next descriptor's address info (8),
// a word, the PN (16), then six MSDU details of 16 bytes each, each starting with its buffer's address info (cookie in 31:12 of
// its second word). 32 + 6 * 16 = 128 (layout facts as ath12k's hal_rx_msdu_link; no code taken).
constexpr uint32_t kDpLinkNextAt = 4, kDpLinkMsduAt = 32, kDpLinkMsduBytes = 16, kDpLinkMsduInfoAt = 8, kDpMsdusPerLink = 6;
static_assert(kDpLinkMsduAt + kDpMsdusPerLink * kDpLinkMsduBytes == kDpLinkDescBytes, "MSDU link descriptor layout");
constexpr uint32_t kDpMaxLinkChain = kDpSw2WbmEntries - 1u;   // longest link chain one SW2WBM0 batch returns
constexpr uint32_t kDpDot11HdrBytes = 24u, kDpCcmpHdrBytes = 8u;
constexpr uint32_t kDpFrameMax = 1600;   // an 802.3 frame of en0 (1514 and a VLAN tag, rounded)
constexpr uint32_t kDpReasmBytes = 8192u, kDpReasmMaxBufs = 5u;

// An A-MSDU's rx_mpdu_start, from its first MSDU (non-first subframes leave it unpopulated).
struct DpMpduMeta {
  uint16_t peerId = 0xffffu;
  uint16_t fctrl = 0;
  uint8_t tid = 0;
  bool toDs = false;
  bool fromDs = false;
  bool encrypted = false;
  bool addrValid = false;
  uint8_t addr1[6] = {};
  uint8_t addr2[6] = {};
  uint8_t addr3[6] = {};
};

// Descriptor metadata for AWDL classification and fail-closed en0 isolation.
struct DpRxMeta {
  uint16_t peerId = 0xffffu;
  uint16_t fctrl = 0;
  uint32_t peerMeta = 0;
  uint32_t decap = 0;
  uint32_t csumValid = 0;
  uint8_t tid = 0;
  bool first = false;
  bool last = false;
  bool toDs = false;
  bool fromDs = false;
  bool encrypted = false;
  bool mcbc = false;
  bool addrValid = false;
  bool fromErrDst = false;
  uint8_t addr1[6] = {};
  uint8_t addr2[6] = {};
  uint8_t addr3[6] = {};
  uint64_t ppduTs = 0;
};

// piano-wifi-l8=N, level 8's switches (each the A/B of a default): bit 0 the receive buffers return to software ring 1 (the
// refill ring's manager; off: the firmware's own, as levels 6 and 7 have it), bit 1 the receive ring selection sent for both
// radio buffer rings, bit 2 the data path's rings programmed at all (off: level 8 does nothing), bit 3 EAPOL frames
// also to en0 (by default only to the 802.1X port), bit 4 the transmit side (off: nothing is sent, the receive side runs).
// Bit 5: the rings programmed at level 6's start, before the copy engine (off: at level 7's start). Boot 10c's reset at that
// placement was the ladder's stack overflowing (10d's mailbox), not the rings.
constexpr uint32_t kL8RbmSw1 = 1u << 0, kL8RxSelection = 1u << 1, kL8Rings = 1u << 2, kL8EapolToEn0 = 1u << 3, kL8Tx = 1u << 4,
                   kL8AtLevel6 = 1u << 5;
// Since boots 10f-a/b (2026-11-14): software ring 1 for the buffers, confirmed on the tablet (with the firmware's manager the
// firmware asserts as the first data frames come; 10f-b), and the rings at level 6's start so that a buffer released during
// the scan finds its ring: 0x37.
constexpr uint32_t kL8Default = kL8RbmSw1 | kL8RxSelection | kL8Rings | kL8Tx | kL8AtLevel6;

struct DpTxBuf {
  uint8_t *va = nullptr;
  uint64_t bus = 0;
  uint32_t length = 0;
  uint16_t nextFree = 0;
  bool busy = false;
};

// One released receive buffer as the release ring and the buffer itself describe it (boot 10f-c: 1891 releases after the
// keys, no frame delivered): the release's source and its push reason and error code, the descriptor's error bits, and two
// protocol facts of the frame (group addressed or not, its Ethernet type). Nothing private: no address, no payload.
struct DpRelRecord {
  uint32_t source = 0, rxdmaPush = 0, rxdmaError = 0, reoPush = 0, reoError = 0, info13 = 0, length = 0, etherType = 0;
  bool groupAddressed = false, descRead = false;
};
constexpr unsigned kDpRelRecords = 16;

struct DpStats {
  // receive
  uint32_t rxByRing[kDpReoDstRings] = {};
  uint32_t rxEntries = 0, rxFrames = 0, rxEapol = 0, rxBytes = 0, rxNotDone = 0, rxBadCookie = 0, rxErrors = 0, rxNullData = 0,
           rxMulti = 0, rxMultiBuf = 0, rxAmsdu = 0, rxAmsduDrop = 0, rxNotEthernet = 0, rxTooLong = 0, rxLinkDesc = 0,
           rxRecycled = 0, rxRecycleFull = 0;
  uint32_t excEntries = 0, relEntries = 0, relRecycled = 0, relOther = 0, relDelivered = 0;
  uint32_t rxHeldDuplicates = 0, rxBeforeRepost = 0, rxRbm4 = 0, rxRbm6 = 0, rxRbm8 = 0, rxRbmOther = 0;
  uint32_t rxPushReasonFiltered = 0;
  uint32_t excLinks = 0, excBufRecycled = 0, excBufOther = 0, excLinkForeign = 0;   // the exception ring's buffers taken back
  uint32_t excLinksReturned = 0, excLinksRelMsdu = 0, excSw2WbmFull = 0;
  uint32_t errDstEntries = 0, errDstLinks = 0, errDstBufRecycled = 0, errDstDelivered = 0, errDstForeign = 0;
  uint32_t errDstCoalesced = 0, errDstCoalesceDrop = 0;
  uint32_t lastErrDstPush = 0, lastErrDstCode = 0, lastErrDstDecap = 0, lastErrDstInfo13 = 0, lastErrDstLen = 0,
           lastErrDstFc = 0;
  uint32_t relBadDescType = 0, relBadSource = 0, relBadRbm = 0;
  // hardware cookie conversion: the REO entries' converted value against the cookie, the converted releases and completions
  uint32_t ccReoMatch = 0, ccReoZero = 0, ccReoMismatch = 0, relCcConverted = 0, relCcBadVa = 0, txCcConverted = 0;
  uint32_t relBySource[8] = {}, relRxdmaError[32] = {}, relReoError[32] = {}, relGroup = 0, relUnicast = 0;
  DpRelRecord rel[kDpRelRecords];   // the first kDpRelRecords releases
  uint32_t relRecorded = 0;
  uint32_t groupRead = 0, groupMissed = 0, groupMissedKey = 0;   // AP group frames decrypted / undecryptable (ref: erhai 9ecc7cc8)
  uint32_t lastEapolLength = 0, lastDecap = 0, lastErrors = 0, lastPushReason = 0, lastErrorCode = 0;
  // transmit
  uint32_t txFrames = 0, txBytes = 0, txNoBuffer = 0, txRingFull = 0, txTooLong = 0, txNotReady = 0, txCompletions = 0,
           txAcked = 0, txNotAcked = 0, txFwReleased = 0, txOtherRelease = 0, txBadCookie = 0, txEapol = 0;
  uint32_t txDoorbells = 0, txCsumOffload = 0, rxCsumValid = 0;
  uint32_t txCacheCleans = 0, rxCacheCleans = 0, txCacheSkips = 0, rxCacheSkips = 0;
  uint32_t lastTxReason = 0, lastTxSource = 0;
};

// A completion already visible before a cookie was reposted cannot belong to its new use.
// Keep absolute positions across ring wraps. The largest backlog (WBM) drains in at most
// 256 polls. Each busy REO destination gets at least 16 entries per poll, or all it has.
struct RxPostHistory {
  static constexpr uint32_t exc = kDpReoDstRings, rel = exc + 1, rings = rel + 1;
  static constexpr uint32_t depth = (kDpRelEntries + kDpRxBudget - 1) / kDpRxBudget;
  static_assert(depth * (kDpRxBudget / kDpReoDstRings) >= kDpReoEntries && depth * kDpRxBudget >= kDpReoExcEntries);
  uint64_t poll = 0, consumed[rings] = {}, end[depth][rings] = {}, posted[kRxRefillEntries] = {};

  void observe(unsigned ring, uint32_t pending)
  {
    end[poll % depth][ring] = consumed[ring] + pending;
  }

  bool beforeRepost(unsigned ring, uint32_t cookie) const
  {
    const uint64_t last = posted[cookie];
    return last && poll - last < depth && consumed[ring] <= end[last % depth][ring];
  }
};

struct Dp {
  CeRing tcl, txComp, reo, reoExc, rel3, idle;
  CeRing sw2wbm, reoReinject, reoCmd, reoStatus;
  CeRing tclExtra[2];
  CeRing txCompExtra[2];
  CeRing reoExtra[kDpReoDstRings - 1];
  CeRing tcl4, wbm2sw5;
  CeRing reoFullExtra[kDpFullReoExtraRings];
  bool full23 = false;
  uint8_t *linkVa = nullptr;
  uint64_t linkBus = 0;
  uint32_t linkDescs = 0;
  uint8_t *sptVa = nullptr;
  uint64_t sptBus = 0;
  uint32_t sptPages = 0, sptFilled = 0;   // SPT pages, and how many of their slots hold their cookie's tag
  uint32_t cmemBase = 0, cmemSize = 0;
  bool cmemValid = false, hwCcWanted = false, hwCcConfigured = false;
  DpTxBuf tx[kDpTxBuffers];
  static_assert(kDpTxBuffers <= UINT16_MAX);
  uint32_t freeTx = 0;             // index of first free TX cookie, kDpTxBuffers ends the list
  HttRx *rx = nullptr;             // the refill ring the receive buffers go back into
  RxLayout rxLayout = RxLayout::Port;
  bool planned = false, programmed = false, txReady = false, stockMmio = false, stockSrngReset = false;
  uint32_t vdevId = 0, pdevId = 0, bank = 0, tclMetadata = 0, searchIndex = 0, cacheSet = 0, tid = 0;
  uint8_t bssid[6] = {};           // associated AP BSSID for silent GTK rekey failure detection
  uint32_t writes = 0;
  uint64_t msiBus = 0;
  uint32_t msiDataBase = 0, msiRings = 0;
  bool msiEnabled = false;
  uint32_t reoCookieCfg = 0, wbmCookieConvert = 0;   // read back at programming, for the log (WifiHw.h)
  uint32_t reoCookieCfg0 = 0, wbmCookieCfg0 = 0, wbmCookieCfg1 = 0, wbmCookieCfg2 = 0, wbmCookieCfg3 = 0;
  uint32_t probeGen = 0, probeIdleMisc = 0;          // block 0's two reads
  uint32_t blocksDone = 0;                           // how many of dpProgramBlocks' blocks ran
  DpStats st;
  RxPostHistory rxHistory;
  bool rxInContinuation[kDpReoDstRings] = {};
  bool rxAmsduActive[kDpReoDstRings] = {};
  DpMpduMeta rxAmsduMpdu[kDpReoDstRings] = {};
  uint8_t errDstReasm[kDpReasmBytes] = {};
  uint32_t txStaged = 0;
  bool coherentActive = false;
  void *syncCtx = nullptr;
  void (*syncForDevice)(void *ctx, const void *addr, uint32_t length) = nullptr;
  void (*syncForCpu)(void *ctx, const void *addr, uint32_t length) = nullptr;
};

// Configure hot-path TX/RX DMA coherency mode strictly gated by SMMU_IDR0.CTTW (bit 14).
inline void dpSetCoherentMode(Dp &dp, bool optIn, bool iovaActive, uint32_t smmuIdr0, bool iovaTableLive)
{
  dp.coherentActive = coherentDmaActive(optIn, iovaActive, iova::idr0HasCttw(smmuIdr0), iovaTableLive);
}

// Translate PIANO_WIFI_CSUM_* transmit offload requests into TCL descriptor info2 enable bits.
inline uint32_t dpTclCksumBits(uint32_t flags)
{
  uint32_t bits = 0;
  if (flags & PIANO_WIFI_CSUM_IP4) bits |= kDpTclCksumIp4;
  if (flags & PIANO_WIFI_CSUM_TCP4) bits |= kDpTclCksumTcp4;
  if (flags & PIANO_WIFI_CSUM_UDP4) bits |= kDpTclCksumUdp4;
  if (flags & PIANO_WIFI_CSUM_TCP6) bits |= kDpTclCksumTcp6;
  if (flags & PIANO_WIFI_CSUM_UDP6) bits |= kDpTclCksumUdp6;
  return bits;
}

// Translate WCN7850/QCC2072 msdu_end info11/info13 into verified PIANO_WIFI_CSUM_* bits.
// Fails closed (returns 0) when IP header is missing, fragmented, has extension headers,
// ambiguous IP version, or either IP or L4 hardware checksum verification failed.
inline uint32_t dpRxCksumValid(uint32_t info11, uint32_t info13)
{
  if ((info11 & (kRxDescIpFrag | kRxDescIpExtnHdrValid)) || !(info11 & kRxDescIpFixedHdrValid)) return 0;
  if (info13 & (kRxDescIpCksumFail | kRxDescTcpUdpCksumFail)) return 0;
  const bool v4 = (info11 & kRxDescIpv4) != 0;
  const bool v6 = (info11 & kRxDescIpv6) != 0;
  if (v4 == v6) return 0;
  uint32_t valid = v4 ? PIANO_WIFI_CSUM_IP4 : 0u;
  const bool tcp = (info11 & kRxDescTcp) != 0;
  const bool udp = (info11 & kRxDescUdp) != 0;
  if (tcp != udp && (info11 & kRxDescTcpUdpHdrValid)) {
    if (v4 && tcp) valid |= PIANO_WIFI_CSUM_TCP4;
    else if (v4 && udp) valid |= PIANO_WIFI_CSUM_UDP4;
    else if (v6 && tcp) valid |= PIANO_WIFI_CSUM_TCP6;
    else if (v6 && udp) valid |= PIANO_WIFI_CSUM_UDP6;
  }
  return valid;
}

namespace dpdetail {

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
inline uint32_t get16(const uint8_t *at) { return uint32_t(at[0] | at[1] << 8); }

inline void write(Dp &dp, const ChipIo &io, uint32_t address, uint32_t value)
{
  ++dp.writes;
  io.write(io.ctx, address, value);
}

inline bool plan(CeRing &r, Arena &arena, uint32_t entries, uint32_t words, uint32_t r0, uint32_t r2, uint32_t ringId,
                 uint8_t *pointers, uint64_t pointersBus, uint32_t &index)
{
  uint64_t bus = 0;
  uint8_t *va = arenaAlloc(arena, entries * words * 4, &bus);
  if (!va) return false;
  r.va = va;
  r.bus = bus;
  r.entries = entries;
  r.words = words;
  r.r0 = r0;
  r.r2 = r2;
  r.shadowReg = 0;
  r.ringId = ringId;
  r.ours = r.taken = 0;
  r.theirs = reinterpret_cast<volatile uint32_t *>(pointers + 4 * index);
  r.theirsBus = pointersBus + 4 * index;
  ++index;
  return true;
}

// One ring's registers: the copy engine's sequence (WifiCe.h programRing), with the idle link ring's two differences — no ring
// identifier check (misc bit 0) and no tail pointer address (the WBM keeps its own).
inline void program(Dp &dp, const ChipIo &io, CeRing &r, bool hostProduces, bool idleLink = false, uint32_t msiVec = 0,
                    uint32_t producerInt = 0)
{
  const uint32_t sizeWords = r.entries * r.words;
  r.ours = r.taken = 0;
  if (r.theirs) *r.theirs = 0;
  const bool msiOn = !hostProduces && dp.msiEnabled && dp.msiBus != 0u && producerInt != 0u;
  if (dp.stockSrngReset) write(dp, io, r.r0 + kRingMisc, kRingMiscReset);
  if (msiOn) {
    write(dp, io, r.r0 + kRingMsi1BaseLo, uint32_t(dp.msiBus & kRingAddrLowMask));
    write(dp, io, r.r0 + kRingMsi1BaseHi, uint32_t((dp.msiBus >> kRingAddrHiShift) & kRingBaseMsbAddrHi) | kRingMsi1Enable);
    write(dp, io, r.r0 + kRingMsi1Data, msiEncodeData(dp.msiDataBase, msiVec));
  }
  write(dp, io, r.r0, uint32_t(r.bus & kRingAddrLowMask));
  write(dp, io, r.r0 + kRingBaseMsb,
        uint32_t((r.bus >> kRingAddrHiShift) & kRingBaseMsbAddrHi) | (sizeWords & kRingBaseMsbSizeMask) << kRingBaseMsbSizeShift);
  write(dp, io, r.r0 + kRingId, (r.words & kRingIdEntrySizeMask) | (hostProduces ? 0u : (r.ringId & 0xffu) << kRingIdRingIdShift));
  if (hostProduces) {
    write(dp, io, r.r0 + kSrcRingConsumerInt0, 0);
    write(dp, io, r.r0 + kSrcRingConsumerInt1, 0);
    if (!idleLink) {
      write(dp, io, r.r0 + kSrcRingTpAddrLo, uint32_t(r.theirsBus & kRingAddrLowMask));
      write(dp, io, r.r0 + kSrcRingTpAddrHi, uint32_t(r.theirsBus >> kRingAddrHiShift));
    }
  } else {
    write(dp, io, r.r0 + kDstRingProducerInt, msiOn ? producerInt : 0u);
    if (msiOn) {
      write(dp, io, r.r0 + kDstRingProducerInt2, 0u);
      ++dp.msiRings;
    }
    write(dp, io, r.r0 + kDstRingHpAddrLo, uint32_t(r.theirsBus & kRingAddrLowMask));
    write(dp, io, r.r0 + kDstRingHpAddrHi, uint32_t(r.theirsBus >> kRingAddrHiShift));
  }
  write(dp, io, r.r2, 0);
  write(dp, io, r.r2 + 4, 0);
  if (r.shadowReg) write(dp, io, r.shadowReg, 0);
  write(dp, io, r.r0 + kRingMisc,
        kRingMiscEnable | (hostProduces ? kRingMiscLoopCountDisable : 0u) | (idleLink ? kRingMiscNoRingId : 0u));
}

inline uint32_t slotOf(const CeRing &r, uint32_t pointer)
{
  const uint32_t size = r.entries * r.words;
  return size ? (pointer % size) / r.words : 0;
}

inline uint32_t load(const volatile uint32_t *at)
{
  if (!at) return 0;
  const uint32_t v = *at;
  dmaRmb();
  return v;
}

// Linux ath12k/hal.c ath12k_hal_srng_access_end: mb() completes DMA reads before releasing destination slots via MMIO.
inline void publishTail(Dp &dp, const ChipIo &io, CeRing &r)
{
  mb();
  write(dp, io, r.shadowReg ? r.shadowReg : (r.r2 + 4), r.ours * r.words);
}

inline uint32_t pending(const CeRing &r)
{
  const uint32_t head = slotOf(r, load(r.theirs));
  return head >= r.ours ? head - r.ours : r.entries - r.ours + head;
}

inline uint32_t srcFree(const CeRing &r)
{
  if (!r.entries || !r.words) return 0;
  const uint32_t tail = slotOf(r, load(r.theirs));
  const uint32_t used = (r.ours + r.entries - tail) % r.entries;
  return r.entries - 1 - used;
}

// The cookie of a buffer address info (bits 31:12 of its second word), and its address.
inline uint32_t cookieOf(const uint8_t *e) { return get32(e + 4) >> 12; }
inline uint64_t addrOf(const uint8_t *e) { return uint64_t(get32(e)) | uint64_t(get32(e + 4) & 0xffu) << 32; }

inline bool isOwnedLinkAddr(const Dp &dp, const uint8_t *bufAddr)
{
  if (!dp.linkVa || !bufAddr) return false;
  const uint32_t index = cookieOf(bufAddr);
  return index < dp.linkDescs && addrOf(bufAddr) == dp.linkBus + uint64_t(index) * kDpLinkDescBytes;
}

// Count the contiguous prefix of owned MSDU link descriptors in a chain starting at `firstBufAddr`,
// guarding against cycles (Floyd) and capping at SW2WBM0's maximum batch size (ref: erhai 688ca69e).
inline uint32_t countOwnedLinkChain(const Dp &dp, const uint8_t *firstBufAddr)
{
  auto nextOf = [&](const uint8_t *p) -> const uint8_t * {
    if (!p || !isOwnedLinkAddr(dp, p)) return nullptr;
    return dp.linkVa + uint64_t(cookieOf(p)) * kDpLinkDescBytes + kDpLinkNextAt;
  };
  const uint8_t *slow = firstBufAddr;
  const uint8_t *fast = firstBufAddr;
  uint32_t count = 0;
  while (count < kDpMaxLinkChain && slow && isOwnedLinkAddr(dp, slow)) {
    ++count;
    slow = nextOf(slow);
    if (fast) fast = nextOf(fast);
    if (fast) fast = nextOf(fast);
    if (slow && fast && isOwnedLinkAddr(dp, slow) && isOwnedLinkAddr(dp, fast) && cookieOf(slow) == cookieOf(fast))
      break;
  }
  return count;
}

inline void returnLinkDescAddr(Dp &dp, uint32_t lo, uint32_t hi, uint32_t action)
{
  CeRing &wbm = dp.sw2wbm;
  uint8_t *dst = wbm.va + wbm.ours * wbm.words * 4;
  put32(dst + 0, lo);
  put32(dst + 4, hi);
  put32(dst + 8, kDpRelSrcSw | (action & 0x7u) << kDpWbmRelBmActShift |
                     kDpWbmRelDescTypeMsduLink << kDpWbmRelDescTypeShift);
  for (uint32_t w = 3; w < wbm.words; ++w) put32(dst + w * 4, 0);
  wbm.ours = (wbm.ours + 1) % wbm.entries;
}

inline void returnLinkDesc(Dp &dp, const uint8_t *reoEntry, uint32_t action)
{
  returnLinkDescAddr(dp, get32(reoEntry + 0), get32(reoEntry + 4), action);
}
// Two consecutive words as one 64-bit value (a converted entry's SPT value).
inline uint64_t vaAt(const uint8_t *e, unsigned word) { return uint64_t(get32(e + 4 * word)) | uint64_t(get32(e + 4 * word + 4)) << 32; }
// The cookie an SPT value of this host names; false for any other value.
inline bool ccCookie(uint64_t va, uint32_t *cookie)
{
  if ((va >> 32) != kDpSptVaTag || uint32_t(va) >= kDpSptPages * kDpSptEntriesPerPage) return false;
  *cookie = uint32_t(va);
  return true;
}

}  // namespace dpdetail

// Every ring, the link descriptors and the transmit buffers out of the window. False when it has no room.
inline bool dpPlan(Dp &dp, Arena &arena, HttRx *rx, RxLayout layout = RxLayout::Port, bool full23 = false)
{
  using namespace dpdetail;
  renew(dp);
  dp.rx = rx;
  dp.rxLayout = layout;
  dp.full23 = full23;
  uint64_t pointersBus = 0;
  uint8_t *pointers = arenaAlloc(arena, 4 * 24, &pointersBus);
  if (!pointers) return false;
  uint32_t index = 0;
  if (!plan(dp.tcl, arena, kDpTclEntries, kDpTclEntryWords, kDpTcl1R0, kDpTcl1R2, 0, pointers, pointersBus, index) ||
      !plan(dp.txComp, arena, kDpTxCompEntries, kDpWbmEntryWords, kDpWbm2Sw0R0, kDpWbm2Sw0R2, kDpRingIdWbm2Sw0, pointers,
            pointersBus, index) ||
      !plan(dp.reo, arena, kDpReoEntries, kDpReoEntryWords, kDpReo2Sw1R0, kDpReo2Sw1R2, kDpRingIdReo2Sw1, pointers, pointersBus,
            index) ||
      !plan(dp.reoExc, arena, kDpReoExcEntries, kDpReoEntryWords, kDpReo2Sw0R0, kDpReo2Sw0R2, kDpRingIdReo2Sw0, pointers,
            pointersBus, index) ||
      !plan(dp.rel3, arena, kDpRelEntries, kDpWbmEntryWords, kDpWbm2Sw0R0 + 3 * kDpWbm2SwR0Stride,
            kDpWbm2Sw0R2 + 3 * kDpWbm2SwR2Stride, kDpRingIdWbm2Sw0 + 3, pointers, pointersBus, index) ||
      !plan(dp.idle, arena, kDpIdleEntries, kDpIdleEntryWords, kDpIdleLinkR0, kDpIdleLinkR2, 0, pointers, pointersBus, index) ||
      !plan(dp.sw2wbm, arena, kDpSw2WbmEntries, kDpWbmEntryWords, kDpSw2WbmR0, kDpSw2WbmR2, 0, pointers, pointersBus, index) ||
      !plan(dp.reoReinject, arena, kDpReoReinjectEntries, kDpReoReinjectEntryWords, kDpReoReinjectR0, kDpReoReinjectR2, 0,
            pointers, pointersBus, index) ||
      !plan(dp.reoCmd, arena, kDpReoCmdEntries, kDpReoCmdEntryWords, kDpReoCmdR0, kDpReoCmdR2, 0, pointers, pointersBus,
            index) ||
      !plan(dp.reoStatus, arena, kDpReoStatusEntries, kDpReoStatusEntryWords, kDpReoStatusR0, kDpReoStatusR2,
            kDpRingIdReoStatus, pointers, pointersBus, index))
    return false;
  for (uint32_t i = 0; i < 2; ++i)
    if (!plan(dp.tclExtra[i], arena, kDpTclEntries, kDpTclEntryWords, kDpTcl1R0 + (i + 1) * kDpTclR0Stride,
              kDpTcl1R2 + (i + 1) * kDpTclR2Stride, 0, pointers, pointersBus, index))
      return false;
  if (!plan(dp.txCompExtra[0], arena, kDpTxCompEntries, kDpWbmEntryWords, kDpWbm2Sw0R0 + 2 * kDpWbm2SwR0Stride,
            kDpWbm2Sw0R2 + 2 * kDpWbm2SwR2Stride, kDpRingIdWbm2Sw0 + 2, pointers, pointersBus, index) ||
      !plan(dp.txCompExtra[1], arena, kDpTxCompEntries, kDpWbmEntryWords, kDpWbm2Sw0R0 + 4 * kDpWbm2SwR0Stride,
            kDpWbm2Sw0R2 + 4 * kDpWbm2SwR2Stride, kDpRingIdWbm2Sw0 + 4, pointers, pointersBus, index))
    return false;
  for (uint32_t i = 0; i < kDpReoDstRings - 1; ++i)
    if (!plan(dp.reoExtra[i], arena, kDpReoEntries, kDpReoEntryWords, kDpReo2Sw1R0 + (i + 1) * kDpReoR0Stride,
              kDpReo2Sw1R2 + (i + 1) * kDpReoR2Stride, kDpRingIdReo2Sw1 + (i + 1), pointers, pointersBus, index))
      return false;
  if (full23) {
    if (!plan(dp.tcl4, arena, kDpTcl4Entries, kDpTclEntryWords, kDpTcl1R0 + 3 * kDpTclR0Stride,
              kDpTcl1R2 + 3 * kDpTclR2Stride, 0, pointers, pointersBus, index) ||
        !plan(dp.wbm2sw5, arena, kDpTxCompEntries, kDpWbmEntryWords, kDpWbm2Sw0R0 + 5 * kDpWbm2SwR0Stride,
              kDpWbm2Sw0R2 + 5 * kDpWbm2SwR2Stride, kDpRingIdWbm2Sw0 + 5, pointers, pointersBus, index))
      return false;
    for (uint32_t i = 0; i < kDpFullReoExtraRings; ++i)
      if (!plan(dp.reoFullExtra[i], arena, kDpReoEntries, kDpReoEntryWords,
                kDpReo2Sw1R0 + (kDpReoDstRings + i) * kDpReoR0Stride,
                kDpReo2Sw1R2 + (kDpReoDstRings + i) * kDpReoR2Stride, kDpRingIdReo2Sw1 + kDpReoDstRings + i,
                pointers, pointersBus, index))
        return false;
  }
  dp.linkDescs = kDpIdleEntries - 1;
  dp.linkVa = arenaAlloc(arena, dp.linkDescs * kDpLinkDescBytes, &dp.linkBus);   // 128-byte aligned (the arena's rule)
  if (!dp.linkVa) return false;
  dp.sptVa = arenaAllocAligned(arena, kDpSptPages * kDpSptPageBytes, kDpSptPageBytes, &dp.sptBus);
  if (!dp.sptVa) return false;
  dp.sptPages = kDpSptPages;
  static_assert(kRxMonStatusCookieBase + kRxRadios * kRxMonStatusEntries <= kDpSptPages * kDpSptEntriesPerPage &&
                    kDpTxBuffers <= kDpSptPages * kDpSptEntriesPerPage,
                "every cookie has an SPT slot");
  for (uint32_t i = 0; i < kDpSptPages * kDpSptEntriesPerPage; ++i) {
    put32(dp.sptVa + 8 * uint64_t(i), i);
    put32(dp.sptVa + 8 * uint64_t(i) + 4, kDpSptVaTag);
  }
  dp.sptFilled = kDpSptPages * kDpSptEntriesPerPage;
  for (uint32_t i = 0; i < kDpTxBuffers; ++i) {
    DpTxBuf &b = dp.tx[i];
    b.nextFree = uint16_t(i + 1);
    b.va = arenaAlloc(arena, kDpTxBufferBytes, &b.bus);
    if (!b.va) return false;
  }
  dp.freeTx = 0;
  dp.planned = true;
  return true;
}

inline void dpConfigureCmem(Dp &dp, uint64_t start, uint64_t size, bool enableHwCc)
{
  if (start >= kChipWindowStart && start <= 0x0fffffffull && size >= uint64_t(dp.sptPages) * 4u) {
    dp.cmemBase = uint32_t(start);
    dp.cmemSize = uint32_t(size);
    dp.cmemValid = true;
    dp.hwCcWanted = enableHwCc;
  } else {
    dp.cmemBase = 0;
    dp.cmemSize = 0;
    dp.cmemValid = false;
    dp.hwCcWanted = false;
  }
}

// Configure opt-in MSI delivery for DP completion/status rings (REO2SW1..4/5..8, WBM2SW0/2/3/4/5, REO2SW0, REO_STATUS).
// Default off (msiEnabled=false) keeps dpProgramRange() bit-identical and polled.
inline void dpConfigureMsi(Dp &dp, bool enabled, uint64_t msiBus, uint32_t msiDataBase)
{
  const bool on = enabled && msiBus != 0u;
  dp.msiEnabled = on;
  dp.msiBus = on ? msiBus : 0u;
  dp.msiDataBase = on ? msiDataBase : 0u;
  if (!on) dp.msiRings = 0;
}

// Disarm MSI1 registers and producer-interrupt thresholds on all DP destination rings (e.g. storm fallback).
inline void dpDisableMsi(Dp &dp, const ChipIo &io)
{
  using namespace dpdetail;
  auto clearDst = [&](const CeRing &r) {
    if (!r.r0) return;
    write(dp, io, r.r0 + kDstRingProducerInt, 0u);
    write(dp, io, r.r0 + kRingMsi1BaseHi, 0u);
    write(dp, io, r.r0 + kRingMsi1BaseLo, 0u);
    write(dp, io, r.r0 + kRingMsi1Data, 0u);
  };
  clearDst(dp.txComp);
  for (const CeRing &r : dp.txCompExtra) clearDst(r);
  clearDst(dp.rel3);
  clearDst(dp.reoExc);
  clearDst(dp.reoStatus);
  clearDst(dp.reo);
  for (const CeRing &r : dp.reoExtra) clearDst(r);
  if (dp.full23) {
    clearDst(dp.wbm2sw5);
    for (const CeRing &r : dp.reoFullExtra) clearDst(r);
  }
  dp.msiEnabled = false;
  dp.msiBus = 0;
  dp.msiDataBase = 0;
  dp.msiRings = 0;
}

inline void dpBindShadow(Dp &dp, const uint32_t *shadow, unsigned count)
{
  auto bindSrc = [&](CeRing &r) { r.shadowReg = ceShadowSlot(shadow, count, r.r2); };
  auto bindDst = [&](CeRing &r) { r.shadowReg = ceShadowSlot(shadow, count, r.r2 + 4); };
  bindSrc(dp.tcl);
  for (CeRing &r : dp.tclExtra) bindSrc(r);
  bindSrc(dp.idle);
  bindSrc(dp.sw2wbm);
  bindSrc(dp.reoReinject);
  bindSrc(dp.reoCmd);
  bindDst(dp.txComp);
  for (CeRing &r : dp.txCompExtra) bindDst(r);
  bindDst(dp.rel3);
  bindDst(dp.reo);
  for (CeRing &r : dp.reoExtra) bindDst(r);
  bindDst(dp.reoExc);
  bindDst(dp.reoStatus);
  if (dp.full23) {
    bindSrc(dp.tcl4);
    bindDst(dp.wbm2sw5);
    for (CeRing &r : dp.reoFullExtra) bindDst(r);
  }
}

// The register blocks dpProgramRange writes, in two phases matching ath12k:
//   Phase 1 (0..kDpBlockReoSetup): after CE init, before WMI_INIT (ath12k_dp_setup)
//   Phase 2 (kDpBlockCc..kDpBlockReo): after WMI_SERVICE_READY_EXT2, right before WMI_INIT (ath12k_hal_cc_config + pdev_reo_setup)
enum DpBlock : uint32_t {
  kDpBlockProbe = 0,       // reads: REO1_GEN_ENABLE, WBM_IDLE_LINK misc
  kDpBlockIdle = 1,        // WBM idle link ring, its link descriptors and head
  kDpBlockSw2Wbm = 2,      // SW2WBM release ring
  kDpBlockTcl = 3,         // TCL data rings 1..3
  kDpBlockTxComp = 4,      // WBM2SW0, WBM2SW2, WBM2SW4 completions
  kDpBlockReoReinject = 5, // SW2REO reinjection ring
  kDpBlockRel = 6,         // WBM2SW3 receive error release ring
  kDpBlockReoExc = 7,      // REO2SW0 exception ring
  kDpBlockReoCmd = 8,      // REO command ring + initial cmd_num sequence
  kDpBlockReoStatus = 9,   // REO status ring
  kDpBlockReoSetup = 10,   // REO setup, DSCP-TID map, and CMEM PPT table
  kDpBlockCc = 11,         // REO/WBM HW Cookie Conversion enable + readbacks
  kDpBlockReo = 12,        // REO2SW1..4 received MSDUs
  kDpBlocks = 13
};

inline const char *dpBlockName(uint32_t block)
{
  switch (block) {
  case kDpBlockProbe: return "two reads of the data path's units (REO1_GEN_ENABLE, the WBM idle link ring's misc)";
  case kDpBlockIdle: return "the WBM idle link ring (its entries and head)";
  case kDpBlockSw2Wbm: return "SW2WBM release ring";
  case kDpBlockTcl: return "TCL data rings 1-3 (transmit)";
  case kDpBlockTxComp: return "WBM2SW0/2/4 (transmit completions)";
  case kDpBlockReoReinject: return "SW2REO reinjection ring";
  case kDpBlockRel: return "WBM2SW3 (the receive error release ring)";
  case kDpBlockReoExc: return "REO2SW0 (the reorder unit's exceptions)";
  case kDpBlockReoCmd: return "REO command ring (TLV64 cmd_num initialized)";
  case kDpBlockReoStatus: return "REO status ring";
  case kDpBlockReoSetup: return "the reorder unit's set-up, DSCP-TID map, and CMEM PPT";
  case kDpBlockCc: return "REO/WBM hardware cookie conversion config";
  case kDpBlockReo: return "REO2SW1-4 (received MSDUs)";
  default: return "?";
  }
}

// A block's addresses: its R0 range and its R2 pair, or for the set-up blocks the lowest and highest register they touch.
struct DpBlockRange {
  uint32_t first = 0, last = 0, r2 = 0;
};
inline DpBlockRange dpBlockRange(const Dp &dp, uint32_t block)
{
  auto ring = [](const CeRing &r, bool hostProduces) {
    DpBlockRange g;
    g.first = r.r0;
    g.last = r.r0 + (hostProduces ? kSrcRingConsumerInt1 : kDstRingProducerInt);
    g.r2 = r.r2;
    return g;
  };
  switch (block) {
  case kDpBlockProbe: return DpBlockRange{kDpReoGenEnable, kDpIdleLinkR0 + kRingMisc, 0};
  case kDpBlockIdle: return ring(dp.idle, true);
  case kDpBlockSw2Wbm: return ring(dp.sw2wbm, true);
  case kDpBlockTcl:
    return DpBlockRange{dp.tcl.r0, (dp.full23 ? dp.tcl4.r0 : dp.tclExtra[1].r0) + kSrcRingConsumerInt1, dp.tcl.r2};
  case kDpBlockTxComp:
    return DpBlockRange{dp.txComp.r0, (dp.full23 ? dp.wbm2sw5.r0 : dp.txCompExtra[1].r0) + kDstRingProducerInt, dp.txComp.r2};
  case kDpBlockReoReinject: return ring(dp.reoReinject, true);
  case kDpBlockRel: return ring(dp.rel3, false);
  case kDpBlockReoExc: return ring(dp.reoExc, false);
  case kDpBlockReoCmd: return ring(dp.reoCmd, true);
  case kDpBlockReoStatus: return ring(dp.reoStatus, false);
  case kDpBlockReoSetup:
    return DpBlockRange{kDpReoGenEnable,
                        dp.stockMmio ? kDpTclMiscCtrl6C0 : (kDpTclDscpTidMap + kDpDscpTidTables * kDpDscpTidTblBytes), 0};
  case kDpBlockCc: return DpBlockRange{kDpWbmSwCookieCfg0, kDpReoSwCookieCfg1, 0};
  case kDpBlockReo:
    return DpBlockRange{dp.reo.r0, (dp.full23 ? dp.reoFullExtra[kDpFullReoExtraRings - 1].r0 : dp.reoExtra[2].r0) + kDstRingProducerInt,
                        dp.reo.r2};
  default: return DpBlockRange{};
  }
}

template <class Trace>
inline void dpProgramRange(Dp &dp, const ChipIo &io, uint32_t firstBlock, uint32_t lastBlock, Trace trace)
{
  using namespace dpdetail;
  if (!dp.planned) return;
  if (firstBlock == 0u) dp.msiRings = 0;
  for (uint32_t block = firstBlock; block < kDpBlocks && block <= lastBlock; ++block) {
    trace(block);
    switch (block) {
    case kDpBlockProbe:
      dp.probeGen = io.read(io.ctx, kDpReoGenEnable);
      dp.probeIdleMisc = io.read(io.ctx, kDpIdleLinkR0 + kRingMisc);
      break;
    case kDpBlockIdle: {
      program(dp, io, dp.idle, true, true);
      for (uint32_t i = 0; i < dp.linkDescs; ++i) {
        uint8_t *e = dp.idle.va + i * dp.idle.words * 4;
        const uint64_t bus = dp.linkBus + uint64_t(i) * kDpLinkDescBytes;
        put32(e, uint32_t(bus & 0xffffffffu));
        put32(e + 4, uint32_t((bus >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | (i & 0xfffffu) << 12);
      }
      dp.idle.ours = dp.linkDescs;
      dmaWmb();
      write(dp, io, dp.idle.shadowReg ? dp.idle.shadowReg : dp.idle.r2, dp.idle.ours * dp.idle.words);
      break;
    }
    case kDpBlockSw2Wbm: program(dp, io, dp.sw2wbm, true); break;
    case kDpBlockTcl:
      program(dp, io, dp.tcl, true);
      for (CeRing &r : dp.tclExtra) program(dp, io, r, true);
      if (dp.full23) program(dp, io, dp.tcl4, true);
      break;
    case kDpBlockTxComp:
      program(dp, io, dp.txComp, false, false, kMsiVecTxComp0, kDstIntWbmTx);
      program(dp, io, dp.txCompExtra[0], false, false, kMsiVecTxComp2, kDstIntWbmTx);
      program(dp, io, dp.txCompExtra[1], false, false, kMsiVecTxComp4, kDstIntWbmTx);
      if (dp.full23) program(dp, io, dp.wbm2sw5, false, false, kMsiVecTxComp5, kDstIntWbmTx);
      break;
    case kDpBlockReoReinject: program(dp, io, dp.reoReinject, true); break;
    case kDpBlockRel: program(dp, io, dp.rel3, false, false, kMsiVecRel3, kDstIntRelOrExc); break;
    case kDpBlockReoExc: program(dp, io, dp.reoExc, false, false, kMsiVecReoExc, kDstIntRelOrExc); break;
    case kDpBlockReoCmd: {
      program(dp, io, dp.reoCmd, true);
      for (uint32_t i = 0; i < dp.reoCmd.entries; ++i) {
        uint8_t *entry = dp.reoCmd.va + i * dp.reoCmd.words * 4;
        put32(entry + 8, i + 1);   // hal_tlv_64_hdr (8B) followed by hal_reo_cmd_hdr.info0 (cmd_number)
      }
      dmaWmb();
      break;
    }
    case kDpBlockReoStatus: program(dp, io, dp.reoStatus, false, false, kMsiVecReoStatus, kDstIntReoStatus); break;
    case kDpBlockReoSetup: {
      const uint32_t gen = io.read(io.ctx, kDpReoGenEnable);
      write(dp, io, kDpReoGenEnable, gen | kDpReoGenAgingList | kDpReoGenAgingFlush);
      const uint32_t misc = io.read(io.ctx, kDpReoMiscCtrl) & ~(kDpReoMiscFragMask | kDpReoMiscBarMask);
      write(dp, io, kDpReoMiscCtrl, misc | kDpRingIdReo2Sw0 << 17);
      write(dp, io, kDpReoAgingIx0 + 0, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 4, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 8, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 12, kDpReoAgingVoUs);
      if (dp.stockMmio) {
        write(dp, io, kDpTclMiscCtrlA4, 0x00000c04u);
        write(dp, io, kDpTclMiscCtrl6C0, 0x00fac688u);
        write(dp, io, kDpReoDestIx0, 0x66543211u);
        write(dp, io, kDpReoDestIx2, 0x21987321u);
        write(dp, io, kDpReoDestIx3, 0x73219873u);
      } else {
        write(dp, io, kDpReoDestIx2, kDpReoHashAllSw1);
        write(dp, io, kDpReoDestIx3, kDpReoHashAllSw1);
      }
      write(dp, io, kDpReoErrDstRemap0, 0);
      write(dp, io, kDpReoErrDstRemap1, 0);
      write(dp, io, kDpReoPnInDest, 1);
      uint8_t dscpBytes[kDpDscpTidTblBytes] = {};
      for (uint32_t i = 0, dscp = 0; i < kDpDscpTidTblBytes; i += 3) {
        uint32_t v = 0;
        for (uint32_t g = 0; g < 8; ++g, ++dscp) v |= (dscp >> 3) << (3u * g);
        dscpBytes[i + 0] = uint8_t(v);
        dscpBytes[i + 1] = uint8_t(v >> 8);
        dscpBytes[i + 2] = uint8_t(v >> 16);
      }
      const uint32_t tclCtrl = io.read(io.ctx, kDpTclCmnCtrl);
      write(dp, io, kDpTclCmnCtrl, tclCtrl | kDpTclDscpTidMapProgEn);
      for (uint32_t id = 0; id < kDpDscpTidTables; ++id)
        for (uint32_t w = 0; w < kDpDscpTidTblBytes; w += 4)
          write(dp, io, kDpTclDscpTidMap + id * kDpDscpTidTblBytes + w, get32(dscpBytes + w));
      write(dp, io, kDpTclCmnCtrl, io.read(io.ctx, kDpTclCmnCtrl) & ~kDpTclDscpTidMapProgEn);
      if (dp.cmemValid && dp.sptPages) {
        for (uint32_t i = 0; i < dp.sptPages; ++i)
          write(dp, io, dp.cmemBase + 4u * i,
                uint32_t((dp.sptBus + uint64_t(i) * kDpSptPageBytes) >> kDpSptAlignShift));
      }
      break;
    }
    case kDpBlockCc: {
      if (dp.hwCcWanted && dp.cmemValid) {
        const uint32_t cfgCommon =
            kDpCmemAddrMsb | (kDpCcPptMsb << 8) | (kDpCcSptMsb << 13) | kDpCookieAlignBit;
        write(dp, io, kDpReoSwCookieCfg0, dp.cmemBase);
        write(dp, io, kDpReoSwCookieCfg1, cfgCommon | kDpReoCookieEnBit | kDpReoCookieGlobalEnBit);
        write(dp, io, kDpWbmSwCookieCfg0, dp.cmemBase);
        write(dp, io, kDpWbmSwCookieCfg1, cfgCommon);
        write(dp, io, kDpWbmSwCookieCfg2, io.read(io.ctx, kDpWbmSwCookieCfg2) | kDpWbmCookieCfg2En);
        write(dp, io, kDpWbmCookieConvert,
              io.read(io.ctx, kDpWbmCookieConvert) | kDpWbmCookieGlobalEn | kDpWbm2SwCcEnable);
        write(dp, io, kDpWbmSwCookieCfg3, io.read(io.ctx, kDpWbmSwCookieCfg3) | kDpWbmSwCookieCfg3Bit);
        dp.hwCcConfigured = true;
      }
      dp.reoCookieCfg0 = io.read(io.ctx, kDpReoSwCookieCfg0);
      dp.reoCookieCfg = io.read(io.ctx, kDpReoSwCookieCfg1);
      dp.wbmCookieCfg0 = io.read(io.ctx, kDpWbmSwCookieCfg0);
      dp.wbmCookieCfg1 = io.read(io.ctx, kDpWbmSwCookieCfg1);
      dp.wbmCookieCfg2 = io.read(io.ctx, kDpWbmSwCookieCfg2);
      dp.wbmCookieCfg3 = io.read(io.ctx, kDpWbmSwCookieCfg3);
      dp.wbmCookieConvert = io.read(io.ctx, kDpWbmCookieConvert);
      break;
    }
    case kDpBlockReo:
      renew(dp.rxHistory);
      for (unsigned i = 0; i < kDpReoDstRings; ++i) {
        dp.rxInContinuation[i] = false;
        dp.rxAmsduActive[i] = false;
      }
      program(dp, io, dp.reo, false, false, kMsiVecReoBase, kDstIntReoRx);
      for (uint32_t i = 0; i < kDpReoDstRings - 1; ++i)
        program(dp, io, dp.reoExtra[i], false, false, kMsiVecReoBase + 1u + i, kDstIntReoRx);
      if (dp.full23)
        for (uint32_t i = 0; i < kDpFullReoExtraRings; ++i)
          program(dp, io, dp.reoFullExtra[i], false, false, kMsiVecReoBase + kDpReoDstRings + i, kDstIntReoRx);
      break;
    default: break;
    }
    if (block + 1 > dp.blocksDone) dp.blocksDone = block + 1;
  }
  if (dp.blocksDone >= kDpBlocks) dp.programmed = true;
}

// Re-program Stock Android's 11 REO control registers after WMI_INIT / HTT setup so firmware WMI_INIT defaults cannot linger.
inline void dpProgramPostWmiReo(Dp &dp, const ChipIo &io)
{
  if (!dp.planned) return;
  dpdetail::write(dp, io, kDpReoGenEnable, 0x807bff0du);
  dpdetail::write(dp, io, kDpReoMiscCtrl, 0x0c000008u);
  dpdetail::write(dp, io, kDpReoAgingIx0 + 0, kDpReoAgingBeUs);
  dpdetail::write(dp, io, kDpReoAgingIx0 + 4, kDpReoAgingBeUs);
  dpdetail::write(dp, io, kDpReoAgingIx0 + 8, kDpReoAgingBeUs);
  dpdetail::write(dp, io, kDpReoAgingIx0 + 12, kDpReoAgingVoUs);
  dpdetail::write(dp, io, kDpReoDestIx2, 0x21987321u);
  dpdetail::write(dp, io, kDpReoDestIx3, 0x73219873u);
  dpdetail::write(dp, io, kDpReoErrDstRemap0, 0u);
  dpdetail::write(dp, io, kDpReoErrDstRemap1, 0u);
  dpdetail::write(dp, io, kDpReoPnInDest, 1u);
}

template <class Trace>
inline void dpProgramBlocks(Dp &dp, const ChipIo &io, uint32_t lastBlock, Trace trace)
{
  dpProgramRange(dp, io, 0, lastBlock, trace);
}

inline void dpProgram(Dp &dp, const ChipIo &io)
{
  dpProgramBlocks(dp, io, kDpBlocks - 1, [](uint32_t) {});
}

// True when the hardware would rewrite the entries' cookies (something else set conversion up): the log says so.
inline bool dpCookieConversionOn(const Dp &dp)
{
  return (dp.reoCookieCfg & kDpReoCookieEnables) || (dp.wbmCookieConvert & kDpWbmCookieEnables);
}

// The transmit side for a joined station: the bank's configuration (bank 0), the TCL metadata naming the device and its radio,
// and the access point's search index (the peer map's hardware peer and hash, which only the second and third peer-map forms
// carry; the first gives none, and then they are 0, as this chip's host leaves them).
// PR #21 (UniXNU/Ath12kWifi 24e29df) bank-profile safety: reject null I/O callbacks or out-of-range
// bank indices before programming or releasing TCL bank configuration registers.
inline bool dpBankValid(uint32_t bank) { return bank < kDpMaxBanks; }

inline void dpTxSetup(Dp &dp, const ChipIo &io, uint32_t vdevId, uint32_t pdevId, uint32_t searchIndex, uint32_t cacheSet)
{
  using namespace dpdetail;
  dp.vdevId = vdevId;
  dp.pdevId = pdevId;
  dp.bank = 0;
  if (!dpBankValid(dp.bank) || !io.write) {
    dp.txReady = false;
    return;
  }
  dp.tclMetadata = kDpTclMetaVdevType | (vdevId & 0xffu) << kDpTclMetaVdevShift | (pdevId & 0x3u) << kDpTclMetaPdevShift;
  dp.searchIndex = searchIndex & 0xfffffu;
  dp.cacheSet = cacheSet & 0xfu;
  write(dp, io, kDpTclBankConfig + 4 * dp.bank, kDpBankStation);
  dp.txReady = dp.programmed;
}

// The same from the access point's peer map (null: no map, index 0).
inline void dpTxSetupPeer(Dp &dp, const ChipIo &io, uint32_t vdevId, uint32_t pdevId, const HttPeerMap *peer)
{
  const bool search = peer && peer->hasSearch;
  dpTxSetup(dp, io, vdevId, pdevId, search ? peer->hwPeerId : 0, search ? peer->astHash : 0);
}

inline void dpTxPutBank(Dp *dp, uint32_t bank)
{
  if (!dp || !dpBankValid(bank)) return;
  if (dp->bank == bank) dp->txReady = false;
}

inline void dpTxStop(Dp &dp)
{
  dp.txReady = false;
  for (unsigned i = 0; i < kDpReoDstRings; ++i) {
    dp.rxInContinuation[i] = false;
    dp.rxAmsduActive[i] = false;
    dp.rxAmsduMpdu[i] = DpMpduMeta{};
  }
}

// Only the existing 18-word configuration can be sent. The Kiwi layouts are for host replay until
// the remaining HTT fields have been checked. Never pair a Kiwi parser with the old command.
inline uint32_t httBuildRxSelection(uint8_t *at, uint32_t capacity, uint32_t radio, RxLayout layout = RxLayout::Port,
                                    bool awdlRx = false)
{
  using namespace dpdetail;
  const uint32_t bytes = kHttRxSelectionWords * 4;
  if (!at || capacity < bytes || radio >= kRxRadios || layout != RxLayout::Port) return 0;
  for (uint32_t i = 0; i < bytes; ++i) at[i] = 0;
  put32(at + 0, kHttMsgRxRingSelectionCfg | ((radio + 1) & 0xffu) << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid |
                    kHttRxSelRxMon);
  put32(at + 4, kRxBufferBytes & 0xffffu);
  put32(at + 4 * 4, kHttRxSelCtrlBar);
  put32(at + 4 * 5, kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull | (awdlRx ? kHttRxSelDataAwdl : 0u));
  put32(at + 4 * 6, kHttRxSelTlvs);
  put32(at + 4 * 7, rxOffsetWord(layout));
  put32(at + 4 * 8, (kRxDescMpduStartTag & 0xffffu) << 16);
  put32(at + 4 * 9, kRxDescMsduEndTag & 0xffffu);
  return bytes;
}

// Explicit opt-in 28-word (112 B) Kiwi monitor-1.0 HTT 0x0c diagnostic builder (piano-wifi-l6rxsel=2/3).
// Encodes statically audited stock Kiwi words W0..W11, W16=0, W20=0 and zero-initializes unwritten
// monitor-1.0 tail words (W12..W15, W17..W19, W21..W27) solely for controlled A/B experiments.
inline uint32_t httBuildRxSelectionKiwi(uint8_t *at, uint32_t capacity, uint32_t radio, bool mode4 = false,
                                        bool awdlRx = false)
{
  using namespace dpdetail;
  const uint32_t bytes = kHttRxSelectionKiwiWords * 4;
  if (!at || capacity < bytes || radio >= kRxRadios) return 0;
  for (uint32_t i = 0; i < bytes; ++i) at[i] = 0;
  const RxLayout layout = mode4 ? RxLayout::KiwiMode4 : RxLayout::Kiwi;
  put32(at + 0, kHttMsgRxRingSelectionCfg | ((radio + 1) & 0xffu) << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid |
                    kHttRxSelDropThreshValid);
  put32(at + 4, kRxBufferBytes & 0xffffu);
  put32(at + 4 * 4, kHttRxSelCtrlBar);
  // 待对照 muyu 实时 FDT/厂商模块核实: confirm WCN7850 Kiwi112 HTT 0x0c word 5 MD/MO bits route AWDL frames to errDst.
  put32(at + 4 * 5, kHttRxSelDataUcast | (awdlRx ? kHttRxSelDataAwdl : 0u));
  put32(at + 4 * 6, kHttRxSelTlvs);
  put32(at + 4 * 7, rxOffsetWord(layout));
  put32(at + 4 * 8, (kRxDescMpduStartTag & 0xffffu) << 16);
  put32(at + 4 * 9, kRxDescMsduEndTag & 0xffffu);
  put32(at + 4 * 11, kHttRxSelKiwiDropThresh);
  return bytes;
}

// Stock dp_cfr_filter_1_0 + htt_h2t_rx_ring_cfg for RXDMA_MONITOR_STATUS
// (w0=0x0801010c/0x0801020c with kHttRxSelDropThreshValid, w1=0x580=1408 B, w11=0x20, filter words 0).
inline uint32_t httBuildRxSelectionMonStatusKiwi(uint8_t *at, uint32_t capacity, uint32_t radio)
{
  using namespace dpdetail;
  const uint32_t bytes = kHttRxSelectionKiwiWords * 4;
  if (!at || capacity < bytes || radio >= kRxRadios) return 0;
  for (uint32_t i = 0; i < bytes; ++i) at[i] = 0;
  put32(at + 0, kHttMsgRxRingSelectionCfg | (((radio + 1) & 0xffu) << 8) | (kHttRingRxdmaMonitorStatus << 16) |
                    kHttRxSelDropThreshValid);
  put32(at + 4, kRxMonStatusBufferBytes & 0xffffu);
  put32(at + 4 * 11, kHttRxSelKiwiDropThresh);
  return bytes;
}

// OpenBSD qwz WCN7850 17-word (68 B) HTT 0x0c selection: 400 B packet offset, 272 B header offset,
// BAR + MCAST/UCAST/NULL, no RX_MON flag and no drop-threshold word (piano-wifi-l6rxsel=4).
inline uint32_t httBuildRxSelectionQwz(uint8_t *at, uint32_t capacity, uint32_t radio, bool awdlRx = false)
{
  using namespace dpdetail;
  const uint32_t bytes = kHttRxSelectionQwzWords * 4;
  if (!at || capacity < bytes || radio >= kRxRadios) return 0;
  for (uint32_t i = 0; i < bytes; ++i) at[i] = 0;
  put32(at + 0, kHttMsgRxRingSelectionCfg | ((radio + 1) & 0xffu) << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid);
  put32(at + 4, kRxBufferBytes & 0xffffu);
  put32(at + 4 * 4, kHttRxSelCtrlBar);
  put32(at + 4 * 5, kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull | (awdlRx ? kHttRxSelDataAwdl : 0u));
  put32(at + 4 * 6, kHttRxSelTlvs);
  put32(at + 4 * 7, rxOffsetWord(RxLayout::Port));
  put32(at + 4 * 8, (kRxDescMpduStartTag & 0xffffu) << 16);
  put32(at + 4 * 9, kRxDescMsduEndTag & 0xffffu);
  return bytes;
}

inline uint32_t httBuildRxSelectionForMode(uint8_t *at, uint32_t capacity, uint32_t radio, HttRxSelMode mode,
                                           bool awdlRx = false)
{
  switch (mode) {
  case HttRxSelMode::Port72: return httBuildRxSelection(at, capacity, radio, RxLayout::Port, awdlRx);
  case HttRxSelMode::Kiwi112: return httBuildRxSelectionKiwi(at, capacity, radio, false, awdlRx);
  case HttRxSelMode::KiwiMode4: return httBuildRxSelectionKiwi(at, capacity, radio, true, awdlRx);
  case HttRxSelMode::Qwz68: return httBuildRxSelectionQwz(at, capacity, radio, awdlRx);
  default: return 0;
  }
}

// Reap WBM2SW0 transmit completions and push freed cookies onto dp.freeTx,
// matching ath12k/dp_tx.c ath12k_dp_tx_release_txbuf().
inline uint32_t dpReapTx(Dp &dp, const ChipIo &io)
{
  using namespace dpdetail;
  uint32_t seen = 0;
  CeRing &r = dp.txComp;
  const uint32_t head = slotOf(r, load(r.theirs));
  bool moved = false;
  while (r.ours != head) {
    const uint8_t *e = r.va + r.ours * r.words * 4;
    const uint32_t info0 = get32(e + 8);
    // A converted completion (info0 bit 30) carries the SPT value in words 0 and 1 instead of the address info as written.
    const bool converted = (info0 & kDpWbmTxCcDone) != 0;
    uint32_t cookie = cookieOf(e);
    const bool decoded = !converted || ccCookie(vaAt(e, 0), &cookie);
    const uint32_t source = info0 & kDpRelSrcMask, reason = (info0 >> kDpTqmReasonShift) & kDpTqmReasonMask;
    ++dp.st.txCompletions;
    dp.st.lastTxSource = source;
    dp.st.lastTxReason = reason;
    if (source == kDpRelSrcTqm) {
      if (reason == 0) ++dp.st.txAcked;
      else ++dp.st.txNotAcked;
    } else if (source == kDpRelSrcFw) {
      ++dp.st.txFwReleased;
    } else {
      ++dp.st.txOtherRelease;
    }
    if (decoded && cookie < kDpTxBuffers && dp.tx[cookie].busy && (converted || addrOf(e) == dp.tx[cookie].bus)) {
      dp.tx[cookie].busy = false;
      dp.tx[cookie].nextFree = uint16_t(dp.freeTx);
      dp.freeTx = cookie;
      if (converted) ++dp.st.txCcConverted;
    } else ++dp.st.txBadCookie;
    r.ours = (r.ours + 1) % r.entries;
    moved = true;
    ++seen;
  }
  if (moved) publishTail(dp, io, r);
  return seen;
}

// Stage one 802.3 frame into a TX buffer and the TCL ring in memory without issuing an MMIO doorbell.
// Callers reap completions before staging when dp.freeTx == kDpTxBuffers, then call dpFlushTx() once per batch.
inline bool dpStageTx(Dp &dp, const uint8_t *frame, uint32_t length, uint32_t csumFlags = 0)
{
  using namespace dpdetail;
  if (!dp.txReady) {
    ++dp.st.txNotReady;
    return false;
  }
  if (!frame || length < 14 || length > kDpTxBufferBytes) {
    ++dp.st.txTooLong;
    return false;
  }
  const uint32_t buffer = dp.freeTx;
  if (buffer == kDpTxBuffers) {
    ++dp.st.txNoBuffer;
    return false;
  }
  CeRing &r = dp.tcl;
  const uint32_t theirs = slotOf(r, load(r.theirs));
  if ((r.ours + 1) % r.entries == theirs) {
    ++dp.st.txRingFull;
    return false;
  }
  DpTxBuf &b = dp.tx[buffer];
  dp.freeTx = b.nextFree;
  __builtin_memcpy(b.va, frame, length);
  b.length = length;
  b.busy = true;
  uint8_t *e = r.va + r.ours * r.words * 4;
  const bool isEapol = length >= 14 && frame[12] == 0x88 && frame[13] == 0x8e;
  const uint32_t csumBits = isEapol ? 0u : dpTclCksumBits(csumFlags);
  put32(e + 0, uint32_t(b.bus & 0xffffffffu));
  put32(e + 4, uint32_t((b.bus >> 32) & 0xffu) | kDpRbmSw0 << 8 | (uint32_t(buffer) & 0xfffffu) << 12);
  put32(e + 8, (dp.bank & 0x3fu) << kDpTclBankShift);                          // a buffer, bank 0
  put32(e + 12, (dp.tclMetadata & 0xffffu) << kDpTclCmdNumShift);
  put32(e + 16, (length & 0xffffu) | csumBits);                                 // no offset, not to the firmware
  put32(e + 20, kDpTclTidOverwrite | (dp.tid & 0xfu) << kDpTclTidShift | (dp.vdevId & 0xffu) << kDpTclVdevShift);
  put32(e + 24, dp.searchIndex | dp.cacheSet << kDpTclCacheSetShift);
  put32(e + 28, 0);
  if (shouldCleanForDma(dp.coherentActive)) {
    if (dp.syncForDevice) {
      dp.syncForDevice(dp.syncCtx, b.va, length);
      dp.syncForDevice(dp.syncCtx, e, r.words * 4);
      ++dp.st.txCacheCleans;
    }
  } else {
    ++dp.st.txCacheSkips;
  }
  r.ours = (r.ours + 1) % r.entries;
  ++dp.txStaged;
  ++dp.st.txFrames;
  dp.st.txBytes += length;
  if (csumBits) ++dp.st.txCsumOffload;
  if (isEapol) ++dp.st.txEapol;
  return true;
}

// Coalesced TCL doorbell publish: issues one DMA write barrier and one MMIO doorbell for all staged descriptors.
inline void dpFlushTx(Dp &dp, const ChipIo &io)
{
  using namespace dpdetail;
  if (!dp.txStaged) return;
  CeRing &r = dp.tcl;
  dmaWmb();
  write(dp, io, r.shadowReg ? r.shadowReg : r.r2, r.ours * r.words);
  ++dp.st.txDoorbells;
  dp.txStaged = 0;
}

// An 802.3 frame out: a transmit buffer, the descriptor, the TCL ring's head. False when the station is not up, the frame does
// not fit, every buffer is in flight or the ring is full (the caller keeps the frame for a later turn or drops it).
inline bool dpSend(Dp &dp, const ChipIo &io, const uint8_t *frame, uint32_t length, uint32_t csumFlags = 0)
{
  if (!dp.txReady) {
    ++dp.st.txNotReady;
    return false;
  }
  if (!frame || length < 14 || length > kDpTxBufferBytes) {
    ++dp.st.txTooLong;
    return false;
  }
  if (dp.freeTx == kDpTxBuffers) dpReapTx(dp, io);
  if (!dpStageTx(dp, frame, length, csumFlags)) return false;
  dpFlushTx(dp, io);
  return true;
}

// What a received frame is to the owner: 0 an 802.3 frame for en0, 1 an EAPOL frame (for the 802.1X path).
enum DpRxKind : uint32_t { kDpRxEthernet = 0, kDpRxEapol = 1, kDpRxOther = 2 };

// Fail-closed en0 isolation check while AWDL receives.
inline bool dpAllowEn0Frame(DpRxKind kind, const DpRxMeta &meta, bool staLive, bool staRsn, const uint8_t bssid[6],
                            const uint8_t selfMac[6], bool strictFilter)
{
  if (kind == kDpRxOther) return false;
  if (!strictFilter) return true;
  if (!staLive || !meta.addrValid || !meta.fromDs || meta.toDs) return false;
  for (unsigned i = 0; i < 6u; ++i)
    if (meta.addr2[i] != bssid[i]) return false;
  bool dstUs = (meta.addr1[0] & 0x01u) != 0u;
  if (!dstUs) {
    dstUs = true;
    for (unsigned i = 0; i < 6u; ++i)
      if (meta.addr1[i] != selfMac[i]) {
        dstUs = false;
        break;
      }
  }
  if (!dstUs) return false;
  if (staRsn && kind != kDpRxEapol && !meta.encrypted) return false;
  return true;
}

inline void dpAwdlRx(Dp &dp, bool on)
{
  if (dp.rx && dp.rx->errDstOwnedByDp != on) {
    dp.rx->errDstOwnedByDp = on;
    for (unsigned i = 0; i < kDpReoDstRings; ++i) {
      dp.rxAmsduActive[i] = false;
      dp.rxAmsduMpdu[i] = DpMpduMeta{};
    }
  }
}

namespace dpdetail {
enum class RxClaim { Invalid, Duplicate, Held };

// Mark a buffer held before any callback. Only the flush at the end of dpPoll publishes it back to DMA. `bus` is the address
// the entry names (a converted entry names none: the buffer's own address stands in) and `rbm` the entry's return manager, or
// -1 when it carries none.
inline RxClaim claimRxCookie(Dp &dp, uint32_t cookie, uint64_t bus, int rbm, unsigned ring)
{
  HttRx *rx = dp.rx;
  if (!rx || cookie >= kRxRefillEntries - 1 || !bus || bus != rx->refillBus[cookie]) return RxClaim::Invalid;
  if (rx->held[cookie]) {
    ++dp.st.rxHeldDuplicates;
    return RxClaim::Duplicate;
  }
  if (dp.rxHistory.beforeRepost(ring, cookie)) {
    ++dp.st.rxBeforeRepost;
    return RxClaim::Duplicate;
  }
  if (!httRefillReturn(*rx, cookie, bus)) return RxClaim::Invalid;
  // Record the return manager after ownership checks. The Kiwi sanity check also accepts 8.
  switch (rbm) {
  case -1: break;
  case kRxBufRbmFw: ++dp.st.rxRbm4; break;
  case kRxBufRbmSw1: ++dp.st.rxRbm6; break;
  case kRxBufRbmSw3: ++dp.st.rxRbm8; break;
  default: ++dp.st.rxRbmOther; break;
  }
  return RxClaim::Held;
}

inline RxClaim claimRxBuffer(Dp &dp, const uint8_t *entry, uint32_t cookie, unsigned ring)
{
  return claimRxCookie(dp, cookie, addrOf(entry), int(entry[5] & 0xfu), ring);
}

inline const uint8_t *rxFrame(const Dp &dp, const uint8_t *va, uint32_t info5, uint32_t length)
{
  const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t offset = rxPacketOffset(dp.rxLayout) + pad;
  return length >= 14 && length <= kRxBufferBytes - offset ? va + offset : nullptr;
}

// RFC 1042 LLC/SNAP header (bytes AA AA 03 00 00 00) appearing as the first A-MSDU subframe's Ethernet DA indicates
// a forged QoS A-MSDU Present bit on a non-A-MSDU frame (CVE-2020-24588; cited from erhai Sm8750Wifi/WifiDp.h).
inline bool isRfc1042Da(const uint8_t *frame)
{
  return frame[0] == 0xaa && frame[1] == 0xaa && frame[2] == 0x03 && frame[3] == 0x00 && frame[4] == 0x00 && frame[5] == 0x00;
}

inline bool sameMac(const uint8_t *a, const uint8_t *b)
{
  for (unsigned i = 0; i < 6; ++i)
    if (a[i] != b[i]) return false;
  return true;
}

// Count undecryptable group-addressed frames from the associated AP (ref: erhai 9ecc7cc8).
// Undecrypted frames retain their 802.11 header (addr2 == BSSID) and CCMP/TKIP header (key index in byte 3 bits 7:6).
// 待对照 muyu 实时 FDT/厂商模块核实: confirm WCN7850 raw undecrypted frame layout and decrypt error code 3 on device.
inline void countGroupMissed(Dp &dp, const uint8_t *va, uint32_t push, uint32_t error)
{
  if (push != kDpEntrPushErrDetected || error != kDpRxdmaErrDecrypt || !(get32(va + kRxDescInfo13) & kRxDescMcbc)) return;
  const uint32_t pad = (get16(va + kRxDescInfo5) >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t offset = rxPacketOffset(dp.rxLayout) + pad;
  if (offset >= kRxBufferBytes || length > kRxBufferBytes - offset) return;
  const uint8_t *f = va + offset;
  if (length < kDpDot11HdrBytes) return;
  const uint32_t header = kDpDot11HdrBytes + ((f[0] & 0x80u) ? 2u : 0u);
  if (length < header + kDpCcmpHdrBytes || !(f[4] & 1u) || !sameMac(f + 10, dp.bssid)) return;
  ++dp.st.groupMissed;
  dp.st.groupMissedKey = f[header + 3] >> 6;
}

// One received MSDU out of its buffer: the descriptor's checks (done, no error, not null data, single buffer, Ethernet II, a
// length that fits), then deliver(kind, frame, length). `first`/`last`/`continuation` are the MSDU's place in its MPDU, as the
// ring entry (or, for a released buffer, the descriptor) gives it. On WCN7850 each single-buffer A-MSDU subframe (!first ||
// !last, !continuation) is hardware-decapsulated into its own 802.3 buffer (erhai Sm8750Wifi/WifiDp.h). `allowAmsdu` is true
// on REO2SW1..4 and false on WBM2SW3. Returns true when the frame was delivered.
inline void syncRxForCpu(Dp &dp, const uint8_t *va)
{
  if (shouldCleanForDma(dp.coherentActive)) {
    if (dp.syncForCpu) {
      dp.syncForCpu(dp.syncCtx, va, kRxBufferBytes);
      ++dp.st.rxCacheCleans;
    }
  } else {
    ++dp.st.rxCacheSkips;
  }
}

template <class Deliver>
inline bool deliverBufferEx(Dp &dp, const uint8_t *va, bool first, bool last, bool continuation, bool allowAmsdu,
                            Deliver &deliver, bool alreadySynced = false, const uint8_t **outVa = nullptr)
{
  if (!alreadySynced) syncRxForCpu(dp, va);
  const uint32_t info14 = get32(va + kRxDescInfo14), info13 = get32(va + kRxDescInfo13);
  const uint32_t info5 = get16(va + kRxDescInfo5), info7 = get16(va + kRxDescInfo7), info11 = get32(va + kRxDescInfo11);
  const uint32_t mpduInfo6 = get32(va + kRxDescMpduInfo6);
  const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint8_t *frame = rxFrame(dp, va, info5, length);
  const uint32_t decap = (info11 >> kRxDescDecapShift) & kRxDescDecapMask;
  const bool amsdu = !first || !last || ((mpduInfo6 & kRxDescMpduAmsduPresent) != 0);
  dp.st.lastDecap = decap;
  if (!(info14 & kRxDescMsduDone)) {
    ++dp.st.rxNotDone;
  } else if ((info13 & kRxDescErrors) || (info7 & kRxDescAmsduParserErr)) {
    ++dp.st.rxErrors;
    dp.st.lastErrors = (info13 & kRxDescErrors) | ((info7 & kRxDescAmsduParserErr) ? kRxDescAmsduErr : 0u);
  } else if (info13 & kRxDescNullData) {
    ++dp.st.rxNullData;
  } else if (continuation) {
    ++dp.st.rxMultiBuf;
    ++dp.st.rxMulti;   // a genuine MSDU spanning more than one buffer: not reassembled at this level
  } else if (amsdu && !allowAmsdu) {
    ++dp.st.rxAmsduDrop;
    ++dp.st.rxMulti;
  } else if (decap != kRxDecapEthernet) {
    ++dp.st.rxNotEthernet;
  } else if (!frame) {
    ++dp.st.rxTooLong;
  } else {
    const bool eapol = frame[12] == 0x88 && frame[13] == 0x8e;
    const bool group = (info13 & kRxDescMcbc) != 0;
    if (amsdu && ((first && isRfc1042Da(frame)) || eapol || group)) {
      ++dp.st.rxAmsduDrop;
      ++dp.st.rxMulti;
      return false;
    }
    const uint32_t csumValid = eapol ? 0u : dpRxCksumValid(info11, info13);
    if (csumValid) ++dp.st.rxCsumValid;
    ++dp.st.rxFrames;
    dp.st.rxBytes += length;
    // While AWDL receives, its peers' group frames can arrive here; only count AP BSSID group frames for en0 GTK watch.
    if (group && (!(get32(va + kRxDescMpduInfo4) & kRxMpduAddr2Valid) || sameMac(va + kRxDescMpduAddr2, dp.bssid)))
      ++dp.st.groupRead;
    if (amsdu) ++dp.st.rxAmsdu;
    if (eapol) {
      ++dp.st.rxEapol;
      dp.st.lastEapolLength = length;
    }
    deliver(eapol ? kDpRxEapol : kDpRxEthernet, frame, length, csumValid);
    if (outVa) *outVa = va;
    return true;
  }
  return false;
}

template <class Deliver>
inline bool deliverBuffer(Dp &dp, const uint8_t *va, bool first, bool last, bool continuation, bool allowAmsdu, Deliver &deliver)
{
  auto wrap = [&](uint32_t kind, const uint8_t *frame, uint32_t length, uint32_t) { deliver(kind, frame, length); };
  return deliverBufferEx(dp, va, first, last, continuation, allowAmsdu, wrap);
}
}  // namespace dpdetail

inline bool errDstPendingEarly(const Dp &dp)
{
  if (!dp.rx || !dp.rx->errDstOwnedByDp) return false;
  const HttRing &errors = dp.rx->ring[kHttErrDst];
  if (!errors.announced) return false;
  if (httdetail::slotOf(errors, httdetail::load(errors.head)) == errors.ours) return false;
  const uint8_t *e = errors.va + errors.ours * errors.entryWords * 4;
  const uint32_t need = dpdetail::countOwnedLinkChain(dp, e);
  return need == 0 || dpdetail::srcFree(dp.sw2wbm) >= need;
}

// Recheck hardware ring heads and deferred refill credit before sleeping,
// matching ath12k/pci.c ath12k_pci_ext_grp_napi_poll (work_done < budget).
inline bool dpTrafficPending(const Dp &dp)
{
  if (!dp.programmed) return false;
  if (dpdetail::pending(dp.reo)) return true;
  for (const CeRing &r : dp.reoExtra)
    if (dpdetail::pending(r)) return true;
  return dpdetail::pending(dp.txComp) || dpdetail::pending(dp.reoExc) ||
         dpdetail::pending(dp.rel3) || (dp.rx && dp.rx->returnCount && httRefillFree(*dp.rx)) ||
         errDstPendingEarly(dp);
}

// One turn: the transmit completions, the received MSDUs (each delivered and its buffer posted again), the release rings'
// buffers posted again, the exception ring passed over. `deliver(kind, frame, length)` gets each frame; the frame lives in the
// receive buffer only until deliver returns. Returns how many entries were seen.
// Checksum-aware poll variant: `deliver(kind, frame, length, csumValid)` receives verified PIANO_WIFI_CSUM_* flags.
namespace dpdetail {
inline uint32_t decapOf(const uint8_t *va) { return (get32(va + kRxDescInfo11) >> kRxDescDecapShift) & kRxDescDecapMask; }

inline void extractRxMeta(DpRxMeta &meta, const uint8_t *mpduVa, const uint8_t *endVa, bool first, bool last,
                          bool kiwiLayout = false)
{
  const uint32_t info5 = get16(endVa + kRxDescInfo5), info13 = get32(endVa + kRxDescInfo13);
  const uint32_t mpduInfo2 = get32(mpduVa + kRxDescMpduInfo2);
  const uint32_t mpduInfo4 = get32(mpduVa + kRxDescMpduInfo4);
  meta.peerId = uint16_t(get16(mpduVa + kRxDescPeerId));
  meta.peerMeta = get32(endVa + kRxDescPeerMeta);
  meta.decap = decapOf(endVa);
  meta.tid = uint8_t((mpduInfo2 >> kRxDescTidShift) & kRxDescTidMask);
  meta.first = first;
  meta.last = last;
  meta.mcbc = (info13 & kRxDescMcbc) != 0;
  meta.fctrl = uint16_t(get16(mpduVa + kRxDescMpduFctrl));
  bool a1nz = false, a2nz = false;
  for (unsigned i = 0; i < 6; ++i) {
    meta.addr1[i] = mpduVa[kRxDescMpduAddr1 + i];
    meta.addr2[i] = mpduVa[kRxDescMpduAddr2 + i];
    meta.addr3[i] = mpduVa[kRxDescMpduAddr3 + i];
    a1nz = a1nz || meta.addr1[i] != 0;
    a2nz = a2nz || meta.addr2[i] != 0;
  }
  if (kiwiLayout) {
    // Live Z66c/Z66d WCN7850 Kiwi112 sample verified fctrl=208 (0x4288), addr1=212, addr2=218, addr3=224,
    // sw_peer_id=196 (0x02df), while offset 184 reads 0x00000002 (not QCC2072's mpdu_info4 valid bits).
    // 待对照 muyu 实时 FDT/厂商模块核实: confirm exact WCN7850 mpdu_start valid-bit dword.
    meta.toDs = ((info5 & kRxDescInfo5ToDs) != 0) || ((meta.fctrl & 0x0100u) != 0);
    meta.fromDs = ((info5 & kRxDescInfo5FromDs) != 0) || ((meta.fctrl & 0x0200u) != 0);
    meta.encrypted = (meta.fctrl & 0x4000u) != 0;
    meta.addrValid = (meta.fctrl & 0x000cu) == 0x0008u && a1nz && a2nz;
  } else {
    meta.toDs = ((info5 & kRxDescInfo5ToDs) != 0) || ((mpduInfo4 & kRxMpduToDs) != 0);
    meta.fromDs = ((info5 & kRxDescInfo5FromDs) != 0) || ((mpduInfo4 & kRxMpduFromDs) != 0);
    meta.encrypted = (mpduInfo4 & kRxMpduEncrypted) != 0;
    meta.addrValid = (mpduInfo4 & kRxMpduCoreAddrValid) == kRxMpduCoreAddrValid;
  }
  meta.ppduTs = uint64_t(get32(endVa + kRxDescPpduTsLo)) | (uint64_t(get32(endVa + kRxDescPpduTsHi)) << 32);
}

inline void captureMpduMeta(DpMpduMeta &out, const DpRxMeta &meta)
{
  out.peerId = meta.peerId;
  out.fctrl = meta.fctrl;
  out.tid = meta.tid;
  out.toDs = meta.toDs;
  out.fromDs = meta.fromDs;
  out.encrypted = meta.encrypted;
  out.addrValid = meta.addrValid;
  for (unsigned i = 0; i < 6; ++i) {
    out.addr1[i] = meta.addr1[i];
    out.addr2[i] = meta.addr2[i];
    out.addr3[i] = meta.addr3[i];
  }
}

inline void extractRxMetaWithMpdu(DpRxMeta &meta, const DpMpduMeta &mpdu, const uint8_t *endVa, bool first, bool last)
{
  const uint32_t info5 = get16(endVa + kRxDescInfo5), info13 = get32(endVa + kRxDescInfo13);
  meta.peerId = mpdu.peerId;
  meta.peerMeta = get32(endVa + kRxDescPeerMeta);
  meta.decap = decapOf(endVa);
  meta.tid = mpdu.tid;
  meta.first = first;
  meta.last = last;
  meta.toDs = mpdu.toDs || ((info5 & kRxDescInfo5ToDs) != 0);
  meta.fromDs = mpdu.fromDs;
  meta.encrypted = mpdu.encrypted;
  meta.mcbc = (info13 & kRxDescMcbc) != 0;
  meta.addrValid = mpdu.addrValid;
  meta.fctrl = mpdu.fctrl;
  for (unsigned i = 0; i < 6; ++i) {
    meta.addr1[i] = mpdu.addr1[i];
    meta.addr2[i] = mpdu.addr2[i];
    meta.addr3[i] = mpdu.addr3[i];
  }
  meta.ppduTs = uint64_t(get32(endVa + kRxDescPpduTsLo)) | (uint64_t(get32(endVa + kRxDescPpduTsHi)) << 32);
}

template <class DeliverEx>
inline bool deliverOther(Dp &dp, const uint8_t *va, bool first, bool last, bool continuation, bool relaxCrypto,
                         bool fromErrDst, DeliverEx &deliverEx)
{
  syncRxForCpu(dp, va);
  const uint32_t info14 = get32(va + kRxDescInfo14), info13 = get32(va + kRxDescInfo13);
  const uint32_t info5 = get16(va + kRxDescInfo5);
  const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t decap = decapOf(va);
  const uint32_t errors = relaxCrypto ? kRxDescErrors & ~((1u << 29) | (1u << 28)) : kRxDescErrors;
  const uint32_t minLen = (decap == kRxDecapNativeWifi || decap == kRxDecapRaw) ? 24u : 14u;
  const uint32_t pktOff = rxPacketOffset(dp.rxLayout);
  if (!(info14 & kRxDescMsduDone) || (info13 & errors) || (info13 & kRxDescNullData) || continuation) return false;
  if (length < minLen || pktOff + pad + length > kRxBufferBytes) return false;
  DpRxMeta meta;
  extractRxMeta(meta, va, va, first, last, dp.rxLayout == RxLayout::Kiwi);
  meta.fromErrDst = fromErrDst;
  deliverEx(kDpRxOther, meta, va + pktOff + pad, length);
  return true;
}
}  // namespace dpdetail

template <bool WithMeta, class Deliver>
inline uint32_t dpPollCore(Dp &dp, const ChipIo &io, Deliver deliver, bool allowNonEth = false)
{
  using namespace dpdetail;
  uint32_t seen = 0;
  if (!dp.programmed) return 0;
  // ---- transmit completions
  seen += dpReapTx(dp, io);
  auto &history = dp.rxHistory;
  ++history.poll;
  // Snapshot each producer once. Divide one budget among nonempty rings, redistributing unused slots.
  auto destination = [&](unsigned i) -> CeRing & { return i ? dp.reoExtra[i - 1] : dp.reo; };
  uint32_t available[kDpReoDstRings], take[kDpReoDstRings] = {};
  unsigned active = 0, left = kDpRxBudget;
  for (unsigned i = 0; i < kDpReoDstRings; ++i) {
    available[i] = pending(destination(i));
    history.observe(i, available[i]);
    if (available[i]) ++active;
  }
  while (active && left) {
    const unsigned share = left < active ? 1u : left / active;
    for (unsigned i = 0; i < kDpReoDstRings && left; ++i) {
      if (!available[i]) continue;
      const unsigned n = available[i] < share ? available[i] : share;
      take[i] += n;
      left -= n;
      available[i] -= n;
      if (!available[i]) --active;
    }
  }
  for (unsigned index = 0; index < kDpReoDstRings; ++index) {
    if (!take[index]) continue;
    CeRing &r = destination(index);
    dp.st.rxByRing[index] += take[index];
    for (uint32_t i = 0; i < take[index]; ++i) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      r.ours = (r.ours + 1) % r.entries;
      ++seen;
      ++dp.st.rxEntries;
      ++history.consumed[index];
      const uint32_t info0 = get32(e + 28), msdu = get32(e + 16);
      if (info0 & kDpReoBufTypeLinkDesc) {   // a link descriptor on the data ring: not ours to read at this level
        dp.rxAmsduActive[index] = false;
        ++dp.st.rxLinkDesc;
        continue;
      }
      const uint32_t cookie = cookieOf(e);
      const RxClaim claim = claimRxBuffer(dp, e, cookie, index);
      if (claim != RxClaim::Held) {
        dp.rxAmsduActive[index] = false;
        if (claim == RxClaim::Invalid) ++dp.st.rxBadCookie;
        continue;
      }
      ++dp.st.rxRecycled;
      // The converted value (words 5 and 6) is read when the push reason says it is there; the cookie stays the one key.
      if (dp.hwCcConfigured && (info0 & kDpReoPushMask)) {
        const uint64_t converted = vaAt(e, 5);
        uint32_t named = 0;
        if (!converted) ++dp.st.ccReoZero;
        else if (ccCookie(converted, &named) && named == cookie) ++dp.st.ccReoMatch;
        else ++dp.st.ccReoMismatch;
      }
      // Track per-ring multi-buffer MSDU continuation chains and A-MSDU allow-list state (erhai Sm8750Wifi/WifiDp.h,
      // CVE-2020-24588): non-first subframes are delivered only while every prior subframe of the same MPDU passed cleanly.
      const bool first = (msdu & kDpMsduFirst) != 0;
      const bool last = (msdu & kDpMsduLast) != 0;
      const bool cont = (msdu & kDpMsduContinuation) != 0;
      const bool wasInCont = dp.rxInContinuation[index];
      const bool inCont = wasInCont || cont;
      dp.rxInContinuation[index] = cont;
      if (first && !wasInCont) {
        dp.rxAmsduActive[index] = false;
        dp.rxAmsduMpdu[index] = DpMpduMeta{};
      }
      const uint32_t pushReason = (info0 >> kDpReoPushShift) & 0x3u;
      if (pushReason != kDpReoPushRoutingInstruction) {
        dp.rxAmsduActive[index] = false;
        ++dp.st.rxPushReasonFiltered;
        continue;
      }
      const uint8_t *va = dp.rx->refillVa[cookie];
      if constexpr (WithMeta) {
        if (allowNonEth && va && dpdetail::decapOf(va) != kRxDecapEthernet) {
          dp.rxAmsduActive[index] = false;
          dp.rxAmsduMpdu[index] = DpMpduMeta{};
          if (!inCont) dpdetail::deliverOther(dp, va, first, last, false, false, false, deliver);
          continue;
        }
      }
      if (inCont) {
        dp.rxAmsduActive[index] = false;
        dp.rxAmsduMpdu[index] = DpMpduMeta{};
        ++dp.st.rxMultiBuf;
        ++dp.st.rxMulti;
        continue;
      }
      if (!first && !dp.rxAmsduActive[index]) {
        dp.rxAmsduActive[index] = false;
        dp.rxAmsduMpdu[index] = DpMpduMeta{};
        ++dp.st.rxAmsduDrop;
        ++dp.st.rxMulti;
        continue;
      }
      bool delivered = false;
      if (va) {
        if constexpr (WithMeta) {
          if (!first && !dp.rxAmsduMpdu[index].addrValid) {
            delivered = false;
          } else {
            auto deliverMeta = [&](uint32_t kind, const uint8_t *frame, uint32_t length, uint32_t csumValid) {
              DpRxMeta meta;
              if (!first) {
                extractRxMetaWithMpdu(meta, dp.rxAmsduMpdu[index], va, first, last);
              } else {
                extractRxMeta(meta, va, va, first, last, dp.rxLayout == RxLayout::Kiwi);
                if (!last) captureMpduMeta(dp.rxAmsduMpdu[index], meta);
              }
              meta.csumValid = csumValid;
              deliver(DpRxKind(kind), meta, frame, length);
            };
            delivered = deliverBufferEx(dp, va, first, last, false, true, deliverMeta);
          }
        } else {
          delivered = deliverBufferEx(dp, va, first, last, false, true, deliver);
        }
      }
      dp.rxAmsduActive[index] = delivered && !last;
      if (!dp.rxAmsduActive[index]) dp.rxAmsduMpdu[index] = DpMpduMeta{};
    }
    publishTail(dp, io, r);
  }
  // ---- the reorder unit's exceptions (2026-11-20, WIFI-RX-STALL.md): the frames are dropped, their receive buffers are not.
  // An entry names an MSDU link descriptor (one of ours: its cookie is its index in the bank, its address that slot's) whose MSDU
  // details carry the receive buffers, or, with buffer type MSDU, one receive buffer itself. Every owned buffer goes back into
  // the refill ring and every owned link descriptor returns to WBM via SW2WBM; when SW2WBM is full, stop before consuming the
  // entry so it drains on a later poll.
  {
    CeRing &r = dp.reoExc;
    const uint32_t excAvailable = pending(r);
    history.observe(RxPostHistory::exc, excAvailable);
    const uint32_t budget = excAvailable < kDpRxBudget ? excAvailable : kDpRxBudget;
    uint32_t sw2wbmRoom = srcFree(dp.sw2wbm);
    bool moved = false, sw2wbmMoved = false;
    for (uint32_t i = 0; i < budget; ++i) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      const uint32_t info0 = get32(e + 28);
      const bool isLink = (info0 & kDpReoBufTypeLinkDesc) != 0;
      const uint32_t ownedChain = isLink ? countOwnedLinkChain(dp, e) : 0u;
      if (ownedChain > sw2wbmRoom) {
        ++dp.st.excSw2WbmFull;
        break;
      }
      dp.st.lastPushReason = (info0 >> kDpReoPushShift) & 0x3u;
      dp.st.lastErrorCode = (info0 >> kDpReoErrShift) & 0x1fu;
      r.ours = (r.ours + 1) % r.entries;
      moved = true;
      ++seen;
      ++dp.st.excEntries;
      ++history.consumed[RxPostHistory::exc];
      auto takeBack = [&](const uint8_t *info) {
        if (claimRxBuffer(dp, info, cookieOf(info), RxPostHistory::exc) == RxClaim::Held)
          ++dp.st.excBufRecycled;
        else if (addrOf(info))
          ++dp.st.excBufOther;
      };
      if (!isLink) {
        takeBack(e);
        continue;
      }
      if (!ownedChain) {
        ++dp.st.excLinkForeign;
        continue;
      }
      // Walk and reclaim the full >6-MSDU multi-link descriptor chain (ref: erhai 688ca69e).
      // Preserve the null-address early break inside every link descriptor (ref: erhai 25c95c6e).
      uint32_t curLo = get32(e + 0), curHi = get32(e + 4);
      for (uint32_t hop = 0; hop < ownedChain; ++hop) {
        ++dp.st.excLinks;
        const uint32_t index = curHi >> 12;
        const uint8_t *link = dp.linkVa + uint64_t(index) * kDpLinkDescBytes;
        const uint32_t nextLo = get32(link + kDpLinkNextAt + 0);
        const uint32_t nextHi = get32(link + kDpLinkNextAt + 4);
        bool ownAll = dp.rx != nullptr;
        for (uint32_t m = 0; m < kDpMsdusPerLink && ownAll; ++m) {
          const uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
          if (!addrOf(info)) break;
          const uint32_t rbm = info[5] & 0xfu;
          ownAll = rbm == dp.rx->rbm || rbm == kRxBufRbmSw3 || rbm == kDpRbmIdleDescDev0;
        }
        uint32_t action = kDpWbmRelBmActRelMsdu;
        if (ownAll) {
          action = kDpWbmRelBmActPutInIdle;
          for (uint32_t m = 0; m < kDpMsdusPerLink; ++m) {
            const uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
            if (!addrOf(info)) break;
            takeBack(info);
          }
        } else {
          ++dp.st.excLinksRelMsdu;
        }
        returnLinkDescAddr(dp, curLo, curHi, action);
        ++dp.st.excLinksReturned;
        --sw2wbmRoom;
        sw2wbmMoved = true;
        curLo = nextLo;
        curHi = nextHi;
      }
    }
    if (sw2wbmMoved) {
      dmaWmb();
      write(dp, io, dp.sw2wbm.shadowReg ? dp.sw2wbm.shadowReg : dp.sw2wbm.r2, dp.sw2wbm.ours * dp.sw2wbm.words);
    }
    if (moved) publishTail(dp, io, r);
  }
  // ---- released receive buffers (ring 3, this chip's host's receive error ring)
  {
    CeRing &r = dp.rel3;
    const uint32_t relAvailable = pending(r);
    history.observe(RxPostHistory::rel, relAvailable);
    const uint32_t budget = relAvailable < kDpRxBudget ? relAvailable : kDpRxBudget;
    bool moved = false;
    for (uint32_t i = 0; i < budget; ++i) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      // why it was released: info0 (word 2) the source (2:0), descriptor type (8:6), the receive DMA's push reason (18:17)
      // and error (23:19), the reorder unit's push reason (25:24) and error (30:26). Bit 16: converted entry (SPT value in
      // words 0..1; RBM in info0 12:9).
      const uint32_t info0 = get32(e + 8);
      const bool converted = (info0 & kDpWbmRxCcDone) != 0;
      const uint32_t descType = (info0 >> kDpWbmRelDescTypeShift) & kDpWbmRelDescTypeMask;
      const uint32_t source = info0 & kDpRelSrcMask;
      const uint32_t rbm = converted ? ((info0 >> kDpWbmRxCcRbmShift) & kDpWbmRxCcRbmMask) : uint32_t(e[5] & 0xfu);
      r.ours = (r.ours + 1) % r.entries;
      moved = true;
      ++seen;
      ++dp.st.relEntries;
      ++history.consumed[RxPostHistory::rel];
      DpRelRecord rec;
      rec.source = source;
      rec.rxdmaPush = (info0 >> 17) & 0x3u;
      rec.rxdmaError = (info0 >> 19) & 0x1fu;
      rec.reoPush = (info0 >> 24) & 0x3u;
      rec.reoError = (info0 >> 26) & 0x1fu;
      ++dp.st.relBySource[rec.source];
      if (rec.source == kDpRelSrcRxdma) ++dp.st.relRxdmaError[rec.rxdmaError];
      if (rec.source == kDpRelSrcReo) ++dp.st.relReoError[rec.reoError];
      HttRx *rx = dp.rx;
      const bool validType = descType == kDpWbmRelDescTypeRelMsdu;
      if (!validType) ++dp.st.relBadDescType;
      const bool validSource = source == kDpRelSrcRxdma || source == kDpRelSrcReo;
      if (!validSource) ++dp.st.relBadSource;
      const bool validRbm = rx && (rbm == rx->rbm || rbm == kRxBufRbmSw3);
      if (!validRbm) ++dp.st.relBadRbm;
      uint32_t cookie = cookieOf(e);
      bool ours = false;
      if (validType && validSource && validRbm) {
        const bool decoded = !converted || ccCookie(vaAt(e, 0), &cookie);
        if (!decoded) ++dp.st.relCcBadVa;
        else if (!converted) ours = claimRxBuffer(dp, e, cookie, RxPostHistory::rel) == RxClaim::Held;
        else if (cookie < kRxRefillEntries - 1) {
          ours = claimRxCookie(dp, cookie, rx->refillBus[cookie], int(rbm), RxPostHistory::rel) == RxClaim::Held;
          if (ours) ++dp.st.relCcConverted;
        }
      }
      if (ours && rx->refillVa[cookie]) {
        const uint8_t *va = rx->refillVa[cookie];
        syncRxForCpu(dp, va);
        rec.descRead = true;
        if (rec.source == kDpRelSrcRxdma) countGroupMissed(dp, va, rec.rxdmaPush, rec.rxdmaError);
        rec.info13 = get32(va + kRxDescInfo13);
        rec.length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
        const uint8_t *frame = rxFrame(dp, va, get16(va + kRxDescInfo5), rec.length);
        if (frame) {
          rec.groupAddressed = (frame[0] & 1) != 0;
          rec.etherType = uint32_t(frame[12]) << 8 | frame[13];
        }
        if (rec.groupAddressed || (rec.info13 & kRxDescMcbc)) ++dp.st.relGroup;
        else ++dp.st.relUnicast;
      }
      if (dp.st.relRecorded < kDpRelRecords) dp.st.rel[dp.st.relRecorded++] = rec;
      // The reorder unit releases a frame for which it has no queue (push reason 0, error 0: the queue descriptor's address is
      // zero) — this chip's group-addressed frames when they are not routed to the non-QoS queue (boot 10g: every ARP and
      // IPv4 broadcast of the access point came this way, decrypted, with no error bit). This chip's host passes such a frame
      // up after the same checks as any other; so does this one.
      if (ours && rec.source == kDpRelSrcReo && rec.reoPush == 0 && rec.reoError == kDpReoErrQueueAddrZero && rx->refillVa[cookie]) {
        const uint8_t *va = rx->refillVa[cookie];
        const uint32_t info5 = get16(va + kRxDescInfo5);
        const bool isFirst = (info5 & kRxDescFirstMsdu) != 0;
        const bool isLast = (info5 & kRxDescLastMsdu) != 0;
        bool relOk = false;
        if constexpr (WithMeta) {
          auto deliverRelMeta = [&](uint32_t kind, const uint8_t *frame, uint32_t length, uint32_t csumValid) {
            DpRxMeta meta;
            extractRxMeta(meta, va, va, isFirst, isLast, dp.rxLayout == RxLayout::Kiwi);
            meta.csumValid = csumValid;
            deliver(DpRxKind(kind), meta, frame, length);
          };
          relOk = deliverBufferEx(dp, va, isFirst, isLast, false, false, deliverRelMeta, /*alreadySynced=*/true);
        } else {
          relOk = deliverBufferEx(dp, va, isFirst, isLast, false, false, deliver, /*alreadySynced=*/true);
        }
        if (relOk) ++dp.st.relDelivered;
      } else if constexpr (WithMeta) {
        if (ours && allowNonEth && rec.source == kDpRelSrcRxdma && rec.rxdmaPush <= 1u && rx->refillVa[cookie]) {
          const uint8_t *va = rx->refillVa[cookie];
          const uint32_t info5 = get16(va + kRxDescInfo5);
          const bool isFirst = (info5 & kRxDescFirstMsdu) != 0;
          const bool isLast = (info5 & kRxDescLastMsdu) != 0;
          dpdetail::deliverOther(dp, va, isFirst, isLast, !isFirst && !isLast, true, false, deliver);
        }
      }
      if (ours)
        ++dp.st.relRecycled;
      else
        ++dp.st.relOther;
    }
    if (moved) publishTail(dp, io, r);
  }
  if (dp.rx && dp.rx->returnCount) {
    bool deferred = false;
    // Only the published prefix has changed ownership. The rest remains held across polls.
    const uint32_t first = dp.rx->returnFirst;
    const uint32_t count = httRefillFlush(*dp.rx, &deferred);
    for (uint32_t i = 0; i < count; ++i)
      history.posted[dp.rx->returned[(first + i) % kRxRefillEntries]] = history.poll;
    if (deferred) ++dp.st.rxRecycleFull;
  }
  return seen;
}

template <class Deliver>
inline uint32_t dpPollEx(Dp &dp, const ChipIo &io, Deliver deliver)
{
  return dpPollCore<false>(dp, io, deliver);
}

template <class Deliver>
inline uint32_t dpPoll(Dp &dp, const ChipIo &io, Deliver deliver)
{
  auto wrap = [&](uint32_t kind, const uint8_t *frame, uint32_t length, uint32_t) { deliver(kind, frame, length); };
  return dpPollEx(dp, io, wrap);
}

namespace dpdetail {
inline bool errDstPending(const Dp &dp)
{
  if (!dp.rx || !dp.rx->errDstOwnedByDp) return false;
  const HttRing &errors = dp.rx->ring[kHttErrDst];
  if (!errors.announced) return false;
  if (httdetail::slotOf(errors, httdetail::load(errors.head)) == errors.ours) return false;
  const uint8_t *e = errors.va + errors.ours * errors.entryWords * 4;
  const uint32_t need = dpdetail::countOwnedLinkChain(dp, e);
  return need == 0 || dpdetail::srcFree(dp.sw2wbm) >= need;
}

template <class DeliverEx>
inline bool deliverCoalescedEx(Dp &dp, const uint8_t *const *vas, uint32_t count, bool first, bool last, DeliverEx &deliver)
{
  if (!vas || count < 2u || count > kDpReasmMaxBufs) return false;
  const uint8_t *lastVa = vas[count - 1u];
  if (!lastVa) return false;
  syncRxForCpu(dp, lastVa);
  const uint32_t info14 = get32(lastVa + kRxDescInfo14), info13 = get32(lastVa + kRxDescInfo13);
  const uint32_t info5 = get16(lastVa + kRxDescInfo5);
  const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t totalLen = get32(lastVa + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t decap = decapOf(lastVa);
  constexpr uint32_t kRxDescAwdlRejectErrors = kRxDescErrors & ~((1u << 29) | (1u << 28));
  const uint32_t minLen = (decap == kRxDecapNativeWifi || decap == kRxDecapRaw) ? 24u : 14u;
  const uint32_t pktOff = rxPacketOffset(dp.rxLayout);
  if (!(info14 & kRxDescMsduDone) || (info13 & kRxDescAwdlRejectErrors) || (info13 & kRxDescNullData)) return false;
  if (totalLen < minLen || totalLen > kDpReasmBytes || pktOff + pad >= kRxBufferBytes) return false;
  const uint32_t firstCap = kRxBufferBytes - pktOff - pad;
  const uint32_t contCap = kRxBufferBytes - pktOff;
  uint32_t rem = totalLen, outOff = 0u;
  for (uint32_t i = 0; i < count; ++i) {
    if (!vas[i]) return false;
    if (i + 1u < count) syncRxForCpu(dp, vas[i]);
    const uint32_t hdrOff = (i == 0u) ? (pktOff + pad) : pktOff;
    const uint32_t cap = (i == 0u) ? firstCap : contCap;
    const uint32_t take = (i + 1u < count) ? cap : rem;
    if ((i + 1u < count && rem <= cap) || take == 0u || take > cap) return false;
    __builtin_memcpy(dp.errDstReasm + outOff, vas[i] + hdrOff, take);
    outOff += take;
    rem -= take;
  }
  if (rem != 0u || outOff != totalLen) return false;
  DpRxMeta meta;
  extractRxMeta(meta, vas[0], lastVa, first, last, dp.rxLayout == RxLayout::Kiwi);
  meta.fromErrDst = true;
  deliver(kDpRxOther, meta, dp.errDstReasm, totalLen);
  return true;
}
}  // namespace dpdetail

// AWDL-aware poll: drains normal REO/TX/rel3 rings via dpPollEx (enforcing en0 metadata
// extraction) plus HTT_RXDMA_NON_MONITOR_DEST when dpAwdlRx(dp, true) is active.
template <class DeliverEx>
inline uint32_t dpPollAwdl(Dp &dp, const ChipIo &io, DeliverEx deliverEx, bool allowNonEth)
{
  using namespace dpdetail;
  if (!dp.programmed) return 0;
  uint32_t seen = dpPollCore<true>(dp, io, deliverEx, allowNonEth);
  if (dp.rx && dp.rx->errDstOwnedByDp && dp.rx->ring[kHttErrDst].announced) {
    HttRx *rx = dp.rx;
    HttRing &errors = rx->ring[kHttErrDst];
    const uint32_t head = httdetail::slotOf(errors, httdetail::load(errors.head));
    const uint32_t available = (head + errors.entries - errors.ours) % errors.entries;
    const uint32_t budget = available < kDpRxBudget ? available : kDpRxBudget;
    uint32_t sw2wbmRoom = srcFree(dp.sw2wbm);
    bool moved = false, sw2wbmMoved = false;
    bool amsduOk = false;
    DpMpduMeta errAmsduMpdu{};
    auto resetErrAmsdu = [&]() {
      amsduOk = false;
      errAmsduMpdu = DpMpduMeta{};
    };
    auto en0FromErrDst = [&](const uint8_t *va, bool isFirst, bool isLast) -> bool {
      if (!isFirst && !errAmsduMpdu.addrValid) return false;
      auto deliverMeta = [&](uint32_t kind, const uint8_t *frame, uint32_t length, uint32_t csumValid) {
        DpRxMeta meta;
        if (!isFirst) {
          extractRxMetaWithMpdu(meta, errAmsduMpdu, va, isFirst, isLast);
        } else {
          extractRxMeta(meta, va, va, isFirst, isLast, dp.rxLayout == RxLayout::Kiwi);
          if (!isLast) captureMpduMeta(errAmsduMpdu, meta);
        }
        meta.fromErrDst = true;
        meta.csumValid = csumValid;
        deliverEx(DpRxKind(kind), meta, frame, length);
      };
      return deliverBufferEx(dp, va, isFirst, isLast, false, true, deliverMeta);
    };
    auto maybeDeliver = [&](const uint8_t *va, uint32_t rxdmaPush, uint32_t rxdmaErr, bool fatalErr, bool isFirst,
                            bool isLast, bool cont) {
      if (isFirst) resetErrAmsdu();
      if (fatalErr || !va) {
        resetErrAmsdu();
        return;
      }
      const uint32_t info5 = get16(va + kRxDescInfo5);
      const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
      const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
      const uint32_t decap = decapOf(va);
      const bool cleanEth = rxdmaPush == kDpEntrPushRouting && rxdmaErr == 0u && decap == kRxDecapEthernet;
      if (!allowNonEth && !cleanEth) {
        resetErrAmsdu();
        return;
      }
      const uint32_t pktOff = rxPacketOffset(dp.rxLayout);
      dp.st.lastErrDstPush = rxdmaPush;
      dp.st.lastErrDstCode = rxdmaErr;
      dp.st.lastErrDstDecap = decap;
      dp.st.lastErrDstInfo13 = get32(va + kRxDescInfo13);
      dp.st.lastErrDstLen = length;
      dp.st.lastErrDstFc = (length >= 2u && pktOff + pad + 2u <= kRxBufferBytes) ? get16(va + pktOff + pad)
                                                                                 : get16(va + kRxDescMpduFctrl);
      bool delivered = false;
      if (cleanEth) {
        if (!cont && (isFirst || amsduOk)) delivered = en0FromErrDst(va, isFirst, isLast);
        amsduOk = delivered && !isLast;
        if (!amsduOk) errAmsduMpdu = DpMpduMeta{};
      } else {
        resetErrAmsdu();
        delivered = deliverOther(dp, va, isFirst, isLast, cont, true, true, deliverEx);
      }
      if (delivered) ++dp.st.errDstDelivered;
    };
    for (uint32_t i = 0; i < budget; ++i) {
      const uint8_t *e = errors.va + errors.ours * errors.entryWords * 4;
      const uint32_t ownedChain = countOwnedLinkChain(dp, e);
      if (ownedChain > sw2wbmRoom) {
        ++dp.st.excSw2WbmFull;
        break;
      }
      const uint32_t info1 = get32(e + kDpEntrInfo1At);
      const uint32_t rxdmaPush = info1 & kDpEntrRxdmaPushMask;
      const uint32_t rxdmaErr = (info1 >> kDpEntrRxdmaErrShift) & kDpEntrRxdmaErrMask;
      const bool fatalErr = (rxdmaPush > kDpEntrPushRouting) ||
                            (rxdmaPush == kDpEntrPushErrDetected && ((1u << rxdmaErr) & kDpRxdmaFatalErrMask) != 0);
      errors.ours = (errors.ours + 1) % errors.entries;
      moved = true;
      ++seen;
      ++rx->errorsSeen;
      ++dp.st.errDstEntries;
      if (ownedChain) {
        uint32_t curLo = get32(e + 0), curHi = get32(e + 4);
        const uint8_t *contVas[kDpReasmMaxBufs] = {};
        uint32_t contCount = 0;
        bool contFirst = false, contPoisoned = false;
        for (uint32_t hop = 0; hop < ownedChain; ++hop) {
          const uint32_t index = curHi >> 12;
          const uint8_t *link = dp.linkVa + uint64_t(index) * kDpLinkDescBytes;
          const uint32_t nextLo = get32(link + kDpLinkNextAt + 0);
          const uint32_t nextHi = get32(link + kDpLinkNextAt + 4);
          ++dp.st.errDstLinks;
          for (uint32_t m = 0; m < kDpMsdusPerLink; ++m) {
            const uint8_t *det = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
            const uint64_t bus = addrOf(det);
            if (!bus) break;   // the first empty slot ends the list (ath12k wifi7/hal_rx.c:304-312)
            const uint32_t cookie = cookieOf(det);
            const uint32_t msduInfo0 = get32(det + kDpLinkMsduInfoAt);
            const bool ours = cookie + 1 < kRxRefillEntries && bus == rx->refillBus[cookie];
            const bool cont = (msduInfo0 & kDpMsduContinuation) != 0;
            if (ours && rx->refillVa[cookie]) {
              const uint8_t *va = rx->refillVa[cookie];
              const uint32_t info5 = get16(va + kRxDescInfo5);
              const bool isFirst = ((info5 & kRxDescFirstMsdu) != 0) || ((msduInfo0 & kDpMsduFirst) != 0);
              const bool isLast = ((info5 & kRxDescLastMsdu) != 0) || ((msduInfo0 & kDpMsduLast) != 0);
              if (cont) {
                resetErrAmsdu();
                if (contCount == 0u) contFirst = isFirst;
                if (!contPoisoned && contCount + 1u < kDpReasmMaxBufs) contVas[contCount++] = va;
                else contPoisoned = true;
              } else if (contCount > 0u || contPoisoned) {
                resetErrAmsdu();
                if (!contPoisoned && allowNonEth && !fatalErr && contCount < kDpReasmMaxBufs) {
                  contVas[contCount++] = va;
                  if (deliverCoalescedEx(dp, contVas, contCount, contFirst, isLast, deliverEx)) {
                    ++dp.st.errDstCoalesced;
                    dp.st.errDstDelivered += contCount;
                  } else {
                    ++dp.st.errDstCoalesceDrop;
                  }
                } else if (allowNonEth) {
                  ++dp.st.errDstCoalesceDrop;
                }
                contCount = 0u;
                contFirst = false;
                contPoisoned = false;
              } else {
                maybeDeliver(va, rxdmaPush, rxdmaErr, fatalErr, isFirst, isLast, false);
              }
            } else if (cont) {
              resetErrAmsdu();
              contPoisoned = true;
            } else {
              resetErrAmsdu();
            }
            if (httRefillReturn(*rx, cookie, bus)) ++dp.st.errDstBufRecycled;
            else ++dp.st.excBufOther;
          }
          returnLinkDescAddr(dp, curLo, curHi, kDpWbmRelBmActPutInIdle);
          ++dp.st.excLinksReturned;
          --sw2wbmRoom;
          sw2wbmMoved = true;
          curLo = nextLo;
          curHi = nextHi;
        }
        if ((contCount > 0u || contPoisoned) && allowNonEth) ++dp.st.errDstCoalesceDrop;
      } else {
        const uint64_t bus = addrOf(e);
        const uint32_t cookie = cookieOf(e);
        if (cookie + 1 < kRxRefillEntries && bus == rx->refillBus[cookie]) {
          if (rx->refillVa[cookie]) {
            const uint8_t *va = rx->refillVa[cookie];
            const uint32_t info5 = get16(va + kRxDescInfo5);
            const bool isFirst = (info5 & kRxDescFirstMsdu) != 0;
            const bool isLast = (info5 & kRxDescLastMsdu) != 0;
            maybeDeliver(va, rxdmaPush, rxdmaErr, fatalErr, isFirst, isLast, !isFirst && !isLast);
          }
          if (httRefillReturn(*rx, cookie, bus)) ++dp.st.errDstBufRecycled;
        } else if (bus) {
          ++dp.st.errDstForeign;
        }
      }
    }
    if (sw2wbmMoved) {
      dmaWmb();
      write(dp, io, dp.sw2wbm.shadowReg ? dp.sw2wbm.shadowReg : dp.sw2wbm.r2, dp.sw2wbm.ours * dp.sw2wbm.words);
    }
    if (moved) {
      dmaMb();
      httdetail::store(errors.tail, errors.ours * errors.entryWords);
    }
    if (rx->returnCount) (void)httRefillFlush(*rx);
  }
  return seen;
}

// Read-only UMAC RXDMA 88-word BAR0 control snapshot (piano-wifi-rxdmadiag, matching Android Candidate C / D1 CTL_SPEC).
// Unmapped HWIO decode holes (0x00944040..50 and 0x00944070..74) are skipped on BAR0 and filled with 0xdeadc0deu.
constexpr uint32_t kRxdmaBar0HoleSentinel = 0xdeadc0deu;
struct RxdmaCtl88 {
  uint32_t ctl4000[8] = {};    // 0x00944000..0x0094401c
  uint32_t ctl4040[24] = {};   // 0x00944040..0x0094409c (holes at [0..4] and [12..13])
  uint32_t ctl5500[32] = {};   // 0x00945500..0x0094557c
  uint32_t ctl6700[24] = {};   // 0x00946700..0x0094675c
};

inline bool isRxdmaCtl4040HoleIndex(unsigned idx)
{
  return idx < 5u || idx == 12u || idx == 13u;
}

inline void dpReadRxdmaCtl88(const ChipIo &io, RxdmaCtl88 &out)
{
  for (unsigned i = 0; i < 8u; ++i) out.ctl4000[i] = io.read(io.ctx, 0x00944000u + i * 4u);
  for (unsigned i = 0; i < 24u; ++i)
    out.ctl4040[i] = isRxdmaCtl4040HoleIndex(i) ? kRxdmaBar0HoleSentinel : io.read(io.ctx, 0x00944040u + i * 4u);
  for (unsigned i = 0; i < 32u; ++i) out.ctl5500[i] = io.read(io.ctx, 0x00945500u + i * 4u);
  for (unsigned i = 0; i < 24u; ++i) out.ctl6700[i] = io.read(io.ctx, 0x00946700u + i * 4u);
}

struct RxdmaStageSnap {
  uint32_t rx0Misc = 0, rx1Misc = 0, rx3Misc = 0, dst0Misc = 0, rx2Misc = 0, rx4Misc = 0, m1Rx1Misc = 0;
  uint32_t rx0St = 0, rx1St = 0, rx3St = 0, dst0Hp = 0;
  uint32_t ctl4054 = 0, ctl4078 = 0, ctl4090 = 0, ctl5538 = 0;
};

inline RxdmaStageSnap dpReadRxdmaStageSnap(const ChipIo &io)
{
  RxdmaStageSnap s;
  s.rx0Misc = io.read(io.ctx, 0x00942268u);
  s.rx1Misc = io.read(io.ctx, 0x00942178u);
  s.rx3Misc = io.read(io.ctx, 0x009424c0u);
  s.dst0Misc = io.read(io.ctx, 0x009426a0u);
  s.rx2Misc = io.read(io.ctx, 0x00942010u);
  s.rx4Misc = io.read(io.ctx, 0x00942358u);
  s.m1Rx1Misc = io.read(io.ctx, 0x009421f0u);
  s.rx0St = io.read(io.ctx, 0x00942264u);
  s.rx1St = io.read(io.ctx, 0x00942174u);
  s.rx3St = io.read(io.ctx, 0x009424bcu);
  s.dst0Hp = io.read(io.ctx, 0x00943070u);
  s.ctl4054 = io.read(io.ctx, 0x00944054u);
  s.ctl4078 = io.read(io.ctx, 0x00944078u);
  s.ctl4090 = io.read(io.ctx, 0x00944090u);
  s.ctl5538 = io.read(io.ctx, 0x00945538u);
  return s;
}

// Read-only UMAC / RXOLE / 0xe093 / 0xe095 18-block BAR0 snapshot matching Android Candidates H2 + H3
// (piano-wifi-rxdmadiag bit1): 376 total words = 275 safe reads + 101 HWIO decode holes filled with 0xdeadc0deu.
struct UmacH2H3Block {
  const char *name;
  uint32_t bar0;
  uint8_t wordCount;
  uint32_t holeMask;
};

inline constexpr UmacH2H3Block kUmacH2H3Blocks[18] = {
    {"u_3080", 0x00903080u, 16u, 0x00000000u},    {"u_0000", 0x00900000u, 24u, 0x00000000u},
    {"u_c000", 0x0090c000u, 8u, 0x00000000u},     {"u_f000", 0x0090f000u, 8u, 0x000000e0u},
    {"r91_0000", 0x00910000u, 16u, 0x0000ff80u},  {"r91_3000", 0x00913000u, 16u, 0x0000ff80u},
    {"r91_e000", 0x0091e000u, 16u, 0x0000ff00u},  {"r91_f000", 0x0091f000u, 16u, 0x00000000u},
    {"r92_1000", 0x00921000u, 32u, 0x7e07e040u},  {"r92_1080", 0x00921080u, 32u, 0x002f0f09u},
    {"r92_1200", 0x00921200u, 32u, 0xff002f0fu},  {"r92_4000", 0x00924000u, 32u, 0x7e07e040u},
    {"r93_9000", 0x00939000u, 16u, 0x00000000u},  {"r93_a000", 0x0093a000u, 16u, 0x00000000u},
    {"r93_b000", 0x0093b000u, 16u, 0x00000000u},  {"r95_4000", 0x00954000u, 32u, 0x00000000u},
    {"r95_a500", 0x0095a500u, 32u, 0xfd0d802au},  {"r95_c000", 0x0095c000u, 16u, 0x0000802au},
};
inline constexpr unsigned kUmacH2H3BlockCount = sizeof(kUmacH2H3Blocks) / sizeof(kUmacH2H3Blocks[0]);

inline bool isUmacH2H3Hole(const UmacH2H3Block &b, unsigned idx)
{
  return idx < b.wordCount && idx < 32u && ((b.holeMask >> idx) & 1u) != 0u;
}

inline void dpReadUmacH2H3Block(const ChipIo &io, const UmacH2H3Block &b, uint32_t *out)
{
  for (unsigned i = 0; i < b.wordCount; ++i)
    out[i] = isUmacH2H3Hole(b, i) ? kRxdmaBar0HoleSentinel : io.read(io.ctx, b.bar0 + i * 4u);
}

// Read-only Boot 78 17-block snapshot (piano-wifi-rxdmadiag bit2): remaining 4 H2 UMAC_CMN blocks,
// 3 WBM/REO public blocks, and 10 dual-MAC WMAC/RXPCU blocks (296 total words = 287 safe reads + 9 holes).
inline constexpr UmacH2H3Block kBoot78H4Blocks[17] = {
    {"h2_903000", 0x00903000u, 16u, 0x00008000u}, {"h2_9030c0", 0x009030c0u, 16u, 0x00000000u},
    {"h2_906000", 0x00906000u, 16u, 0x00000000u}, {"h2_909000", 0x00909000u, 16u, 0x00000000u},
    {"a3_00c0", 0x00a300c0u, 24u, 0x00000000u},   {"a3_4040", 0x00a34040u, 24u, 0x00080f00u},
    {"a3_8000", 0x00a38000u, 24u, 0x00c00000u},   {"m0_c060", 0x00a8c060u, 32u, 0x00000000u},
    {"m0_c380", 0x00a8c380u, 16u, 0x00000000u},   {"m0_c4e0", 0x00a8c4e0u, 8u, 0x00000000u},
    {"m0_c5a0", 0x00a8c5a0u, 8u, 0x00000080u},    {"m0_ca50", 0x00a8ca50u, 16u, 0x00000000u},
    {"m0_cdc0", 0x00a8cdc0u, 16u, 0x00000000u},   {"m1_c060", 0x00acc060u, 32u, 0x00000000u},
    {"m1_c380", 0x00acc380u, 8u, 0x00000000u},    {"m1_ca50", 0x00acca50u, 16u, 0x00000000u},
    {"m1_cdc0", 0x00accdc0u, 8u, 0x00000000u},
};
inline constexpr unsigned kBoot78H4BlockCount = sizeof(kBoot78H4Blocks) / sizeof(kBoot78H4Blocks[0]);

// Read-only QMI 0x0030 Q6 peek table (piano-wifi-q6peek bit1): runtime rx0/1/3 R0 +0x30..+0x4c plus
// Candidate H5 always-on UMAC_REG (0xe014), WCSS_REG (0xe0b4/b5/b6/ba), DMAC_REG (0xe094b/900), and s_pmm_r2.
struct Q6PeekH5Spec {
  const char *tag;
  uint32_t memType;    // 0x0c = HWIO (BAR0 offset), 0x25 = Q6 raw VA
  uint32_t offset;
  uint32_t dispBase;
  uint32_t length;     // <= 128 B, 4-byte aligned
};

inline constexpr Q6PeekH5Spec kQ6PeekH5Specs[15] = {
    {"r0_rx0_30", 0x0cu, 0x00942288u, 0xe0942288u, 32u},
    {"r0_rx1_30", 0x0cu, 0x00942198u, 0xe0942198u, 32u},
    {"r0_rx3_30", 0x0cu, 0x009424e0u, 0xe09424e0u, 32u},
    {"u14_0000", 0x0cu, 0x00140000u, 0xe0140000u, 64u},
    {"u14_0200", 0x0cu, 0x00140200u, 0xe0140200u, 128u},
    {"u14_0600", 0x0cu, 0x00140600u, 0xe0140600u, 128u},
    {"u14_4020", 0x0cu, 0x00144020u, 0xe0144020u, 100u},
    {"wcss_b5_0000", 0x0cu, 0x00b50000u, 0xe0b50000u, 128u},
    {"wcss_b5_0200", 0x0cu, 0x00b50200u, 0xe0b50200u, 128u},
    {"wcss_b6_0000", 0x0cu, 0x00b60000u, 0xe0b60000u, 128u},
    {"wcss_b4_0000", 0x0cu, 0x00b40000u, 0xe0b40000u, 128u},
    {"wcss_ba_0000", 0x0cu, 0x00ba0000u, 0xe0ba0000u, 128u},
    {"dmac_94b000", 0x0cu, 0x0094b000u, 0xe094b000u, 128u},
    {"dmac_900000", 0x0cu, 0x00900000u, 0xe0900000u, 128u},
    {"s_pmm_r2", 0x25u, 0x01564ec0u, 0x01564ec0u, 128u},
};
inline constexpr unsigned kQ6PeekH5SpecCount = sizeof(kQ6PeekH5Specs) / sizeof(kQ6PeekH5Specs[0]);

// Read-only QMI 0x0030 Q6 peek table (piano-wifi-q6peek bit2): Candidate R2 DMAC_CMN (0xe0903030/3070),
// DMAC_M0/M1 IRQ/IDLE (0xe0906000..7f, 0xe0909040..7f), GLOTIM (0xe0b51030), and SLP_TMR (0xe0b9001c/a8).
inline constexpr Q6PeekH5Spec kQ6PeekR2Specs[8] = {
    {"h_903030", 0x0cu, 0x00903030u, 0xe0903030u, 4u},
    {"h_903070", 0x0cu, 0x00903070u, 0xe0903070u, 4u},
    {"h_906000", 0x0cu, 0x00906000u, 0xe0906000u, 64u},
    {"h_906040", 0x0cu, 0x00906040u, 0xe0906040u, 64u},
    {"h_909040", 0x0cu, 0x00909040u, 0xe0909040u, 64u},
    {"h_b51030", 0x0cu, 0x00b51030u, 0xe0b51030u, 8u},
    {"h_b9001c", 0x0cu, 0x00b9001cu, 0xe0b9001cu, 4u},
    {"h_b900a8", 0x0cu, 0x00b900a8u, 0xe0b900a8u, 8u},
};
inline constexpr unsigned kQ6PeekR2SpecCount = sizeof(kQ6PeekR2Specs) / sizeof(kQ6PeekR2Specs[0]);

// Read-only QMI 0x0030 Q6 peek table (piano-wifi-q6peek bit3): Candidate R4 missing RXDMA R0 baselines
// (WBM2RXDMA_LINK, RXDMA2REO_CMD, RXDMA_ERR_DST, and DST0 M0 full 30-word R0 windows).
inline constexpr Q6PeekH5Spec kQ6PeekR4Specs[4] = {
    {"r0_wbm2rxdma_link", 0x0cu, 0x00942438u, 0xe0942438u, 120u},
    {"r0_rxdma2reo_cmd", 0x0cu, 0x009425a0u, 0xe09425a0u, 120u},
    {"r0_rxdma_err_dst", 0x0cu, 0x00942618u, 0xe0942618u, 120u},
    {"r0_dst0_m0", 0x0cu, 0x00942690u, 0xe0942690u, 120u},
};
inline constexpr unsigned kQ6PeekR4SpecCount = sizeof(kQ6PeekR4Specs) / sizeof(kQ6PeekR4Specs[0]);

}  // namespace pianowifi
