// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 7, the join: after level 6's scan, on the virtual device level 6 created, the network of the join profile is
// chosen and joined in the order this chip's own host uses — a portable step machine the owner
// steps with a clock, exactly as WifiLink.h's (host tests: tests/sta_host.cpp, against a firmware model). New code for this
// repository; the messages are WifiAssoc.h's, the frames WifiDot11.h's.
//
// The steps, each with its own deadline. In the opt-in qwz probe, 708 precedes 705-707.
// Target synchronization then runs from START_RESP through peer setup and, if needed, 718.
//   701 the join profile          <- machdep.piano_wifi_join (the owner hands it in: staSetProfile)
//   702 the network               -- the profile's network out of the scan list: the strongest of its access points, a 5 GHz
//                                    one first (the profile's access point when it names one)
//   703 a scan of our own         -> only when the list does not have it (at most piano-wifi-l7scans of them)
//   704 the station's parameters  -> 802.3 out and in, the stream count, the power-save parameters, power save off
//   705 the peer                  -> WMI_PEER_CREATE for the access point
//   706 its peer map              <- the data interface names the peer (HTT peer map)
//   707 its data set-up           -> the default routing, then one reorder queue per traffic identifier (0-16)
//   708 the device started        -> WMI_VDEV_START on the network's channel, its start response
//   718 target synchronization    <- fresh beacon or probe response for an exact-target diagnostic
//   709 authentication            -> Open System through WMI_MGMT_TX; its answer comes back as WMI_MGMT_RX
//   710 the association           -> the association request; its answer carries the status and the association identifier
//   711 the peer's association    -> WMI_PEER_ASSOC with its rates and (WPA2) the four-way-handshake flag; its confirmation
//   712 the station up            -> WMI_VDEV_UP with the network's address and the association identifier
//   713 authorised                -> an open network's peer is authorised at once; a WPA2 network's waits for the keys
//   714 associated                -- watched: a deauthentication, a disassociation, a kickout or a beacon miss ends it
//   715 the teardown              -> (a deauthentication of ours), the station down, the peer deleted, the device stopped
// Every command is written into the outbox (`out`), and the owner sends it and calls staSent: one command outstanding at a
// time, as on level 6. The log gets step names, status codes, counts and lengths: never the network's name, an address or a key.
// Nothing here allocates, maps or sleeps.
#pragma once
#include <stdint.h>
#include "WifiAssoc.h"
#include "WifiBip.h"
#include "WifiDot11.h"
#include "WifiHtt.h"
#include "WifiWmi.h"
#include "WifiFastRejoin.h"
#include "WifiSha256.h"

namespace pianowifi {

enum StaStep : int {
  kStaIdle = 700, kStaProfileWait = 701, kStaChoose = 702, kStaRescan = 703, kStaParams = 704, kStaPeerCreate = 705,
  kStaPeerMap = 706, kStaPeerData = 707, kStaVdevStart = 708, kStaAuth = 709, kStaAssoc = 710, kStaPeerAssoc = 711,
  kStaVdevUp = 712, kStaAuthorize = 713, kStaAssociated = 714, kStaTeardown = 715, kStaDone = 716, kStaStopped = 717,
  kStaJoinSync = 718,   // preserve existing stage numbers in boot logs
};

enum StaError : int {
  kStaErrNone = 0, kStaErrNoProfile = -1, kStaErrNotFound = -2, kStaErrSecurity = -3, kStaErrTimeout = -4,
  kStaErrStartRefused = -5, kStaErrAuthRefused = -6, kStaErrAssocRefused = -7, kStaErrNoAnswer = -8, kStaErrBuild = -9,
  kStaErrDisconnected = -10, kStaErrStopped = -11, kStaErrMemory = -12,
};

// piano-wifi-l7 (a bitmask; a decimal value is always safe to write)
constexpr uint32_t kStaFlagParams = 1u << 0;      // the station's parameters after the virtual device (704)
constexpr uint32_t kStaFlagPeerData = 1u << 1;    // the peer's default routing and reorder queues (707)
constexpr uint32_t kStaFlagPeerMap = 1u << 2;     // wait for the data interface's peer map (706)
constexpr uint32_t kStaFlagPrefer5 = 1u << 3;     // a 5 GHz access point before a 2.4 GHz one
constexpr uint32_t kStaFlagRadarOk = 1u << 4;     // a radar channel may be chosen (joined passively: the device listens first)
constexpr uint32_t kStaFlagDeauth = 1u << 5;      // the teardown says goodbye with a deauthentication of ours
constexpr uint32_t kStaFlagNativeWifi = 1u << 6;  // native Wi-Fi frames out and in instead of 802.3 (the A/B of 704's format)
constexpr uint32_t kStaFlagNoJoin = 1u << 7;      // choose and log the network, then stop: nothing is created (a dry run)
// Boot 10a (2026-11-13): these three came with its lessons.
constexpr uint32_t kStaFlagTxPower = 1u << 8;     // the radio's transmit power limits (both bands) with the parameters of 704
constexpr uint32_t kStaFlagDirected = 1u << 9;    // level 7's own scans begin with directed probes (a network that hides its name)
constexpr uint32_t kStaFlagNextAp = 1u << 10;     // an access point that does not answer or refuses: the next candidate is tried
constexpr uint32_t kStaFlagNssChainParams = 1u << 11;  // opt-in: send WMI 0x5021 (VDEV_NSS_CHAIN_PARAMS) before VDEV_START
constexpr uint32_t kStaFlagCustomAggrSize = 1u << 12;  // opt-in: send WMI 0x5019 (AMPDU + AMSDU sizes) before VDEV_START
constexpr uint32_t kStaFlagsDefault = kStaFlagParams | kStaFlagPeerData | kStaFlagPeerMap | kStaFlagPrefer5 |
                                      kStaFlagRadarOk | kStaFlagDeauth | kStaFlagTxPower | kStaFlagDirected | kStaFlagNextAp;
// Validated SM8635/WCN7850 daily profile default (winZ28-16k-daily.plist: piano-wifi-l7=7999).
constexpr uint32_t kStaFlagsDailyDefault = kStaFlagsDefault | kStaFlagNssChainParams | kStaFlagCustomAggrSize;
static_assert(kStaFlagsDailyDefault == 7999u, "kStaFlagsDailyDefault must match winZ28 piano-wifi-l7=7999");

// Keep the post-open DHCP grace across every association, including rejoins (erhai 8e42b0e).
constexpr uint32_t kBgScanAfterOpenMs = 10000;

// Tracks beacon RSSI from firmware vdev counters and raises a single edge when entering weak-link
// territory (<= kMacRoamTriggerDbm, -75 dBm) to trigger a background refresh scan (erhai 8e42b0e).
struct BeaconSignal {
  int32_t dbm = 0;
  bool weak = false;

  int32_t read() const { return __atomic_load_n(&dbm, __ATOMIC_RELAXED); }
  void reset()
  {
    __atomic_store_n(&dbm, 0, __ATOMIC_RELAXED);
    weak = false;
  }

  bool update(int32_t sample, bool authorized)
  {
    // Ignore empty/full sentinel readings (ath12k ATH12K_INVALID_RSSI_EMPTY / FULL).
    if (sample <= -128 || sample >= -1) return false;
    __atomic_store_n(&dbm, sample, __ATOMIC_RELAXED);
    if (!authorized) return false;
    const bool wasWeak = weak;
    weak = sample <= kMacRoamTriggerDbm;
    return weak && !wasWeak;
  }
};

// The order the candidates are tried in, by their channel's class: a 5 GHz channel the station may transmit on at once, then a
// radar (passive) 5 GHz one, then 2.4 GHz, then a 5 GHz one weaker than minRssi5. Each try's class is logged, which separates
// "transmission on a passive or radar channel is blocked" from "our frame is wrong everywhere".
enum StaClass : uint32_t { kStaClass5 = 0, kStaClassRadar = 1, kStaClass24 = 2, kStaClassWeak5 = 3 };
constexpr unsigned kStaCandidatesMax = 12;

inline const char *staClassName(uint32_t c)
{
  switch (c) {
  case kStaClass5: return "5 GHz, not radar";
  case kStaClassRadar: return "5 GHz, radar (passive)";
  case kStaClass24: return "2.4 GHz";
  default: return "5 GHz, weak";
  }
}

// The self-check of every management frame before it goes out (WifiSta.h postFrame): what the frame and its command carry,
// against what they must, as one bit each; all set is kStaFrameCheckAll. Only these booleans are logged, never an address.
enum StaFrameCheck : uint32_t {
  kStaChkAddr1 = 1u << 0,    // the receiver is the access point
  kStaChkAddr2 = 1u << 1,    // the transmitter is the virtual device's own address
  kStaChkAddr3 = 1u << 2,    // the network is the access point
  kStaChkType = 1u << 3,     // a management frame of the subtype meant
  kStaChkFlags = 1u << 4,    // no frame-control flags (not to or from DS, not protected, no retry)
  kStaChkSeq = 1u << 5,      // the sequence control carries our sequence number, fragment 0
  kStaChkVdev = 1u << 6,     // the command names our device
  kStaChkFreq = 1u << 7,     // the command's frequency is 0: the device's own (started) channel
  kStaChkTxParams = 1u << 8, // no transmit parameters
  kStaChkInline = 1u << 9,   // the inline copy is the frame's first bytes, at most 64
  kStaChkBus = 1u << 10,     // the frame's bus address is in the 32-bit window, its length the frame's
  kStaChkOwnUsable = 1u << 11,   // our address is a usable individual one
};
constexpr uint32_t kStaFrameCheckAll = 0xfffu;

// What the owner reports as it happens (the kext prints a line for each; the tests count them).
enum StaReport : uint32_t {
  kStaRepChosen = 1,       // a: the list index, b: how many access points carry the name
  kStaRepPeerMap,          // a: the peer identifier, b: the hardware peer
  kStaRepStartResp,        // a: the status, b: milliseconds after the command
  kStaRepAuthAnswer,       // a: the status, b: milliseconds after the frame
  kStaRepAssocAnswer,      // a: the status, b: the association identifier
  kStaRepTxStatus,         // a: the descriptor, b: the status
  kStaRepPeerAssocConf,    // a: 1 when confirmed, b: milliseconds
  kStaRepDisconnect,       // a: the kind (StaDisconnect), b: the reason
  kStaRepTry,              // a: the step, b: the try (1, 2, ...)
  kStaRepScanDone,         // a: the rescan's number, b: how many entries the list has now
  kStaRepTeardown,         // a: the piece (StaTeardownPiece), b: 1 answered / 0 not
  kStaRepCandidate,        // a: the candidate's number (1, 2, ...), b: its class (StaClass)
  kStaRepCandidateEnd,     // a: the candidate's number, b: what ended it (the StaError, as a positive number)
  kStaRepFrameCheck,       // a: the frame's descriptor, b: the check's bits (StaFrameCheck)
  kStaRepScanPlan,         // a: the scan's number, b: its kind (1 directed 5 GHz, 2 directed 2.4 GHz, 3 passive) | channels << 8
  kStaRepKickoutKept,      // a: the firmware's reason, b: how many in this association (options.kickoutEnds off)
  kStaRepJoinSync,         // a: management subtype, or zero on timeout, b: ms from start response
  kStaRepPmfRefused,       // a: why (StaPmfRefusal), b: frame reason or receive status (ref: erhai c0426f8c)
  kStaRepSaQuery,          // a: event (StaSaQueryEvent), b: reason, request index, or sent | acked << 8
  kStaRepGroupMissed,      // a: key index of first undecryptable AP group frame (ref: erhai 9ecc7cc8)
  kStaRepGroupLost,        // a: missed count, b: elapsed ms before rejoin
};

enum StaDisconnect : uint32_t {
  kStaDiscNone = 0,
  kStaDiscDeauth,
  kStaDiscDisassoc,
  kStaDiscKickout,
  kStaDiscBeaconMiss,
  kStaDiscSaQuery,
  kStaDiscGroupKey,
};
enum StaPmfRefusal : uint32_t { kStaRefusedNotKnown = 0, kStaRefusedOpen, kStaRefusedReplay, kStaRefusedGroup, kStaRefusedUnread };
enum StaSaQueryEvent : uint32_t { kStaSaQueryAsked = 0, kStaSaQueryAnswered, kStaSaQueryUnanswered, kStaSaQueryOurAnswer };
enum StaTeardownPiece : uint32_t { kStaTdDeauth = 1, kStaTdDown, kStaTdPeerDelete, kStaTdStop };

inline const char *staStepName(int step)
{
  switch (step) {
  case kStaIdle: return "idle";
  case kStaProfileWait: return "waiting for the join profile";
  case kStaChoose: return "the network";
  case kStaRescan: return "a scan of our own";
  case kStaParams: return "the station's parameters";
  case kStaPeerCreate: return "the peer";
  case kStaPeerMap: return "the peer's map";
  case kStaPeerData: return "the peer's data set-up";
  case kStaVdevStart: return "the device started";
  case kStaJoinSync: return "waiting for a target beacon or probe response";
  case kStaAuth: return "authentication";
  case kStaAssoc: return "the association";
  case kStaPeerAssoc: return "the peer's association";
  case kStaVdevUp: return "the station up";
  case kStaAuthorize: return "authorised";
  case kStaAssociated: return "associated";
  case kStaTeardown: return "the teardown";
  case kStaDone: return "done";
  default: return "stopped";
  }
}

inline const char *staErrorName(int error)
{
  switch (error) {
  case kStaErrNone: return "none";
  case kStaErrNoProfile: return "no join profile was set";
  case kStaErrNotFound: return "the profile's network is not in the scan list";
  case kStaErrSecurity: return "the network's security is not the profile's or not supported";
  case kStaErrTimeout: return "a step timed out";
  case kStaErrStartRefused: return "the firmware refused to start the device";
  case kStaErrAuthRefused: return "the access point refused the authentication";
  case kStaErrAssocRefused: return "the access point refused the association";
  case kStaErrNoAnswer: return "the access point did not answer";
  case kStaErrBuild: return "a message could not be built";
  case kStaErrDisconnected: return "the access point ended the association";
  case kStaErrStopped: return "the owner stopped the join";
  default: return "no memory for the frames or the queues";
  }
}

inline const char *staDisconnectName(uint32_t kind)
{
  switch (kind) {
  case kStaDiscDeauth: return "a deauthentication";
  case kStaDiscDisassoc: return "a disassociation";
  case kStaDiscKickout: return "the firmware's kickout";
  case kStaDiscBeaconMiss: return "a beacon miss";
  case kStaDiscSaQuery: return "no answer to our SA Query";
  case kStaDiscGroupKey: return "the group key changed without us";
  default: return "nothing";
  }
}

inline const char *staPmfRefusalName(uint32_t why)
{
  switch (why) {
  case kStaRefusedNotKnown: return "unprotected, AP says unknown: starting SA Query";
  case kStaRefusedOpen: return "unprotected";
  case kStaRefusedReplay: return "protected with an old packet number";
  case kStaRefusedGroup: return "group addressed under PMF";
  default: return "it did not decrypt";
  }
}

struct StaOptions {
  bool exactBssid = false;   // diagnostic association must never fall back to a different AP
  bool waitForJoinFrame = false;
  bool qwzOrder = false;              // OpenBSD qwz_auth: start the VDEV before creating its BSS peer
  uint32_t flags = kStaFlagsDefault;
  uint32_t vdevId = 0;
  WmiVdevNss vdevNss;                 // per-band counts accepted at VDEV_CREATE
  uint32_t profileWaitMs = kAssocProfileWaitMs;
  uint32_t stepMs = 3000;              // a command's answer (the start response, the peer map, the confirmation)
  uint32_t frameWaitMs = kAssocFrameWaitMs, frameTries = kAssocFrameTries;
  uint32_t holdMs = kAssocHoldMs;      // associated: how long the watch runs; 0: until the owner stops it
  uint32_t rescans = 3, scanWaitMs = kScanWaitMsDefault;
  uint32_t maxCandidates = 8;          // how many access points of the name are tried, one after another (bit 10)
  uint32_t paceMs = 20;                // between the many small commands of 704 and 707
  uint32_t authDelayMs = 0;            // optional observation period after a successful VDEV start
  int32_t minRssi5 = -82;              // a 5 GHz access point weaker than this loses to a stronger 2.4 GHz one
  uint32_t phy = 0;                    // boot 10r: the most wanted (WifiHtVht.h kPhyLegacy, kPhyHt, kPhyVht)
  // 2026-11-20 (WIFI-DEAF-REJOIN.md): scanFirst: one scan of our own before the choice (a rejoin after an end that was not
  // ours: a supplicant scans after such a disconnect); kickoutEnds: the firmware's kickout ends the association (the old
  // behaviour; by default it is reported and the association kept, as ath12k's low-ack report is)
  bool scanFirst = false, kickoutEnds = false;
  // Fast wake / disconnect rejoin: optional cached AP for a directed single-channel probe (~150 ms) before full-band scan.
  FastRejoinCache fastRejoin;
  uint32_t fastRejoinMinRound = 0;
};

struct StaDma {
  uint8_t *va = nullptr;
  uint64_t bus = 0;
  uint32_t bytes = 0;
};

// What the owner gives the machine: the device's own address, level 6's results, the data interface's state, and window memory
// for the frames (the firmware reads a frame by DMA until its completion) and the 17 reorder queues.
struct StaEnv {
  const uint8_t *ownMac = nullptr;
  const ScanList *scan = nullptr;
  const RegDomain *reg = nullptr;
  const HeRadio *heRadio = nullptr;
  const HeRadio *heRadio2g = nullptr;
  uint32_t fwVhtCaps = 0;
  bool svc11ax = false;
  bool svcAggrFlag = false;
  const ChanList *chanList = nullptr;
  const HttRx *htt = nullptr;           // null: the data interface is not connected (no peer map to wait for)
  StaDma frame[kAssocFrameBuffers];
  StaDma reoq;                          // at least 16 x 1536 + 128 bytes (24,704 B), 128-byte aligned
};

struct StaChoice {
  bool found = false;
  uint32_t index = 0, candidates = 0, excludedRadar = 0, excludedDomain = 0;
  uint32_t freq = 0, channel = 0;
  int32_t rssi = 0;
  bool band5 = false, passive = false, radar = false;
  int32_t powerDbm = 20;
  uint32_t cls = kStaClass5;            // StaClass
  ScanEntry net;                        // a copy: a rescan may change the list
};

constexpr uint32_t kStaOutBytes = 768;
constexpr unsigned kStaFrameAuth = 0, kStaFrameAssoc = 1, kStaFrameDeauth = 2;

enum StaSyncResult : unsigned {
  kSyncMalformed, kSyncBadStatus, kSyncOutsideWindow, kSyncOtherMgmt, kSyncWrongAp, kSyncWrongRecipient,
  kSyncWrongChannel, kSyncWrongName, kSyncSecurity, kSyncMatched, kSyncResultCount
};

struct StaSyncRx {
  uint32_t events = 0, targets = 0, firstEventMs = 0, firstTargetMs = 0;
  uint32_t result[kSyncResultCount] = {};
};

// IEEE 802.11-2020 11.13 SA Query timing (ref: erhai c0426f8c): 201 TU (~206 ms) retry, 5 tries, 10 s quiet window.
constexpr uint32_t kSaQueryRetryMs = 206, kSaQueryTries = 5, kSaQueryQuietMs = 10000;
constexpr uint32_t kSaQueryLogged = 4;
constexpr uint32_t kSaQueryDescBase = 0x5a000000u, kSaQueryDescAnswer = 1u << 16;

struct StaSaQuery {
  bool active = false, answer = false;
  uint16_t answerId = 0, firstId = 0, reason = 0;
  uint32_t sent = 0, acked = 0, begun = 0, answers = 0;
  uint64_t begunAt = 0, nextAt = 0;
};

// Silent GTK rekey failure detector (ref: erhai 9ecc7cc8): 16 undecryptable AP group frames over 5 s
// with none decrypted in between triggers teardown/rejoin (reason 16), with 10 min hold-off and VLAN guard.
constexpr uint32_t kGroupMissedFrames = 16, kGroupMissedMs = 5000, kGroupHoldOffMs = 600000;

struct StaGroupWatch {
  bool keyed = false, read = false, said = false;
  uint32_t missed = 0, others = 0;
  uint64_t since = 0;
};

struct Sta {
  StaOptions options;
  PhyChoice phy;                       // boot 10r: this candidate's HT/VHT (postVdevStart)
  StaEnv env;
  int step = kStaIdle, error = kStaErrNone, failedStep = 0;
  uint64_t began = 0, deadline = 0, pace = 0, sentAt = 0, stepAt = 0;
  // the profile (the name's bytes are kept only to compare them with the scan list's)
  bool profileSet = false, bssidGiven = false;
  uint8_t ssid[kSsidMax] = {}, ssidLength = 0, security = 0, bssidPref[6] = {};
  StaChoice choice;
  StaChoice cand[kStaCandidatesMax];    // every access point of the name, in the order they are tried
  uint32_t candCount = 0, candAt = 0, hiddenSeen = 0;
  int candResult[kStaCandidatesMax] = {};
  bool nextCandidate = false;           // the teardown running is between two candidates: the next one follows it
  uint8_t bssid[6] = {};
  bool rsn = false, pmf = false, pmfRequired = false, sae = false, saeH2e = false;
  uint8_t saePmkid[16] = {};
  bool saePmkidSet = false;
  uint8_t saeLastBody[kDot11AuthBodyMax] = {};
  uint32_t saeLastLen = 0, saeTries = 0, saeRetries = 0;
  uint64_t saeRetryAt = 0;
  bool pmfTxProtected = false, rxMgmtPnSet = false;
  bool pmfBipHave = false;
  uint8_t pmfBipKeyId = 0;
  uint8_t pmfBipKey[16] = {};
  uint8_t pmfBipLastIpn[kBipIpnBytes] = {};
  uint64_t txMgmtPn = 0, rxMgmtPn = 0;
  uint32_t pmfDropped = 0, pmfRefusalsSaid = 0;
  StaSaQuery saQuery;
  StaGroupWatch group;
  uint64_t groupLostAt = 0;   // preserved across staBegin()
  bool scanning = false;      // owner sets true while a scan holds the radio off-channel
  uint8_t groupCipher = 0, pairwise = 0, akm = 0, groupMgmtCipher = 0;
  // the outbox: one command waiting to be sent, and what it is
  uint8_t out[kStaOutBytes] = {};
  uint32_t outLength = 0;
  int outStep = 0;
  uint32_t commands = 0, lastCommandStep = 0;
  // the steps' progress
  uint32_t paramsSent = 0, tidsSent = 0, rescansDone = 0, scanId = 0;
  bool refreshNss = false;
  bool scanFirstDone = false;           // options.scanFirst's scan asked
  bool fastRejoinProbing = false, fastRejoinAttempted = false, fastRejoinHit = false, fastRejoinFallback = false;
  uint32_t kickouts = 0, lastKickoutReason = 0;   // kickouts kept in this association
  bool routingSent = false, nssChainSent = false, scanAsked = false, scanDone = false;
  uint8_t aggrSent = 0;
  bool peerCreated = false, peerMapped = false, vdevStartSent = false, vdevStarted = false, vdevUp = false, authorized = false;
  uint32_t peerId = 0, hwPeerId = 0;
  VdevStartResp startResp;
  uint32_t startMalformed = 0, startWrongType = 0, startOutsideWindow = 0;
  uint64_t vdevStartedAt = 0;
  uint32_t syncFrames = 0, syncMatched = 0;
  StaSyncRx syncRx;
  uint32_t tries = 0, descId = 0, lastFrameCheck = 0;
  uint16_t seq = 0;
  bool frameOut = false;                // the current frame went out (its answer is waited for)
  bool authAnswered = false, assocAnswered = false, heMuSent = false, peerAssocSent = false, peerAssocConf = false;
  uint16_t authStatus = 0, assocStatus = 0, aid = 0, assocCapability = 0;
  Dot11Answer assocAnswer;
  uint32_t authMs = 0, assocMs = 0;
  uint32_t txQueued = 0, txCompletions = 0, txAcked = 0, txLastStatus = 0;
  // the watch
  uint64_t associatedAt = 0;
  uint32_t disconnect = kStaDiscNone, disconnectReason = 0, disconnectMs = 0;
  // the teardown
  bool stopAsked = false, deauthSent = false, downSent = false, peerDeleteSent = false, peerDeleted = false, stopSent = false,
       vdevStopped = false;
  uint32_t tdPhase = 0;
  uint64_t teardownWait = 0;
  // counters
  uint32_t events = 0, mgmtSeen = 0, mgmtOurs = 0, mgmtOthers = 0;
  void (*note)(void *ctx, int step, const char *what) = nullptr;
  void (*report)(void *ctx, uint32_t what, uint32_t a, uint32_t b) = nullptr;
  void (*onSaeRx)(void *ctx, const uint8_t *body, uint32_t length) = nullptr;
  void *ctx = nullptr;
};

inline bool stationMayScan(const Sta &sta, bool linkUp, uint64_t authorizedAt, uint64_t now)
{
  return linkUp && sta.step == kStaAssociated && sta.authorized && !sta.disconnect &&
         now >= authorizedAt && now - authorizedAt >= kBgScanAfterOpenMs;
}

// Guard countryTurn(): never tear down an active, authorized mid-session association
// because of a regulatory domain update; the new channel list applies on future scans/joins.
inline bool staShouldLeaveForCountry(const Sta &sta, bool joining, bool channelAllowed)
{
  if (!joining || channelAllowed || !sta.vdevUp || sta.disconnect) return false;
  if (sta.step == kStaAssociated && sta.authorized) return false;
  return sta.choice.freq != 0;
}

inline void staKeyInstalled(Sta &s, bool group)
{
  if (!group) {
    if (s.pmf) s.pmfTxProtected = true;
    return;
  }
  const uint32_t others = s.group.others;
  s.group = StaGroupWatch{};
  s.group.keyed = true;
  if (others >= kGroupMissedFrames) s.group.others = others;
}

inline bool staPmfArm(Sta &s, uint8_t keyId, const uint8_t key[16], uint64_t rsc)
{
  if (!s.pmf || !key || (keyId != 4 && keyId != 5)) return false;
  s.pmfBipHave = true;
  s.pmfBipKeyId = keyId;
  for (unsigned i = 0; i < 16; ++i) s.pmfBipKey[i] = key[i];
  for (unsigned i = 0; i < kBipIpnBytes; ++i) s.pmfBipLastIpn[i] = uint8_t(rsc >> (8 * i));
  return true;
}

inline void staPmfDisarm(Sta &s)
{
  s.pmfBipHave = false;
  s.pmfBipKeyId = 0;
  bipdetail::wipeBytes(s.pmfBipKey, sizeof s.pmfBipKey);
  bipdetail::wipeBytes(s.pmfBipLastIpn, sizeof s.pmfBipLastIpn);
}

inline bool staPmfActive(const Sta &s) { return s.rsn && s.pmf; }

inline void staPmfReset(Sta &s)
{
  staPmfDisarm(s);
  s.pmfTxProtected = s.rxMgmtPnSet = false;
  s.txMgmtPn = s.rxMgmtPn = 0;
}

inline void staSaeReset(Sta &s)
{
  bipdetail::wipeBytes(s.saePmkid, sizeof s.saePmkid);
  bipdetail::wipeBytes(s.saeLastBody, sizeof s.saeLastBody);
  s.saePmkidSet = false;
  s.saeLastLen = 0;
  s.saeTries = 0;
  s.saeRetryAt = 0;
}

inline bool staMgmtPnTake(Sta &s, uint64_t pn)
{
  if (!pn || (s.rxMgmtPnSet && pn <= s.rxMgmtPn)) return false;
  s.rxMgmtPn = pn;
  s.rxMgmtPnSet = true;
  return true;
}

inline bool staPmfEndAllowed(Sta &s, const uint8_t *f, uint32_t length, const Dot11Answer &a)
{
  if (!s.pmf) return !a.protectedFrame;
  if (a.toUs) {
    if (!s.pmfTxProtected) return !a.protectedFrame;
    if (!a.protectedFrame) return false;
    return staMgmtPnTake(s, a.pn);
  }
  if (a.broadcast) {
    if (!s.assocAnswered || s.assocStatus != kDot11StatusSuccess) return !a.protectedFrame;
    if (a.protectedFrame || !s.pmfBipHave) return false;
    uint8_t keyId = 0;
    const uint8_t *mic = nullptr, *ipn = nullptr;
    if (!bipParseMmie(f, length, keyId, mic, ipn)) return false;
    if (keyId != s.pmfBipKeyId || !bipIpnNewer(ipn, s.pmfBipLastIpn)) return false;
    if (!bipMicOk(s.pmfBipKey, f, length, mic)) return false;
    for (unsigned i = 0; i < kBipIpnBytes; ++i) s.pmfBipLastIpn[i] = ipn[i];
    return true;
  }
  return false;
}

namespace stadetail {

inline bool sameMac(const uint8_t *a, const uint8_t *b)
{
  for (unsigned i = 0; i < 6; ++i)
    if (a[i] != b[i]) return false;
  return true;
}

inline void enter(Sta &s, int step, uint64_t nowMs, uint32_t waitMs)
{
  s.step = step;
  s.stepAt = nowMs;
  s.deadline = nowMs + waitMs;
  if (s.note) s.note(s.ctx, step, staStepName(step));
}

inline void say(Sta &s, uint32_t what, uint32_t a, uint32_t b)
{
  if (s.report) s.report(s.ctx, what, a, b);
}

// The teardown follows any failure after something was created; a failure before that only stops the machine.
inline void beginTeardown(Sta &s, uint64_t nowMs)
{
  s.outLength = 0;
  s.saQuery.active = s.saQuery.answer = false;
  staPmfDisarm(s);
  enter(s, kStaTeardown, nowMs, s.options.stepMs * 4);
  s.teardownWait = 0;
  s.tdPhase = 0;
}

inline void loseAssociation(Sta &s, uint32_t kind, uint32_t reason, uint64_t nowMs)
{
  s.disconnect = kind;
  s.disconnectReason = reason;
  s.disconnectMs = s.associatedAt ? uint32_t(nowMs - s.associatedAt) : 0;
  say(s, kStaRepDisconnect, kind, reason);
  beginTeardown(s, nowMs);
}

inline int fail(Sta &s, int error, uint64_t nowMs)
{
  s.failedStep = s.step;
  s.error = error;
  if (s.peerCreated || s.vdevStartSent) {
    beginTeardown(s, nowMs);
  } else {
    s.outLength = 0;
    s.step = kStaStopped;
    if (s.note) s.note(s.ctx, kStaStopped, staStepName(kStaStopped));
  }
  return error;
}

// The outbox: a WMI message built in place.
template <class Build>
inline bool post(Sta &s, Build build)
{
  WmiWriter w;
  const uint32_t length = build(w, s.out, kStaOutBytes);
  if (!length) return false;
  s.outLength = length;
  s.outStep = s.step;
  return true;
}

// The band, the channel and its regulatory facts of a frequency.
// Returns false for a channel the firmware's domain does not allow (a country's law, never transmitted on).
inline bool channelFacts(const Sta &s, StaChoice &c)
{
  c.band5 = c.freq >= 4900;
  c.channel = c.band5 ? (c.freq - 5000) / 5 : (c.freq == 2484 ? 14u : (c.freq - 2407) / 5);
  c.passive = false;
  c.radar = false;
  c.powerDbm = 20;
  if (s.env.reg && s.env.reg->seen) {
    RegChannel rc;
    if (!regChannel(*s.env.reg, c.freq, rc) || !rc.allowed) return false;
    c.passive = rc.passive;
    c.radar = rc.radar;
    c.powerDbm = rc.powerDbm > 0 ? rc.powerDbm : 20;
    return true;
  }
  // no regulatory word on it: the 5 GHz radar range is treated as a radar channel, as the fallback channel list does
  c.radar = c.band5 && c.freq >= 5260 && c.freq <= 5700;
  c.passive = c.radar;
  return true;
}

// The class a candidate is tried in (StaClass): a 5 GHz one weaker than minRssi5 goes after the 2.4 GHz ones.
inline uint32_t classOf(const Sta &s, const StaChoice &c)
{
  if (!c.band5) return kStaClass24;
  if (c.rssi < s.options.minRssi5) return kStaClassWeak5;
  return c.radar ? kStaClassRadar : kStaClass5;
}

// Keep radar distinct for diagnostics and passive operation. A permitted radar channel competes
// on signal with other 5 GHz channels; below minRssi5 both yield to 2.4 GHz (erhai 8e42b0e).
struct SecurityChoice {
  bool rsn = false, pmf = false, pmfRequired = false, sae = false, saeH2e = false;
  uint8_t groupCipher = 0, pairwise = 0, akm = 0, groupMgmtCipher = 0;
};
inline bool selectSecurity(uint8_t security, const ScanEntry &n, SecurityChoice &s);

struct CandidateRank {
  bool compatible = false, preferred = false;
  uint32_t band = 0;
  int32_t rssi = 0;
  bool radar = false;

  bool before(const CandidateRank &other) const
  {
    if (compatible != other.compatible) return compatible;
    if (preferred != other.preferred) return preferred;
    if (band != other.band) return band < other.band;
    if (rssi != other.rssi) return rssi > other.rssi;
    return !radar && other.radar;
  }
};

// Rank before bounding the candidate list so incompatible or weaker BSSs cannot crowd out a usable
// stronger peer (including a permitted radar-channel 5 GHz BSS; erhai 8e42b0e).
inline uint32_t chooseAll(const Sta &s, StaChoice *out, uint32_t capacity, uint32_t &total, uint32_t &radar, uint32_t &hidden)
{
  total = radar = hidden = 0;
  uint32_t outside = 0;
  if (!s.env.scan || !out || !capacity) return 0;
  if (capacity > kStaCandidatesMax) capacity = kStaCandidatesMax;
  const ScanList &list = *s.env.scan;
  uint32_t kept = 0;
  CandidateRank keys[kStaCandidatesMax] = {};
  for (uint32_t i = 0; i < list.count; ++i) {
    const ScanEntry &e = list.entries[i];
    if (s.options.exactBssid && (!s.bssidGiven || !sameMac(e.bssid, s.bssidPref))) continue;
    if (e.hidden) {
      ++hidden;
      continue;
    }
    if (e.ssidLength != s.ssidLength) continue;
    bool same = true;
    for (uint32_t k = 0; k < s.ssidLength && same; ++k) same = e.ssidRaw[k] == s.ssid[k];
    if (!same || !e.freq) continue;
    ++total;
    StaChoice c;
    c.found = true;
    c.index = i;
    c.freq = e.freq;
    c.rssi = e.rssi;
    c.net = e;
    if (!channelFacts(s, c)) {
      ++outside;
      continue;
    }
    if (c.radar && !(s.options.flags & kStaFlagRadarOk)) {
      ++radar;
      continue;
    }
    c.cls = classOf(s, c);
    SecurityChoice selection;
    const bool prefer5 = (s.options.flags & kStaFlagPrefer5) != 0;
    const uint32_t band = !prefer5 || c.cls == kStaClassRadar ? kStaClass5 : c.cls;
    const CandidateRank key{selectSecurity(s.security, e, selection), s.bssidGiven && sameMac(e.bssid, s.bssidPref),
                            band, c.rssi, prefer5 && c.radar};
    uint32_t at = kept;
    while (at > 0 && key.before(keys[at - 1])) --at;
    if (at >= capacity) continue;
    const uint32_t last = kept < capacity ? kept : capacity - 1;
    for (uint32_t k = last; k > at; --k) {
      out[k] = out[k - 1];
      keys[k] = keys[k - 1];
    }
    out[at] = c;
    keys[at] = key;
    if (kept < capacity) ++kept;
  }
  for (uint32_t i = 0; i < kept; ++i) {
    out[i].candidates = total;
    out[i].excludedRadar = radar;
    out[i].excludedDomain = outside;
  }
  return kept;
}

// The first candidate (the tests' and the dry run's view).
inline StaChoice choose(const Sta &s)
{
  StaChoice list[kStaCandidatesMax];
  uint32_t total = 0, radar = 0, hidden = 0;
  const uint32_t n = chooseAll(s, list, kStaCandidatesMax, total, radar, hidden);
  StaChoice none;
  none.candidates = total;
  none.excludedRadar = radar;
  return n ? list[0] : none;
}

// The security the profile wants against the network's: open (0), WPA2-PSK (1), or WPA3-SAE (2). Returns false
// when the join must not be tried.
inline bool selectSecurity(uint8_t security, const ScanEntry &n, SecurityChoice &s)
{
  const ScanSecurity &sec = n.security;
  s.pmf = false;
  s.pmfRequired = false;
  s.sae = false;
  s.saeH2e = false;
  s.groupMgmtCipher = 0;
  if (security == 0) {   // open
    s.rsn = false;
    return !(n.capability & kDot11CapPrivacy) && !sec.rsn && !sec.wpa1;
  }
  if (!sec.rsn || sec.truncated) return false;
  const uint8_t chosenPairwise = (sec.pairwise & (1u << kRsnCipherCcmp))   ? kRsnCipherCcmp
                               : (sec.pairwise & (1u << kRsnCipherGcmp))   ? kRsnCipherGcmp
                               : (sec.pairwise & (1u << kRsnCipherGcmp256)) ? kRsnCipherGcmp256
                                                                            : 0;
  if (!chosenPairwise) return false;
  if (sec.groupCipher != kRsnCipherCcmp && sec.groupCipher != kRsnCipherTkip && sec.groupCipher != kRsnCipherGcmp &&
      sec.groupCipher != kRsnCipherGcmp256)
    return false;
  const bool bipOk = sec.groupMgmtCipher == 0 || sec.groupMgmtCipher == kRsnCipherBip ||
                     sec.groupMgmtCipher == kRsnCipherBipGmac128 || sec.groupMgmtCipher == kRsnCipherBipGmac256;
  const uint8_t chosenMgmt = sec.groupMgmtCipher ? sec.groupMgmtCipher : kRsnCipherBip;
  if (security == 2) {   // WPA3-SAE (always PMF capable, H2E when valid RSNXE bit 5 is advertised)
    if (!(sec.akm & (1u << kRsnAkmSae)) || !(sec.rsnCaps & kRsnCapMfpCapable) || !bipOk || n.rsnxeMalformed) return false;
    s.rsn = true;
    s.pmf = true;
    s.pmfRequired = (sec.rsnCaps & kRsnCapMfpRequired) != 0;
    s.sae = true;
    s.saeH2e = (sec.rsnxeCap & kRsnxeCapSaeH2e) != 0;
    s.groupCipher = sec.groupCipher;
    s.pairwise = chosenPairwise;
    s.akm = kRsnAkmSae;
    s.groupMgmtCipher = chosenMgmt;
    return true;
  }
  if (security != 1) return false;
  bool usePmf = false;
  uint8_t chosenAkm = 0;
  // Prefer AKM 6 (PSK-SHA256) + PMF whenever the AP offers both AKM 6 and MFP Capable (matching erhai / 802.11w).
  const bool canPskSha256Pmf = (sec.akm & (1u << kRsnAkmPskSha256)) != 0 && (sec.rsnCaps & kRsnCapMfpCapable) != 0 &&
                               bipOk && sec.groupCipher == kRsnCipherCcmp;
  if (canPskSha256Pmf) {
    chosenAkm = kRsnAkmPskSha256;
    usePmf = true;
  } else if (sec.rsnCaps & kRsnCapMfpRequired) {
    if (!bipOk) return false;
    if (sec.akm & (1u << kRsnAkmPskSha256)) chosenAkm = kRsnAkmPskSha256;
    else if (sec.akm & (1u << kRsnAkmPsk)) chosenAkm = kRsnAkmPsk;
    else return false;
    usePmf = true;
  } else if (sec.akm & (1u << kRsnAkmPsk)) {
    chosenAkm = kRsnAkmPsk;
    usePmf = false;
  } else if ((sec.akm & (1u << kRsnAkmPskSha256)) && bipOk) {
    chosenAkm = kRsnAkmPskSha256;
    usePmf = (sec.rsnCaps & kRsnCapMfpCapable) != 0;
  } else {
    return false;
  }
  s.rsn = true;
  s.pmf = usePmf;
  s.pmfRequired = usePmf && (sec.rsnCaps & kRsnCapMfpRequired) != 0;
  s.groupCipher = sec.groupCipher;
  s.pairwise = chosenPairwise;
  s.akm = chosenAkm;
  s.groupMgmtCipher = usePmf ? chosenMgmt : 0;
  return true;
}

inline bool securityFits(Sta &s)
{
  SecurityChoice selected;
  const bool fits = selectSecurity(s.security, s.choice.net, selected);
  s.rsn = selected.rsn;
  s.pmf = selected.pmf;
  s.pmfRequired = selected.pmfRequired;
  s.sae = selected.sae;
  s.saeH2e = selected.saeH2e;
  s.groupCipher = selected.groupCipher;
  s.pairwise = selected.pairwise;
  s.akm = selected.akm;
  s.groupMgmtCipher = selected.groupMgmtCipher;
  return fits;
}

// The station's parameters, in the order this chip's own host sends them after a virtual device: the transmit
// encapsulation, the receive decapsulation, the stream count, the three power-save parameters, power save off — and (bit 8)
// the radio's transmit power limits for both bands, which that host sends right after them (its value for this chip: 30
// half-dB with the SAR reason). Level 6 sent none of them before boot 10a.
inline uint32_t paramCount(const Sta &s) { return (s.options.flags & kStaFlagTxPower) ? 9u : 7u; }

constexpr uint32_t kNssParamIndex = 2;
inline bool postParam(Sta &s, uint32_t index)
{
  const uint32_t vdev = s.options.vdevId;
  const uint32_t format = (s.options.flags & kStaFlagNativeWifi) ? kWmiTxRxNativeWifi : kWmiTxRxEthernet;
  const uint32_t nss = s.options.vdevNss.forBand(s.choice.band5);
  return post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) -> uint32_t {
    switch (index) {
    case 0: return assocBuildVdevSetParam(w, b, c, vdev, kWmiVdevParamTxEncapType, format);
    case 1: return assocBuildVdevSetParam(w, b, c, vdev, kWmiVdevParamRxDecapType, format);
    case kNssParamIndex: return assocBuildVdevSetParam(w, b, c, vdev, kWmiVdevParamNss, nss);
    case 3: return assocBuildStaPsParam(w, b, c, vdev, kWmiStaPsParamRxWakePolicy, kWmiStaPsRxWakePolicyWake);
    case 4: return assocBuildStaPsParam(w, b, c, vdev, kWmiStaPsParamTxWakeThreshold, kWmiStaPsTxWakeThresholdAlways);
    case 5: return assocBuildStaPsParam(w, b, c, vdev, kWmiStaPsParamPspollCount, kWmiStaPsPspollCountNoMax);
    case 6: return assocBuildPowersaveOff(w, b, c, vdev);
    case 7: return assocBuildPdevSetParam(w, b, c, kWmiPdevParamTxPowerLimit2g, kWmiTxPowerLimitValue);
    default: return assocBuildPdevSetParam(w, b, c, kWmiPdevParamTxPowerLimit5g, kWmiTxPowerLimitValue);
    }
  });
}

// A queue descriptor's place in the owner's memory: the 16 QoS ones of 512 bytes, then the non-QoS one.
inline uint32_t reoqOffset(uint32_t tid) { return tid == kStaNonQosTid ? 16 * kReoQueueQosBytes : tid * kReoQueueQosBytes; }
constexpr uint32_t kStaReoqBytes = 16 * kReoQueueQosBytes + kReoQueueNonQosBytes;

// The frame and its command, checked against what they must carry (StaFrameCheck), from the bytes that go out: the frame in
// the window and the command in the outbox, read back as the firmware and the access point read them.
inline uint32_t frameCheck(const Sta &s, const StaDma &d, uint32_t length, uint8_t subtype, bool protectedFrame = false)
{
  uint32_t bits = 0;
  const uint8_t *f = d.va;
  if (f && length >= kDot11HeaderBytes) {
    if (sameMac(f + 4, s.bssid)) bits |= kStaChkAddr1;
    if (s.env.ownMac && sameMac(f + 10, s.env.ownMac)) bits |= kStaChkAddr2;
    if (sameMac(f + 16, s.bssid)) bits |= kStaChkAddr3;
    if ((f[0] & kDot11FcTypeMask) == kDot11FcTypeManagement && (f[0] & kDot11FcSubtypeMask) == subtype &&
        (f[0] & 0x03) == 0)
      bits |= kStaChkType;
    if (f[1] == (protectedFrame ? kDot11FcProtected : 0u)) bits |= kStaChkFlags;
    if (uint32_t(f[22] | f[23] << 8) == uint32_t(s.seq) << kStaFrameSeqShift) bits |= kStaChkSeq;
  }
  if (s.env.ownMac && wmiMacUsable(s.env.ownMac)) bits |= kStaChkOwnUsable;
  if (s.outLength > kWmiCmdHeaderBytes) {
    uint32_t size = 0;
    const uint8_t *cmd = wmiFind(s.out + kWmiCmdHeaderBytes, s.outLength - kWmiCmdHeaderBytes, kWmiTagMgmtTxSendCmd, &size);
    if (cmd && size >= kWmiMgmtTxWords * 4) {
      if (wmiGet(cmd, 0) == s.options.vdevId) bits |= kStaChkVdev;
      if (wmiGet(cmd, 2) == 0) bits |= kStaChkFreq;
      if (wmiGet(cmd, 7) == 0) bits |= kStaChkTxParams;
      const uint64_t bus = uint64_t(wmiGet(cmd, 3)) | uint64_t(wmiGet(cmd, 4)) << 32;
      if (bus == d.bus && bus && bus + length <= (1ull << 32) && wmiGet(cmd, 5) == length && length <= d.bytes)
        bits |= kStaChkBus;
      const uint32_t want = length < kWmiMgmtTxInlineMax ? length : kWmiMgmtTxInlineMax;
      uint32_t inlineSize = 0;
      const uint8_t *inl = wmiFind(s.out + kWmiCmdHeaderBytes, s.outLength - kWmiCmdHeaderBytes, kWmiTagArrayByte, &inlineSize);
      bool same = inl && wmiGet(cmd, 6) == want && inlineSize >= want && f;
      for (uint32_t i = 0; same && i < want; ++i) same = inl[i] == f[i];
      if (same) bits |= kStaChkInline;
    }
  }
  return bits;
}

inline bool postFrame(Sta &s, unsigned which, uint32_t length, uint8_t subtype, bool protectedFrame = false)
{
  const StaDma &d = s.env.frame[which];
  MgmtTx tx;
  tx.vdevId = s.options.vdevId;
  tx.descId = ++s.descId;
  tx.freq = 0;   // the device's own channel
  tx.bus = d.bus;
  tx.frame = d.va;
  tx.bytes = length;
  if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildMgmtTx(w, b, c, tx); })) return false;
  s.lastFrameCheck = frameCheck(s, d, length, subtype, protectedFrame);
  say(s, kStaRepFrameCheck, tx.descId, s.lastFrameCheck);
  return true;
}

// Reuse the idle association request DMA buffer (8 x 128 B slots) for protected SA Query frames.
inline bool postSaQuery(Sta &s, uint8_t action, uint16_t id)
{
  constexpr uint32_t slot = kAssocFrameBytes / 8u;
  static_assert(slot >= kSaQueryBytes, "SA Query slot must fit frame");
  const StaDma &all = s.env.frame[kStaFrameAssoc];
  const uint32_t at = ((id & 3u) | (action == kSaQueryResponse ? 4u : 0u)) * slot;
  if (!all.va || all.bytes < at + slot) return false;
  const StaDma d{all.va + at, all.bus + at, slot};
  uint64_t pn = s.txMgmtPn;
  MgmtTx tx;
  tx.vdevId = s.options.vdevId;
  tx.descId = kSaQueryDescBase | (action == kSaQueryResponse ? kSaQueryDescAnswer : 0u) | id;
  tx.freq = 0;
  tx.bus = d.bus;
  tx.frame = d.va;
  tx.bytes = dot11BuildSaQuery(d.va, d.bytes, s.env.ownMac, s.bssid, ++s.seq, action, id, pn);
  if (!tx.bytes || !post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildMgmtTx(w, b, c, tx); })) return false;
  s.txMgmtPn = pn;
  s.lastFrameCheck = frameCheck(s, d, tx.bytes, kDot11Action, true);
  return true;
}

inline void sayRefused(Sta &s, uint32_t why, uint32_t detail)
{
  if (s.pmfRefusalsSaid & (1u << why)) return;
  s.pmfRefusalsSaid |= 1u << why;
  say(s, kStaRepPmfRefused, why, detail);
}

inline void sayQuery(Sta &s, uint32_t event, uint32_t detail)
{
  if (s.saQuery.begun <= kSaQueryLogged) say(s, kStaRepSaQuery, event, detail);
}

inline void endRefused(Sta &s, const Dot11Answer &a, uint64_t nowMs)
{
  ++s.pmfDropped;
  const bool open = a.toUs && !a.protectedFrame;
  const bool notKnown = open && (a.reason == kDot11ReasonClass2 || a.reason == kDot11ReasonClass3);
  sayRefused(s, notKnown ? kStaRefusedNotKnown : open ? kStaRefusedOpen : a.broadcast ? kStaRefusedGroup : kStaRefusedReplay,
             a.reason);
  StaSaQuery &q = s.saQuery;
  if (!notKnown || s.step != kStaAssociated || q.active || (q.begun && nowMs - q.begunAt < kSaQueryQuietMs)) return;
  q.active = true;
  q.reason = a.reason;
  q.firstId = uint16_t(q.firstId + q.sent);
  q.sent = q.acked = 0;
  ++q.begun;
  q.begunAt = q.nextAt = nowMs;
  sayQuery(s, kStaSaQueryAsked, a.reason);
}

inline bool saQueryHeard(Sta &s, const uint8_t *f, uint32_t length)
{
  uint8_t action = 0;
  uint16_t id = 0;
  uint64_t pn = 0;
  if (!s.pmf || !s.pmfTxProtected || !dot11ParseSaQuery(f, length, s.env.ownMac, s.bssid, action, id, pn)) return false;
  StaSaQuery &q = s.saQuery;
  if (!staMgmtPnTake(s, pn)) {
    ++s.pmfDropped;
    return true;
  }
  if (action == kSaQueryRequest) {
    q.answer = true;
    q.answerId = id;
  } else if (q.active && uint16_t(id - q.firstId) < q.sent) {
    q.active = false;
    sayQuery(s, kStaSaQueryAnswered, uint16_t(id - q.firstId) + 1u);
  }
  return true;
}

inline void saQueryTurn(Sta &s, uint64_t nowMs)
{
  StaSaQuery &q = s.saQuery;
  if (q.answer) {
    q.answer = false;
    if (postSaQuery(s, kSaQueryResponse, q.answerId) && ++q.answers <= kSaQueryLogged)
      say(s, kStaRepSaQuery, kStaSaQueryOurAnswer, q.answers);
    return;
  }
  if (!q.active) return;
  if (s.scanning) {
    q.nextAt = nowMs + kSaQueryRetryMs;
    return;
  }
  if (nowMs < q.nextAt) return;
  if (q.sent >= kSaQueryTries) {
    q.active = false;
    sayQuery(s, kStaSaQueryUnanswered, (q.sent & 0xffu) | (q.acked << 8));
    loseAssociation(s, kStaDiscSaQuery, q.reason, nowMs);
    return;
  }
  const uint16_t id = uint16_t(q.firstId + q.sent);
  if (postSaQuery(s, kSaQueryRequest, id)) {
    ++q.sent;
    q.nextAt = nowMs + kSaQueryRetryMs;
  }
}

inline bool postAuth(Sta &s)
{
  const StaDma &d = s.env.frame[kStaFrameAuth];
  const uint32_t length = dot11BuildAuth(d.va, d.bytes, s.env.ownMac, s.bssid, ++s.seq);
  return length && postFrame(s, kStaFrameAuth, length, kDot11Auth);
}

inline bool postAssoc(Sta &s)
{
  const StaDma &d = s.env.frame[kStaFrameAssoc];
  AssocRequest r;
  r.own = s.env.ownMac;
  r.bssid = s.bssid;
  r.ssid = s.ssid;
  r.ssidLength = s.ssidLength;
  r.band5 = s.choice.band5;
  r.seq = ++s.seq;
  r.net = &s.choice.net;
  r.rsn = s.rsn;
  r.pmf = s.pmf;
  r.mfpr = s.pmfRequired;
  r.rsnxeH2e = s.sae && s.saeH2e;
  r.groupCipher = s.groupCipher;
  r.pairwise = s.pairwise;
  r.akm = s.akm;
  r.groupMgmtCipher = s.groupMgmtCipher ? s.groupMgmtCipher : kRsnCipherBip;
  if (s.sae && s.saePmkidSet) {
    for (unsigned i = 0; i < 16u; ++i) r.pmkid[i] = s.saePmkid[i];
    r.pmkidSet = true;
  }
  r.maxPowerDbm = int8_t(s.choice.powerDbm);
  // the supported channels of the spectrum-management pair: the 5 GHz sub-band the network is in, four channels of 20 MHz
  r.firstChannel = uint8_t(s.choice.channel >= 149 ? 149 : s.choice.channel >= 100 ? 100 : s.choice.channel >= 52 ? 52 : 36);
  r.channelCount = uint8_t(s.choice.channel >= 149 ? 5 : s.choice.channel >= 100 ? 12 : 4);
  r.ht = s.phy.kind != kPhyLegacy;
  r.vht = (s.phy.peerFlags & kWmiPeerFlagVht) != 0;
  r.vhtCap = s.phy.ownVhtCap;
  r.he = s.phy.kind == kPhyHe ? &s.phy.ownHe : nullptr;
  r.wmm = s.phy.qos;
  const uint32_t length = dot11BuildAssocRequest(d.va, d.bytes, r);
  return length && postFrame(s, kStaFrameAssoc, length, kDot11AssocRequest);
}

inline uint32_t phyMode(const Sta &s)
{
  if (s.phy.kind != kPhyLegacy) return s.phy.phyMode;   // boot 10r: HT or VHT (WifiHtVht.h)
  if (s.choice.band5) return kWmiModeLegacy5;
  for (uint32_t i = 0; i < s.choice.net.rateCount; ++i)
    if (dot11RateIsOfdm(s.choice.net.rates[i])) return kWmiModeLegacy24;
  return kWmiModeLegacy24Cck;
}

inline bool postPeerAssoc(Sta &s)
{
  PeerAssoc a;
  a.vdevId = s.options.vdevId;
  a.aid = s.aid;
  for (unsigned i = 0; i < 6; ++i) a.peer[i] = s.bssid[i];
  a.capability = s.assocCapability;
  a.listenInterval = kStaListenInterval;
  // the rates the association answer confirms, else the ones we offered
  uint8_t offered[16] = {};
  uint32_t count = 0;
  if (s.assocAnswer.rateCount) {
    for (uint32_t i = 0; i < s.assocAnswer.rateCount && count < sizeof offered; ++i)
      if (dot11RateUsable(s.assocAnswer.rates[i], s.choice.band5)) offered[count++] = s.assocAnswer.rates[i];
  }
  if (!count) count = dot11OfferRates(s.choice.net, s.choice.band5, offered, sizeof offered);
  for (uint32_t i = 0; i < count && i < sizeof a.legacyRates; ++i) a.legacyRates[i] = dot11RateForFirmware(offered[i]);
  a.legacyRateCount = count;
  a.phyMode = phyMode(s);
  a.qos = s.phy.qos;
  if (s.phy.kind != kPhyLegacy) {
    a.htFlags = s.phy.peerFlags;
    a.htCaps = s.phy.htCaps;
    a.maxMpdu = s.phy.maxMpdu;
    a.mpduDensity = s.phy.mpduDensity;
    a.rateCaps = s.phy.rateCaps;
    a.nss = s.phy.nss;
    a.vhtCaps = s.phy.vhtCaps;
    for (uint32_t i = 0; i < s.phy.htRateCount && i < sizeof a.htRates; ++i) a.htRates[i] = s.phy.htRates[i];
    a.htRateCount = s.phy.htRateCount;
    a.vht = (s.phy.peerFlags & kWmiPeerFlagVht) != 0;
    a.vhtRxMaxRate = s.phy.vhtRxMaxRate;
    a.vhtRxMcs = s.phy.vhtRxMcs;
    a.vhtTxMaxRate = s.phy.vhtTxMaxRate;
    a.vhtTxMcs = s.phy.vhtTxMcs;
    if (s.phy.kind == kPhyHe) {
      HeCaps peer = s.phy.peerHe;
      if (s.assocAnswer.he.seen) {
        peer = s.assocAnswer.he;
        for (unsigned i = 0; i < 2; ++i) {
          peer.rx[i] = phydetail::vhtLimit(peer.rx[i], s.phy.ownHe.tx[i]);
          peer.tx[i] = phydetail::vhtLimit(peer.tx[i], s.phy.ownHe.rx[i]);
        }
        peer.phy[0] &= ~kHePhyCap0Bw80p80;
        if (!s.phy.bw160) peer.phy[0] &= ~kHePhyCap0Bw160;
      }
      a.he = true;
      a.bwRxNssOverride = s.phy.heBwRxNssOverride;
      hePpeToWmi(peer.ppe, peer.ppeBytes, a.ppetNssM1, a.ppetRuMask, a.ppet);
      a.heCapInfo = heGet32(peer.mac);
      a.heCapInfoExt = heGet16(peer.mac + 4);
      a.heOps = (s.assocAnswer.heOp.seen ? s.assocAnswer.heOp.params : s.phy.heOpParams) & 0x00ffffffu;
      a.heCapPhy[0] = heGet32(peer.phy);
      a.heCapPhy[1] = heGet32(peer.phy + 4);
      a.heCapPhy[2] = uint32_t(peer.phy[8]) | uint32_t(peer.phy[9]) << 8 | uint32_t(peer.phy[10]) << 16;
      a.heMcsCount = s.phy.peerHeMcsCount;
      for (unsigned i = 0; i < a.heMcsCount && i < 2; ++i) {
        a.heRxMcs[i] = peer.rx[i];
        a.heTxMcs[i] = peer.tx[i];
      }
    }
  }
  a.needPtk4Way = s.rsn;
  a.needGtk2Way = false;
  a.pmf = s.pmf;
  a.newAssoc = true;
  return post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildPeerAssoc(w, b, c, a); });
}

inline bool postVdevStart(Sta &s)
{
  // boot 10r: the candidate's HT/VHT choice, made here (its first use) and kept for the association and the peer's
  const uint32_t nss = s.options.vdevNss.forBand(s.choice.band5);
  s.phy = phyChoose(s.choice.net, s.options.phy, nss, s.choice.band5, s.choice.freq,
                    s.env.heRadio, s.env.svc11ax, s.env.reg, (s.options.flags & kStaFlagRadarOk) != 0,
                    s.env.heRadio2g, s.env.fwVhtCaps);
  VdevStart v;
  v.vdevId = s.options.vdevId;
  v.freq = s.choice.freq;
  v.mode = phyMode(s);
  v.centerFreq = s.phy.centerFreq;
  v.centerFreq2 = s.phy.centerFreq2;
  v.heOps = s.phy.heOpParams;
  v.allowHt = s.phy.kind != kPhyLegacy;
  v.allowVht = (s.phy.peerFlags & kWmiPeerFlagVht) != 0;
  v.allowHe = s.phy.kind == kPhyHe;
  v.ht40Above = s.phy.ht40Above;
  v.beaconIntervalTu = s.choice.net.beaconInterval ? s.choice.net.beaconInterval : 100;
  v.dtimPeriod = s.choice.net.dtimPeriod ? s.choice.net.dtimPeriod : 1;
  v.txStreams = nss;
  v.rxStreams = v.txStreams;
  v.maxPowerDbm = s.choice.powerDbm;
  v.passive = s.choice.passive;
  v.radar = false;   // the radar flag is an access point's business; a station's channel is only passive
  v.pmf = s.pmf;
  return post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildVdevStart(w, b, c, v); });
}

// The candidate at candAt, or the next one whose security fits the profile: its choice, its address, its security. False when
// none is left.
inline bool takeCandidate(Sta &s)
{
  while (s.candAt < s.candCount) {
    s.choice = s.cand[s.candAt];
    for (unsigned i = 0; i < 6; ++i) s.bssid[i] = s.choice.net.bssid[i];
    if (securityFits(s)) return true;
    s.candResult[s.candAt] = kStaErrSecurity;
    say(s, kStaRepCandidateEnd, s.candAt + 1, uint32_t(-kStaErrSecurity));
    ++s.candAt;
  }
  return false;
}

// What one candidate's join left behind, cleared for the next one (the station's parameters stay: they are the device's).
inline void resetJoin(Sta &s)
{
  s.routingSent = false;
  s.nssChainSent = false;
  s.aggrSent = 0;
  s.tidsSent = 0;
  s.peerCreated = s.peerMapped = s.vdevStartSent = s.vdevStarted = s.vdevUp = s.authorized = false;
  s.peerId = s.hwPeerId = 0;
  renew(s.startResp);
  s.startMalformed = s.startWrongType = s.startOutsideWindow = 0;
  s.vdevStartedAt = 0;
  s.syncFrames = s.syncMatched = 0;
  renew(s.syncRx);
  s.tries = 0;
  s.frameOut = false;
  s.authAnswered = s.assocAnswered = s.heMuSent = s.peerAssocSent = s.peerAssocConf = false;
  s.authStatus = s.assocStatus = s.aid = s.assocCapability = 0;
  renew(s.assocAnswer);
  s.authMs = s.assocMs = 0;
  s.associatedAt = 0;
  s.disconnect = kStaDiscNone;
  s.disconnectReason = s.disconnectMs = 0;
  staPmfReset(s);
  staSaeReset(s);
  s.pmfDropped = s.pmfRefusalsSaid = 0;
  s.saQuery = StaSaQuery{};
  s.group = StaGroupWatch{};
  s.deauthSent = s.downSent = s.peerDeleteSent = s.peerDeleted = s.stopSent = s.vdevStopped = false;
  s.tdPhase = 0;
  s.teardownWait = 0;
}

inline void beginCandidateSetup(Sta &s, uint64_t nowMs)
{
  enter(s, s.options.qwzOrder ? kStaVdevStart : kStaPeerCreate, nowMs, s.options.stepMs);
}

inline void awaitAuthentication(Sta &s, uint64_t nowMs)
{
  if (s.options.waitForJoinFrame && !s.syncMatched)
    enter(s, kStaJoinSync, nowMs, s.options.stepMs);
  else
    enter(s, kStaAuth, nowMs, s.sae ? 8000u : (s.options.frameWaitMs + s.options.authDelayMs));
}

inline void afterPeerSetup(Sta &s, uint64_t nowMs)
{
  if (s.options.qwzOrder) awaitAuthentication(s, nowMs);
  else enter(s, kStaVdevStart, nowMs, s.options.stepMs);
}

// The next candidate after the previous one's teardown.
inline void advanceCandidate(Sta &s, uint64_t nowMs)
{
  const uint32_t oldNss = s.options.vdevNss.forBand(s.choice.band5);
  s.nextCandidate = false;
  resetJoin(s);
  ++s.candAt;
  if (!takeCandidate(s)) {
    s.step = kStaStopped;   // the last candidate's error stands
    if (s.note) s.note(s.ctx, kStaStopped, staStepName(kStaStopped));
    return;
  }
  s.error = kStaErrNone;
  s.failedStep = 0;
  say(s, kStaRepCandidate, s.candAt + 1, s.choice.cls);
  if ((s.options.flags & kStaFlagParams) && oldNss != s.options.vdevNss.forBand(s.choice.band5)) {
    s.refreshNss = true;
    enter(s, kStaParams, nowMs, s.options.stepMs);
  } else beginCandidateSetup(s, nowMs);
}

// A failure of this candidate (no answer, a refusal): with bit 10 and another candidate left, its pieces are taken down and the
// next one is tried; else the join fails as before.
inline int failCandidate(Sta &s, int error, uint64_t nowMs)
{
  if (s.candAt < kStaCandidatesMax) s.candResult[s.candAt] = error;
  say(s, kStaRepCandidateEnd, s.candAt + 1, uint32_t(-error));
  if ((s.options.flags & kStaFlagNextAp) && s.candAt + 1 < s.candCount) {
    s.failedStep = s.step;
    s.error = error;
    s.nextCandidate = true;
    if (s.peerCreated || s.vdevStartSent) beginTeardown(s, nowMs);
    else advanceCandidate(s, nowMs);
    return error;
  }
  return fail(s, error, nowMs);
}

// The probe requests' rates (a probe request must carry them): the 5 GHz band's eight OFDM rates; the 2.4 GHz band's four
// CCK rates and four OFDM ones, and the other four OFDM rates as extended rates (500 kb/s units, bit 7 basic).
inline constexpr uint8_t kProbeIes5[] = {kDot11ElementRates, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};

// Active directed scan planner by band:
//   kind 1: active directed probes on non-passive 5 GHz channels
//   kind 2: active directed probes on non-passive 2.4 GHz channels
//   kind 3: passive scan across all channels (fallback when a requested band has no active channels)
inline uint32_t planDirected(WmiScanRequest &req, const ChanList *chanList, uint32_t kind, const WmiScanName *names,
                             uint32_t count)
{
  for (int pass = 0; pass < 2; ++pass) {
    req.channelCount = 0;
    if (chanList && chanList->count) {
      for (uint32_t i = 0; i < chanList->count && req.channelCount < sizeof req.channels / sizeof req.channels[0]; ++i) {
        const ChanListEntry &e = chanList->entry[i];
        const bool five = e.freq >= 4900, passive = (e.info & kWmiChanInfoPassive) != 0;
        if (kind == 1 && (!five || passive)) continue;
        if (kind == 2 && (five || passive)) continue;
        req.channels[req.channelCount++] = e.freq;
      }
    } else {
      wmiScanChannels(req, true);
      if (kind != 3) {
        uint32_t keep = 0;
        for (uint32_t i = 0; i < req.channelCount; ++i) {
          const bool five = req.channels[i] >= 4900;
          if ((kind == 1) == five) req.channels[keep++] = req.channels[i];
        }
        req.channelCount = keep;
      }
    }
    if (req.channelCount || kind == 3) break;
    kind = 3;   // no channel of that kind: a passive scan instead
  }
  req.passive = kind == 3;
  if (kind != 3) {
    req.ssids = names;
    req.ssidCount = count;
    req.extraIe = kind == 1 ? kProbeIes5 : kProbeIes24;
    req.extraIeLength = kind == 1 ? uint32_t(sizeof kProbeIes5) : uint32_t(sizeof kProbeIes24);
  }
  return kind;
}

// Level 7's own scan number `n` (0, 1, ...): with bit 9 the first is an active scan with a directed probe on the 5 GHz
// channels the station may transmit on, the second the same on 2.4 GHz (a network that hides its name answers only a probe
// that names it), and the rest passive over every channel; without bit 9 all are passive. Returns the kind (1, 2, 3).
inline uint32_t planScan(const Sta &s, uint32_t n, WmiScanRequest &req)
{
  renew(req);
  req.scanId = kAssocScanId + n;
  req.requestorId = kWmiScanRequestorId;
  req.vdevId = s.options.vdevId;
  const uint32_t reqKind = (s.options.flags & kStaFlagDirected) ? (n == 0 ? 1u : n == 1 ? 2u : 3u) : 3u;
  const uint32_t kind = planDirected(req, s.env.chanList, reqKind, nullptr, 0);
  if (kind != 3) {
    req.ssidLength = s.ssidLength;
    for (uint32_t i = 0; i < s.ssidLength && i < kSsidMax; ++i) req.ssid[i] = s.ssid[i];
  }
  return kind;
}

}  // namespace stadetail

// The machine begins: the owner's environment and options, and a deadline for the profile.
inline void staBegin(Sta &s, const StaOptions &options, const StaEnv &env, uint64_t nowMs)
{
  const auto note = s.note;
  const auto report = s.report;
  const auto onSaeRx = s.onSaeRx;
  void *const ctx = s.ctx;
  // A profile handed in before the machine began (the kext hands it whenever it is set) is kept.
  const bool hadProfile = s.profileSet;
  uint8_t ssid[kSsidMax] = {}, bssid[6] = {};
  const uint8_t ssidLength = s.ssidLength, security = s.security;
  const uint64_t groupLostAt = s.groupLostAt;
  const bool bssidGiven = s.bssidGiven;
  for (unsigned i = 0; i < kSsidMax; ++i) ssid[i] = s.ssid[i];
  for (unsigned i = 0; i < 6; ++i) bssid[i] = s.bssidPref[i];
  staPmfDisarm(s);
  renew(s);
  s.note = note;
  s.report = report;
  s.onSaeRx = onSaeRx;
  s.ctx = ctx;
  s.groupLostAt = groupLostAt;
  if (hadProfile) {
    s.profileSet = true;
    s.ssidLength = ssidLength;
    s.security = security;
    s.bssidGiven = bssidGiven;
    for (unsigned i = 0; i < kSsidMax; ++i) s.ssid[i] = ssid[i];
    for (unsigned i = 0; i < 6; ++i) s.bssidPref[i] = bssid[i];
  }
  for (unsigned i = 0; i < kSsidMax; ++i) ssid[i] = 0;
  s.options = options;
  s.env = env;
  s.began = nowMs;
  stadetail::enter(s, kStaProfileWait, nowMs, options.profileWaitMs);
}

// The profile: the network's name (1-32 bytes), its security (0 open, 1 WPA2-PSK, 2 WPA3-SAE) and, when given, the access
// point to prefer. The passphrase is not the kernel's business at this level (auth/handshake run in user space, piece 3).
inline bool staSetProfile(Sta &s, const uint8_t *ssid, uint32_t ssidLength, uint8_t security, const uint8_t *bssid)
{
  if (!ssid || !ssidLength || ssidLength > kSsidMax || security > 2) return false;
  s.ssidLength = uint8_t(ssidLength);
  for (uint32_t i = 0; i < kSsidMax; ++i) s.ssid[i] = i < ssidLength ? ssid[i] : 0;
  s.security = security;
  s.bssidGiven = bssid != nullptr;
  for (unsigned i = 0; i < 6; ++i) s.bssidPref[i] = bssid ? bssid[i] : 0;
  s.profileSet = true;
  return true;
}

// The association-only probe selects a visible AP by the first 128 bits of SHA256(SSID || BSSID).
// No password or plaintext network identifier goes into the boot arguments. The usual security
// and regulatory checks still apply before peer creation. Never use this as a supplicant profile.
inline bool staProbeTarget(Sta &s, const char *target)
{
  if (!target || target[0] != 't' || !s.env.scan || s.step != kStaProfileWait) return false;
  for (unsigned i = 1; i <= 32; ++i)
    if (!((target[i] >= '0' && target[i] <= '9') || (target[i] >= 'a' && target[i] <= 'f'))) return false;
  if (target[33]) return false;
  for (uint32_t i = 0; i < s.env.scan->count; ++i) {
    const ScanEntry &e = s.env.scan->entries[i];
    if (e.hidden || !e.ssidLength || e.ssidLength > kSsidMax || e.freq < 2412 || e.freq > 2472) continue;
    Sha256 sha;
    uint8_t digest[32];
    sha256Update(sha, e.ssidRaw, e.ssidLength);
    sha256Update(sha, e.bssid, sizeof e.bssid);
    sha256Final(sha, digest);
    unsigned n = 0;
    for (; n < 32; ++n) {
      const unsigned nibble = (digest[n / 2] >> ((n & 1) ? 0 : 4)) & 15u;
      if (target[1 + n] != "0123456789abcdef"[nibble]) break;
    }
    if (n != 32) continue;
    s.options.exactBssid = true;
    s.options.waitForJoinFrame = true;
    s.options.rescans = 0;
    s.options.scanFirst = false;
    return staSetProfile(s, e.ssidRaw, e.ssidLength, 1, e.bssid);
  }
  return false;
}

inline bool staQwzPeerSetup(const Sta &s)
{
  return s.options.qwzOrder && s.vdevStarted &&
         (s.step == kStaPeerCreate || s.step == kStaPeerMap || s.step == kStaPeerData);
}

inline bool staPreAuthCheckDue(const Sta &s, uint64_t nowMs, bool scheduled)
{
  // A frame built but waiting for WMI credit still needs the pre-submit health check.
  if (!s.vdevStarted || s.txQueued || s.stopAsked) return false;
  if (staQwzPeerSetup(s))
    return scheduled || nowMs >= s.vdevStartedAt + s.options.authDelayMs;
  if (s.step == kStaJoinSync) return scheduled || s.options.qwzOrder;
  return s.step == kStaAuth && (scheduled || nowMs >= s.pace || s.outLength);
}

// The owner sent the outbox's command.
inline void staSent(Sta &s, uint64_t nowMs)
{
  if (s.outLength >= kWmiCmdHeaderBytes) {
    const uint32_t cmd = wmiGet(s.out, 0) & kWmiCmdIdMask;
    if (cmd == kWmiCmdMgmtTxSend) {
      ++s.txQueued;
      if ((s.outStep == kStaAuth && !s.sae) || s.outStep == kStaAssoc)
        s.deadline = nowMs + uint64_t(s.options.frameWaitMs) * (s.outStep == kStaAuth ? 1u : 2u);
    }
    // A blocked PEER_CREATE can be cancelled while the VDEV is already running.
    if (cmd == kWmiCmdPeerCreate && s.outStep == kStaPeerCreate) s.peerCreated = true;
    if (cmd == kWmiCmdVdevStart && s.outStep == kStaVdevStart) {
      s.vdevStartSent = true;
      s.deadline = nowMs + s.options.stepMs;
    }
  }
  s.outLength = 0;
  s.sentAt = nowMs;
  s.pace = nowMs + s.options.paceMs;
  s.lastCommandStep = uint32_t(s.outStep);
  ++s.commands;
}

// The owner wants the join to end (a suspend, the level's deadline): the teardown runs from wherever the machine is. A
// suspend has little time: `answerWaitMs` then bounds each answer the teardown waits for.
inline void staStop(Sta &s, uint64_t nowMs, uint32_t answerWaitMs = 0)
{
  if (answerWaitMs) s.options.stepMs = answerWaitMs;
  if (s.step == kStaDone || s.step == kStaStopped) return;
  s.stopAsked = true;
  // A failed candidate may already be draining. Keep its phase, but forbid
  // advanceCandidate from starting another authentication after a user stop.
  if (s.step == kStaTeardown) return;
  if (!s.error) s.error = kStaErrStopped;
  s.failedStep = s.step;
  stadetail::fail(s, s.error, nowMs);
}

inline bool staFinished(const Sta &s) { return s.step == kStaDone || s.step == kStaStopped; }

// Apple80211 GET21: an explicit stop must not expose the previous join's
// retained success flags. Cancellation is terminal2; a new accepted profile
// generation overrides the old stop with pending0 before staBegin consumes it.
inline uint32_t staAppleAssociateResult(const Sta &s, bool newRequest = false)
{
  if (newRequest) return 0;
  if (s.stopAsked) return 2;
  if (s.nextCandidate) return 0;
  if (s.error && (s.step == kStaTeardown || staFinished(s)))
    return s.error == kStaErrTimeout || s.error == kStaErrNoAnswer ? 9u : 2u;
  if (!s.assocAnswered) return 0;
  if (s.assocStatus != kDot11StatusSuccess || s.disconnect) return 2u;
  return s.vdevUp && s.authorized ? 1u : 0u;
}

inline bool staQueueSaeAuthTx(Sta &s, const uint8_t *body, uint32_t bodyLength, uint64_t nowMs)
{
  if (!s.sae || s.step != kStaAuth || s.authAnswered || s.outLength || !body || bodyLength < kDot11AuthBodyBytes ||
      bodyLength > kDot11AuthBodyMax || !s.env.ownMac)
    return false;
  const StaDma &d = s.env.frame[kStaFrameAuth];
  const uint32_t length = dot11BuildAuthRaw(d.va, d.bytes, s.env.ownMac, s.bssid, ++s.seq, body, bodyLength);
  if (!length || !stadetail::postFrame(s, kStaFrameAuth, length, kDot11Auth)) return false;
  for (uint32_t i = 0; i < bodyLength; ++i) s.saeLastBody[i] = body[i];
  s.saeLastLen = bodyLength;
  s.saeTries = 1;
  s.saeRetryAt = nowMs + s.options.frameWaitMs;
  s.frameOut = true;
  const uint64_t next = nowMs + 4000u, cap = s.stepAt + 15000u;
  s.deadline = next < cap ? next : cap;
  return true;
}

inline bool staSaeComplete(Sta &s, bool ok, bool usedH2e, uint16_t status, uint64_t nowMs, const uint8_t *pmkid = nullptr)
{
  if (!s.sae || s.step != kStaAuth || s.authAnswered) return false;
  bipdetail::wipeBytes(s.saeLastBody, sizeof s.saeLastBody);
  s.saeLastLen = 0;
  s.saeTries = 0;
  s.saeRetryAt = 0;
  s.authAnswered = true;
  s.authStatus = status;
  s.authMs = nowMs >= s.stepAt ? uint32_t(nowMs - s.stepAt) : 0;
  stadetail::say(s, kStaRepAuthAnswer, status, s.authMs);
  if (!ok) {
    stadetail::failCandidate(s, kStaErrAuthRefused, nowMs);
    return true;
  }
  s.saeH2e = usedH2e;
  if (pmkid) {
    for (unsigned i = 0; i < 16u; ++i) s.saePmkid[i] = pmkid[i];
    s.saePmkidSet = true;
  } else {
    bipdetail::wipeBytes(s.saePmkid, sizeof s.saePmkid);
    s.saePmkidSet = false;
  }
  s.tries = 0;
  s.frameOut = false;
  stadetail::enter(s, kStaAssoc, nowMs, s.options.frameWaitMs * 2);
  return true;
}

inline bool staTxComplete(Sta &s, const MgmtTxComplete &c)
{
  if (s.step == kStaIdle || staFinished(s)) return false;
  if ((c.descId & 0xff000000u) == kSaQueryDescBase) {
    if (s.saQuery.active && !(c.descId & kSaQueryDescAnswer) &&
        uint16_t(c.descId - s.saQuery.firstId) < s.saQuery.sent && c.status == kWmiMgmtTxStatusOk)
      ++s.saQuery.acked;
    return true;
  }
  if (!c.descId || c.descId > s.descId) return false;
  ++s.txCompletions;
  if (c.status == kWmiMgmtTxStatusOk) ++s.txAcked;
  s.txLastStatus = c.status;
  stadetail::say(s, kStaRepTxStatus, c.descId, c.status);
  return true;
}

// Use only the current event. Scan entries merge observations across channels and can predate VDEV_START.
inline StaSyncResult staJoinFrameResult(const Sta &s, const WmiMgmtRx &rx)
{
  using namespace stadetail;
  const uint8_t *f = rx.frame;
  constexpr unsigned fixed = kDot11HeaderBytes + kDot11BeaconFixedBytes;
  if (!f || !rx.bytes) return kSyncMalformed;
  if (rx.status & (kWmiRxStatusBad | kWmiRxStatusErrMic)) return kSyncBadStatus;
  if (f[0] != kDot11SubtypeBeacon && f[0] != kDot11SubtypeProbeResponse) return kSyncOtherMgmt;
  if (rx.bytes < fixed || (f[1] & 3u)) return kSyncMalformed;
  if (!sameMac(f + 10, s.bssid) || !sameMac(f + 16, s.bssid)) return kSyncWrongAp;
  if (f[0] == kDot11SubtypeProbeResponse) {
    if (!s.env.ownMac || !sameMac(f + 4, s.env.ownMac)) return kSyncWrongRecipient;
  } else {
    for (unsigned i = 4; i < 10; ++i) if (f[i] != 0xff) return kSyncWrongRecipient;
  }
  if ((!rx.freq && !rx.channel) || (rx.freq && rx.freq != s.choice.freq) ||
      (rx.channel && rx.channel != s.choice.channel)) return kSyncWrongChannel;
  const uint8_t cap = f[kDot11HeaderBytes + 10];
  if (!(cap & kDot11CapEss) || !(f[kDot11HeaderBytes + 8] | f[kDot11HeaderBytes + 9])) return kSyncMalformed;
  if (bool(cap & kDot11CapPrivacy) != s.rsn) return kSyncSecurity;
  bool named = false;
  ScanSecurity security{};
  for (uint32_t pos = fixed; pos < rx.bytes;) {
    if (rx.bytes - pos < 2) return kSyncMalformed;
    const uint8_t id = f[pos], n = f[pos + 1];
    pos += 2;
    if (n > rx.bytes - pos) return kSyncMalformed;
    const uint8_t *body = f + pos;
    if (id == kDot11ElementSsid) {
      if (named) return kSyncMalformed;
      if (!n || n != s.ssidLength) return kSyncWrongName;
      for (unsigned i = 0; i < n; ++i) if (body[i] != s.ssid[i]) return kSyncWrongName;
      named = true;
    } else if (id == kDot11ElementDsParams || id == kDot11ElementHtOperation) {
      if (!n || (id == kDot11ElementDsParams && n != 1)) return kSyncMalformed;
      if (body[0] != s.choice.channel) return kSyncWrongChannel;
    } else if (id == kDot11ElementRsn) {
      if (security.rsn || n < 18 || body[0] != 1 || body[1]) return kSyncMalformed;
      wmiParseRsn(security, body, n);
    }
    pos += n;
  }
  if (!named) return kSyncWrongName;
  if (security.truncated) return kSyncMalformed;
  if (security.rsn != s.rsn || (s.rsn && (security.groupCipher != s.groupCipher || !(security.pairwise & (1u << s.pairwise)) ||
      !(security.akm & (1u << s.akm)) || ((security.rsnCaps & kRsnCapMfpRequired) && !s.pmf) ||
      (s.pmf && security.groupMgmtCipher && security.groupMgmtCipher != kRsnCipherBip &&
       security.groupMgmtCipher != kRsnCipherBipGmac128 && security.groupMgmtCipher != kRsnCipherBipGmac256)))) return kSyncSecurity;
  return kSyncMatched;
}

// An event of the firmware's message interface: true when it was the join's (the owner then gives it to nobody else).
// Management frames that are not the join's (beacons, other networks' frames) are left to the owner's scan list.
inline bool staOnEvent(Sta &s, uint32_t id, const uint8_t *payload, uint32_t length, uint64_t nowMs)
{
  using namespace stadetail;
  if (s.step == kStaIdle || s.step == kStaDone || s.step == kStaStopped) return false;
  ++s.events;
  switch (id) {
  case kWmiEvtVdevStartResp: {
    VdevStartResp r;
    if (!assocParseVdevStartResp(r, payload, length)) {
      ++s.startMalformed;
      return false;
    }
    if (r.vdevId != s.options.vdevId) return false;
    if (s.step != kStaVdevStart || !s.vdevStartSent || s.outLength || s.lastCommandStep != kStaVdevStart ||
        nowMs < s.sentAt || nowMs > s.deadline) {
      ++s.startOutsideWindow;
      return true;
    }
    if (r.respType != kWmiVdevRespStart) {
      ++s.startWrongType;
      return true;
    }
    s.startResp = r;
    say(s, kStaRepStartResp, r.status, uint32_t(nowMs - s.sentAt));
    if (r.status != kWmiVdevStartOk) {
      failCandidate(s, kStaErrStartRefused, nowMs);
      return true;
    }
    s.vdevStarted = true;
    s.vdevStartedAt = nowMs;
    s.tries = 0;
    s.frameOut = false;
    if (s.options.qwzOrder) {
      enter(s, kStaPeerCreate, nowMs, s.options.stepMs + s.options.authDelayMs);
    } else {
      if (s.options.authDelayMs && s.pace < nowMs + s.options.authDelayMs) s.pace = nowMs + s.options.authDelayMs;
      awaitAuthentication(s, nowMs);
    }
    return true;
  }
  case kWmiEvtMgmtTxCompletion: {
    MgmtTxComplete c;
    if (!assocParseMgmtTxComplete(c, payload, length)) return false;
    return staTxComplete(s, c);
  }
  case kWmiEvtMgmtRx: {
    WmiMgmtRx rx;
    const bool parsed = wmiParseMgmtRx(rx, payload, length);
    // Latch a valid early beacon without skipping the peer map or any REO commands.
    const bool waiting = s.choice.found && !s.syncMatched &&
                         (s.step == kStaJoinSync || (staQwzPeerSetup(s) && s.options.waitForJoinFrame));
    const bool inWindow = nowMs >= s.vdevStartedAt && nowMs <= s.vdevStartedAt + s.options.stepMs;
    StaSyncResult result = kSyncOtherMgmt;
    if (waiting) {
      StaSyncRx &stats = s.syncRx;
      const uint32_t elapsed = nowMs >= s.vdevStartedAt ? uint32_t(nowMs - s.vdevStartedAt) : 0;
      if (!stats.events++) stats.firstEventMs = elapsed;
      result = !inWindow ? kSyncOutsideWindow : !parsed ? kSyncMalformed : staJoinFrameResult(s, rx);
      ++stats.result[result];
      if (inWindow && parsed && !(rx.status & (kWmiRxStatusBad | kWmiRxStatusErrMic)) && rx.bytes >= kDot11HeaderBytes &&
          (rx.frame[0] == kDot11SubtypeBeacon || rx.frame[0] == kDot11SubtypeProbeResponse) &&
          sameMac(rx.frame + 10, s.bssid) && sameMac(rx.frame + 16, s.bssid)) {
        if (!stats.targets++) stats.firstTargetMs = elapsed;
      }
    }
    if (!parsed) return false;
    const Dot11Answer a = s.choice.found ? dot11Classify(rx.frame, rx.bytes, s.env.ownMac, s.bssid) : Dot11Answer{};
    if (rx.status & kWmiRxStatusBad) {
      if (!(rx.status & kWmiRxStatusErrCrc) && s.step == kStaAssociated && a.fromBssid && a.toUs &&
          (a.kind == kDot11AnsDeauth || a.kind == kDot11AnsDisassoc))
        sayRefused(s, kStaRefusedUnread, rx.status);
      return false;
    }
    ++s.mgmtSeen;
    if (!s.choice.found) return false;
    if (saQueryHeard(s, rx.frame, rx.bytes)) {
      ++s.mgmtOurs;
      return true;
    }
    if (waiting && inWindow && (rx.frame[0] == kDot11SubtypeBeacon || rx.frame[0] == kDot11SubtypeProbeResponse)) {
      ++s.syncFrames;
      if (result == kSyncMatched) {
        s.syncMatched = rx.frame[0];
        say(s, kStaRepJoinSync, s.syncMatched, uint32_t(nowMs - s.vdevStartedAt));
        if (s.step == kStaJoinSync) awaitAuthentication(s, nowMs);
      }
      return false;   // keep the scan list's normal processing of this event
    }
    if (!a.fromBssid || a.kind == kDot11AnsNone || a.kind == kDot11AnsOther) {
      ++s.mgmtOthers;
      return false;   // a beacon or someone else's: the scan list's
    }
    if (a.kind == kDot11AnsAuth && a.toUs && (s.sae || a.authSeq == kDot11AuthRespSeq)) {
      if (s.sae && a.authAlg != kDot11AuthSae) return true;
      ++s.mgmtOurs;
      if (s.step != kStaAuth || s.authAnswered) return true;
      if (s.sae) {
        s.saeRetryAt = 0;   // peer answered; stop air retransmission of our last SAE frame
        const uint64_t next = nowMs + 4000u, cap = s.stepAt + 15000u;
        s.deadline = next < cap ? next : cap;
        if (s.onSaeRx && rx.bytes >= kDot11HeaderBytes + kDot11AuthBodyBytes)
          s.onSaeRx(s.ctx, rx.frame + kDot11HeaderBytes, rx.bytes - kDot11HeaderBytes);
        return true;
      }
      if (s.lastCommandStep != kStaAuth) return true;
      s.authAnswered = true;
      s.authStatus = a.status;
      s.authMs = uint32_t(nowMs - s.sentAt);
      say(s, kStaRepAuthAnswer, a.status, s.authMs);
      if (a.status != kDot11StatusSuccess) {
        failCandidate(s, kStaErrAuthRefused, nowMs);
        return true;
      }
      s.tries = 0;
      s.frameOut = false;
      enter(s, kStaAssoc, nowMs, s.options.frameWaitMs * 2);
      return true;
    }
    if (a.kind == kDot11AnsAssoc && a.toUs) {
      ++s.mgmtOurs;
      if (s.step != kStaAssoc || s.assocAnswered || s.lastCommandStep != kStaAssoc) return true;
      s.assocAnswered = true;
      s.assocStatus = a.status;
      s.assocMs = uint32_t(nowMs - s.sentAt);
      s.assocAnswer = a;
      say(s, kStaRepAssocAnswer, a.status, a.aid);
      if (a.status != kDot11StatusSuccess) {
        failCandidate(s, kStaErrAssocRefused, nowMs);
        return true;
      }
      s.aid = a.aid;
      s.assocCapability = a.capability;
      enter(s, kStaPeerAssoc, nowMs, s.options.stepMs);
      if (s.phy.kind == kPhyHe) {
        // Set HE MU mode before WMI_PEER_ASSOC (ath12k_bss_assoc, mac.c:3728-3787, 3988-3995).
        s.heMuSent = true;
        s.peerAssocSent = false;
        const uint32_t vdev = s.options.vdevId, mu = s.phy.heMuMode;
        if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) {
              return assocBuildVdevSetParam(w, b, c, vdev, kWmiVdevParamSetHeMuMode, mu);
            }))
          fail(s, kStaErrBuild, nowMs);
      } else {
        s.peerAssocSent = true;
        if (!postPeerAssoc(s)) fail(s, kStaErrBuild, nowMs);
      }
      return true;
    }
    if ((a.kind == kDot11AnsDeauth || a.kind == kDot11AnsDisassoc) && (a.toUs || a.broadcast)) {
      if (!staPmfEndAllowed(s, rx.frame, rx.bytes, a)) {
        endRefused(s, a, nowMs);
        return true;
      }
      ++s.mgmtOurs;
      if (!s.sae && (s.step == kStaAuth || s.step == kStaAssoc) && s.tries < s.options.frameTries) {
        s.frameOut = false;
        s.authAnswered = false;
        s.pace = nowMs + 120;
        if (s.step == kStaAssoc) enter(s, kStaAuth, nowMs, s.options.frameWaitMs);
        return true;
      }
      if (s.disconnect) return true;
      s.disconnect = a.kind == kDot11AnsDeauth ? kStaDiscDeauth : kStaDiscDisassoc;
      s.disconnectReason = a.reason;
      s.disconnectMs = s.associatedAt ? uint32_t(nowMs - s.associatedAt) : 0;
      say(s, kStaRepDisconnect, s.disconnect, a.reason);
      if (s.step == kStaAssociated) beginTeardown(s, nowMs);
      else if (s.step != kStaTeardown) failCandidate(s, kStaErrDisconnected, nowMs);
      return true;
    }
    ++s.mgmtOthers;
    return false;
  }
  case kWmiEvtPeerAssocConf: {
    PeerAssocConf c;
    if (!assocParsePeerAssocConf(c, payload, length) || c.vdevId != s.options.vdevId) return false;
    if (s.step == kStaPeerAssoc && !s.peerAssocConf) {
      s.peerAssocConf = true;
      say(s, kStaRepPeerAssocConf, 1, uint32_t(nowMs - s.sentAt));
    }
    return true;
  }
  case kWmiEvtPeerStaKickout: {
    PeerKickout k;
    if (!assocParseKickout(k, payload, length) || !s.choice.found || !sameMac(k.peer, s.bssid)) return false;
    if (!s.disconnect && (s.step == kStaAssociated || s.step == kStaAuthorize || s.step == kStaVdevUp)) {
      if (!s.options.kickoutEnds) {   // reported, the association kept: a dead link ends by the beacon miss or a deauthentication
        ++s.kickouts;
        s.lastKickoutReason = k.reason;
        say(s, kStaRepKickoutKept, k.reason, s.kickouts);
        return true;
      }
      loseAssociation(s, kStaDiscKickout, k.reason, nowMs);
    }
    return true;
  }
  case kWmiEvtRoam: {
    RoamEvent r;
    if (!assocParseRoam(r, payload, length) || r.vdevId != s.options.vdevId) return false;
    if (r.reason == kWmiRoamReasonBeaconMiss && !s.disconnect && s.step == kStaAssociated)
      loseAssociation(s, kStaDiscBeaconMiss, r.reason, nowMs);
    return true;
  }
  case kWmiEvtVdevStopped: {
    uint32_t vdev = 0;
    if (!assocParseVdevStopped(vdev, payload, length) || vdev != s.options.vdevId) return false;
    s.vdevStopped = true;
    return true;
  }
  case kWmiEvtPeerDeleteResp: {
    uint32_t vdev = 0;
    uint8_t peer[6] = {};
    if (!assocParsePeerDeleteResp(vdev, peer, payload, length) || vdev != s.options.vdevId) return false;
    if (s.choice.found && sameMac(peer, s.bssid)) s.peerDeleted = true;
    return true;
  }
  case kWmiEvtScan: {
    WmiScanEvent ev;
    if (!wmiParseScanEvent(ev, payload, length) || !s.scanAsked || ev.scanId != s.scanId) return false;
    if (ev.type & (kWmiScanEvCompleted | kWmiScanEvDequeued | kWmiScanEvStartFailed)) s.scanDone = true;
    return true;
  }
  default:
    return false;
  }
}

// Track AP group frames seen by the data path per turn (ref: erhai 9ecc7cc8).
inline void staGroupFrames(Sta &s, uint32_t read, uint32_t missed, uint32_t keyIndex, uint64_t nowMs)
{
  StaGroupWatch &g = s.group;
  if (s.step != kStaAssociated || !g.keyed) return;
  if (read) {
    // Frames arriving before the first decrypted group frame under a key (during an ordinary rekey)
    // must not poison the VLAN guard counter.
    if (g.read) g.others += g.missed + missed;
    g.missed = 0;
    g.read = true;
    return;
  }
  if (!missed || !g.read) return;
  if (!g.missed) g.since = nowMs;
  g.missed += missed;
  if (!g.said) {
    g.said = true;
    stadetail::say(s, kStaRepGroupMissed, keyIndex, 0);
  }
  if (!g.read || g.others >= kGroupMissedFrames || g.missed < kGroupMissedFrames || nowMs - g.since < kGroupMissedMs ||
      (s.groupLostAt && nowMs - s.groupLostAt < kGroupHoldOffMs))
    return;
  s.groupLostAt = nowMs;
  stadetail::say(s, kStaRepGroupLost, g.missed, uint32_t(nowMs - g.since));
  stadetail::loseAssociation(s, kStaDiscGroupKey, kDot11ReasonGroupKeyTimeout, nowMs);
}

// One turn: the step's own progress, its deadline, the next command into the outbox. Returns the step.
inline int staRun(Sta &s, uint64_t nowMs)
{
  using namespace stadetail;
  if (s.step == kStaIdle || staFinished(s)) return s.step;
  // A blocked delete/stop command cannot drain its outbox. Respect the existing
  // teardown deadline without calling fail(), which would restart teardown.
  if (s.step == kStaTeardown && s.outLength && nowMs > s.deadline) {
    if (!s.error) {
      s.failedStep = kStaTeardown;
      s.error = kStaErrTimeout;
    }
    s.outLength = 0;
    s.nextCandidate = false;
    s.step = kStaStopped;
    if (s.note) s.note(s.ctx, s.step, staStepName(s.step));
    return s.step;
  }
  if (s.outLength) {
    // a command is still waiting for the transport; only a step's deadline moves the machine meanwhile
    if (s.step == kStaAssociated) s.saQuery.nextAt = nowMs + kSaQueryRetryMs;
    else if (nowMs > s.deadline + s.options.stepMs && s.step != kStaTeardown) fail(s, kStaErrTimeout, nowMs);
    return s.step;
  }
  const bool paced = nowMs >= s.pace;
  switch (s.step) {
  case kStaProfileWait:
    if (s.profileSet) {
      enter(s, kStaChoose, nowMs, s.options.stepMs);
      break;
    }
    if (nowMs > s.deadline) fail(s, kStaErrNoProfile, nowMs);
    break;
  case kStaChoose: {
    uint32_t total = 0, radar = 0, hidden = 0;
    const uint32_t cap = s.options.maxCandidates && s.options.maxCandidates < kStaCandidatesMax ? s.options.maxCandidates
                                                                                                  : kStaCandidatesMax;
    if (s.options.scanFirst && !s.scanFirstDone) {   // a rejoin after an end that was not ours: the list is refreshed first
      s.scanFirstDone = true;
      WmiScanRequest req;
      if (fastRejoinCacheMatchesProfile(s.options.fastRejoin, s.ssid, s.ssidLength, s.security,
                                        s.bssidPref, s.bssidGiven) &&
          fastRejoinPlanDirectedProbe(s.options.fastRejoin, kFastRejoinScanId, s.options.vdevId, req, s.env.chanList)) {
        s.fastRejoinProbing = true;
        s.fastRejoinAttempted = true;
        s.scanId = req.scanId;
        s.scanAsked = true;
        s.scanDone = false;
        say(s, kStaRepScanPlan, 0, 4u | (req.channelCount << 8));   // kind 4: directed single-channel fast rejoin probe
        enter(s, kStaRescan, nowMs, kFastRejoinProbeMs);
        if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return wmiBuildStartScan(w, b, c, req); }))
          fail(s, kStaErrBuild, nowMs);
        break;
      }
      const uint32_t kind = planScan(s, 0, req);
      s.scanId = req.scanId;
      s.scanAsked = true;
      s.scanDone = false;
      say(s, kStaRepScanPlan, 0, kind | req.channelCount << 8);
      enter(s, kStaRescan, nowMs, s.options.scanWaitMs);
      if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return wmiBuildStartScan(w, b, c, req); }))
        fail(s, kStaErrBuild, nowMs);
      break;
    }
    s.candCount = chooseAll(s, s.cand, cap, total, radar, hidden);
    s.hiddenSeen = hidden;
    s.candAt = 0;
    if (!s.candCount) {
      renew(s.choice);
      s.choice.candidates = total;
      s.choice.excludedRadar = radar;
      if (s.rescansDone < s.options.rescans) {
        WmiScanRequest req;
        const uint32_t kind = planScan(s, s.rescansDone, req);
        s.scanId = req.scanId;
        s.scanAsked = true;
        s.scanDone = false;
        ++s.rescansDone;
        say(s, kStaRepScanPlan, s.rescansDone, kind | req.channelCount << 8);
        enter(s, kStaRescan, nowMs, s.options.scanWaitMs);
        if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return wmiBuildStartScan(w, b, c, req); }))
          fail(s, kStaErrBuild, nowMs);
        break;
      }
      fail(s, kStaErrNotFound, nowMs);
      break;
    }
    if (!takeCandidate(s)) {
      fail(s, kStaErrSecurity, nowMs);
      break;
    }
    say(s, kStaRepChosen, s.choice.index, s.choice.candidates);
    say(s, kStaRepCandidate, s.candAt + 1, s.choice.cls);
    if (s.options.flags & kStaFlagNoJoin) {
      s.step = kStaDone;
      if (s.note) s.note(s.ctx, kStaDone, "done (piano-wifi-l7 bit 7: the network was chosen, nothing joined)");
      break;
    }
    if (!s.env.ownMac || !s.env.frame[kStaFrameAuth].va || !s.env.frame[kStaFrameAssoc].va ||
        s.env.frame[kStaFrameAssoc].bytes < 256 ||
        ((s.options.flags & kStaFlagPeerData) && (!s.env.reoq.va || s.env.reoq.bytes < kStaReoqBytes))) {
      fail(s, kStaErrMemory, nowMs);
      break;
    }
    if (s.options.flags & kStaFlagParams) {
      s.paramsSent = 0;
      enter(s, kStaParams, nowMs, s.options.stepMs * 2);
    } else {
      beginCandidateSetup(s, nowMs);
    }
    break;
  }
  case kStaRescan:
    if (s.scanDone || nowMs > s.deadline) {
      if (s.fastRejoinProbing) {
        s.fastRejoinProbing = false;
        s.scanAsked = false;
        if (s.env.scan && fastRejoinTargetHeard(*s.env.scan, s.options.fastRejoin, s.options.fastRejoinMinRound)) {
          s.fastRejoinHit = true;
          say(s, kStaRepScanDone, 0, s.env.scan->count);
          enter(s, kStaChoose, nowMs, s.options.stepMs);
          break;
        }
        // Target AP did not respond within the directed probe window: clear fast cache and fall back to full-band scan.
        s.fastRejoinFallback = true;
        fastRejoinCacheClear(s.options.fastRejoin);
        WmiScanRequest req;
        const uint32_t kind = planScan(s, 0, req);
        s.scanId = req.scanId;
        s.scanAsked = true;
        s.scanDone = false;
        say(s, kStaRepScanPlan, 0, kind | req.channelCount << 8);
        enter(s, kStaRescan, nowMs, s.options.scanWaitMs);
        if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return wmiBuildStartScan(w, b, c, req); }))
          fail(s, kStaErrBuild, nowMs);
        break;
      }
      say(s, kStaRepScanDone, s.rescansDone, s.env.scan ? s.env.scan->count : 0);
      s.scanAsked = false;
      enter(s, kStaChoose, nowMs, s.options.stepMs);
    }
    break;
  case kStaParams:
    if (!paced) break;
    if (s.refreshNss) {
      if (!postParam(s, kNssParamIndex)) fail(s, kStaErrBuild, nowMs);
      else s.refreshNss = false;
      break;
    }
    if (s.paramsSent < paramCount(s)) {
      if (!postParam(s, s.paramsSent)) fail(s, kStaErrBuild, nowMs);
      else ++s.paramsSent;
      break;
    }
    beginCandidateSetup(s, nowMs);
    break;
  case kStaPeerCreate:
    if (!paced || (s.options.qwzOrder && nowMs < s.vdevStartedAt + s.options.authDelayMs)) break;
    if (!s.peerCreated) {
      const uint32_t vdev = s.options.vdevId;
      const uint8_t *peer = s.bssid;
      if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildPeerCreate(w, b, c, vdev, peer); })) {
        fail(s, kStaErrBuild, nowMs);
        break;
      }
      break;
    }
    if ((s.options.flags & kStaFlagPeerMap) && s.env.htt) enter(s, kStaPeerMap, nowMs, s.options.stepMs);
    else if (s.options.flags & kStaFlagPeerData) enter(s, kStaPeerData, nowMs, s.options.stepMs * 3);
    else afterPeerSetup(s, nowMs);
    break;
  case kStaPeerMap: {
    const HttPeerMap *p = s.env.htt ? httPeerMapOf(*s.env.htt, s.options.vdevId, s.bssid) : nullptr;
    if (p || nowMs > s.deadline) {
      if (p) {
        s.peerMapped = true;
        s.peerId = p->peerId;
        s.hwPeerId = p->hwPeerId;
        say(s, kStaRepPeerMap, p->peerId, p->hwPeerId);
      } else {
        say(s, kStaRepPeerMap, 0xffffffffu, 0xffffffffu);   // not named in time: the join goes on (the log says so)
      }
      if (s.options.flags & kStaFlagPeerData) enter(s, kStaPeerData, nowMs, s.options.stepMs * 3);
      else afterPeerSetup(s, nowMs);
    }
    break;
  }
  case kStaPeerData: {
    if (!paced) break;
    const uint32_t vdev = s.options.vdevId;
    const uint8_t *peer = s.bssid;
    if (!s.routingSent) {
      const uint32_t value = kDpRxHashEnable | kDpReoDestRing << 1;
      if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) {
            return assocBuildPeerSetParam(w, b, c, vdev, peer, kWmiPeerParamDefaultRouting, value);
          }))
        fail(s, kStaErrBuild, nowMs);
      s.routingSent = true;
      break;
    }
    if (s.tidsSent < kStaTids) {
      const uint32_t tid = s.tidsSent;
      uint8_t *q = s.env.reoq.va + reoqOffset(tid);
      reoQueueInit(q, tid, 1, 0);
      const uint64_t bus = s.env.reoq.bus + reoqOffset(tid);
      if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) {
            return assocBuildReorderQueueSetup(w, b, c, vdev, peer, tid, bus, 1);
          }))
        fail(s, kStaErrBuild, nowMs);
      ++s.tidsSent;
      break;
    }
    afterPeerSetup(s, nowMs);
    break;
  }
  case kStaVdevStart:
    if ((s.options.flags & kStaFlagNssChainParams) && !s.nssChainSent) {
      if (!paced) break;
      const uint32_t vdev = s.options.vdevId;
      const WmiVdevNss nss = s.options.vdevNss;
      if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) {
            return assocBuildVdevNssChainParams(w, b, c, vdev, nss);
          })) {
        fail(s, kStaErrBuild, nowMs);
        break;
      }
      s.nssChainSent = true;
      break;
    }
    if ((s.options.flags & kStaFlagCustomAggrSize) && s.aggrSent < 2) {
      if (!paced) break;
      const uint32_t vdev = s.options.vdevId;
      const uint32_t extFlag = s.env.svcAggrFlag ? kWmiAggrFlagExt : 0u;
      const bool amsdu = s.aggrSent == 1;
      const uint32_t size = amsdu ? 0u : kWmiKiwiAmpduAggrSize;
      const uint32_t flags = extFlag | (amsdu ? kWmiAggrFlagAmsdu : 0u);
      if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) {
            return assocBuildVdevCustomAggrSize(w, b, c, vdev, size, size, flags);
          })) {
        fail(s, kStaErrBuild, nowMs);
        break;
      }
      ++s.aggrSent;
      break;
    }
    if (!s.vdevStartSent) {
      if (!paced) break;
      if (!postVdevStart(s)) {
        fail(s, kStaErrBuild, nowMs);
        break;
      }
      // Bound the outbox wait. staSent starts the response window on transport acceptance.
      s.deadline = nowMs + s.options.stepMs;
      break;
    }
    if (nowMs > s.deadline) fail(s, kStaErrTimeout, nowMs);
    break;
  case kStaJoinSync:
    if (nowMs > s.vdevStartedAt + s.options.stepMs) {
      say(s, kStaRepJoinSync, 0, uint32_t(nowMs - s.vdevStartedAt));
      failCandidate(s, kStaErrTimeout, nowMs);
    }
    break;
  case kStaAuth:
  case kStaAssoc: {
    const bool auth = s.step == kStaAuth;
    if (auth && s.sae) {
      if (s.saeRetryAt && nowMs >= s.saeRetryAt && s.saeLastLen && !s.outLength && !s.authAnswered) {
        if (s.saeTries < s.options.frameTries) {
          const StaDma &d = s.env.frame[kStaFrameAuth];
          const uint32_t length = dot11BuildAuthRaw(d.va, d.bytes, s.env.ownMac, s.bssid, ++s.seq, s.saeLastBody, s.saeLastLen);
          if (length && postFrame(s, kStaFrameAuth, length, kDot11Auth)) {
            ++s.saeTries;
            ++s.saeRetries;
            s.saeRetryAt = nowMs + s.options.frameWaitMs;
            say(s, kStaRepTry, uint32_t(kStaAuth), s.saeTries);
          } else {
            s.saeRetryAt = 0;
          }
        } else {
          s.saeRetryAt = 0;
        }
      }
      if (nowMs > s.deadline) failCandidate(s, kStaErrNoAnswer, nowMs);
      break;
    }
    if (!s.frameOut) {
      if (!paced) break;
      if (s.tries >= s.options.frameTries) {
        failCandidate(s, kStaErrNoAnswer, nowMs);
        break;
      }
      ++s.tries;
      say(s, kStaRepTry, uint32_t(s.step), s.tries);
      if (!(auth ? postAuth(s) : postAssoc(s))) {
        fail(s, kStaErrBuild, nowMs);
        break;
      }
      s.frameOut = true;
      s.deadline = nowMs + (auth ? s.options.frameWaitMs : s.options.frameWaitMs * 2);
      break;
    }
    if (nowMs > s.deadline) s.frameOut = false;   // no answer in time: the next try
    break;
  }
  case kStaPeerAssoc:
    if (!s.peerAssocSent) {
      if (!paced) break;
      s.peerAssocSent = true;
      if (!postPeerAssoc(s)) fail(s, kStaErrBuild, nowMs);
      break;
    }
    if (s.peerAssocConf || nowMs > s.deadline) {
      if (!s.peerAssocConf) say(s, kStaRepPeerAssocConf, 0, uint32_t(nowMs - s.sentAt));
      enter(s, kStaVdevUp, nowMs, s.options.stepMs);
      const uint32_t vdev = s.options.vdevId, aid = s.aid;
      const uint8_t *bssid = s.bssid;
      if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildVdevUp(w, b, c, vdev, aid, bssid); }))
        fail(s, kStaErrBuild, nowMs);
    }
    break;
  case kStaVdevUp:
    // the command went out (the outbox is empty): the station is up
    s.vdevUp = true;
    s.associatedAt = nowMs;
    if (!s.rsn) {
      enter(s, kStaAuthorize, nowMs, s.options.stepMs);
      const uint32_t vdev = s.options.vdevId;
      const uint8_t *peer = s.bssid;
      if (!post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) {
            return assocBuildPeerSetParam(w, b, c, vdev, peer, kWmiPeerParamAuthorize, 1);
          }))
        fail(s, kStaErrBuild, nowMs);
      break;
    }
    enter(s, kStaAssociated, nowMs, s.options.holdMs);
    break;
  case kStaAuthorize:
    // Reachable only from kStaVdevUp when !s.rsn (open networks). Protected RSN associations stay
    // unauthorized here and are gated by PianoWifi.cpp level8Requests + netKeysCanAuthorize (PTK+GTK ACK epochs).
    if (!s.rsn) s.authorized = true;
    enter(s, kStaAssociated, nowMs, s.options.holdMs);
    break;
  case kStaAssociated:
    if (s.options.holdMs && nowMs > s.deadline) beginTeardown(s, nowMs);
    else saQueryTurn(s, nowMs);
    break;
  case kStaTeardown: {
    // In order, each piece only when what it undoes was done: our deauthentication (and a moment for it to leave), the station
    // down, the peer deleted (its answer waited for, bounded), the device stopped (the same). A piece the firmware does not
    // answer is reported and the teardown goes on.
    const uint32_t vdev = s.options.vdevId;
    const uint8_t *peer = s.bssid;
    if (!paced || (s.teardownWait && nowMs < s.teardownWait && !(s.tdPhase == 4 && s.peerDeleted) &&
                   !(s.tdPhase == 6 && s.vdevStopped)))
      break;
    switch (s.tdPhase) {
    case 0:
      s.tdPhase = 1;
      if (s.vdevUp && (!s.disconnect || s.disconnect == kStaDiscSaQuery || s.disconnect == kStaDiscGroupKey) &&
          (s.options.flags & kStaFlagDeauth) && s.env.frame[kStaFrameDeauth].va) {
        const StaDma &d = s.env.frame[kStaFrameDeauth];
        const bool protect = s.pmf && s.pmfTxProtected;
        uint64_t nextPn = s.txMgmtPn;
        const uint32_t length = dot11BuildDeauth(d.va, d.bytes, s.env.ownMac, s.bssid, ++s.seq, kDot11ReasonLeaving,
                                                 protect, protect ? &nextPn : nullptr);
        if (length && postFrame(s, kStaFrameDeauth, length, kDot11Deauth, protect)) {
          if (protect) s.txMgmtPn = nextPn;
          s.deauthSent = true;
          s.teardownWait = nowMs + 150;   // the frame leaves before the station goes down
          say(s, kStaRepTeardown, kStaTdDeauth, 1);
        }
      }
      break;
    case 1:
      s.tdPhase = 2;
      s.teardownWait = 0;
      if (s.vdevUp && post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildVdevDown(w, b, c, vdev); })) {
        s.downSent = true;
        say(s, kStaRepTeardown, kStaTdDown, 1);
      }
      break;
    case 2:
      s.tdPhase = 4;   // the peer's answer is waited for in phase 4
      if (s.peerCreated && post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildPeerDelete(w, b, c, vdev, peer); })) {
        s.peerDeleteSent = true;
        s.teardownWait = nowMs + s.options.stepMs;
      }
      break;
    case 4:
      if (s.peerDeleteSent) say(s, kStaRepTeardown, kStaTdPeerDelete, s.peerDeleted ? 1 : 0);
      s.teardownWait = 0;
      s.tdPhase = 6;   // the device's answer is waited for in phase 6
      if (s.vdevStartSent && post(s, [&](WmiWriter &w, uint8_t *b, uint32_t c) { return assocBuildVdevStop(w, b, c, vdev); })) {
        s.stopSent = true;
        s.teardownWait = nowMs + s.options.stepMs;
      }
      break;
    default:
      if (s.stopSent) say(s, kStaRepTeardown, kStaTdStop, s.vdevStopped ? 1 : 0);
      s.teardownWait = 0;
      if (s.nextCandidate && !s.stopAsked) {
        advanceCandidate(s, nowMs);
        break;
      }
      s.step = s.error ? kStaStopped : kStaDone;
      if (s.note) s.note(s.ctx, s.step, staStepName(s.step));
      break;
    }
    break;
  }
  default:
    break;
  }
  // a deadline of a step that waits for an answer (the start response and the frames have their own handling above)
  if (!staFinished(s) && s.step != kStaTeardown && s.step != kStaAssociated && s.step != kStaAuth && s.step != kStaAssoc &&
      s.step != kStaVdevStart && s.step != kStaProfileWait && s.step != kStaRescan && s.step != kStaPeerMap &&
      s.step != kStaPeerAssoc && nowMs > s.deadline + s.options.stepMs)
    fail(s, kStaErrTimeout, nowMs);
  return s.step;
}

}  // namespace pianowifi
