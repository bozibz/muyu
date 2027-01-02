// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 7: active directed-probe scan state machine for hidden SSIDs.
// Probes named SSIDs across active 5 GHz channels first, then active 2.4 GHz channels,
// using band-appropriate supported rate IEs (WifiSta.h stadetail::planDirected).
// Portable: the owner steps it with a clock, sends what it plans, and feeds WMI scan events.
#pragma once
#include "WifiSta.h"

namespace pianowifi {

// Error codes returned when a live scan ask cannot run: radio busy (EBUSY) or no scan ran (EIO).
constexpr int kLiveBusyError = 16, kLiveNoScanError = 5;   // EBUSY, EIO (Darwin)

struct NameScan {
  WmiScanName names[kScanNamesMax];   // SSIDs carried in active directed probes
  uint32_t nameCount = 0;
  uint32_t kind = 0;                  // current band: 1 = 5 GHz active, 2 = 2.4 GHz active, 0 = idle
  uint32_t scanId = 0;                // alternating kNameScanId / kNameScanId+1 to reject late events
  uint32_t count = 0;                 // scans sent since boot
  bool sent = false, done = false;
  uint64_t sentAt = 0;
  uint32_t ran = 0, refused = 0, late = 0;   // completed, start-refused, timed-out band scans
};

enum NameScanStep : uint32_t { kNameScanIdle = 0, kNameScanSend, kNameScanWait, kNameScanOver };

inline bool nameScanActive(const NameScan &n) { return n.kind != 0; }

// Copy up to kScanNamesMax valid (1..kSsidMax byte) SSIDs into the state machine and arm 5 GHz first.
inline void nameScanBegin(NameScan &n, const uint8_t (*names)[kSsidMax], const uint8_t *lengths, uint32_t count)
{
  n.nameCount = 0;
  for (WmiScanName &k : n.names) k = WmiScanName();
  for (uint32_t k = 0; k < count && n.nameCount < kScanNamesMax; ++k) {
    if (!lengths[k] || lengths[k] > kSsidMax) continue;
    WmiScanName &to = n.names[n.nameCount++];
    to.length = lengths[k];
    for (uint32_t i = 0; i < to.length; ++i) to.bytes[i] = names[k][i];
  }
  n.kind = n.nameCount ? 1u : 0u;
  n.sent = n.done = false;
  n.ran = n.refused = n.late = 0;
}

// Clear sensitive SSID bytes and return to idle.
inline void nameScanEnd(NameScan &n)
{
  for (WmiScanName &k : n.names) {
    bipdetail::wipeBytes(k.bytes, kSsidMax);
    k.length = 0;
  }
  n.nameCount = 0;
  n.kind = 0;
  n.sent = n.done = false;
}

// Advance one turn.
// - kNameScanSend: `req` holds the next active directed scan (5 GHz then 2.4 GHz); caller sends and calls nameScanSent/NotSent.
// - kNameScanWait: waiting for the active band scan to complete (bounded by `waitMs`).
// - kNameScanOver: all available bands finished; machine is cleared and idle.
inline NameScanStep nameScanRun(NameScan &n, const ChanList *chanList, uint32_t vdevId, uint32_t waitMs, uint64_t nowMs,
                                WmiScanRequest &req)
{
  if (!n.kind) return kNameScanIdle;
  if (n.sent) {
    if (!n.done && nowMs <= n.sentAt + waitMs) return kNameScanWait;
    if (!n.done) ++n.late;
    n.sent = false;
    ++n.kind;
  }
  for (; n.kind <= 2; ++n.kind) {
    renew(req);
    if (stadetail::planDirected(req, chanList, n.kind, n.names, n.nameCount) != n.kind) continue;   // no active channel in band
    req.scanId = kNameScanId + (n.count & 1u);
    req.requestorId = kWmiScanRequestorId;
    req.vdevId = vdevId;
    return kNameScanSend;
  }
  nameScanEnd(n);
  return kNameScanOver;
}

inline void nameScanSent(NameScan &n, const WmiScanRequest &req, uint64_t nowMs)
{
  n.scanId = req.scanId;
  n.sent = true;
  n.done = false;
  n.sentAt = nowMs;
  ++n.count;
}

inline void nameScanNotSent(NameScan &n)
{
  ++n.refused;
  ++n.kind;
}

// Consume WMI scan events belonging to kNameScanId / kNameScanId + 1.
inline bool nameScanEvent(NameScan &n, const WmiScanEvent &ev)
{
  if (ev.scanId != kNameScanId && ev.scanId != kNameScanId + 1) return false;
  if (!n.kind || !n.sent || n.done || ev.scanId != n.scanId) return true;
  if (ev.type & kWmiScanEvStartFailed) {
    ++n.refused;
    n.done = true;
  } else if (ev.type & kWmiScanEvCompleted) {
    ++n.ran;
    n.done = true;
  } else if (ev.type & kWmiScanEvDequeued) {
    n.done = true;
  }
  return true;
}

// Coalesced pending live scan requests from the Apple80211 front end (guarded by caller lock).
struct LiveAsks {
  uint32_t serial = 0, taken = 0, answered = 0;
  int result = 0;
  uint32_t count = 0;
  uint8_t length[kScanNamesMax] = {};
  uint8_t names[kScanNamesMax][kSsidMax] = {};
  uint32_t bgRide = 0, scanRide = 0;
};

inline void liveAsksWipe(LiveAsks &a)
{
  a.count = 0;
  for (uint32_t k = 0; k < kScanNamesMax; ++k) {
    a.length[k] = 0;
    bipdetail::wipeBytes(a.names[k], kSsidMax);
  }
}

// Queue a new ask (empty names => broadcast/all networks), coalescing unique SSIDs up to kScanNamesMax.
inline uint32_t liveAskAdd(LiveAsks &a, const uint8_t (*names)[kSsidMax], const uint8_t *lengths, uint32_t count)
{
  if (a.serial == a.taken) liveAsksWipe(a);
  for (uint32_t k = 0; k < count && a.count < kScanNamesMax; ++k) {
    if (!lengths[k] || lengths[k] > kSsidMax) continue;
    bool have = false;
    for (uint32_t j = 0; j < a.count && !have; ++j) {
      have = a.length[j] == lengths[k];
      for (uint32_t i = 0; i < lengths[k] && have; ++i) have = a.names[j][i] == names[k][i];
    }
    if (have) continue;
    a.length[a.count] = lengths[k];
    for (uint32_t i = 0; i < lengths[k]; ++i) a.names[a.count][i] = names[k][i];
    ++a.count;
  }
  return ++a.serial;
}

// Mark asks up to `upTo` complete with `result` (monotonically advancing); `all` completes every queued ask.
inline uint32_t liveAskEnd(LiveAsks &a, uint32_t upTo, int result, bool all = false)
{
  if (all) {
    upTo = a.taken = a.serial;
    a.bgRide = a.scanRide = 0;
    liveAsksWipe(a);
  }
  if (int32_t(upTo - a.answered) <= 0) return 0;
  a.answered = upTo;
  a.result = result;
  return upTo;
}

enum LiveStep : uint32_t {
  kLiveIdle = 0,
  kLiveBusy,
  kLiveRideScan,
  kLiveRideBg,
  kLiveArmBg,
  kLiveNames,
};

inline LiveStep liveAskTake(LiveAsks &a, bool mayScan, bool bgSent, bool scanActive, uint8_t (*names)[kSsidMax],
                            uint8_t *lengths, uint32_t &count, uint32_t &serial)
{
  const bool waiting = a.serial != a.taken;
  if (!mayScan) {
    if (!waiting && !a.bgRide && !a.scanRide) return kLiveIdle;
    liveAskEnd(a, 0, kLiveBusyError, true);
    return kLiveBusy;
  }
  if (!waiting) return kLiveIdle;
  if (!a.count) {
    if (scanActive) {
      a.scanRide = a.taken = a.serial;
      return kLiveRideScan;
    }
    a.bgRide = a.taken = a.serial;
    return bgSent ? kLiveRideBg : kLiveArmBg;
  }
  if (scanActive || bgSent) return kLiveIdle;
  count = a.count;
  for (uint32_t k = 0; k < kScanNamesMax; ++k) {
    lengths[k] = a.length[k];
    for (uint32_t i = 0; i < kSsidMax; ++i) names[k][i] = a.names[k][i];
  }
  serial = a.taken = a.serial;
  liveAsksWipe(a);
  return kLiveNames;
}

inline uint32_t liveAskBgEnded(LiveAsks &a, bool ran)
{
  const uint32_t ride = a.bgRide;
  a.bgRide = 0;
  return ride ? liveAskEnd(a, ride, ran ? 0 : kLiveNoScanError) : 0;
}

inline uint32_t liveAskScanEnded(LiveAsks &a, uint32_t serving, bool ran)
{
  const uint32_t upTo = a.scanRide && int32_t(a.scanRide - serving) > 0 ? a.scanRide : serving;
  a.scanRide = 0;
  return liveAskEnd(a, upTo, ran ? 0 : kLiveNoScanError);
}

}  // namespace pianowifi
