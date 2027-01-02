// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 6, the ladder: the copy engine (WifiCe.h), the host transport (WifiHtc.h) and the firmware's message interface
// (WifiWmi.h) as one step machine the owner steps with a clock, so that a host test drives exactly what the kext drives (tests/
// wmi_host.cpp, against a model of the copy engine and a firmware that speaks the transport and the message interface). New code
// for this repository.
//
// The steps, each with its own deadline (piano-wifi-wmitimeout, and piano-wifi-scanwait for the scan itself):
//   601 the transport's ready       <- the firmware speaks first: its credits and its credit size
//   602 the message interface       -> connect that service, and take the endpoint its answer gives
//   603 set-up complete             -> the handshake's last control message
//   604 the chip's capability       <- the service-ready event (radio chains, bands, how much memory it wants: none here) and
//                                      the one or two extended ones behind it, which this firmware's own host waits for too
//   605 the host's initialisation   -> the resource configuration
//   606 the firmware is ready       <- the ready event, with the chip's own MAC address
//   607 a station virtual device    -> created, never started (a scan needs no started device on this chip)
//   608 a passive scan              -> the channel list of WifiHw.h
//   609 the scan's results          <- started, one management frame per beacon or probe answer, completed
//   610 the teardown                -> the scan stopped if it still runs, the virtual device deleted, the rings disabled
// Level 6 ends there: no association, no keys and no data path (levels 7 and 8).
//
// Every command the machine wants to send is written down as the one command outstanding and sent by the next turn, because a
// command of the firmware's message interface costs credits and a turn may find none left: a credit wait is not a failure, and
// the step's deadline is what decides. Nothing here allocates, maps or sleeps.
#pragma once
#include <stdint.h>
#include "WifiAssoc.h"
#include "WifiCe.h"
#include "WifiDp.h"
#include "WifiHtc.h"
#include "WifiHtt.h"
#include "WifiWmi.h"

namespace pianowifi {

enum LinkStep : int {
  kLinkIdle = 600, kLinkTransport = 601, kLinkConnect = 602, kLinkSetup = 603, kLinkCapability = 604, kLinkInit = 605,
  kLinkReadyWait = 606, kLinkVdev = 607, kLinkScanStart = 608, kLinkScanning = 609, kLinkTeardown = 610, kLinkDone = 611,
  kLinkStopped = 612,
  // The radio's set-up between the firmware's ready event and the virtual device (P22, docs §10.27), each behind a bit of
  // piano-wifi-l6pre. They run in this order, and their numbers are above the ladder's so that 601-612 keep their meaning.
  kLinkHwMode = 620, kLinkPdevParams = 621, kLinkRegWait = 622, kLinkChanList = 623, kLinkHold = 624,
  // The receive buffers and the scan's diagnostics (P23, docs §10.28): the data interface connected before the message
  // interface, the radio's statistics after a scan, the data interface's version, the receive rings announced, and then the
  // second scan.
  kLinkConnectHtt = 625, kLinkStats = 626, kLinkHttVersion = 627, kLinkRxRings = 628,
  // Level 7 (WifiSta.h): the scan is done and the virtual device is kept; the transport keeps running and every event goes to
  // the owner's hook first. The level's teardown is then the owner's, after its join.
  kLinkHandOff = 629,
  // The country of piano-wifi-country: after the regulatory wait and before the channel list, which is then built from the
  // domain the firmware confirmed (its number is above the ladder's; afterPre places it).
  kLinkCountry = 630,
  // Opt-in HTT 0x0c (RX_RING_SELECTION_CFG) sent right after SRNG setup and before VDEV_CREATE (piano-wifi-l6rxsel).
  kLinkRxSelection = 631,
  // Opt-in WMI 0x1d010 (WMI_LRO_CONFIG_CMDID, RX hash seed setup) before or after VDEV_CREATE (piano-wifi-rxhash).
  kLinkRxHash = 632,
  // Opt-in WMI 0xa005 (DFS PHY-error offload enable) right after WMI_READY (kPreDfsPhyerrOffload).
  kLinkDfsPhyerr = 633,
  // Opt-in stock Android pre-scan PDEV params (0x1d01f/0x4003), FST/FISA HTT messages (0x12/0x15), and post-VDEV 0x401f.
  kLinkStockPdevParams = 634, kLinkStockHttExtra = 635, kLinkDualMacCfg = 636,
  // Opt-in stock Android post-HTT PDEV params + deferred WMI_SCAN_CHAN_LIST, and post-VDEV 4-byte HTT 0x25.
  kLinkStockPostHttParams = 637, kLinkHttVdev25 = 638,
};

enum LinkError : int {
  kLinkErrNone = 0, kLinkErrNoBuffer = -1, kLinkErrSend = -2, kLinkErrMessage = -3, kLinkErrTransport = -4,
  kLinkErrRefused = -5, kLinkErrMemory = -6, kLinkErrScan = -7, kLinkErrTimeout = -8, kLinkErrState = -9, kLinkErrBuild = -10,
  kLinkErrHwMode = -11,
};

// What the machine still has to send. One at a time: the firmware answers each before the next is due.
enum LinkPending : uint32_t {
  kLinkSendNothing = 0, kLinkSendMacConfig, kLinkSendConnect, kLinkSendSetup, kLinkSendInit, kLinkSendVdev, kLinkSendScan, kLinkSendStopScan,
  kLinkSendDeleteVdev, kLinkSendHwMode, kLinkSendPdevParam, kLinkSendChanList, kLinkSendConnectHtt, kLinkSendStats,
  kLinkSendHttVersion, kLinkSendSrng, kLinkSendRxSel, kLinkSendRxHash, kLinkSendDfsPhyerr, kLinkSendStockPdevParam,
  kLinkSendStockHttExtra, kLinkSendDualMacCfg, kLinkSendStockPostHttParam, kLinkSendHttVdev25, kLinkSendCountry,
};

// The country: where a change stands, and how it ended. A change is done only when the firmware's regulatory event says
// the domain is that country's and the channel list of that domain went out; a refusal, or no answer, leaves the radio in the
// domain the firmware last confirmed (Link::reg), whose channel list is the one the firmware has.
enum LinkCountryState : uint32_t { kCountryIdle = 0, kCountrySend, kCountryWait, kCountryList };
enum LinkCountryResult : int {
  kCountryNone = 0, kCountrySet = 1, kCountryAlready = 2, kCountryRefused = -1, kCountryTimeout = -2,
};

inline const char *linkCountryResultName(int result)
{
  switch (result) {
  case kCountrySet: return "confirmed by the firmware's regulatory event";
  case kCountryAlready: return "already the firmware's domain";
  case kCountryRefused: return "refused by the firmware";
  case kCountryTimeout: return "not answered in time";
  default: return "not asked";
  }
}

inline const char *linkStepName(int step)
{
  switch (step) {
  case kLinkIdle: return "idle";
  case kLinkTransport: return "waiting for the transport's ready";
  case kLinkConnect: return "connecting the firmware's message interface";
  case kLinkSetup: return "the transport's set-up complete";
  case kLinkCapability: return "waiting for the chip's capability";
  case kLinkInit: return "the host's initialisation";
  case kLinkReadyWait: return "waiting for the firmware to be ready";
  case kLinkVdev: return "a station virtual device";
  case kLinkScanStart: return "a passive scan";
  case kLinkScanning: return "the scan's results";
  case kLinkTeardown: return "the teardown";
  case kLinkDone: return "done";
  case kLinkHwMode: return "the radio's hardware mode";
  case kLinkPdevParams: return "the radio's parameters";
  case kLinkRegWait: return "waiting for the regulatory event";
  case kLinkChanList: return "the channel list";
  case kLinkHold: return "holding after the virtual device (piano-wifi-l6pre bit 6)";
  case kLinkConnectHtt: return "connecting the firmware's data interface";
  case kLinkStats: return "the radio's statistics";
  case kLinkHttVersion: return "the data interface's version";
  case kLinkRxRings: return "the receive rings";
  case kLinkHandOff: return "the scan is done: the virtual device stays for level 7";
  case kLinkCountry: return "setting the country (piano-wifi-country)";
  case kLinkRxSelection: return "the receive ring selection";
  case kLinkRxHash: return "the receive hash seed configuration";
  case kLinkDfsPhyerr: return "the DFS PHY-error offload enable";
  case kLinkStockPdevParams: return "stock pre-scan radio parameters";
  case kLinkStockHttExtra: return "stock FST and FISA data setup";
  case kLinkDualMacCfg: return "stock dual-MAC scan configuration";
  case kLinkStockPostHttParams: return "stock post-HTT radio parameters";
  case kLinkHttVdev25: return "stock post-VDEV HTT 0x25 message";
  default: return "stopped";
  }
}

inline const char *linkErrorName(int error)
{
  switch (error) {
  case kLinkErrNone: return "none";
  case kLinkErrNoBuffer: return "no transport buffer was free";
  case kLinkErrSend: return "the copy engine refused the message";
  case kLinkErrMessage: return "a message did not parse";
  case kLinkErrTransport: return "the transport's handshake did not work";
  case kLinkErrRefused: return "the firmware refused the service";
  case kLinkErrMemory: return "the firmware asked for memory this level does not hand out";
  case kLinkErrScan: return "the scan did not run";
  case kLinkErrTimeout: return "a step timed out";
  case kLinkErrHwMode: return "the requested Kiwi DBS mode was unavailable or unconfirmed";
  case kLinkErrState: return "a message arrived in the wrong step";
  default: return "a message could not be built";
  }
}

struct FwlogFullMeta;

struct LinkOptions {
  WmiVdevNss staNss;
  uint32_t timeoutMs = kWmiTimeoutMs;
  uint32_t scanWaitMs = kScanWaitMsDefault;
  uint32_t vdevId = 0;
  bool with5GHz = true;
  bool shortScan = false;   // level 6 diagnostic: restrict START_SCAN only, keep the full regulatory list
  bool batchScan = false;   // successive passive requests on one 2.4 GHz VDEV, optionally retained for association
  uint32_t firstChannel = 0; // move a test AP's channel to the front without adding any channels
  bool singleChannel = false; // association probe: only this channel, subject to the regulatory list
  bool probeFirst = false;    // precede passive listening with one wildcard scan on an active channel
  uint32_t compareChannels = 0; // 1 separate, 2 combined, 3 combined stock dwell, 4 combined with 11 before 6
  bool passive = true;
  uint32_t settleMs = 100;        // between the virtual device and the scan, as this firmware's own host leaves it
  uint32_t extWaitMs = 500;       // compatibility grace when an extension's service word is unavailable
  // The radio's set-up before the virtual device (P22, §10.27): piano-wifi-l6pre and its three times.
  uint32_t pre = kPreDefault;
  uint32_t regWaitMs = kPreRegWaitMsDefault;
  uint32_t paceMs = kPrePaceMsDefault;
  uint32_t holdMs = kPreHoldMsDefault;
  // P23: the receive rings the owner planned and filled (null: no receive buffers, whatever the bit says), how long the
  // statistics and the data interface's version are waited for, and how long the rings settle before the second scan.
  HttRx *htt = nullptr;
  uint64_t msiBus = 0;
  uint32_t msiDataBase = 0;
  bool requestTclV2 = false;
  bool kiwiDbs = false;        // piano-wifi-kiwi-dbs=1: require a confirmed runtime mode before HTT setup
  bool singleMacHtt = false;   // piano-wifi-htt1mac=1: restrict HTT announcements only, keep both DMA allocations
  uint32_t initW53 = kWmiCfgUsePdevId;
  uint32_t initW54 = 0;
  uint32_t initExt = 0;
  HttRxSelMode rxSelection = HttRxSelMode::Off;
  WmiRxHashMode rxHashMode = WmiRxHashMode::Off;
  bool rxHashAfterVdev = false;
  bool captureFwlog = false;
  uint8_t *fwlogFullBuf = nullptr;
  uint32_t fwlogFullCap = 0;
  FwlogFullMeta *fwlogFullMeta = nullptr;
  uint32_t fwlogFullMaxFrames = 0;
  uint32_t rxHashPdevId = kWmiPdevIdSoc;
  uint32_t rxHashIpv4[kWmiLroIpv4SeedWords] = {0x6d5a1fa7u, 0x25f50e63u, 0x8a3c4b91u, 0xd4e2715bu, 0x39a8c60du};
  uint32_t rxHashIpv6[kWmiLroIpv6SeedWords] = {0x6d5a1fa7u, 0x25f50e63u, 0x8a3c4b91u, 0xd4e2715bu, 0x39a8c60du, 0x7c14e923u,
                                                0x51b93a8fu, 0xa260d4c7u, 0x1e8f75b2u, 0x93c46109u, 0x4b7d28e5u};
  uint32_t statsWaitMs = 1000, httVersionWaitMs = 2000, ringSettleMs = 300;
  // Level 7: after the last scan the virtual device is kept and the ladder hands its transport over (kLinkHandOff) instead of
  // tearing it down.
  bool handOff = false;
  // A restart's fast join (level 8, piano-wifi-fastrestart): with the hand-off, no scan at all. The virtual device, the data
  // interface's version and the receive rings are as with the scans; level 7 then joins the network it joined last.
  bool noScan = false;
  // The station's own address when the join profile names one (set before the virtual device is created): it wins over every
  // other source, and en1 takes the same.
  bool ownMacSet = false;
  uint8_t ownMac[6] = {};
  const char *ownMacFrom = "the join profile's address";
  // The country the radio is put in before its channel list (two capital letters; none keeps the firmware's own domain),
  // and how long the firmware's answer is waited for (here and for level 7's changes).
  char country[3] = {};
  uint32_t countryWaitMs = kCountryWaitMsDefault;

  // httPlan orders the shared refill first, then one contiguous group ending in status per radio; with
  // kPreStockExtraHtt it follows stock Android cold-init order across all 11 HttRingIndex slots.
  uint32_t httRadios() const { return singleMacHtt ? 1u : kRxRadios; }
  bool stockExtraHtt() const { return (pre & kPreStockExtraHtt) != 0; }
  uint32_t srngOrderSlot(uint32_t pos) const
  {
    if (!stockExtraHtt()) return pos;
    static constexpr uint8_t kStockOrder[kHttMaxRings] = {
        kHttRefill,   kHttRefill1,  kHttTxMonBuf,  kHttMacBuf0, kHttErrDst0, kHttStatus0,
        kHttTxMonDst0, kHttMacBuf1, kHttErrDst1, kHttStatus1, kHttTxMonDst1,
    };
    return pos < kHttMaxRings ? kStockOrder[pos] : pos;
  }
  bool srngSlotWanted(uint32_t slot) const
  {
    if (httRadios() == 1u &&
        (slot == kHttMacBuf1 || slot == kHttErrDst1 || slot == kHttStatus1 || slot == kHttTxMonDst1))
      return false;
    if ((pre & kPreNoMonStatus) && (slot == kHttStatus0 || slot == kHttStatus1)) return false;
    if ((pre & kPreSingleErrDst) && slot == kHttErrDst1) return false;
    if (!stockExtraHtt() && slot >= kHttRings) return false;
    if (htt && slot < kHttMaxRings && !htt->ring[slot].planned) return false;
    return true;
  }
  uint32_t srngEnd() const
  {
    if (stockExtraHtt()) return (httRadios() == 1u) ? 7u : kHttMaxRings;
    return httStatusIndex(httRadios() - 1) + 1;
  }
  uint32_t srngCount() const
  {
    const uint32_t end = srngEnd();
    uint32_t n = 0;
    for (uint32_t pos = 0; pos < end; ++pos)
      if (srngSlotWanted(srngOrderSlot(pos))) ++n;
    return n;
  }
  bool monRxSelWanted() const
  {
    return (rxSelection == HttRxSelMode::Kiwi112 || rxSelection == HttRxSelMode::KiwiMode4) &&
           !(pre & kPreNoMonStatus) && !(pre & kPreNoMonStatusRxSel);
  }
  uint32_t monRxSelTarget() const { return monRxSelWanted() ? httRadios() : 0u; }
};

// One channel visit as the firmware's channel-information event ends it.
struct ChanVisit {
  uint32_t freq = 0, busy = 0, cycles = 0, rxFrames = 0, txFrames = 0, clockMhz = 0;
  int32_t noiseFloor = 0;
};
constexpr unsigned kChanVisitsMax = 32;

// The radio's statistics, as one record of the stats event carries them (the counters this level logs).
struct PdevStats {
  bool seen = false;
  int32_t noiseFloor = 0;
  uint32_t txCycles = 0, rxCycles = 0, busyCycles = 0, cycles = 0, phyErrCount = 0;
  uint32_t statusRcvd = 0, httMsdus = 0, httMpdus = 0, locMsdus = 0, locMpdus = 0, phyErrs = 0, phyErrDrop = 0, mpduErrs = 0;
};

// What one scan round saw (the first without the receive buffers, the second with them).
struct ScanRound {
  bool ran = false, started = false, completed = false;
  uint32_t reason = 0, scanEvents = 0, channels = 0, mgmtFrames = 0, frames = 0, networks = 0;
  ChanVisit visit[kChanVisitsMax];
  uint32_t visits = 0, visitStarts = 0;
  PdevStats stats;
};

struct EventCount {
  uint32_t id = 0, count = 0;
};

constexpr unsigned kScanLogMax = 48;
struct RingSnap {
  uint32_t atMs = 0, refillTail = 0, mac0 = 0, mac1 = 0, errHead = 0, errHead1 = 0, stat0 = 0, stat1 = 0, events = 0,
           scanEvents = 0;
  uint32_t bhiDbg2 = 0, bhiDbg3 = 0;
  int wmiCredits = -1;
};
constexpr unsigned kRingSnapMax = 12;
constexpr uint32_t kRingSnapAt[kRingSnapMax] = {100, 200, 300, 400, 500, 600, 700, 800, 1000, 1500, 3000, 8000};
struct ScanEvLog {
  uint32_t atMs = 0, type = 0, reason = 0, freq = 0;
};
constexpr unsigned kScanDiagMax = 12;
struct ScanDiag {
  uint32_t atMs = 0, visits = 0, bytes = 0, tag = 0, length = 0, first = 0, second = 0;
};
constexpr unsigned kFwlogRingMax = 24, kFwlogWords = 8;
constexpr unsigned kFwlogFullMaxFrames = 48;
constexpr uint32_t kFwlogFullMaxBytes = 65536u;
struct FwlogEntry {
  uint32_t atMs = 0, eventId = 0, step = 0, bytes = 0, tag = 0, length = 0, wordCount = 0;
  uint32_t words[kFwlogWords] = {};
};
struct FwlogFullMeta {
  uint32_t seq = 0, atMs = 0, step = 0, eventId = 0, tag = 0, offset = 0, length = 0;
};

// Only keep the shape of Kiwi's byte-array diagnostic. Its inner data is opaque.
struct StartDiagStats {
  uint32_t count = 0, malformed = 0, otherTag = 0, arrays = 0, prefix = 0, aboveForwardLimit = 0;
  uint32_t firstMs = 0, lastMs = 0, minBytes = 0, maxBytes = 0, afterSync = 0;

  void record(const WmiTlvRef &tlv, bool valid, uint32_t elapsed, bool syncing)
  {
    if (!count++) firstMs = elapsed;
    lastMs = elapsed;
    if (!syncing) ++afterSync;
    if (!valid) { ++malformed; return; }
    if (tlv.tag != kWmiTagArrayByte) { ++otherTag; return; }
    if (!arrays || tlv.length < minBytes) minBytes = tlv.length;
    if (!arrays || tlv.length > maxBytes) maxBytes = tlv.length;
    ++arrays;
    // diag_fw_handler checks these offsets before reading the word at +12 on its initial path.
    if (tlv.length >= 16 && !tlv.value[7] && !tlv.value[10] && !tlv.value[11]) ++prefix;
    if (tlv.length > 1500) ++aboveForwardLimit;
  }
};

// Keep the first events in dispatch order, including events delivered in the same CE poll.
struct StartEventTrace {
  struct Event {
    uint32_t atMs = 0, id = 0, bytes = 0, firstTlv = 0;
  };
  static constexpr unsigned capacity = 8;
  Event events[capacity];
  uint64_t began = 0;
  uint32_t total = 0;
  bool active = false, beforeAuth = false;
  StartDiagStats diag;

  void begin(uint64_t now)
  {
    began = now;
    total = 0;
    diag = StartDiagStats{};
    active = beforeAuth = true;
  }
  void endSync(bool waitForAuth)
  {
    active = false;
    if (!waitForAuth) beforeAuth = false;
  }
  void record(uint32_t id, const uint8_t *payload, uint32_t length, uint64_t now)
  {
    const bool diagnostic = beforeAuth && id == kWmiEvtDiag;
    if ((!active && !diagnostic) || now < began) return;
    const uint32_t index = active ? total++ : capacity;
    if (!diagnostic && index >= capacity) return;
    const uint32_t elapsed = uint32_t(now - began), bytes = length;
    WmiTlvRef tlv;
    const bool valid = wmiNext(payload, length, tlv);
    if (diagnostic) diag.record(tlv, valid, elapsed, active);
    if (index < capacity) events[index] = {elapsed, id, bytes, valid ? tlv.tag : 0u};
  }
};

constexpr unsigned kScanBatchMax = 5;
static_assert(kScanChannelCount24 <= 3 * kScanBatchMax);
struct ScanBatch {
  uint32_t freq[3] = {}, count = 0, id = 0, visits = 0, networks = 0, elapsedMs = 0;
  uint32_t mgmt = 0, malformed = 0, ignored = 0, bad = 0, beacons = 0, probes = 0, otherFreq = 0;
  uint64_t sentAt = 0;
  bool completed = false;
  bool active = false;
};

struct Link {
  // the scan's own timeline (Boot 42): every scan event with its time since the scan went out, and when the last WMI event and
  // the last credit report came
  ScanEvLog scanLog[kScanLogMax];
  ScanBatch batches[kScanBatchMax];
  uint32_t batchCount = 0, batchIndex = 0, batchRequested = 0;
  uint32_t ignoredFc = 0, ignoredBytes = 0, ignoredFreq = 0;
  uint32_t compareRx[4] = {}; // WMI-reported RX frequency: 1, 6, 11, other or unspecified
  uint64_t nextBatchAt = 0;
  ScanDiag diag[kScanDiagMax];
  FwlogEntry fwlog[kFwlogRingMax];
  uint32_t fwlogCount = 0, fwlogBytes = 0, fwlogDiagCount = 0, fwlogDebugCount = 0, fwlogPrinted = 0;
  uint32_t fwlogFullCount = 0, fwlogFullUsed = 0, fwlogFullDropped = 0, fwlogFullPrinted = 0;
  uint64_t fwlogEpochMs = 0;
  StartEventTrace startTrace;
  uint32_t diagCount = 0;
  RingSnap ringSnap[kRingSnapMax];
  uint32_t ringSnaps = 0;
  uint32_t scanLogCount = 0, creditReportsSeen = 0;
  uint64_t scanSentAt = 0, stopSentAt = 0, lastWmiEventAt = 0, lastCreditAt = 0;
  Ce *ce = nullptr;
  Dp *stationDp = nullptr;   // Level 7 only, installed after the last Level 6 turn
  uint32_t stationPolls = 0, stationEntries = 0, stationDiscarded = 0;
  ChipIo io;
  Htc htc;
  LinkOptions options;
  WmiServiceReady caps;
  WmiReady ready;
  WmiScanRequest request;
  ScanList scan;
  int step = kLinkIdle, error = kLinkErrNone, failedStep = 0;
  int endpoint = -1;                               // the endpoint the firmware's message interface got
  uint32_t pending = kLinkSendNothing;
  uint64_t deadline = 0, settle = 0, extSettle = 0, began = 0;
  bool macConfigSeen = false, macConfigSent = false;
  uint32_t concurrentScanConfig = 0, firmwareModeConfig = 0;
  bool scanStarted = false, scanCompleted = false, scanTimedOut = false, stopped = false, deleted = false;
  uint32_t scanReason = 0, scanChannels = 0, scanEventsSeen = 0;
  // the radio's set-up (P22, §10.27). reg: the last regulatory event whose status says the domain is set (the firmware's domain
  // now); regEvent: the last one as it came, a refusal included. regApplied: the accepted events the channel list sent covers.
  RegDomain reg, regEvent;
  uint32_t regEvents = 0, regAccepted = 0, regRefused = 0, regApplied = 0, chanListsSent = 0;
  // The country asked for (piano-wifi-country at step 630, or level 7's linkSetCountry), the firmware's status of a refusal
  char countryAsked[3] = {};
  // Passive 802.11d country alpha2 learned from strongest scanned Country IE (no 11D offload stall).
  char learnedCountry[3] = {};
  uint32_t countryState = kCountryIdle, countryStatus = 0, countryMark = 0;
  int countryResult = kCountryNone;
  uint64_t countryDeadline = 0, countrySentAt = 0, countryDoneAt = 0;
  ChanList chanList;
  uint32_t paramsSent = 0, hwModeStatus = 0, hwModeConfigured = 0, chanListChannels = 0;
  bool hwModeSent = false, hwModeAnswered = false, chanListSent = false, chanListFromEvent = false;
  uint64_t pace = 0, hold = 0, regDeadline = 0;
  uint8_t vdevMac[6] = {};
  const char *vdevMacFrom = "the firmware's ready event";
  // counters for the log
  uint32_t mgmtEvents = 0;   // includes malformed events and events consumed by the owner's hook
  uint32_t commands = 0, events = 0, unexpected = 0, mgmtFrames = 0, controlMessages = 0, creditWaits = 0,
           badMessages = 0, extEvents = 0;
  uint32_t lastEvent = 0;
  // every event this level knows nothing about, so that a log names them instead of a count alone
  uint32_t unknownEvent[8] = {};
  uint32_t unknownEvents = 0;
  int lastCommandStep = 0;        // the step whose command went out last: what a firmware death comes after
  // P23: the data interface's endpoint, the two scan rounds, every event identifier with its count
  int httEndpoint = -1;
  bool httRefused = false, httVersionSent = false, rxHashSent = false, dfsPhyerrSent = false, vdevSent = false,
       dualMacCfgSent = false, httVdev25Sent = false;
  WmiVdevNss vdevNss;
  // srngSent is the next ring index, including skipped status slots. HttRx::announced counts actual sends.
  uint32_t srngSent = 0, rxSelSent = 0, monRxSelSent = 0, httMessages = 0, diagCeFrames = 0;
  uint32_t stockPdevIdx = 0, stockPdevSent = 0, stockPostHttIdx = 0, stockPostHttSent = 0, stockHttIdx = 0, stockHttSent = 0;
  uint32_t round = 0;             // the scan round running (0 the first, 1 the second)
  ScanRound rounds[2];
  uint64_t statsDeadline = 0, httDeadline = 0, ringSettle = 0;
  EventCount eventCount[24];
  uint32_t eventKinds = 0, eventKindsDropped = 0;
  void (*note)(void *ctx, int step, const char *what) = nullptr;
  void *noteCtx = nullptr;
  void (*beforeInit)(void *ctx) = nullptr;
  void *beforeInitCtx = nullptr;
  void (*onInitBuilt)(void *ctx, const uint8_t *msg, uint32_t length) = nullptr;
  void *onInitBuiltCtx = nullptr;
  bool beforeInitDone = false, onInitBuiltDone = false;
  // Level 7's hook: every event of the message interface goes to it first, and one it takes (returns true) goes nowhere else.
  bool (*hook)(void *ctx, uint32_t id, const uint8_t *payload, uint32_t length, uint64_t nowMs) = nullptr;
  void *hookCtx = nullptr;
  uint32_t hooked = 0;
};

inline bool linkLearnPassiveCountry(Link &link)
{
  if (kWmiUse11dOffload || link.options.country[0] || link.learnedCountry[0]) return false;
  return wmiLearnCountryFromScan(link.scan, link.learnedCountry);
}

namespace linkdetail {

// The chain mask the resource configuration and a virtual device take, out of the chain count the firmware reported: a count
// that is not between one and eight is not believed (it would shift a word off its end), and the chip's two chains are what
// the mask falls back to.
inline uint32_t chainMaskOf(uint32_t chains)
{
  if (!chains || chains > 8) return 0x3u;
  return (1u << chains) - 1u;
}

inline WmiVdevNss stationStreams(WmiVdevNss configured, uint32_t rfChains)
{
  // Retain the two-stream mobile default for unavailable chain reports.
  if (rfChains == 1) return {1, 1};
  return {configured.forBand(false), configured.forBand(true)};
}

inline uint32_t wmiControlCredits(uint32_t targetCredits)
{
  return htcAllocatable(targetCredits > 1 ? targetCredits - 1 : targetCredits);
}

inline int fail(Link &link, int error)
{
  link.failedStep = link.step;
  link.error = error;
  link.step = kLinkStopped;
  link.pending = kLinkSendNothing;
  return link.error;
}

inline void enter(Link &link, int step, uint64_t nowMs)
{
  link.step = step;
  link.deadline = nowMs + (step == kLinkScanning ? link.options.scanWaitMs
                           : step == kLinkRegWait ? link.options.regWaitMs + link.options.timeoutMs
                           : step == kLinkCountry ? link.options.countryWaitMs + link.options.timeoutMs
                           : step == kLinkHold    ? link.options.holdMs + link.options.timeoutMs
                                                  : link.options.timeoutMs);
  if (link.note) link.note(link.noteCtx, step, linkStepName(step));
}

// The address the virtual device is created with: the firmware's own when it reports one, then the address its ready event
// carries behind it, and last — only with piano-wifi-l6pre bit 3 — a locally administered one of piano's own. A virtual
// device with an all-zero address is what this firmware's own host never creates (P22, §10.27). The address itself is never
// logged here: only where it came from.
inline void chooseVdevMac(Link &link)
{
  const uint8_t *from = nullptr;
  if (link.options.ownMacSet && wmiMacUsable(link.options.ownMac)) {
    from = link.options.ownMac;
    link.vdevMacFrom = link.options.ownMacFrom;
  } else if (wmiMacUsable(link.ready.mac)) {
    from = link.ready.mac;
    link.vdevMacFrom = "the firmware's ready event";
  } else if (link.ready.extraMacSeen) {
    from = link.ready.extraMac;
    link.vdevMacFrom = "the address behind the ready event";
  } else if (link.options.pre & kPreVdevMac) {
    from = kLocalMac;
    link.vdevMacFrom = "a locally administered address of piano's own (the firmware reported none)";
  } else {
    link.vdevMacFrom = "the firmware's ready event (all zeros: piano-wifi-l6pre bit 3 is off)";
  }
  for (unsigned i = 0; i < 6; ++i) link.vdevMac[i] = from ? from[i] : 0;
}

// Where the ladder goes after the firmware's ready event: the first of the radio's set-up steps the options ask for, and the
// virtual device when they ask for none.
inline void afterReady(Link &link, uint64_t nowMs);
inline void afterPre(Link &link, int from, uint64_t nowMs);

inline uint32_t buildStockPreScanPdevParam(uint32_t idx, uint8_t *at, uint32_t capacity)
{
  WmiWriter w;
  switch (idx) {
  case 0: {
    static constexpr WmiParamPair p[] = {{0x94u, 1u}, {0x8bu, 1u}, {0x96u, 0u}};
    return wmiBuildMultiSetParam(w, at, capacity, 0, kWmiPdevIdSoc, p, 3);
  }
  case 1: {
    static constexpr WmiParamPair p[] = {{0x4du, 0u}, {0x6du, 15u}, {0xd5u, 0u}, {0x90u, 0u},
                                         {0x91u, 0u}, {0x25u, 1u}, {0xe5u, 0u}};
    return wmiBuildMultiSetParam(w, at, capacity, 0, kWmiPdevIdSoc, p, 7);
  }
  case 2: return assocBuildPdevSetParam(w, at, capacity, 0xcau, 1u);
  case 3: return assocBuildPdevSetParam(w, at, capacity, 0xcfu, 0u);
  default: return 0;
  }
}

inline uint32_t buildStockPostHttPdevParam(uint32_t idx, uint8_t *at, uint32_t capacity)
{
  WmiWriter w;
  switch (idx) {
  case 0: {
    static constexpr WmiParamPair p[] = {{0xa4u, 0u}, {0xa5u, 0u}, {0xc1u, 60u}, {0xc2u, 120u}};
    return wmiBuildMultiSetParam(w, at, capacity, 0, kWmiPdevIdSoc, p, 4);
  }
  case 1: return assocBuildPdevSetParam(w, at, capacity, 0x2cu, 1u);
  case 2: return assocBuildPdevSetParam(w, at, capacity, 0x9au, 5u);
  case 3: return assocBuildPdevSetParam(w, at, capacity, 0x9bu, 1u);
  case 4: {
    static constexpr WmiParamPair p[] = {{0x3u, 286u}, {0x4u, 286u}};
    return wmiBuildMultiSetParam(w, at, capacity, 0, kWmiPdevIdSoc, p, 2);
  }
  case 5: {
    static constexpr WmiParamPair p[] = {{0x9cu, 1u}, {0x99u, 0u}};
    return wmiBuildMultiSetParam(w, at, capacity, 0, kWmiPdevIdSoc, p, 2);
  }
  default: return 0;
  }
}

inline void proceedToVdev(Link &link, uint64_t nowMs)
{
  if (!link.options.rxHashAfterVdev && link.options.rxHashMode != WmiRxHashMode::Off && !link.rxHashSent) {
    enter(link, kLinkRxHash, nowMs);
    link.pending = kLinkSendRxHash;
    return;
  }
  chooseVdevMac(link);
  enter(link, kLinkVdev, nowMs);
  link.pending = kLinkSendVdev;
}

inline void advanceAfterVdevChain(Link &link, uint64_t nowMs)
{
  if (link.options.rxHashAfterVdev && link.options.rxHashMode != WmiRxHashMode::Off && !link.rxHashSent) {
    enter(link, kLinkRxHash, nowMs);
    link.pending = kLinkSendRxHash;
    return;
  }
  if ((link.options.pre & kPreStockDualMacCfg) && !link.dualMacCfgSent) {
    enter(link, kLinkDualMacCfg, nowMs);
    link.pending = kLinkSendDualMacCfg;
    return;
  }
  if ((link.options.pre & kPreStockHtt56Msi) && !link.httVdev25Sent && link.options.htt && link.httEndpoint > 0) {
    enter(link, kLinkHttVdev25, nowMs);
    link.pending = kLinkSendHttVdev25;
    return;
  }
  if (link.step != kLinkVdev) enter(link, kLinkVdev, nowMs);
  link.settle = nowMs + link.options.settleMs;
  link.pending = kLinkSendNothing;
}

inline uint32_t buildStockDualMacCfg(const Link &link, uint8_t *at, uint32_t capacity)
{
  WmiWriter w;
  const uint32_t scanCfg = link.macConfigSeen ? link.concurrentScanConfig : 0xf8000000u;
  const uint32_t fwModeCfg = link.macConfigSeen ? (link.firmwareModeConfig & 0xf8000000u) : 0xb8000000u;
  return wmiBuildDualMacConfig(w, at, capacity, kWmiPdevIdSoc, scanCfg, fwModeCfg);
}

// The pipes a service uses are not negotiated: they are the entries level 5 sent the firmware (WifiHw.h kCeServices).
inline bool pipesOf(uint32_t service, uint8_t &ulPipe, uint8_t &dlPipe)
{
  bool haveOut = false, haveIn = false;
  for (const CeServiceConfig &entry : kCeServices) {
    if (entry.service != service) continue;
    if (entry.dir == kCeDirOut) {
      ulPipe = uint8_t(entry.pipe);
      haveOut = true;
    } else if (entry.dir == kCeDirIn) {
      dlPipe = uint8_t(entry.pipe);
      haveIn = true;
    }
  }
  return haveOut && haveIn;
}

// One message out on an endpoint: a claimed buffer, the message built after the transport's header, the credits taken (an
// endpoint under credit flow control), the header written and one descriptor on the endpoint's outbound pipe.
// Returns 1 sent, 0 "not now" (no credits, no buffer of ours free), -1 failed for good.
template <class Build>
inline int send(Link &link, uint8_t endpoint, Build build)
{
  if (endpoint >= kHtcEndpoints || !link.htc.ep[endpoint].used) return fail(link, kLinkErrState), -1;
  const int buffer = ceClaim(*link.ce);
  if (buffer < 0) {
    ++link.creditWaits;
    return 0;                      // every send buffer is in flight: the next turn frees one
  }
  uint8_t *va = link.ce->tx[buffer].va;
  const uint32_t capacity = link.ce->tx[buffer].bytes - kHtcHeaderBytes;
  const uint32_t payload = build(va + kHtcHeaderBytes, capacity);
  if (!payload) {
    ceRelease(*link.ce, uint32_t(buffer));
    return fail(link, kLinkErrBuild), -1;
  }
  if (!htcTakeCredits(link.htc, endpoint, payload + kHtcHeaderBytes)) {
    ceRelease(*link.ce, uint32_t(buffer));
    ++link.creditWaits;
    return 0;                      // the firmware gives credits back in the trailer of what it sends
  }
  const uint32_t total = htcPrepare(link.htc, endpoint, va, payload);
  const int pipe = ceIndexOf(link.htc.ep[endpoint].ulPipe);
  // The descriptor's own identifier is the endpoint, which is what the firmware's host puts there and what comes back in the
  // completion's status entry.
  if (pipe < 0 || !ceSend(*link.ce, link.io, unsigned(pipe), unsigned(buffer), total, endpoint)) {
    ceRelease(*link.ce, uint32_t(buffer));
    return fail(link, kLinkErrSend), -1;
  }
  if (endpoint == 0) ++link.controlMessages;
  else ++link.commands;
  return 1;
}

// WMI_SET_CURRENT_COUNTRY for the country asked; once it is out, the firmware's next regulatory events are what answers it.
inline int sendCountry(Link &link, uint64_t nowMs)
{
  const char *alpha2 = link.countryAsked;
  const int rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
    WmiWriter w;
    return assocBuildSetCountry(w, at, capacity, alpha2);
  });
  if (rc == 1) {
    link.countryState = kCountryWait;
    link.countryMark = link.regEvents;
    link.countrySentAt = nowMs;
    link.countryDeadline = nowMs + link.options.countryWaitMs;
  }
  return rc;
}

// The answer to a country sent: a refusal ends the change (the firmware keeps its domain, Link::reg); an accepted event of the
// country asked confirms it (kCountryList: its channel list goes out next); an accepted event of another country (an earlier
// domain's, arriving late) is not the answer, and the wait goes on until its deadline.
inline void countryCheck(Link &link, uint64_t nowMs)
{
  if (link.countryState != kCountryWait) return;
  if (link.regEvents != link.countryMark) {
    link.countryMark = link.regEvents;
    if (link.regEvent.status != kRegStatusPass) {
      link.countryStatus = link.regEvent.status;
      link.countryResult = kCountryRefused;
      link.countryState = kCountryIdle;
      link.countryDoneAt = nowMs;
      return;
    }
    if (regIsCountry(link.reg, link.countryAsked)) {
      link.countryState = kCountryList;
      return;
    }
  }
  if (nowMs >= link.countryDeadline) {
    link.countryResult = kCountryTimeout;
    link.countryState = kCountryIdle;
    link.countryDoneAt = nowMs;
  }
}

// The channel list of the firmware's domain (Link::reg), or this driver's static one when the firmware has said none; with the
// domain's own list the scans visit every channel it allows (P23b).
inline void chanListFromReg(Link &link)
{
  link.chanListFromEvent = false;
  if (link.reg.seen) chanListBuild(link.chanList, link.reg, link.options.with5GHz);
  if (link.reg.seen && link.chanList.count) link.chanListFromEvent = true;
  else chanListFallback(link.chanList, link.options.with5GHz);
  link.chanListChannels = link.chanList.count;
  // P23b: the scan visits every channel the firmware's own domain allows — its radar channels too, which a passive scan may
  // listen on (the 10:40 boot missed a network the static 22 left out) — instead of the static table. Only a list that came
  // from the regulatory event is used this way: the fallback names channels the domain may not allow.
  if (link.chanListFromEvent && link.chanList.count) {
    link.request.channelCount = 0;
    for (uint32_t i = 0; i < link.chanList.count && i < sizeof link.request.channels / sizeof link.request.channels[0]; ++i)
      link.request.channels[link.request.channelCount++] = link.chanList.entry[i].freq;
  }
}

// Start with the same 1/6/11 request as the short scan, then 2/7/12, 3/8/13, 4/9 and 5/10.
// Intersect each group with the regulatory list. Never send an empty request.
inline bool planScanBatches(Link &link)
{
  const WmiScanRequest &r = link.request;
  if (link.options.compareChannels) {
    if (!link.chanListFromEvent) return false;
    constexpr unsigned order[][3] = {{1, 6, 11}, {1, 11, 6}};
    for (unsigned channel : order[link.options.compareChannels == 4 ? 1 : 0]) {
      for (uint32_t i = 0; i < r.channelCount; ++i) {
        if (r.channels[i] != kScanChannels24[channel - 1]) continue;
        const unsigned index = link.options.compareChannels == 1 ? link.batchCount : 0;
        ScanBatch &b = link.batches[index];
        b.id = kWmiScanId + 2 * index;
        b.freq[b.count++] = r.channels[i];
        link.batchCount = index + 1;
        break;
      }
    }
    link.request.dwellPassiveMs = link.options.compareChannels == 3 ? kWmiScanDwellPassiveMs : 350;
    return link.batchCount != 0;
  }
  if (link.options.singleChannel) {
    const uint32_t ch = link.options.firstChannel;
    if (!link.chanListFromEvent || !ch || ch > kScanChannelCount24) return false;
    const uint32_t freq = kScanChannels24[ch - 1];
    for (uint32_t i = 0; i < r.channelCount; ++i) {
      if (r.channels[i] != freq) continue;
      ScanBatch &b = link.batches[0];
      b.id = kWmiScanId;
      b.count = link.batchCount = 1;
      b.freq[0] = freq;
      link.request.dwellPassiveMs = 350;
      if (link.options.probeFirst && i < link.chanList.count && link.chanList.entry[i].freq == freq &&
          !(link.chanList.entry[i].info & (kWmiChanInfoPassive | kWmiChanInfoDfs))) {
        link.batches[1] = b;
        link.batches[1].id += 2;
        b.active = true;
        link.batchCount = 2;
      }
      return true;
    }
    return false;
  }
  for (unsigned group = 0; group < kScanBatchMax; ++group) {
    ScanBatch &b = link.batches[link.batchCount];
    for (unsigned ch = group; ch < kScanChannelCount24; ch += kScanBatchMax)
      for (uint32_t i = 0; i < r.channelCount; ++i)
        if (r.channels[i] == kScanChannels24[ch]) {
          b.freq[b.count++] = r.channels[i];
          break;
        }
    if (b.count) {
      b.id = kWmiScanId + 2 * link.batchCount;
      ++link.batchCount;
    }
  }
  if (link.batchCount && link.options.firstChannel >= 1 && link.options.firstChannel <= kScanChannelCount24) {
    const uint32_t wanted = kScanChannels24[link.options.firstChannel - 1];
    for (uint32_t i = 0; i < link.batchCount; ++i)
      for (uint32_t j = 0; j < link.batches[i].count; ++j)
        if (link.batches[i].freq[j] == wanted) {
          link.batches[i].freq[j] = link.batches[0].freq[0];
          link.batches[0].freq[0] = wanted;
          return true;
        }
  }
  return link.batchCount != 0;
}

// The one command outstanding, if the turn can send it. Returns true when it went out.
inline bool sendPending(Link &link, uint64_t nowMs)
{
  const WmiScanRequest &request = link.request;   // by reference: the request is a few hundred bytes
  const uint32_t vdevId = link.options.vdevId;
  int rc = 0;
  switch (link.pending) {
  case kLinkSendConnect: {
    const uint32_t credits = wmiControlCredits(link.htc.credits);   // reserve 1 control credit when target gives multiple
    rc = send(link, 0, [&](uint8_t *at, uint32_t capacity) {
      return htcBuildConnect(at, capacity, uint16_t(kSvcWmiControl), credits, true);
    });
    break;
  }
  case kLinkSendSetup:
    rc = send(link, 0, [](uint8_t *at, uint32_t capacity) { return htcBuildSetupComplete(at, capacity); });
    if (rc == 1) enter(link, kLinkCapability, nowMs);
    break;
  case kLinkSendMacConfig:
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      // SET_MAC_CONFIG directly follows SET_HW_MODE in the WCN7850/QCA command and tag tables.
      wmiBegin(w, at, capacity, kWmiCmdPdevSetHwMode + 1);
      auto *cmd = wmiStruct(w, kWmiTagPdevSetHwModeCmd + 1, 3);
      if (cmd) {
        wmiPut(cmd, 0, kWmiPdevIdSoc);
        wmiPut(cmd, 1, link.concurrentScanConfig);
        wmiPut(cmd, 2, link.firmwareModeConfig & 0xe0000000u);
      }
      return wmiEnd(w);
    });
    if (rc != 1) return false;
    link.macConfigSent = true;
    link.pending = kLinkSendNothing;
    afterPre(link, kLinkHwMode, nowMs);
    return true;
  case kLinkSendInit: {
    if (link.beforeInit && !link.beforeInitDone) {
      link.beforeInitDone = true;
      link.beforeInit(link.beforeInitCtx);
    }
    const uint32_t chains = chainMaskOf(link.caps.rfChains);
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      const uint32_t n = wmiBuildInit(w, at, capacity, link.caps, chains, link.options.initW53, link.options.initW54,
                                      link.options.initExt);
      if (n && link.onInitBuilt && !link.onInitBuiltDone) {
        link.onInitBuiltDone = true;
        link.onInitBuilt(link.onInitBuiltCtx, at, n);
      }
      return n;
    });
    if (rc == 1) enter(link, kLinkReadyWait, nowMs);
    break;
  }
  case kLinkSendDfsPhyerr:
    rc = send(link, uint8_t(link.endpoint), [](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return assocBuildDfsPhyerrOffloadEn(w, at, capacity, kWmiPdevIdSoc);
    });
    if (rc == 1) {
      link.dfsPhyerrSent = true;
      link.pending = kLinkSendNothing;
      link.lastCommandStep = link.step;
      afterReady(link, nowMs);
      return true;
    }
    break;
  case kLinkSendStockPdevParam:
    if (link.stockPdevIdx >= 4u) {
      link.pending = kLinkSendNothing;
      return false;
    }
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      return buildStockPreScanPdevParam(link.stockPdevIdx, at, capacity);
    });
    if (rc == 1) {
      ++link.stockPdevIdx;
      ++link.stockPdevSent;
      link.lastCommandStep = link.step;
      if (link.stockPdevIdx < 4u) {
        link.pace = nowMs + link.options.paceMs;
        link.pending = kLinkSendStockPdevParam;
        return true;
      }
      link.pending = kLinkSendNothing;
      afterPre(link, kLinkStockPdevParams, nowMs);
      return true;
    }
    break;
  case kLinkSendStockPostHttParam: {
    const bool needChanList = (link.options.pre & kPreChanList) != 0 && !link.chanListSent;
    if (link.stockPostHttIdx == 3u && needChanList) {
      chanListFromReg(link);
      const ChanList list = link.chanList;
      rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
        WmiWriter w;
        return assocBuildChanList(w, at, capacity, list, false);
      });
      if (rc == 1) {
        link.regApplied = link.regAccepted;
        link.chanListSent = true;
        ++link.chanListsSent;
        link.lastCommandStep = link.step;
        link.pending = kLinkSendStockPostHttParam;
        return true;
      }
      break;
    }
    if (link.stockPostHttIdx >= 6u) {
      link.pending = kLinkSendNothing;
      proceedToVdev(link, nowMs);
      return false;
    }
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      return buildStockPostHttPdevParam(link.stockPostHttIdx, at, capacity);
    });
    if (rc == 1) {
      ++link.stockPostHttIdx;
      ++link.stockPostHttSent;
      link.lastCommandStep = link.step;
      if (link.stockPostHttIdx < 6u || ((link.options.pre & kPreChanList) != 0 && !link.chanListSent)) {
        link.pace = nowMs + link.options.paceMs;
        link.pending = kLinkSendStockPostHttParam;
        return true;
      }
      link.pending = kLinkSendNothing;
      proceedToVdev(link, nowMs);
      return true;
    }
    break;
  }
  case kLinkSendRxHash: {
    const WmiRxHashMode mode = link.options.rxHashMode;
    if (mode == WmiRxHashMode::Off || link.rxHashSent) {
      link.pending = kLinkSendNothing;
      return false;
    }
    const bool lroEnable = mode == WmiRxHashMode::KiwiGro;
    const uint32_t tcpFlags = lroEnable ? kWmiLroKiwiTcpFlags : 0u;
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return assocBuildLroConfig(w, at, capacity, link.options.rxHashPdevId, link.options.rxHashIpv4,
                                 link.options.rxHashIpv6, lroEnable, tcpFlags);
    });
    if (rc == 1) {
      link.rxHashSent = true;
      link.lastCommandStep = link.step;
      if (link.vdevSent) {
        advanceAfterVdevChain(link, nowMs);
      } else {
        chooseVdevMac(link);
        enter(link, kLinkVdev, nowMs);
        link.pending = kLinkSendVdev;
      }
      return true;
    }
    break;
  }
  case kLinkSendVdev: {
    const auto nss = stationStreams(link.options.staNss, link.caps.rfChains);
    const uint8_t *mac = link.vdevMac;
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return wmiBuildVdevCreate(w, at, capacity, vdevId, mac, kWmiPdevIdSoc, nss);
    });
    // A virtual device is answered by no event of its own: the scan follows a settle time later
    // (or stock-ordered post-VDEV 0x1d010 RX hash / 0x401f dual-MAC config / HTT 0x25 fire before settling).
    if (rc == 1) {
      link.vdevSent = true;
      link.vdevNss = nss;
      link.lastCommandStep = link.step;
      advanceAfterVdevChain(link, nowMs);
      return true;
    }
    break;
  }
  case kLinkSendDualMacCfg:
    if (link.dualMacCfgSent) {
      link.pending = kLinkSendNothing;
      return false;
    }
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      return buildStockDualMacCfg(link, at, capacity);
    });
    if (rc == 1) {
      link.dualMacCfgSent = true;
      link.macConfigSent = true;
      link.lastCommandStep = link.step;
      advanceAfterVdevChain(link, nowMs);
      return true;
    }
    break;
  case kLinkSendHttVdev25:
    if (link.httVdev25Sent || !link.options.htt || link.httEndpoint <= 0) {
      link.pending = kLinkSendNothing;
      return false;
    }
    rc = send(link, uint8_t(link.httEndpoint), [&](uint8_t *at, uint32_t capacity) {
      return httBuildVdevMsg25(at, capacity, uint8_t(vdevId));
    });
    if (rc == 1) {
      link.httVdev25Sent = true;
      ++link.stockHttSent;
      ++link.httMessages;
      link.lastCommandStep = link.step;
      advanceAfterVdevChain(link, nowMs);
      return true;
    }
    break;
  case kLinkSendConnectHtt:
    // The data interface: no credit flow control and no receive credits, as this chip's own host connects it.
    rc = send(link, 0, [](uint8_t *at, uint32_t capacity) {
      return htcBuildConnect(at, capacity, uint16_t(kSvcHttData), 0, false);
    });
    break;
  case kLinkSendStats:
    rc = send(link, uint8_t(link.endpoint), [](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      wmiBegin(w, at, capacity, kWmiCmdRequestStats);
      uint8_t *cmd = wmiStruct(w, kWmiTagRequestStatsCmd, 5);
      if (cmd) {
        wmiPut(cmd, 0, kWmiStatsPdev);
        wmiPut(cmd, 1, 0);          // the device: none (the radio's own counters)
        wmiPut(cmd, 4, kWmiPdevIdSoc);
      }
      return wmiEnd(w);
    });
    break;
  case kLinkSendHttVersion:
    if (nowMs > link.deadline) return false;
    rc = send(link, uint8_t(link.httEndpoint), [&](uint8_t *at, uint32_t capacity) {
      return httBuildVersionReq(at, capacity, link.options.requestTclV2);
    });
    if (rc == 1) {
      link.httVersionSent = true;
      link.httDeadline = nowMs + link.options.httVersionWaitMs;
      link.deadline = link.httDeadline;
      ++link.httMessages;
    }
    break;
  case kLinkSendSrng: {
    HttRx *rx = link.options.htt;
    const uint32_t end = link.options.srngEnd();
    while (link.srngSent < end && !link.options.srngSlotWanted(link.options.srngOrderSlot(link.srngSent)))
      ++link.srngSent;
    if (!rx || link.srngSent >= end) {
      link.pending = kLinkSendNothing;
      return false;
    }
    HttRing &ring = rx->ring[link.options.srngOrderSlot(link.srngSent)];
    const bool withThresholds = (link.options.pre & kPreZeroSrngThresh) == 0;
    const bool stock56Msi = (link.options.pre & kPreStockHtt56Msi) != 0;
    rc = send(link, uint8_t(link.httEndpoint), [&](uint8_t *at, uint32_t capacity) {
      return httBuildSrngSetup(at, capacity, ring, withThresholds, stock56Msi, link.options.msiBus,
                               link.options.msiDataBase);
    });
    if (rc != 1) break;   // retry this ring when a CE buffer becomes available
    ring.announced = true;
    ++rx->announced;
    ++link.srngSent;
    ++link.httMessages;
    while (link.srngSent < end && !link.options.srngSlotWanted(link.options.srngOrderSlot(link.srngSent)))
      ++link.srngSent;
    // A skipped final slot and a successful final send both finish the same plan.
    if (link.srngSent < end) {
      link.pending = kLinkSendSrng;
    } else if (link.options.rxSelection != HttRxSelMode::Off) {
      enter(link, kLinkRxSelection, nowMs);
      link.pending = kLinkSendRxSel;
    } else if ((link.options.pre & kPreStockFstFisa) && link.stockHttIdx < 2u) {
      enter(link, kLinkStockHttExtra, nowMs);
      link.pending = kLinkSendStockHttExtra;
    } else {
      link.ringSettle = nowMs + link.options.ringSettleMs;
      link.pending = kLinkSendNothing;
    }
    link.lastCommandStep = link.step;
    return true;
  }
  case kLinkSendRxSel: {
    const uint32_t radios = link.options.httRadios();
    const uint32_t monTarget = link.options.monRxSelTarget();
    if (link.options.rxSelection == HttRxSelMode::Off || !link.options.htt ||
        (link.rxSelSent >= radios && link.monRxSelSent >= monTarget)) {
      if ((link.options.pre & kPreStockFstFisa) && link.stockHttIdx < 2u) {
        enter(link, kLinkStockHttExtra, nowMs);
        link.pending = kLinkSendStockHttExtra;
        return false;
      }
      if (!link.ringSettle) link.ringSettle = nowMs + link.options.ringSettleMs;
      link.pending = kLinkSendNothing;
      return false;
    }
    if (link.rxSelSent < radios) {
      const uint32_t radio = link.rxSelSent;
      const HttRxSelMode mode = link.options.rxSelection;
      rc = send(link, uint8_t(link.httEndpoint), [&](uint8_t *at, uint32_t capacity) {
        return httBuildRxSelectionForMode(at, capacity, radio, mode);
      });
      if (rc == 1) {
        ++link.rxSelSent;
        ++link.httMessages;
      }
    } else {
      const uint32_t radio = link.monRxSelSent;
      rc = send(link, uint8_t(link.httEndpoint), [&](uint8_t *at, uint32_t capacity) {
        return httBuildRxSelectionMonStatusKiwi(at, capacity, radio);
      });
      if (rc == 1) {
        ++link.monRxSelSent;
        ++link.httMessages;
      }
    }
    if (rc == 1) {
      if (link.rxSelSent < radios || link.monRxSelSent < monTarget) {
        link.pending = kLinkSendRxSel;   // the next selection on a later turn
        link.lastCommandStep = link.step;
        return true;
      }
      if ((link.options.pre & kPreStockFstFisa) && link.stockHttIdx < 2u) {
        enter(link, kLinkStockHttExtra, nowMs);
        link.pending = kLinkSendStockHttExtra;
        link.lastCommandStep = link.step;
        return true;
      }
      link.ringSettle = nowMs + link.options.ringSettleMs;
    }
    break;
  }
  case kLinkSendStockHttExtra:
    if (link.stockHttIdx >= 2u || !link.options.htt) {
      if (!link.ringSettle) link.ringSettle = nowMs + link.options.ringSettleMs;
      link.pending = kLinkSendNothing;
      return false;
    }
    rc = send(link, uint8_t(link.httEndpoint), [&](uint8_t *at, uint32_t capacity) {
      return link.stockHttIdx == 0
                 ? httBuildRxFlowFstSetup(at, capacity, kWmiPdevIdSoc, kHttFstCmemOffset, kHttFstBaseAddrHi,
                                          kHttDefaultFstKey)
                 : httBuildRxFisaConfig(at, capacity);
    });
    if (rc == 1) {
      ++link.stockHttIdx;
      ++link.stockHttSent;
      ++link.httMessages;
      link.lastCommandStep = link.step;
      if (link.stockHttIdx < 2u) {
        link.pending = kLinkSendStockHttExtra;
        return true;
      }
      link.ringSettle = nowMs + link.options.ringSettleMs;
    }
    break;
  case kLinkSendHwMode:
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return assocBuildSetHwMode(w, at, capacity, link.options.kiwiDbs ? link.caps.hwMode : kWmiHwModeDbs);
    });
    if (rc == 1) {
      link.hwModeSent = true;
      link.pace = nowMs + link.options.paceMs;
    }
    break;
  case kLinkSendPdevParam: {
    PdevParam plan[kPdevParamCount];
    const uint32_t count = pdevParamPlan(plan, kPdevParamCount, chainMaskOf(link.caps.rfChains));
    if (link.paramsSent >= count) {
      link.pending = kLinkSendNothing;
      return false;
    }
    const PdevParam one = plan[link.paramsSent];
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return assocBuildPdevSetParam(w, at, capacity, one.param, one.value);
    });
    if (rc == 1) {
      ++link.paramsSent;
      link.pace = nowMs + link.options.paceMs;
      if (link.paramsSent < count) {
        link.pending = kLinkSendPdevParam;   // the next one on a later turn
        link.lastCommandStep = link.step;
        return true;
      }
    }
    break;
  }
  case kLinkSendChanList: {
    const ChanList list = link.chanList;
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return assocBuildChanList(w, at, capacity, list, false);
    });
    if (rc == 1) {
      link.chanListSent = true;
      ++link.chanListsSent;
      link.pace = nowMs + link.options.paceMs;
    }
    break;
  }
  case kLinkSendScan:
    if (link.options.batchScan) {
      if (nowMs < link.nextBatchAt) return false;
      if (!link.batchCount && !planScanBatches(link)) {
        fail(link, kLinkErrScan);
        return false;
      }
      const ScanBatch &b = link.batches[link.batchIndex];
      link.request.passive = !b.active;
      link.request.extraIe = b.active ? kProbeIes24 : nullptr;
      link.request.extraIeLength = b.active ? uint32_t(sizeof kProbeIes24) : 0;
      link.request.scanId = b.id;
      link.request.channelCount = b.count;
      for (uint32_t i = 0; i < b.count; ++i) link.request.channels[i] = b.freq[i];
    } else if (link.options.shortScan) {
      // Intersect with the existing list. A zero count would ask some firmware to scan all channels.
      uint32_t count = 0;
      for (uint32_t i = 0; i < request.channelCount; ++i) {
        const uint32_t f = request.channels[i];
        if (f == 2412 || f == 2437 || f == 2462) link.request.channels[count++] = f;
      }
      if (!count) {
        fail(link, kLinkErrScan);
        return false;
      }
      link.request.channelCount = count;
    }
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return wmiBuildStartScan(w, at, capacity, request);
    });
    if (rc == 1) {
      if (link.options.batchScan) {
        link.batches[link.batchIndex].sentAt = nowMs;
        link.batchRequested += request.channelCount;
      }
      // Ring snapshots and diagnostic events use a single timeline across the batches.
      if (!link.batchIndex) link.scanSentAt = nowMs;
      enter(link, kLinkScanning, nowMs);
    }
    break;
  case kLinkSendCountry:
    rc = sendCountry(link, nowMs);
    break;
  case kLinkSendStopScan:
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return wmiBuildStopScan(w, at, capacity, request);
    });
    if (rc == 1) {
      link.stopped = true;
      link.stopSentAt = nowMs;
    }
    break;
  case kLinkSendDeleteVdev:
    rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return wmiBuildVdevDelete(w, at, capacity, vdevId);
    });
    if (rc == 1) link.deleted = true;
    break;
  default:
    return false;
  }
  if (rc == 1) {
    link.pending = kLinkSendNothing;
    link.lastCommandStep = link.step;
  }
  return rc == 1;
}

// The order of the radio's set-up: the hardware mode, the parameters, the regulatory event, the channel list, and then the
// virtual device (or the hold, with piano-wifi-l6pre bit 6). Each piece is skipped when its bit is off.
inline void afterPre(Link &link, int from, uint64_t nowMs)
{
  const uint32_t pre = link.options.pre;
  const bool skipLegacyPdevSetup = wmiSkipLegacyPdevSetup(link.caps);
  link.pace = 0;
  // The country (630) runs between the regulatory wait (622) and the channel list (623): after it the ladder goes on as after
  // the wait, the country left out.
  const bool pastCountry = from == kLinkCountry;
  if (pastCountry) from = kLinkRegWait;
  if (from == kLinkStockPdevParams) from = kLinkPdevParams;
  // ath12k configures DBS first, then applies the firmware's MAC policy (only when neither mobile ext2 nor WMI_INIT hw_mode took over).
  if (!skipLegacyPdevSetup && from == kLinkHwMode && link.macConfigSeen && !link.macConfigSent) {
    link.pending = kLinkSendMacConfig;
    return;
  }
  if (!skipLegacyPdevSetup && from < kLinkPdevParams && (pre & kPrePdevParams)) {
    enter(link, kLinkPdevParams, nowMs);
    link.pending = kLinkSendPdevParam;
    return;
  }
  if (from < kLinkRegWait && (pre & kPreChanList) && (pre & kPreRegWait) && !link.reg.seen) {
    enter(link, kLinkRegWait, nowMs);
    link.regDeadline = nowMs + link.options.regWaitMs;
    return;
  }
  // The country of piano-wifi-country, unless the firmware's domain already is that country's. Whatever its answer, the
  // channel list below is built from the domain the firmware last confirmed.
  if (!pastCountry && from < kLinkChanList && (pre & kPreChanList) && countryValid(link.options.country)) {
    link.countryAsked[0] = link.options.country[0];
    link.countryAsked[1] = link.options.country[1];
    link.countryAsked[2] = 0;
    if (regIsCountry(link.reg, link.countryAsked)) {
      link.countryResult = kCountryAlready;
    } else {
      enter(link, kLinkCountry, nowMs);
      link.countryState = kCountrySend;
      link.pending = kLinkSendCountry;
      return;
    }
  }
  const bool deferChanListToPostHtt = (pre & kPreStockPostHttParams) != 0 && (pre & kPreRxRings) != 0 &&
                                       link.options.htt && link.httEndpoint > 0 && !link.httVersionSent;
  if (from < kLinkChanList && (pre & kPreChanList) && !deferChanListToPostHtt) {
    // The firmware's own domain when its event arrived, and the static list of WifiHw.h when it did not.
    chanListFromReg(link);
    link.regApplied = link.regAccepted;
    enter(link, kLinkChanList, nowMs);
    link.pending = kLinkSendChanList;
    return;
  }
  if ((pre & kPreRxRings) && link.options.htt && link.httEndpoint > 0 && !link.httVersionSent) {
    enter(link, kLinkHttVersion, nowMs);
    link.pending = kLinkSendHttVersion;
    return;
  }
  proceedToVdev(link, nowMs);
}

inline void afterReady(Link &link, uint64_t nowMs)
{
  if ((link.options.pre & kPreDfsPhyerrOffload) && !link.dfsPhyerrSent) {
    enter(link, kLinkDfsPhyerr, nowMs);
    link.pending = kLinkSendDfsPhyerr;
    return;
  }
  if ((link.options.pre & kPreStockPreScan) && link.stockPdevIdx < 4u) {
    enter(link, kLinkStockPdevParams, nowMs);
    link.pending = kLinkSendStockPdevParam;
    return;
  }
  const bool skipLegacyPdevSetup = wmiSkipLegacyPdevSetup(link.caps);
  // P0-b deliberately tests 0x401e alone. Leave the EXT2 gates in afterPre intact.
  if (link.options.kiwiDbs || (!skipLegacyPdevSetup && (link.options.pre & kPreHwMode))) {
    enter(link, kLinkHwMode, nowMs);
    if (link.options.kiwiDbs && (link.ready.status || !wmiHasKiwiDbs(link.caps) || link.options.singleMacHtt ||
                                !(link.options.pre & kPreHwMode) || !(link.options.pre & kPreRxRings) ||
                                !link.options.htt || link.httEndpoint <= 0)) {
      fail(link, kLinkErrHwMode);
      return;
    }
    link.pending = kLinkSendHwMode;
    return;
  }
  afterPre(link, kLinkHwMode, nowMs);
}

// Every event identifier with its count (P23): the first 24 kinds are kept, the rest counted together.
inline void countEvent(Link &link, uint32_t id)
{
  for (uint32_t i = 0; i < link.eventKinds; ++i)
    if (link.eventCount[i].id == id) {
      ++link.eventCount[i].count;
      return;
    }
  if (link.eventKinds < sizeof link.eventCount / sizeof link.eventCount[0]) {
    link.eventCount[link.eventKinds].id = id;
    link.eventCount[link.eventKinds].count = 1;
    ++link.eventKinds;
    return;
  }
  ++link.eventKindsDropped;
}

// The round's own counts, taken when it ends (the scan list and the frame counters run on across both rounds).
inline void closeRound(Link &link)
{
  ScanRound &r = link.rounds[link.round < 2 ? link.round : 1];
  if (!r.ran) return;
  uint32_t framesBefore = 0, mgmtBefore = 0, eventsBefore = 0, channelsBefore = 0, networksBefore = 0;
  if (link.round == 1) {
    framesBefore = link.rounds[0].frames;
    mgmtBefore = link.rounds[0].mgmtFrames;
    eventsBefore = link.rounds[0].scanEvents;
    channelsBefore = link.rounds[0].channels;
    networksBefore = link.rounds[0].networks;
  }
  r.frames = link.scan.frames - framesBefore;
  r.mgmtFrames = link.mgmtFrames - mgmtBefore;
  r.scanEvents = link.scanEventsSeen - eventsBefore;
  r.channels = link.scanChannels - channelsBefore;
  r.networks = link.scan.count - networksBefore;
  r.started = link.scanStarted;
  r.completed = link.scanCompleted;
  r.reason = link.scanReason;
}

// After a scan round: the radio's statistics (bit 8), then — after the first round, with the receive buffers asked for and the
// data interface connected — the data interface's version, the receive rings and the second round; then the teardown.
inline void afterScan(Link &link, uint64_t nowMs)
{
  const uint32_t pre = link.options.pre;
  ScanRound &r = link.rounds[link.round < 2 ? link.round : 1];
  if ((pre & kPreDiag) && !r.stats.seen && link.step != kLinkStats) {
    enter(link, kLinkStats, nowMs);
    link.statsDeadline = nowMs + link.options.statsWaitMs;
    link.pending = kLinkSendStats;
    return;
  }
  closeRound(link);
  (void)linkLearnPassiveCountry(link);
  if (link.round == 0 && (pre & kPreRxRings) && link.options.htt && link.httEndpoint > 0 && !link.httVersionSent) {
    enter(link, kLinkHttVersion, nowMs);
    link.pending = kLinkSendHttVersion;
    return;
  }
  if (link.options.handOff) {
    if (link.options.batchScan) {
      if (!link.batchCount || link.batchIndex + 1 != link.batchCount || link.scanTimedOut) {
        fail(link, kLinkErrScan);
        return;
      }
      for (uint32_t i = 0; i < link.batchCount; ++i)
        if (!link.batches[i].completed) {
          fail(link, kLinkErrScan);
          return;
        }
    }
    enter(link, kLinkHandOff, nowMs);   // level 7 joins on the same device; its teardown is the owner's
    link.pending = kLinkSendNothing;
    return;
  }
  enter(link, kLinkTeardown, nowMs);
  link.stopped = true;   // nothing to stop: the scan ended by itself
  link.pending = kLinkSendDeleteVdev;
}

// The second round: a fresh scan identifier (so that a late event of the first is not taken for one of the second), and
// the flags of a scan that has not run yet.
inline void startRound2(Link &link, uint64_t nowMs)
{
  link.round = 1;
  link.rounds[1].ran = true;
  link.request.scanId = kWmiScanId + 2;
  link.scanStarted = false;
  link.scanCompleted = false;
  link.scanReason = 0;
  enter(link, kLinkScanStart, nowMs);
  link.pending = kLinkSendScan;
}

inline void onControl(Link &link, const HtcRx &rx, uint64_t nowMs)
{
  switch (rx.message) {
  case kHtcMsgReady: {
    if (link.step != kLinkTransport) {
      ++link.unexpected;
      return;
    }
    if (!htcParseReady(link.htc, rx.payload, rx.length)) {
      fail(link, kLinkErrTransport);
      return;
    }
    uint8_t ul = 0, dl = 0;
    if (!pipesOf(kSvcWmiControl, ul, dl)) {
      fail(link, kLinkErrState);
      return;
    }
    // P23: the data interface is connected before the message interface, as this chip's own host does, when the receive
    // buffers are asked for and the owner planned them (and pipe 4 with them).
    if ((link.options.pre & kPreRxRings) && link.options.htt) {
      enter(link, kLinkConnectHtt, nowMs);
      link.pending = kLinkSendConnectHtt;
      return;
    }
    enter(link, kLinkConnect, nowMs);
    link.pending = kLinkSendConnect;
    return;
  }
  case kHtcMsgConnectServiceResp: {
    if (link.step == kLinkConnectHtt) {
      // The data interface's answer. A refusal is not the level's failure: the receive buffers are then left out and the
      // message interface is connected as before.
      HtcConnect answer;
      uint8_t ul = 0, dl = 0;
      if (htcParseConnectResp(link.htc, rx.payload, rx.length, answer) && answer.service == kSvcHttData &&
          pipesOf(answer.service, ul, dl) && htcEndpointOpen(link.htc, answer, ul, dl, false, 0))
        link.httEndpoint = int(answer.endpoint);
      else
        link.httRefused = true;
      enter(link, kLinkConnect, nowMs);
      link.pending = kLinkSendConnect;
      return;
    }
    if (link.step != kLinkConnect) {
      ++link.unexpected;
      return;
    }
    HtcConnect answer;
    if (!htcParseConnectResp(link.htc, rx.payload, rx.length, answer)) {
      fail(link, answer.refused ? kLinkErrRefused : kLinkErrTransport);
      return;
    }
    uint8_t ul = 0, dl = 0;
    if (!pipesOf(answer.service, ul, dl) ||
        !htcEndpointOpen(link.htc, answer, ul, dl, true, wmiControlCredits(link.htc.credits))) {
      fail(link, kLinkErrTransport);
      return;
    }
    link.endpoint = int(answer.endpoint);
    enter(link, kLinkSetup, nowMs);
    link.pending = kLinkSendSetup;
    return;
  }
  default:
    ++link.unexpected;
    return;
  }
}

// The firmware declares EXT in SERVICE_READY, and EXT2 in SERVICE_AVAILABLE.
// An announced event is required through the capability deadline. A short bitmap is inconclusive.
inline bool initCapabilitiesReady(const Link &link, uint64_t nowMs)
{
  const auto &c = link.caps;
  if (!c.seen) return false;
  if (!link.macConfigSeen) {
    if (c.svcReadyExt == WmiSupport::Absent) return true;
    if (c.svcReadyExt == WmiSupport::Present || c.svcReadyExt2 == WmiSupport::Present) return false;
    return nowMs >= link.extSettle;
  }
  if (c.ext2Parsed || c.svcReadyExt2 == WmiSupport::Absent) return true;
  return c.svcReadyExt2 == WmiSupport::Unknown && nowMs >= link.extSettle;
}

// Record bounded WMI diagnostic/debug event payload into Link's ring without retaining CE buffer pointers.
inline void recordFwlog(Link &link, uint32_t id, const uint8_t *payload, uint32_t payloadLength, uint64_t nowMs)
{
  if (!link.options.captureFwlog) return;
  link.fwlogBytes += payloadLength;
  if (id == kWmiEvtDiag) ++link.fwlogDiagCount;
  else if (id == kWmiEvtDebugMessage) ++link.fwlogDebugCount;
  const uint32_t seq = link.fwlogCount++;
  FwlogEntry &e = link.fwlog[seq % kFwlogRingMax];
  e = FwlogEntry{};
  e.atMs = nowMs >= link.fwlogEpochMs ? uint32_t(nowMs - link.fwlogEpochMs) : 0u;
  e.eventId = id;
  e.step = uint32_t(link.step);
  e.bytes = payloadLength;
  const uint8_t *p = payload;
  uint32_t left = payloadLength;
  WmiTlvRef tlv;
  if (wmiNext(p, left, tlv)) {
    e.tag = tlv.tag;
    e.length = tlv.length;
    uint32_t nw = tlv.length / 4u;
    if (nw > kFwlogWords) nw = kFwlogWords;
    e.wordCount = nw;
    for (uint32_t k = 0; k < nw; ++k) e.words[k] = wmiGet(tlv.value, k);
    if (link.options.fwlogFullBuf && link.options.fwlogFullCap &&
        link.options.fwlogFullMeta && link.options.fwlogFullMaxFrames && tlv.length > 0) {
      if (link.fwlogFullCount < link.options.fwlogFullMaxFrames &&
          tlv.length <= link.options.fwlogFullCap - link.fwlogFullUsed) {
        const uint32_t off = link.fwlogFullUsed;
        for (uint32_t b = 0; b < tlv.length; ++b) link.options.fwlogFullBuf[off + b] = tlv.value[b];
        link.options.fwlogFullMeta[link.fwlogFullCount++] = FwlogFullMeta{seq, e.atMs, e.step, id, tlv.tag, off, tlv.length};
        link.fwlogFullUsed = off + tlv.length;
      } else {
        ++link.fwlogFullDropped;
      }
    }
  }
}

inline void onEvent(Link &link, const uint8_t *message, uint32_t length, uint64_t nowMs)
{
  const uint32_t id = wmiEventId(message, length);
  const uint8_t *payload = message + kWmiCmdHeaderBytes;
  const uint32_t payloadLength = length - kWmiCmdHeaderBytes;
  ++link.events;
  if (id == kWmiEvtMgmtRx) ++link.mgmtEvents;
  link.startTrace.record(id, payload, payloadLength, nowMs);
  link.lastEvent = id;
  countEvent(link, id);
  if (link.hook && link.hook(link.hookCtx, id, payload, payloadLength, nowMs)) {
    ++link.hooked;
    return;
  }
  switch (id) {
  case kWmiEvtServiceReady:
    if (link.step != kLinkCapability || link.caps.seen) {
      ++link.unexpected;
      return;
    }
    if (!wmiParseServiceReady(link.caps, payload, payloadLength)) {
      fail(link, kLinkErrMessage);
      return;
    }
    if (link.caps.memRequests) {   // this chip's firmware asks for none; one that does is not answered at this level
      fail(link, kLinkErrMemory);
      return;
    }
    link.extSettle = nowMs + link.options.extWaitMs;
    return;
  case kWmiEvtReady:
    if (link.step != kLinkReadyWait) {
      ++link.unexpected;
      return;
    }
    if (!wmiParseReady(link.ready, payload, payloadLength)) {
      fail(link, kLinkErrMessage);
      return;
    }
    afterReady(link, nowMs);
    return;
  case kWmiEvtScan: {
    WmiScanEvent ev;
    if (!wmiParseScanEvent(ev, payload, payloadLength)) {
      ++link.unexpected;
      return;
    }
    if (ev.scanId != link.request.scanId || (link.options.batchScan &&
        (link.step != kLinkScanning || ev.vdevId != link.request.vdevId))) {
      ++link.unexpected;
      return;
    }
    if (link.scanLogCount < kScanLogMax)
      link.scanLog[link.scanLogCount++] = ScanEvLog{uint32_t(nowMs - link.scanSentAt), ev.type, ev.reason, ev.freq};
    ++link.scanEventsSeen;
    if (ev.type & kWmiScanEvStarted) link.scanStarted = true;
    if (ev.type & (kWmiScanEvForeignChannel | kWmiScanEvBssChannel)) {
      ++link.scanChannels;
      if (link.options.batchScan) ++link.batches[link.batchIndex].visits;
    }
    if (ev.type & kWmiScanEvStartFailed) {
      link.scanReason = ev.reason;
      fail(link, kLinkErrScan);
      return;
    }
    if (ev.type & (kWmiScanEvCompleted | kWmiScanEvDequeued)) {
      link.scanCompleted = true;
      link.scanReason = ev.reason;
      if (link.options.batchScan) {
        ScanBatch &b = link.batches[link.batchIndex];
        b.elapsedMs = uint32_t(nowMs - b.sentAt);
        b.networks = link.scan.count;
        if (!(ev.type & kWmiScanEvCompleted) || ev.reason != kWmiScanReasonCompleted) {
          fail(link, kLinkErrScan);
          return;
        }
        b.completed = true;
        if (link.batchIndex + 1 < link.batchCount) {
          ++link.batchIndex;
          link.scanStarted = link.scanCompleted = false;
          link.nextBatchAt = nowMs + (b.active || link.options.compareChannels ? 500 : 100);
          enter(link, kLinkScanStart, nowMs);
          link.pending = kLinkSendScan;
          return;
        }
      }
      if (link.step != kLinkTeardown) afterScan(link, nowMs);   // the teardown may already be running (it asked it to stop)
    }
    return;
  }
  case kWmiEvtChanInfo: {
    // The channel visit's counters (P23): one event at its start and one at its end; the end's are kept for the round.
    uint32_t size = 0;
    const uint8_t *ev = wmiFind(payload, payloadLength, kWmiTagChanInfoEvent, &size);
    if (!ev || size < 13 * 4) return;
    ScanRound &r = link.rounds[link.round < 2 ? link.round : 1];
    if (wmiGet(ev, 2) == 0) {
      ++r.visitStarts;
      return;
    }
    if (r.visits == kChanVisitsMax) return;
    ChanVisit &v = r.visit[r.visits++];
    v.freq = wmiGet(ev, 1);
    v.noiseFloor = int32_t(wmiGet(ev, 3));
    v.busy = wmiGet(ev, 4);
    v.cycles = wmiGet(ev, 5);
    v.rxFrames = wmiGet(ev, 8);
    v.txFrames = wmiGet(ev, 11);
    v.clockMhz = wmiGet(ev, 12);
    return;
  }
  case kWmiEvtUpdateStats: {
    // The radio's statistics (P23): the fixed structure says how many records of each kind the byte array carries; the
    // radio's come after the device and beacon records, as the chip's own host reads them.
    uint32_t size = 0;
    const uint8_t *fixed = wmiFind(payload, payloadLength, kWmiTagStatsEvent, &size);
    uint32_t dataSize = 0;
    const uint8_t *data = wmiFind(payload, payloadLength, kWmiTagArrayByte, &dataSize);
    if (!fixed || size < 9 * 4 || !data) return;
    const uint32_t pdevs = wmiGet(fixed, 1), vdevs = wmiGet(fixed, 2), bcns = wmiGet(fixed, 8);
    if (!pdevs || vdevs || bcns) return;   // only the radio's record was asked for
    if (dataSize < kWmiPdevStatsWords * 4) return;
    PdevStats &st = link.rounds[link.round < 2 ? link.round : 1].stats;
    st.seen = true;
    st.noiseFloor = int32_t(wmiGet(data, 0));
    st.txCycles = wmiGet(data, 1);
    st.rxCycles = wmiGet(data, 2);
    st.busyCycles = wmiGet(data, 3);
    st.cycles = wmiGet(data, 4);
    st.phyErrCount = wmiGet(data, 5);
    const uint8_t *rxs = data + kWmiPdevStatsRxAt * 4;
    st.statusRcvd = wmiGet(rxs, 1);
    st.httMsdus = wmiGet(rxs, 6);
    st.httMpdus = wmiGet(rxs, 7);
    st.locMsdus = wmiGet(rxs, 8);
    st.locMpdus = wmiGet(rxs, 9);
    st.phyErrs = wmiGet(rxs, 11);
    st.phyErrDrop = wmiGet(rxs, 12);
    st.mpduErrs = wmiGet(rxs, 13);
    return;
  }
  case kWmiEvtMgmtRx: {
    // WMI management events carry no scan ID. Count only inside a live request and flag mismatched frequencies.
    ScanBatch *batch = link.step == kLinkScanning && link.batchIndex < link.batchCount ? &link.batches[link.batchIndex] : nullptr;
    if (batch) ++batch->mgmt;
    WmiMgmtRx rx;
    if (!wmiParseMgmtRx(rx, payload, payloadLength)) {
      if (batch) ++batch->malformed;
      ++link.unexpected;
      return;
    }
    ++link.mgmtFrames;
    if (link.options.compareChannels)
      ++link.compareRx[rx.freq == 2412 ? 0 : rx.freq == 2437 ? 1 : rx.freq == 2462 ? 2 : 3];
    const uint32_t ignored = link.scan.ignored;
    const uint32_t beacons = link.scan.beacons, probes = link.scan.probes, bad = link.scan.badFrames;
    (void)scanAdd(link.scan, rx);
    if (batch) {
      batch->ignored += link.scan.ignored - ignored;
      batch->bad += link.scan.badFrames - bad;
      batch->beacons += link.scan.beacons - beacons;
      batch->probes += link.scan.probes - probes;
      if (batch->count == 1 && rx.freq && rx.freq != batch->freq[0]) ++batch->otherFreq;
    }
    if (link.scan.ignored != ignored) {
      link.ignoredFc = rx.frame[0];
      link.ignoredBytes = rx.bytes;
      link.ignoredFreq = rx.freq;
    }
    return;
  }
  case kWmiEvtServiceReadyExt: {
    if (link.step != kLinkCapability || !link.caps.seen || link.macConfigSeen ||
        link.caps.svcReadyExt == WmiSupport::Absent) {
      ++link.unexpected;
      return;
    }
    uint32_t size = 0;
    const auto *ext = wmiFind(payload, payloadLength, kWmiTagServiceReadyExtEvent, &size);
    if (!ext || size < 8 || (size & 3u)) { fail(link, kLinkErrMessage); return; }
    link.caps.extParseErr = wmiParseServiceReadyExt(link.caps, payload, payloadLength);
    // Missing HE support can still yield usable topology. An advertised EXT needs complete mode and regulatory rows.
    if (link.caps.svcReadyExt == WmiSupport::Present && !link.caps.bandToMacCount) {
      fail(link, kLinkErrMessage);
      return;
    }
    link.concurrentScanConfig = wmiGet(ext, 0);
    link.firmwareModeConfig = wmiGet(ext, 1);
    link.macConfigSeen = true;
    ++link.extEvents;
    return;
  }
  case kWmiEvtServiceReadyExt2:
    if (link.step != kLinkCapability || !link.macConfigSeen || link.caps.ext2Parsed ||
        link.caps.svcReadyExt2 == WmiSupport::Absent) {
      ++link.unexpected;
      return;
    }
    if (!wmiParseServiceReadyExt2(link.caps, payload, payloadLength)) {
      ++link.badMessages;
      return;
    }
    ++link.extEvents;
    return;
  case kWmiEvtRegChanListCc:
  case kWmiEvtRegChanListCcExt:
    // The firmware sends its regulatory domain by itself after the initialisation: it is what the channel list is built from
    // (P22, §10.27). A later one replaces it when its status says the domain is set (a country change, ours or the firmware's);
    // one that refuses a change describes no domain the firmware is in, and only answers that change (countryCheck).
    if (!regParse(link.regEvent, payload, payloadLength, id == uint32_t(kWmiEvtRegChanListCcExt))) {
      ++link.badMessages;
      return;
    }
    ++link.regEvents;
    if (link.regEvent.status == kRegStatusPass) {
      link.reg = link.regEvent;
      ++link.regAccepted;
    } else {
      ++link.regRefused;
    }
    return;
  case kWmiEvtPdevSetHwModeResp: {
    if (link.options.kiwiDbs) {
      if (link.step != kLinkHwMode || !link.hwModeSent || link.hwModeAnswered) {
        ++link.unexpected;
        return;
      }
      if (nowMs > link.deadline) {
        fail(link, kLinkErrTimeout);
        return;
      }
      if (!wmiKiwiDbsResponse(payload, payloadLength, link.hwModeStatus, link.hwModeConfigured)) {
        ++link.badMessages;
        fail(link, kLinkErrMessage);
        return;
      }
      link.hwModeAnswered = true;
      if (link.hwModeStatus || link.hwModeConfigured != link.caps.hwMode) fail(link, kLinkErrHwMode);
      return;
    }
    link.hwModeAnswered = true;
    uint32_t size = 0;
    const uint8_t *ev = wmiFind(payload, payloadLength, kWmiTagPdevSetHwModeResp, &size);
    if (ev && size >= 8) link.hwModeStatus = wmiGet(ev, 1);
    return;
  }
  case kWmiEvtServiceAvailable:
    if (link.step != kLinkCapability || link.caps.svcAvailSeen) {
      // Capabilities are frozen for INIT. Do not issue a diagnostic switch on ambiguous ownership.
      if (link.options.kiwiDbs && !link.hwModeSent &&
          (link.step == kLinkCapability || link.step == kLinkInit || link.step == kLinkReadyWait || link.step == kLinkHwMode))
        fail(link, kLinkErrHwMode);
      ++link.unexpected;
      return;
    }
    (void)wmiParseServiceAvailable(link.caps, payload, payloadLength);
    return;
  case kWmiEvtDiag:
    recordFwlog(link, id, payload, payloadLength, nowMs);
    if (link.scanSentAt && link.step == kLinkScanning && (!link.options.handOff || link.options.batchScan)) {
      // Keep only the diagnostic header, never a pointer into a recycled CE buffer. Print after the scan.
      ScanDiag &d = link.diag[link.diagCount++ % kScanDiagMax];
      d = ScanDiag{};
      d.atMs = uint32_t(nowMs - link.scanSentAt);
      d.visits = link.scanChannels;
      d.bytes = payloadLength;
      const uint8_t *p = payload;
      uint32_t left = payloadLength;
      WmiTlvRef tlv;
      if (wmiNext(p, left, tlv)) {
        d.tag = tlv.tag;
        d.length = tlv.length;
        if (tlv.length >= 4) d.first = wmiGet(tlv.value, 0);
        if (tlv.length >= 8) d.second = wmiGet(tlv.value, 1);
      }
    }
    return;
  case kWmiEvtDebugMessage:
    recordFwlog(link, id, payload, payloadLength, nowMs);
    return;                     // read and counted, acted on by no step of this level
  case kWmiEvtVdevDeleteResp:
    return;                     // read and counted, acted on by no step of this level
  default:
    ++link.unexpected;
    // The identifier of an event this level knows nothing about: a count alone said nothing about the three the first level 6
    // boot saw (§10.27), so the first eight are kept for the log.
    if (link.unknownEvents < sizeof link.unknownEvent / sizeof link.unknownEvent[0])
      link.unknownEvent[link.unknownEvents] = id;
    ++link.unknownEvents;
    return;
  }
}

}  // namespace linkdetail

// The ladder begins: the copy engine's rings must already run (the owner planned and programmed them, and posted the receive
// buffers), and the firmware speaks first, so this only sets the step and its deadline.
// A link made fresh, all but the scan list's storage, which is the owner's (WifiWmi.h ScanList).
inline void linkReset(Link &link)
{
  ScanEntry *const entries = link.scan.entries;
  const uint32_t capacity = link.scan.capacity;
  renew(link);
  link.scan.entries = entries;
  link.scan.capacity = capacity;
}

inline void linkBegin(Link &link, Ce &ce, const ChipIo &io, const LinkOptions &options, uint64_t nowMs)
{
  const auto note = link.note;
  void *const ctx = link.noteCtx;
  const auto hook = link.hook;
  void *const hookCtx = link.hookCtx;
  const auto beforeInit = link.beforeInit;
  void *const beforeInitCtx = link.beforeInitCtx;
  const auto onInitBuilt = link.onInitBuilt;
  void *const onInitBuiltCtx = link.onInitBuiltCtx;
  linkReset(link);
  link.ce = &ce;
  link.io = io;
  link.options = options;
  link.note = note;
  link.noteCtx = ctx;
  link.hook = hook;
  link.hookCtx = hookCtx;
  link.beforeInit = beforeInit;
  link.beforeInitCtx = beforeInitCtx;
  link.onInitBuilt = onInitBuilt;
  link.onInitBuiltCtx = onInitBuiltCtx;
  link.began = nowMs;
  link.fwlogEpochMs = nowMs;
  htcBegin(link.htc);
  link.request.scanId = kWmiScanId;
  link.request.requestorId = kWmiScanRequestorId;
  link.request.vdevId = options.vdevId;
  link.request.passive = options.passive;
  wmiScanChannels(link.request, options.with5GHz);
  linkdetail::enter(link, kLinkTransport, nowMs);
}

// One message out of a receive buffer, through the transport and into the step machine. The transport's part runs whatever step
// the machine is in, because the credits a message carries back are what lets the teardown's own commands go out.
inline void linkReceive(Link &link, const uint8_t *data, uint32_t length, uint64_t nowMs)
{
  using namespace linkdetail;
  const HtcRx rx = htcReceive(link.htc, data, length);
  if (link.htc.creditReports != link.creditReportsSeen) {
    link.creditReportsSeen = link.htc.creditReports;
    link.lastCreditAt = nowMs;
  }
  if (link.step == kLinkDone || link.step == kLinkStopped) return;
  switch (rx.kind) {
  case kHtcControl:
    onControl(link, rx, nowMs);
    return;
  case kHtcPayload:
    if (link.httEndpoint > 0 && int(rx.endpoint) == link.httEndpoint) {
      if (link.options.htt && rx.length >= 4 && rx.payload[0] == kHttT2hVersionConf &&
          (link.step != kLinkHttVersion || !link.httVersionSent || link.options.htt->versionSeen || nowMs > link.httDeadline)) {
        ++link.unexpected;
        return;
      }
      if (link.options.htt) httReceive(*link.options.htt, rx.payload, rx.length);
      return;
    }
    if (int(rx.endpoint) != link.endpoint || rx.length < kWmiCmdHeaderBytes) {
      ++link.unexpected;
      return;
    }
    link.lastWmiEventAt = nowMs;
    onEvent(link, rx.payload, rx.length, nowMs);
    return;
  case kHtcBad:
    // A message the transport cannot read is dropped and counted, never acted on and never fatal: this firmware's own host
    // does the same, and a link that only ever sends rubbish runs into the step's deadline anyway.
    ++link.badMessages;
    return;
  default:
    return;
  }
}

// The scan owner polls until handoff. Level 8 owns its own delivery and TX loop.
inline void linkAttachStationDp(Link &link, unsigned level, Dp *dp)
{
  link.stationDp = level == 7 && link.step == kLinkHandOff && dp && dp->planned && dp->programmed &&
                   dp->rx && dp->rx == link.options.htt && dp->rx->ring[kHttRefill].announced ? dp : nullptr;
}

// The transport's own turn: the copy engine's events (each message through the transport and into the step machine or the
// hook), the buffers given back, the receive rings kept from running dry.
inline void linkPump(Link &link, uint64_t nowMs)
{
  if (!link.ce) return;
  cePoll(*link.ce, link.io, [&](uint32_t kind, uint32_t pipe, uint8_t *va, uint32_t length, uint32_t) {
    if (kind != kCeReceived) return;
    if (pipe == kCeHostPipes[kCePipeDiagIn].pipe) ++link.diagCeFrames;
    else linkReceive(link, va, length, nowMs);
  });
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) cePostRx(*link.ce, link.io, i);
  // The receive rings the hardware consumes, kept from running dry (P23), every turn once they are announced.
  if (link.options.htt && link.options.htt->announced) httTurn(*link.options.htt);
  if (link.stationDp && link.step == kLinkHandOff) {
    ++link.stationPolls;
    link.stationEntries += dpPoll(*link.stationDp, link.io, [&](uint32_t, const uint8_t *, uint32_t) {
      ++link.stationDiscarded;
    });
  }
}

// A message of the owner's (level 7's commands, already built with their WMI header) on the message interface's endpoint.
// Returns 1 sent, 0 "not now" (no credits or no transport buffer: the next turn tries again), -1 failed for good.
inline int linkSendWmi(Link &link, const uint8_t *message, uint32_t length)
{
  if (link.endpoint <= 0 || !message || !length) return -1;
  const int rc = linkdetail::send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) -> uint32_t {
    if (length > capacity) return 0;
    for (uint32_t i = 0; i < length; ++i) at[i] = message[i];
    return length;
  });
  return rc;
}

// A message of the owner's on the data interface's endpoint (level 8's receive ring selection): the same contract.
inline int linkSendHtt(Link &link, const uint8_t *message, uint32_t length)
{
  if (link.httEndpoint <= 0 || !message || !length) return -1;
  const int rc = linkdetail::send(link, uint8_t(link.httEndpoint), [&](uint8_t *at, uint32_t capacity) -> uint32_t {
    if (length > capacity) return 0;
    for (uint32_t i = 0; i < length; ++i) at[i] = message[i];
    return length;
  });
  if (rc == 1) ++link.httMessages;
  return rc;
}

// Level 7's share of the ladder, each hand-off turn: a country asked (linkSetCountry) goes out and its answer is read;
// and whenever the firmware has set a domain whose channel list it does not have yet — the country asked, or one it changed
// to by itself, or an answer that came after its wait — that list goes out, and the scans' channels follow it. A change is
// confirmed (kCountrySet) only once its list is out.
inline void handOffTurn(Link &link, uint64_t nowMs)
{
  using namespace linkdetail;
  if (link.countryState == kCountrySend && sendCountry(link, nowMs) < 0) return;   // a refused send stopped the link
  countryCheck(link, nowMs);
  const bool lists = (link.options.pre & kPreChanList) != 0;
  if (lists && link.regAccepted != link.regApplied) {
    const uint32_t accepted = link.regAccepted;
    chanListFromReg(link);
    const ChanList *list = &link.chanList;
    const int rc = send(link, uint8_t(link.endpoint), [&](uint8_t *at, uint32_t capacity) {
      WmiWriter w;
      return assocBuildChanList(w, at, capacity, *list, false);
    });
    if (rc < 0) return;
    if (rc == 1) {
      link.regApplied = accepted;
      link.chanListSent = true;
      ++link.chanListsSent;
    }
  }
  if (link.countryState == kCountryList && (!lists || link.regApplied == link.regAccepted)) {
    link.countryResult = kCountrySet;
    link.countryState = kCountryIdle;
    link.countryDoneAt = nowMs;
  }
}

// A country change at level 7: taken only on the hand-off and when no other change runs. Returns false when not taken;
// a country that already is the firmware's domain is done at once (kCountryAlready). The result is Link::countryResult.
inline bool linkSetCountry(Link &link, const char *alpha2, uint64_t nowMs)
{
  if (link.step != kLinkHandOff || !countryValid(alpha2) || link.countryState != kCountryIdle) return false;
  link.countryAsked[0] = alpha2[0];
  link.countryAsked[1] = alpha2[1];
  link.countryAsked[2] = 0;
  link.countryResult = kCountryNone;
  link.countryStatus = 0;
  link.countrySentAt = link.countryDoneAt = 0;
  if (regIsCountry(link.reg, alpha2)) {
    link.countryResult = kCountryAlready;
    link.countryDoneAt = nowMs;
    return true;
  }
  link.countryState = kCountrySend;   // the next hand-off turn sends it
  return true;
}

// One turn of the ladder: the copy engine's events, the buffers given back, the one command outstanding if it can go out, the
// steps that move by themselves (the scan after its settle time, the teardown), then the step's deadline. Returns the step.
inline int linkRun(Link &link, uint64_t nowMs)
{
  using namespace linkdetail;
  if (!link.ce || link.step == kLinkDone || link.step == kLinkStopped) return link.step;
  linkPump(link, nowMs);
  if (link.scanSentAt && link.ringSnaps < kRingSnapMax && nowMs - link.scanSentAt >= kRingSnapAt[link.ringSnaps]) {
    RingSnap &s = link.ringSnap[link.ringSnaps++];
    s.atMs = uint32_t(nowMs - link.scanSentAt);
    if (link.options.htt) {
      const HttRx &h = *link.options.htt;
      s.refillTail = httRingSlot(h.ring[kHttRefill], false);
      s.mac0 = httRingSlot(h.ring[kHttMacBuf0], true);
      s.mac1 = httRingSlot(h.ring[kHttMacBuf1], true);
      s.errHead = httRingSlot(h.ring[kHttErrDst0], true);
      s.errHead1 = httRingSlot(h.ring[kHttErrDst1], true);
      s.stat0 = httRingSlot(h.ring[kHttStatus0], false);
      s.stat1 = httRingSlot(h.ring[kHttStatus1], false);
    }
    s.events = link.events;
    s.scanEvents = link.scanEventsSeen;
    if (link.endpoint > 0) s.wmiCredits = int(link.htc.ep[link.endpoint].credits);
  }
  if (link.step == kLinkHandOff) {   // level 7's: the transport, and a country change or a new domain's channel list
    handOffTurn(link, nowMs);
    return link.step;
  }
  if (link.step == kLinkDone || link.step == kLinkStopped) return link.step;
  if (link.step == kLinkHwMode && link.options.kiwiDbs && nowMs > link.deadline && !link.hwModeAnswered) {
    fail(link, kLinkErrTimeout);
    return link.step;
  }
  if (link.pending != kLinkSendNothing) {
    sendPending(link, nowMs);
    if (link.step == kLinkStopped) return link.step;
  }
  // P23: the radio's statistics arrived, or their wait ran out.
  if (link.step == kLinkStats && link.pending == kLinkSendNothing &&
      (link.rounds[link.round < 2 ? link.round : 1].stats.seen || nowMs >= link.statsDeadline)) {
    const bool answered = link.rounds[link.round < 2 ? link.round : 1].stats.seen;
    if (!answered) link.options.pre &= ~kPreDiag;   // no answer: not asked again this level
    afterScan(link, nowMs);
    sendPending(link, nowMs);
    return link.step;
  }
  // P23: the data interface's version answered (or not), then the rings announced one per turn, then the second round.
  if (link.step == kLinkHttVersion && link.httVersionSent && link.pending == kLinkSendNothing &&
      (link.options.htt->versionSeen || nowMs >= link.httDeadline)) {
    enter(link, kLinkRxRings, nowMs);
    link.pending = kLinkSendSrng;
    sendPending(link, nowMs);
    return link.step;
  }
  const bool rxRingsReady =
      (link.step == kLinkRxRings && link.srngSent == link.options.srngEnd() && link.options.rxSelection == HttRxSelMode::Off &&
       (!(link.options.pre & kPreStockFstFisa) || link.stockHttIdx >= 2u)) ||
      (link.step == kLinkRxSelection && link.rxSelSent == link.options.httRadios() &&
       link.monRxSelSent == link.options.monRxSelTarget() &&
       (!(link.options.pre & kPreStockFstFisa) || link.stockHttIdx >= 2u)) ||
      (link.step == kLinkStockHttExtra && link.stockHttIdx >= 2u);
  if (rxRingsReady && link.pending == kLinkSendNothing && link.ringSettle && nowMs >= link.ringSettle) {
    link.ringSettle = 0;
    if (!link.vdevSent) {
      if ((link.options.pre & kPreStockPostHttParams) &&
          (link.stockPostHttIdx < 6u || ((link.options.pre & kPreChanList) && !link.chanListSent))) {
        enter(link, kLinkStockPostHttParams, nowMs);
        link.pending = kLinkSendStockPostHttParam;
        sendPending(link, nowMs);
        return link.step;
      }
      proceedToVdev(link, nowMs);
      sendPending(link, nowMs);
      return link.step;
    }
    if (link.options.noScan && link.options.handOff) {   // no second round either: the hand-off
      enter(link, kLinkHandOff, nowMs);
      link.pending = kLinkSendNothing;
      return link.step;
    }
    startRound2(link, nowMs);
    sendPending(link, nowMs);
    return link.step;
  }
  if (link.step == kLinkCapability && link.pending == kLinkSendNothing && nowMs <= link.deadline &&
      initCapabilitiesReady(link, nowMs)) {
    link.extSettle = 0;
    enter(link, kLinkInit, nowMs);
    link.pending = kLinkSendInit;
    sendPending(link, nowMs);
    return link.step;
  }
  // The radio's set-up: each piece moves on once its command is out and the pace time has passed (with piano-wifi-l6pre bit
  // 5; without it the next turn goes straight on, as before).
  if (link.pending == kLinkSendNothing &&
      (link.step == kLinkHwMode || link.step == kLinkPdevParams || link.step == kLinkChanList)) {
    const bool paced = !(link.options.pre & kPrePace) || !link.pace || nowMs >= link.pace;
    const bool waitingForDbs = link.step == kLinkHwMode && link.options.kiwiDbs && !link.hwModeAnswered;
    if (paced && !waitingForDbs) {
      afterPre(link, link.step, nowMs);
      sendPending(link, nowMs);
      return link.step;
    }
  }
  // The regulatory event, or the wait for it running out.
  if (link.step == kLinkRegWait && link.pending == kLinkSendNothing && (link.reg.seen || nowMs >= link.regDeadline)) {
    afterPre(link, kLinkRegWait, nowMs);
    sendPending(link, nowMs);
    return link.step;
  }
  // The firmware's answer to the country, or its wait running out; the channel list follows either way.
  if (link.step == kLinkCountry && link.pending == kLinkSendNothing) {
    countryCheck(link, nowMs);
    if (link.countryState == kCountryList) link.countryResult = kCountrySet;   // the list is the next step
    if (link.countryResult != kCountryNone) {
      link.countryState = kCountryIdle;
      if (!link.countryDoneAt) link.countryDoneAt = nowMs;
      afterPre(link, kLinkCountry, nowMs);
      sendPending(link, nowMs);
    }
    return link.step;
  }
  // The scan follows the virtual device once the settle time has passed — or, with piano-wifi-l6pre bit 6, the level holds
  // there instead, so that a firmware death after the virtual device cannot be blamed on the scan.
  if (link.step == kLinkVdev && link.pending == kLinkSendNothing && link.settle && nowMs >= link.settle) {
    link.settle = 0;
    if (link.options.noScan && link.options.handOff) {
      // no first round: the data interface's version and the rings (as after it), or the hand-off at once
      if ((link.options.pre & kPreRxRings) && link.options.htt && link.httEndpoint > 0 && !link.httVersionSent) {
        enter(link, kLinkHttVersion, nowMs);
        link.pending = kLinkSendHttVersion;
      } else {
        enter(link, kLinkHandOff, nowMs);
        link.pending = kLinkSendNothing;
      }
      sendPending(link, nowMs);
      return link.step;
    }
    if (link.options.pre & kPreNoScan) {
      enter(link, kLinkHold, nowMs);
      link.hold = nowMs + link.options.holdMs;
      return link.step;
    }
    enter(link, kLinkScanStart, nowMs);
    link.rounds[0].ran = true;
    link.pending = kLinkSendScan;
    sendPending(link, nowMs);
    return link.step;
  }
  // The hold's end: the teardown, as a completed scan reaches it.
  if (link.step == kLinkHold && nowMs >= link.hold) {
    enter(link, kLinkTeardown, nowMs);
    link.stopped = true;   // no scan ran
    link.pending = kLinkSendDeleteVdev;
    sendPending(link, nowMs);
    return link.step;
  }
  if (link.step == kLinkTeardown && link.pending == kLinkSendNothing) {
    if (!link.stopped) {
      link.pending = kLinkSendStopScan;
      sendPending(link, nowMs);
      return link.step;
    }
    // The firmware ends a stopped scan with its own event; the vdev delete waits for it (bounded), as the stock host does.
    if (link.scanStarted && !link.scanCompleted && link.stopSentAt && nowMs < link.stopSentAt + kStopScanWaitMs) return link.step;
    if (!link.deleted) {
      link.pending = kLinkSendDeleteVdev;
      sendPending(link, nowMs);
      return link.step;
    }
    link.step = kLinkDone;
    if (link.note) link.note(link.noteCtx, kLinkDone, linkStepName(kLinkDone));
    return link.step;
  }
  if (nowMs > link.deadline) {
    // A scan that started and then stopped answering is not a failure of the level: what it found stands and the teardown
    // runs. Anything else at a deadline is.
    if (link.step == kLinkScanning && link.scanStarted) {
      link.scanTimedOut = true;
      closeRound(link);
      if (link.options.batchScan) return fail(link, kLinkErrTimeout);
      enter(link, kLinkTeardown, nowMs);
      return link.step;
    }
    // The statistics, the data interface's version and the rings have their own waits above; a deadline there is not the
    // level's failure either: the teardown runs with what the first round found.
    if (link.step == kLinkStats || link.step == kLinkHttVersion || link.step == kLinkRxRings ||
        link.step == kLinkRxSelection || link.step == kLinkStockHttExtra) {
      closeRound(link);
      enter(link, kLinkTeardown, nowMs);
      link.stopped = true;
      if (!link.vdevSent) {
        link.deleted = true;
        link.pending = kLinkSendNothing;
      } else {
        link.pending = kLinkSendDeleteVdev;
      }
      return link.step;
    }
    return fail(link, kLinkErrTimeout);
  }
  return link.step;
}

// What the owner calls when it gives up on the ladder, or when the radio must stop (a suspend): the scan stopped and the
// virtual device deleted. One turn each, so that the owner's loop stays bounded; true when there is nothing left to send and
// the chip has taken everything that was sent — only then may the rings be disabled, because a ring disabled with a descriptor
// the chip has not read yet loses that message.
inline bool linkStopRequest(Link &link, uint64_t nowMs)
{
  using namespace linkdetail;
  link.stationDp = nullptr;
  if (!link.ce) return true;
  cePoll(*link.ce, link.io, [&](uint32_t kind, uint32_t pipe, uint8_t *va, uint32_t length, uint32_t) {
    if (kind != kCeReceived) return;
    if (pipe == kCeHostPipes[kCePipeDiagIn].pipe) ++link.diagCeFrames;
    else linkReceive(link, va, length, nowMs);
  });
  for (unsigned i = 0; i < kCeHostPipeCount; ++i) cePostRx(*link.ce, link.io, i);
  if (link.endpoint > 0) {
    if (link.scanStarted && !link.scanCompleted && !link.stopped) {
      link.pending = kLinkSendStopScan;
      sendPending(link, nowMs);
      return false;
    }
    if (link.vdevSent && !link.deleted) {
      link.pending = kLinkSendDeleteVdev;
      sendPending(link, nowMs);
      return false;
    }
  }
  link.pending = kLinkSendNothing;
  return ceIdle(*link.ce);
}

// The rings disabled, after linkStopRequest said there is nothing in flight (or after the owner's bounded wait gave up on it).
// The window itself is never freed (wifi.md section 10.10): only a reset guarantees the chip has stopped reading it.
inline void linkDisable(Link &link)
{
  link.stationDp = nullptr;
  if (!link.ce) return;
  link.pending = kLinkSendNothing;
  ceStop(*link.ce, link.io);
}

inline bool linkFinished(const Link &link) { return link.step == kLinkDone || link.step == kLinkHandOff; }

}  // namespace pianowifi
