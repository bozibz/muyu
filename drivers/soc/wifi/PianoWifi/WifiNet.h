// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 8: the portable side of the network boundary (PianoWifiNet.h): the 802.1X port's messages read and built,
// the EAPOL frames wrapped and unwrapped, the keys' order (the pairwise key before the group key), the frame queues between
// the threads that hand frames in and the one that sends them, and the handshake's message numbers for the log. Nothing here
// locks, allocates or sleeps: the kext wraps each piece in its own lock (host tests: tests/net_host.cpp).
#pragma once
#include <stdint.h>
#include "PianoWifiNet.h"
#include "WifiDot11.h"
#include "WifiHw.h"

namespace pianowifi {

namespace netdetail {
inline void put16(uint8_t *at, uint32_t v)
{
  at[0] = uint8_t(v);
  at[1] = uint8_t(v >> 8);
}
inline void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
inline uint32_t get16(const uint8_t *at) { return uint32_t(at[0] | at[1] << 8); }
inline uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
inline void copy(uint8_t *to, const uint8_t *from, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) to[i] = from[i];
}
inline void wipe(volatile uint8_t *at, uint32_t n)
{
  for (uint32_t i = 0; i < n; ++i) at[i] = 0;
}
}  // namespace netdetail

constexpr uint32_t kNetHdrBytes = sizeof(piano_wifi_8021x_hdr);
static_assert(sizeof(piano_wifi_8021x_hdr) == 8, "the header's size is part of the boundary");
static_assert(sizeof(piano_wifi_8021x_link) == 164, "the link message's size is part of the boundary");
static_assert(sizeof(piano_wifi_8021x_eapol) == 12, "the EAPOL part's size is part of the boundary");
static_assert(sizeof(piano_wifi_8021x_auth) == 12, "the auth part's size is part of the boundary");
static_assert(kDot11AuthBodyMax == PIANO_WIFI_8021X_AUTH_MAX, "max SAE auth body matches socket limit");
static_assert(sizeof(piano_wifi_8021x_key) == 48, "the key message's size is part of the boundary");
static_assert(sizeof(piano_wifi_8021x_request) == 8, "the request's size is part of the boundary");
static_assert(sizeof(piano_wifi_8021x_result) == 12, "the result's size is part of the boundary");
static_assert(sizeof(piano_wifi_8021x_profile) == 108, "the profile message's size is part of the boundary");

// ---------------------------------------------------------------------------------------------- the client's requests
enum NetRequestKind : uint32_t {
  kNetReqNone = 0, kNetReqEapol, kNetReqKey, kNetReqAuthorize, kNetReqLinkQuery, kNetReqLeave, kNetReqAuthTx, kNetReqAuthDone
};

struct NetRequest {
  uint32_t kind = kNetReqNone;
  uint32_t type = 0, seq = 0, generation = 0;
  // EAPOL_TX
  const uint8_t *pdu = nullptr;
  uint32_t pduLength = 0;
  // AUTH_TX
  const uint8_t *authBody = nullptr;
  uint32_t authBodyLength = 0;
  // KEY
  piano_wifi_8021x_key key = {};
  // LEAVE / AUTH_DONE
  uint16_t reason = 0;
  uint16_t flags = 0;
  uint8_t pmkid[16] = {};
  bool pmkidSet = false;
  int error = 0;   // why the message was refused (an errno), 0 when it was read
};

// One message of the client, read. The key's bytes are copied into the request (the caller wipes it when done).
inline NetRequest netParseRequest(const uint8_t *m, uint32_t length)
{
  using namespace netdetail;
  NetRequest r;
  if (!m || length < kNetHdrBytes || get16(m + 2) != length) {
    r.error = 22;   // EINVAL
    return r;
  }
  r.type = get16(m);
  r.seq = get32(m + 4);
  const uint8_t *body = m + kNetHdrBytes;
  const uint32_t bodyLength = length - kNetHdrBytes;
  switch (r.type) {
  case PIANO_WIFI_8021X_EAPOL_TX: {
    if (bodyLength < sizeof(piano_wifi_8021x_eapol)) break;
    r.generation = get32(body);
    r.pduLength = get16(body + 10);
    if (r.pduLength < 4 || r.pduLength > PIANO_WIFI_8021X_EAPOL_MAX || sizeof(piano_wifi_8021x_eapol) + r.pduLength != bodyLength)
      break;
    r.pdu = body + sizeof(piano_wifi_8021x_eapol);
    r.kind = kNetReqEapol;
    return r;
  }
  case PIANO_WIFI_8021X_KEY: {
    if (bodyLength != sizeof(piano_wifi_8021x_key)) break;
    copy(reinterpret_cast<uint8_t *>(&r.key), body, sizeof r.key);
    r.generation = r.key.generation;
    const uint8_t c = r.key.cipher;
    const uint16_t len = r.key.key_len;
    const bool ccmp = c == kRsnCipherCcmp, tkip = c == kRsnCipherTkip, gcmp = c == kRsnCipherGcmp,
               gcmp256 = c == kRsnCipherGcmp256;
    const bool igtkOk = (c == kRsnCipherBip && len == 16) || (c == kRsnCipherBipGmac128 && len == 16) ||
                        (c == kRsnCipherBipGmac256 && len == 32);
    if (r.key.group == PIANO_WIFI_KEY_PAIRWISE) {
      if (!(((ccmp || gcmp) && len == 16) || (gcmp256 && len == 32)) || r.key.index != 0) break;
    } else if (r.key.group == PIANO_WIFI_KEY_GTK) {
      if (!(((ccmp || gcmp) && len == 16) || ((tkip || gcmp256) && len == 32))) break;
      if (r.key.index < 1 || r.key.index > 3) break;
    } else if (r.key.group == PIANO_WIFI_KEY_IGTK) {
      if (!igtkOk || (r.key.index != 4 && r.key.index != 5)) break;
    } else {
      break;
    }
    r.kind = kNetReqKey;
    return r;
  }
  case PIANO_WIFI_8021X_AUTHORIZE:
  case PIANO_WIFI_8021X_LINK_QUERY:
  case PIANO_WIFI_8021X_LEAVE:
  case PIANO_WIFI_8021X_AUTH_DONE: {
    const bool hasPmkid = r.type == PIANO_WIFI_8021X_AUTH_DONE &&
                          bodyLength == sizeof(piano_wifi_8021x_request) + 16u;
    if (bodyLength != sizeof(piano_wifi_8021x_request) && !hasPmkid) break;
    r.generation = get32(body);
    r.reason = uint16_t(get16(body + 4));
    r.flags = uint16_t(get16(body + 6));
    if (hasPmkid) {
      if (!(r.flags & PIANO_WIFI_AUTH_DONE_PMKID)) break;
      copy(r.pmkid, body + sizeof(piano_wifi_8021x_request), 16u);
      r.pmkidSet = true;
    } else if (r.type == PIANO_WIFI_8021X_AUTH_DONE && (r.flags & PIANO_WIFI_AUTH_DONE_PMKID)) {
      break;
    }
    r.kind = r.type == PIANO_WIFI_8021X_AUTHORIZE ? kNetReqAuthorize
           : r.type == PIANO_WIFI_8021X_LEAVE     ? kNetReqLeave
           : r.type == PIANO_WIFI_8021X_AUTH_DONE ? kNetReqAuthDone
                                                  : kNetReqLinkQuery;
    return r;
  }
  case PIANO_WIFI_8021X_AUTH_TX: {
    if (bodyLength < sizeof(piano_wifi_8021x_auth)) break;
    r.generation = get32(body);
    r.authBodyLength = get16(body + 10);
    if (r.authBodyLength < kDot11AuthBodyBytes || r.authBodyLength > PIANO_WIFI_8021X_AUTH_MAX ||
        sizeof(piano_wifi_8021x_auth) + r.authBodyLength != bodyLength)
      break;
    r.authBody = body + sizeof(piano_wifi_8021x_auth);
    r.kind = kNetReqAuthTx;
    return r;
  }
  default:
    break;
  }
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&r.key), sizeof r.key);
  r.kind = kNetReqNone;
  r.error = 22;
  return r;
}

inline void netWipeRequest(NetRequest &r)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&r.key), sizeof r.key);
  netdetail::wipe(r.pmkid, sizeof r.pmkid);
  r.pmkidSet = false;
  r.pdu = nullptr;
  r.authBody = nullptr;
  r.authBodyLength = 0;
}

// ------------------------------------------------------------------------------------------- the kext's messages
inline uint32_t netHeader(uint8_t *m, uint32_t type, uint32_t length, uint32_t seq)
{
  netdetail::put16(m, type);
  netdetail::put16(m + 2, length);
  netdetail::put32(m + 4, seq);
  return kNetHdrBytes;
}

inline uint32_t netBuildLink(uint8_t *m, uint32_t capacity, uint32_t seq, const piano_wifi_8021x_link &link)
{
  const uint32_t length = kNetHdrBytes + sizeof link;
  if (!m || capacity < length) return 0;
  netHeader(m, PIANO_WIFI_8021X_LINK, length, seq);
  netdetail::copy(m + kNetHdrBytes, reinterpret_cast<const uint8_t *>(&link), sizeof link);
  return length;
}

inline uint32_t netBuildProfile(uint8_t *m, uint32_t capacity, uint32_t seq, const piano_wifi_8021x_profile &profile)
{
  const uint32_t length = kNetHdrBytes + sizeof profile;
  if (!m || capacity < length) return 0;
  netHeader(m, PIANO_WIFI_8021X_PROFILE, length, seq);
  netdetail::copy(m + kNetHdrBytes, reinterpret_cast<const uint8_t *>(&profile), sizeof profile);
  return length;
}

inline uint32_t netBuildEapolRx(uint8_t *m, uint32_t capacity, uint32_t seq, uint32_t generation, const uint8_t *peer,
                                const uint8_t *pdu, uint32_t pduLength)
{
  using namespace netdetail;
  const uint32_t length = kNetHdrBytes + sizeof(piano_wifi_8021x_eapol) + pduLength;
  if (!m || !pdu || pduLength > PIANO_WIFI_8021X_EAPOL_MAX || capacity < length) return 0;
  netHeader(m, PIANO_WIFI_8021X_EAPOL_RX, length, seq);
  uint8_t *body = m + kNetHdrBytes;
  put32(body, generation);
  for (unsigned i = 0; i < 6; ++i) body[4 + i] = peer ? peer[i] : 0;
  put16(body + 10, pduLength);
  copy(body + sizeof(piano_wifi_8021x_eapol), pdu, pduLength);
  return length;
}

inline uint32_t netBuildAuthRx(uint8_t *m, uint32_t capacity, uint32_t seq, uint32_t generation, const uint8_t *peer,
                               const uint8_t *body, uint32_t bodyLength)
{
  using namespace netdetail;
  const uint32_t length = kNetHdrBytes + sizeof(piano_wifi_8021x_auth) + bodyLength;
  if (!m || !body || bodyLength < kDot11AuthBodyBytes || bodyLength > PIANO_WIFI_8021X_AUTH_MAX || capacity < length) return 0;
  netHeader(m, PIANO_WIFI_8021X_AUTH_RX, length, seq);
  uint8_t *hdr = m + kNetHdrBytes;
  put32(hdr, generation);
  for (unsigned i = 0; i < 6; ++i) hdr[4 + i] = peer ? peer[i] : 0;
  put16(hdr + 10, bodyLength);
  copy(hdr + sizeof(piano_wifi_8021x_auth), body, bodyLength);
  return length;
}

inline uint32_t netBuildResult(uint8_t *m, uint32_t capacity, uint32_t seq, uint32_t request, int status, uint32_t detail,
                               uint32_t generation)
{
  using namespace netdetail;
  const uint32_t length = kNetHdrBytes + sizeof(piano_wifi_8021x_result);
  if (!m || capacity < length) return 0;
  netHeader(m, PIANO_WIFI_8021X_RESULT, length, seq);
  uint8_t *body = m + kNetHdrBytes;
  put16(body, request);
  put16(body + 2, uint32_t(uint16_t(int16_t(status))));
  put32(body + 4, detail);
  put32(body + 8, generation);
  return length;
}

// ------------------------------------------------------------------------------------------------ EAPOL frames
// Our RSN element as the association request carries it (delegates to dot11BuildRsnElement):
// 22 bytes, 28 with PMF, 40 with PMKID, or 44 with PMF + PMKID.
inline uint32_t netRsnElement(uint8_t *out, uint32_t capacity, uint8_t group, uint8_t pairwise, uint8_t akm, bool pmf = false,
                              bool mfpr = false, uint8_t groupMgmtCipher = kRsnCipherBip, const uint8_t *pmkid = nullptr)
{
  return dot11BuildRsnElement(out, capacity, group, pairwise, akm, pmf, mfpr, groupMgmtCipher, pmkid);
}

// An EAPOL PDU into an Ethernet frame: to the access point, from the station, type 0x888e.
inline uint32_t netEapolFrame(uint8_t *f, uint32_t capacity, const uint8_t *own, const uint8_t *bssid, const uint8_t *pdu,
                              uint32_t pduLength)
{
  if (!f || !own || !bssid || !pdu || capacity < 14 + pduLength) return 0;
  netdetail::copy(f, bssid, 6);
  netdetail::copy(f + 6, own, 6);
  f[12] = uint8_t(kEtherTypeEapol >> 8);
  f[13] = uint8_t(kEtherTypeEapol);
  netdetail::copy(f + 14, pdu, pduLength);
  return 14 + pduLength;
}

// Which message of the handshakes an EAPOL PDU is, for the log (protocol fields only, nothing of the keys): 1-4 the four-way
// handshake's, 5 the group key handshake's first, 6 its second, 0 an EAPOL frame that is not a key frame or not one of those.
struct EapolKind {
  uint32_t message = 0;
  uint32_t type = 0, descriptor = 0, keyInfo = 0, keyDataLength = 0;
};
constexpr uint32_t kEapolTypeKey = 3;
constexpr uint32_t kEapolKeyInfoPairwise = 1u << 3, kEapolKeyInfoInstall = 1u << 6, kEapolKeyInfoAck = 1u << 7,
                   kEapolKeyInfoMic = 1u << 8, kEapolKeyInfoSecure = 1u << 9, kEapolKeyInfoEncrypted = 1u << 12;
constexpr uint32_t kEapolKeyFixedBytes = 4 + 95;   // the 802.1X header and the key frame's fields up to its data length

inline EapolKind netEapolKind(const uint8_t *pdu, uint32_t length)
{
  EapolKind k;
  if (!pdu || length < 4) return k;
  k.type = pdu[1];
  if (k.type != kEapolTypeKey || length < kEapolKeyFixedBytes) return k;
  k.descriptor = pdu[4];
  k.keyInfo = uint32_t(pdu[5]) << 8 | pdu[6];
  k.keyDataLength = uint32_t(pdu[4 + 93]) << 8 | pdu[4 + 94];
  const uint32_t i = k.keyInfo;
  const bool pairwise = i & kEapolKeyInfoPairwise, ack = i & kEapolKeyInfoAck, mic = i & kEapolKeyInfoMic,
             secure = i & kEapolKeyInfoSecure, install = i & kEapolKeyInfoInstall;
  if (pairwise) {
    if (ack && !mic) k.message = 1;
    else if (ack && mic && install) k.message = 3;
    else if (!ack && mic && !secure) k.message = 2;
    else if (!ack && mic && secure) k.message = 4;
  } else {
    if (ack && mic) k.message = 5;
    else if (!ack && mic) k.message = 6;
  }
  return k;
}

inline const char *netEapolMessageName(uint32_t message)
{
  switch (message) {
  case 1: return "message 1 of the four-way handshake";
  case 2: return "message 2 of the four-way handshake";
  case 3: return "message 3 of the four-way handshake";
  case 4: return "message 4 of the four-way handshake";
  case 5: return "message 1 of the group key handshake";
  case 6: return "message 2 of the group key handshake";
  default: return "an EAPOL frame that is not one of the handshakes' key messages";
  }
}

// ---------------------------------------------------------------------------------------------- the frame queue
// Frames handed in by other threads (en0's output, the 802.1X port's EAPOL_TX) for the ladder's thread to send; a fixed ring
// of copies. EAPOL frames may go out before the port is open; the others only after. (Boot 10s: 128 slots, 32 up to 10r; boot
// 10r's uploads filled 32 at once: 3627 frames refused.)
constexpr uint32_t kNetQueueSlots = PIANO_WIFI_NET_QUEUE_SLOTS;
struct NetFrame {
  uint16_t length = 0;
  bool eapol = false;
  uint32_t csumFlags = 0;
  uint8_t bytes[PIANO_WIFI_NET_FRAME_MAX];
};
struct NetQueue {
  // The slots are the owner's: the kext allocates them once at its start, up to kNetQueueSlots (200 KiB: not in its static
  // data, which the kernel collection places in the few gaps its own data leaves). None: every frame is refused as "full".
  NetFrame *slot = nullptr;
  uint32_t slots = 0;
  uint32_t head = 0, tail = 0;   // head: the next slot written; tail: the next one sent
  bool stalled = false;          // a family-owned mbuf awaits space
  bool dataPaused = false;       // link still published during the short disconnect grace
  uint32_t highWater = 0, dataCount = 0;
  uint32_t queued = 0, full = 0, sent = 0, dropped = 0;
};

inline uint32_t netQueueCount(const NetQueue &q) { return q.slots ? (q.head + q.slots - q.tail) % q.slots : 0; }

// Leave one usable slot for the supplicant during a group rekey under load.
inline uint32_t netDataCapacity(const NetQueue &q)
{
  return q.slots > 2 ? q.slots - 2 : uint32_t(q.slots == 2);
}

enum class NetOffer { queued, down, full, retry, badFrame };

template <class Copy>
inline NetOffer netOffer(NetQueue &q, bool open, bool control, bool canRetry, uint32_t length, Copy copy,
                         uint32_t csumFlags = 0)
{
  if (!open) return NetOffer::down;
  if (length < 14 || length > PIANO_WIFI_NET_FRAME_MAX) return NetOffer::badFrame;
  if (q.dataPaused && !control) {
    if (!canRetry || q.slots < 2) return NetOffer::down;
    q.stalled = true;            // the family retains the frame until resume or link-down flush
    return NetOffer::retry;
  }
  if (q.slots < 2 || netQueueCount(q) == q.slots - 1 || (!control && q.dataCount >= netDataCapacity(q))) {
    ++q.full;
    if (!canRetry || q.slots < 2) return NetOffer::full;
    q.stalled = true;
    return NetOffer::retry;
  }
  NetFrame &f = q.slot[q.head];
  if (!copy(f)) return NetOffer::badFrame;
  if (!control) ++q.dataCount;
  f.eapol = control;
  f.csumFlags = control ? 0u : csumFlags;
  f.length = uint16_t(length);
  q.head = (q.head + 1) % q.slots;
  const uint32_t used = netQueueCount(q);
  if (used > q.highWater) q.highWater = used;
  ++q.queued;
  return NetOffer::queued;
}

inline bool netQueuePut(NetQueue &q, const uint8_t *frame, uint32_t length, bool eapol)
{
  return frame && netOffer(q, true, eapol, false, length, [&](NetFrame &f) {
    netdetail::copy(f.bytes, frame, length);
    return true;
  }) == NetOffer::queued;
}

inline bool netQueueWake(const NetQueue &q, bool waiting) { return waiting && netQueueCount(q) == 1; }

// Resume once the software ring has drained to half the usable data quota (matches PianoUsbNet's size / 2 low-water mark).
inline bool netQueueResume(NetQueue &q)
{
  if (q.dataPaused || !q.stalled || netQueueCount(q) > netDataCapacity(q) / 2) return false;
  q.stalled = false;
  return true;
}

inline const NetFrame *netQueuePeek(const NetQueue &q) { return q.head == q.tail ? nullptr : &q.slot[q.tail]; }

inline void netQueuePop(NetQueue &q, bool sent)
{
  if (q.head == q.tail) return;
  if (!q.slot[q.tail].eapol) --q.dataCount;
  q.slot[q.tail].length = 0;
  q.tail = (q.tail + 1) % q.slots;
  if (sent) ++q.sent;
  else ++q.dropped;
}

inline void netQueueClear(NetQueue &q)
{
  q.stalled = false;
  q.dataPaused = false;
  while (q.head != q.tail) netQueuePop(q, false);
}

inline void netQueuePauseData(NetQueue &q)
{
  // Retire software-owned frames, preserving any family-owned retry.
  q.dataPaused = true;
  while (q.head != q.tail) netQueuePop(q, false);
}

// The owner returns to RX, completions and station control between slices. A blocked head
// waits for the next hardware poll even when producers continue to fill the tail.
enum class TxStep { empty, advanced, blocked };
enum class TxSlice { empty, budget, blocked };
template <class Step> inline TxSlice netDrain(unsigned budget, Step step)
{
  for (unsigned i = 0; i < budget; ++i) {
    const TxStep result = step();
    if (result == TxStep::empty) return TxSlice::empty;
    if (result == TxStep::blocked) return TxSlice::blocked;
  }
  return TxSlice::budget;
}

inline bool netShouldWait(const NetQueue &q, bool blocked) { return blocked || q.head == q.tail; }

// --------------------------------------------------------------------------------------------- idle poll backoff
constexpr uint32_t kTxIdlePollMinMs = 2u;
constexpr uint32_t kTxIdlePollDefaultMs = 16u;
constexpr uint32_t kTxIdlePollMaxMs = 100u;

inline uint32_t clampTxIdlePollMs(int raw)
{
  if (raw <= int(kTxIdlePollMinMs)) return kTxIdlePollMinMs;
  if (raw >= int(kTxIdlePollMaxMs)) return kTxIdlePollMaxMs;
  return uint32_t(raw);
}

// Adaptive idle sleep backoff for PianoWifi's polled ladder thread when associated and quiet.
// Starts at 2 ms, doubles on each timeout up to idlePollMaxMs (default 16 ms; 2 ms = legacy A/B),
// and resets immediately on TX enqueue wake, traffic, active 50 ms window, or pending control work.
struct TxIdleBackoff {
  uint32_t currentUs = kTxIdlePollMinMs * 1000u;

  void reset() { currentUs = kTxIdlePollMinMs * 1000u; }

  uint32_t nextSleepUs(bool active, uint32_t activePollUs, bool allowBackoff, uint32_t idlePollMaxMs) const
  {
    if (active) return activePollUs;
    const uint32_t minUs = kTxIdlePollMinMs * 1000u;
    if (!allowBackoff) return minUs;
    const uint32_t capUs = clampTxIdlePollMs(int(idlePollMaxMs)) * 1000u;
    if (capUs <= minUs) return minUs;
    return currentUs > capUs ? capUs : currentUs;
  }

  void onWaitDone(bool timedOut, bool active, bool allowBackoff, uint32_t idlePollMaxMs)
  {
    if (!timedOut || active || !allowBackoff) {
      reset();
      return;
    }
    const uint32_t minUs = kTxIdlePollMinMs * 1000u;
    const uint32_t capUs = clampTxIdlePollMs(int(idlePollMaxMs)) * 1000u;
    if (capUs <= minUs) {
      reset();
      return;
    }
    if (currentUs < capUs) {
      const uint32_t doubled = currentUs > capUs / 2u ? capUs : currentUs * 2u;
      currentUs = doubled < minUs ? minUs : doubled;
    } else {
      currentUs = capUs;
    }
  }
};

// Safe idle poll cap while a background scan is in flight (gBgScan == kBgScanSent):
// allows backoff above 2 ms so background scans no longer pin the thread at 500 Hz,
// while leaving headroom on the 64-entry kCePipeMsgIn ring during dense-channel scans.
constexpr uint32_t kTxIdlePollBgScanCapMs = 32u;

inline uint32_t bgScanEffectiveIdlePollMs(bool bgScanInFlight, uint32_t idlePollMaxMs)
{
  const uint32_t clamped = clampTxIdlePollMs(int(idlePollMaxMs));
  return bgScanInFlight && clamped > kTxIdlePollBgScanCapMs ? kTxIdlePollBgScanCapMs : clamped;
}

// Bounds the sleep duration while a background scan is in flight:
// returns 0 when the scan has completed/failed or passed its timeout deadline so bgScanTurn
// runs immediately; otherwise clamps sleepUs so the timeout fires promptly.
inline uint32_t boundBgScanSleepUs(uint32_t sleepUs, bool bgScanInFlight, bool bgScanDone, uint64_t nowMs,
                                   uint64_t timeoutAtMs)
{
  if (!bgScanInFlight) return sleepUs;
  if (bgScanDone) return 0u;
  if (nowMs > timeoutAtMs) return 0u;
  const uint64_t wakeAtMs = timeoutAtMs == UINT64_MAX ? UINT64_MAX : timeoutAtMs + 1u;
  const uint64_t remainMs = wakeAtMs - nowMs;
  if (remainMs >= uint64_t(UINT32_MAX / 1000u)) return sleepUs;
  const uint32_t remainUs = uint32_t(remainMs) * 1000u;
  return remainUs < sleepUs ? remainUs : sleepUs;
}

// ----------------------------------------------------------------------------------------------------- the keys
// The firmware of this chip family installs a group key only after the pairwise one: a group key that comes first waits here
// until the pairwise key's completion. One firmware key is in flight at a time (its completion event names it).
// IGTK (key indices 4 and 5) is handled purely in host software after the pairwise key completes, matching Linux
// ath12k_mac_op_set_key(), and tracked separately so firmware never rejects/ignores it and GTK failure cannot be masked.
struct NetKeys {
  piano_wifi_8021x_key pairwise = {}, group = {}, igtk = {};
  uint32_t pairwiseSeq = 0, groupSeq = 0, igtkSeq = 0;
  bool pairwiseWaiting = false, groupWaiting = false, igtkWaiting = false;   // given by the client, not installed yet
  bool inFlight = false, inFlightGroup = false, inFlightPeerSet = false;
  uint8_t inFlightKind = 0;     // 0 pairwise, 1 GTK group
  uint32_t inFlightVdev = 0;
  uint32_t inFlightIndex = 0;
  uint8_t inFlightPeer[6] = {};
  uint32_t inFlightSeq = 0;
  uint64_t inFlightAt = 0;
  bool pairwiseDone = false, groupDone = false, igtkDone = false, keyFailed = false;
  // Set if a firmware key command timed out or was still in flight across teardown:
  // WMI_VDEV_INSTALL_KEY_COMPLETE_EVENT carries no generation number, so a late reply from
  // a previous association could otherwise match a new association to the same BSSID.
  // Cleared only by netKeysRadioReset() after the chip is powered down and firmware reloads.
  bool completionUncertain = false;
  uint32_t pairwiseEpoch = 0, groupEpoch = 0, igtkEpoch = 0;
  uint32_t assocRefused = 0, installed = 0, refused = 0;
};

inline bool netKeysIsIgtk(const piano_wifi_8021x_key &key)
{
  return key.group == PIANO_WIFI_KEY_IGTK;
}

inline void netKeysReset(NetKeys &k)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.pairwise), sizeof k.pairwise);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.group), sizeof k.group);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  const uint32_t installed = k.installed, refused = k.refused;
  const bool uncertain = k.completionUncertain || k.inFlight;
  renew(k);
  k.completionUncertain = uncertain;
  k.installed = installed;
  k.refused = refused;
}

// Called only after the radio has been powered down and before firmware reloads on a fresh pass.
inline void netKeysRadioReset(NetKeys &k)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.pairwise), sizeof k.pairwise);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.group), sizeof k.group);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  const uint32_t installed = k.installed, refused = k.refused;
  renew(k);
  k.installed = installed;
  k.refused = refused;
}

// Client socket disconnected while the association may still be live: wipe unsent keys and orphan any
// in-flight completion sequence so a later client never receives a stale RESULT, while preserving
// pairwiseDone/groupDone/igtkDone and in-flight firmware tracking for the association.
inline void netKeysClientDisconnect(NetKeys &k)
{
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.pairwise), sizeof k.pairwise);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.group), sizeof k.group);
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  k.pairwiseWaiting = k.groupWaiting = k.igtkWaiting = false;
  k.pairwiseSeq = k.groupSeq = k.igtkSeq = 0;
  k.inFlightSeq = 0;
}

// A key of the client's. False (EBUSY / uncertain firmware state) when refused.
inline bool netKeysOffer(NetKeys &k, const piano_wifi_8021x_key &key, uint32_t seq)
{
  if (k.completionUncertain) return false;
  if (netKeysIsIgtk(key)) {
    if (k.igtkWaiting) return false;
    netdetail::copy(reinterpret_cast<uint8_t *>(&k.igtk), reinterpret_cast<const uint8_t *>(&key), sizeof key);
    k.igtkSeq = seq;
    k.igtkWaiting = true;
    k.igtkDone = false;
    k.keyFailed = false;
    return true;
  }
  if (key.group == PIANO_WIFI_KEY_GTK) {
    if (k.groupWaiting) return false;
    netdetail::copy(reinterpret_cast<uint8_t *>(&k.group), reinterpret_cast<const uint8_t *>(&key), sizeof key);
    k.groupSeq = seq;
    k.groupWaiting = true;
    k.groupDone = false;
    k.keyFailed = false;
    return true;
  }
  if (k.pairwiseWaiting) return false;
  netdetail::copy(reinterpret_cast<uint8_t *>(&k.pairwise), reinterpret_cast<const uint8_t *>(&key), sizeof key);
  k.pairwiseSeq = seq;
  k.pairwiseWaiting = true;
  k.pairwiseDone = false;
  k.keyFailed = false;
  return true;
}

// The next firmware key to send now, if any: pairwise first, GTK only after pairwise completes.
// IGTK is handled purely in host software via netKeysTakeIgtk().
inline const piano_wifi_8021x_key *netKeysNext(const NetKeys &k, uint32_t *seq)
{
  if (k.completionUncertain || k.inFlight) return nullptr;
  if (k.pairwiseWaiting) {
    if (seq) *seq = k.pairwiseSeq;
    return &k.pairwise;
  }
  if (k.groupWaiting && k.pairwiseDone) {
    if (seq) *seq = k.groupSeq;
    return &k.group;
  }
  return nullptr;
}

// The firmware key netKeysNext gave went out: its copy is wiped, its completion awaited.
inline void netKeysSent(NetKeys &k, uint8_t kind, uint64_t nowMs, uint32_t keyIndex = 0, uint32_t vdevId = 0,
                        const uint8_t *peer = nullptr)
{
  k.inFlight = true;
  k.inFlightKind = kind;
  k.inFlightGroup = kind != PIANO_WIFI_KEY_PAIRWISE;
  k.inFlightVdev = vdevId;
  k.inFlightIndex = keyIndex;
  k.inFlightPeerSet = peer != nullptr;
  for (unsigned i = 0; i < 6; ++i) k.inFlightPeer[i] = peer ? peer[i] : 0;
  k.inFlightAt = nowMs;
  if (kind == PIANO_WIFI_KEY_GTK) {
    k.inFlightSeq = k.groupSeq;
    k.groupWaiting = false;
    netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.group), sizeof k.group);
  } else {
    k.inFlightSeq = k.pairwiseSeq;
    k.pairwiseWaiting = false;
    netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.pairwise), sizeof k.pairwise);
  }
}

inline bool netKeysMatches(const NetKeys &k, uint32_t vdevId, uint32_t index, uint32_t flags, const uint8_t *peer,
                           bool hasStatus)
{
  if (k.completionUncertain || !k.inFlight || !hasStatus) return false;
  if (vdevId != k.inFlightVdev || index != k.inFlightIndex) return false;
  // Qualcomm WMI key_flags: bit 0 selects group (kWmiKeyGroup=1) vs pairwise (0).
  if ((flags & kWmiKeyGroup) != (k.inFlightGroup ? kWmiKeyGroup : 0u)) return false;
  if (!k.inFlightPeerSet) return true;
  if (!peer) return false;
  for (unsigned i = 0; i < 6; ++i)
    if (peer[i] != k.inFlightPeer[i]) return false;
  return true;
}

// Its completion (status 0: installed). Returns the client's seq of the key it answers (0 if orphaned).
inline uint32_t netKeysDone(NetKeys &k, bool ok, bool timedOut = false)
{
  if (!k.inFlight) return 0;
  k.inFlight = false;
  k.inFlightPeerSet = false;
  if (ok) {
    ++k.installed;
    if (k.inFlightKind == PIANO_WIFI_KEY_PAIRWISE) {
      k.pairwiseDone = true;
      ++k.pairwiseEpoch;
    } else if (k.inFlightKind == PIANO_WIFI_KEY_GTK) {
      k.groupDone = true;
      ++k.groupEpoch;
    }
  } else {
    if (k.inFlightKind == PIANO_WIFI_KEY_PAIRWISE) k.pairwiseDone = false;
    else if (k.inFlightKind == PIANO_WIFI_KEY_GTK) k.groupDone = false;
    k.keyFailed = true;
    if (timedOut) k.completionUncertain = true;
    ++k.assocRefused;
    ++k.refused;
  }
  return k.inFlightSeq;
}

// Host-software IGTK dequeue after pairwise completion; copies out and wipes the slot immediately.
inline bool netKeysTakeIgtk(NetKeys &k, piano_wifi_8021x_key &out, uint32_t &seq)
{
  if (!k.igtkWaiting || !k.pairwiseDone) return false;
  netdetail::copy(reinterpret_cast<uint8_t *>(&out), reinterpret_cast<const uint8_t *>(&k.igtk), sizeof out);
  seq = k.igtkSeq;
  k.igtkWaiting = false;
  k.igtkSeq = 0;
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  return true;
}

inline bool netKeysRejectIgtk(NetKeys &k, uint32_t &seq)
{
  if (!k.igtkWaiting) return false;
  seq = k.igtkSeq;
  k.igtkWaiting = false;
  k.igtkSeq = 0;
  netdetail::wipe(reinterpret_cast<volatile uint8_t *>(&k.igtk), sizeof k.igtk);
  ++k.refused;
  return true;
}

inline void netKeysIgtkDone(NetKeys &k, bool ok)
{
  if (ok) {
    ++k.installed;
    k.igtkDone = true;
    ++k.igtkEpoch;
  } else {
    ++k.refused;
    ++k.assocRefused;
    k.igtkDone = false;
    k.keyFailed = true;
  }
}

// Legacy 4-argument completion matcher retained for host test compatibility; live WMI events use netKeysMatches().
inline bool netKeysMatchesComplete(const NetKeys &k, uint32_t expectedVdev, uint32_t evVdev, uint32_t evIndex)
{
  return !k.completionUncertain && k.inFlight && evVdev == expectedVdev && evIndex == k.inFlightIndex;
}

// Authorization gate: open networks authorize immediately; RSN networks require confirmed WMI INSTALL_KEY_COMPLETE
// ACKs for both PTK and GTK (and host-software IGTK when PMF requires it) with zero pending, refused, or uncertain keys.
inline bool netKeysCanAuthorize(const NetKeys &k, bool rsn, bool needIgtk = false)
{
  if (!rsn) return true;
  return !k.completionUncertain && !k.keyFailed && !k.inFlight && k.pairwiseDone && k.groupDone &&
         k.pairwiseEpoch > 0 && k.groupEpoch > 0 && k.assocRefused == 0 &&
         !k.pairwiseWaiting && !k.groupWaiting && !k.igtkWaiting && (!needIgtk || k.igtkDone);
}

// Bounded 4-slot FIFO for pre-association WPA3-SAE AUTH_TX messages: an AP may send Commit and Confirm back-to-back,
// causing the supplicant to submit AUTH_TX(CONFIRM) and AUTH_DONE before the ladder thread drains the first slot.
// Every slot is volatile-wiped on dequeue or reset.
constexpr uint32_t kSaePortAuthSlots = 4u;
struct SaePortAuthItem {
  uint32_t seq = 0;
  uint32_t bodyLen = 0;
  uint8_t body[PIANO_WIFI_8021X_AUTH_MAX] = {};
};
struct SaePortAuthQueue {
  SaePortAuthItem slots[kSaePortAuthSlots] = {};
  uint32_t head = 0, count = 0;
};

inline void netSaeAuthReset(SaePortAuthQueue &q)
{
  for (uint32_t i = 0; i < kSaePortAuthSlots; ++i) {
    netdetail::wipe(q.slots[i].body, sizeof q.slots[i].body);
    q.slots[i].seq = 0;
    q.slots[i].bodyLen = 0;
  }
  q.head = q.count = 0;
}

inline bool netSaeAuthPush(SaePortAuthQueue &q, uint32_t seq, const uint8_t *body, uint32_t bodyLen)
{
  if (!body || bodyLen < kDot11AuthBodyBytes || bodyLen > PIANO_WIFI_8021X_AUTH_MAX || q.count >= kSaePortAuthSlots)
    return false;
  SaePortAuthItem &slot = q.slots[(q.head + q.count) % kSaePortAuthSlots];
  slot.seq = seq;
  slot.bodyLen = bodyLen;
  netdetail::copy(slot.body, body, bodyLen);
  ++q.count;
  return true;
}

inline bool netSaeAuthPop(SaePortAuthQueue &q, uint32_t &seq, uint8_t *bodyOut, uint32_t cap, uint32_t &bodyLen)
{
  if (!q.count || !bodyOut) return false;
  SaePortAuthItem &slot = q.slots[q.head];
  if (slot.bodyLen > cap) return false;
  seq = slot.seq;
  bodyLen = slot.bodyLen;
  netdetail::copy(bodyOut, slot.body, bodyLen);
  netdetail::wipe(slot.body, sizeof slot.body);
  slot.seq = 0;
  slot.bodyLen = 0;
  q.head = (q.head + 1u) % kSaePortAuthSlots;
  --q.count;
  return true;
}

constexpr uint16_t kNetReasonFourWayTimeout = 15;

// Refuse 4-way handshake timeout leaves (IEEE 802.11 reason 15) on open networks (no 4-way handshake)
// or already-authorized associations; keep legitimate disconnects/deauths and unauthorized RSN timeouts intact.
inline bool netShouldRefuseLeave(bool rsn, bool authorized, uint16_t reason)
{
  return reason == kNetReasonFourWayTimeout && (!rsn || authorized);
}

// Snapshot of consumer range so the sole consumer thread may copy frame bytes and stage hardware
// descriptors outside the queue lock while producers only write at head.
struct NetBatchSpan {
  uint32_t tail = 0;
  uint32_t slots = 0;
  uint32_t count = 0;
};

// Snapshot of consumer range so the sole consumer thread may copy frame bytes and stage hardware
// descriptors outside the queue lock while producers only write at head.
// Caller must hold gTxLock while calling netQueueSnapshot().
inline NetBatchSpan netQueueSnapshot(const NetQueue &q, uint32_t maxCount)
{
  NetBatchSpan s;
  const uint32_t avail = netQueueCount(q);
  if (!avail || !q.slot || !q.slots) return s;
  s.tail = q.tail;
  s.slots = q.slots;
  s.count = avail < maxCount ? avail : maxCount;
  return s;
}

inline const NetFrame *netQueueSlotAt(const NetQueue &q, const NetBatchSpan &s, uint32_t idx)
{
  if (!q.slot || !s.slots || idx >= s.count) return nullptr;
  return &q.slot[(s.tail + idx) % s.slots];
}

}  // namespace pianowifi
