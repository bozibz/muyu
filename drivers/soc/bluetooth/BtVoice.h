// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single-owner BR/EDR voice state. Only the UART worker touches these objects.
// All offsets include the H4 indicator (Bluetooth Core, vol 4, part E).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "BtScoFormat.h"

namespace sm8750bt {

// Command Status has an opcode but no peer. Keep wire order separately for each
// enhanced opcode, including commands issued natively by the host.
struct BtVoiceReplies {
  struct Entry {
    uint64_t generation = 0;
    BtScoFormat format{};
  };
  static constexpr unsigned kDepth = 8;
  Entry entries[kDepth]{};
  unsigned head = 0, count = 0, overflow = 0;
  // A client close does not reset the controller. A late raw status has
  // neither a handle nor a session ID. Retain only the number at risk.
  unsigned retired = 0;
  void retireOwner()
  {
    const uint64_t pending = uint64_t(retired) + count + overflow;
    retired = pending > UINT32_MAX ? UINT32_MAX : unsigned(pending);
    for (auto &e : entries) e = {};
    head = count = overflow = 0;
  }
  void drainRetired()
  {
    if (retired && retired != UINT32_MAX) --retired;
  }
  // Do not wait for a lost status. Pass legacy commands through on their
  // original opcode until all ambiguous replies drain or the radio resets.
  bool full() const { return count == kDepth || overflow || retired; }
  bool translated() const { return count && entries[head].format.translated; }
  void push(Entry e)
  {
    if (retired) {
      // A native enhanced command is still sent, but its status cannot
      // safely be used for per-client negotiation while the FIFO is ambiguous.
      if (retired != UINT32_MAX) ++retired;
      return;
    }
    if (full()) {
      // Only unmodified native commands can enter overflow. Wait for the
      // whole tail to drain before admitting any new translations.
      if (overflow != UINT32_MAX) ++overflow;
      return;
    }
    entries[(head + count++) % kDepth] = e;
  }
  Entry pop()
  {
    if (retired) {
      drainRetired();
      return {};
    }
    if (!count) {
      if (overflow && overflow != UINT32_MAX) --overflow;
      return {};
    }
    const Entry e = entries[head];
    head = (head + 1) % kDepth;
    --count;
    return e;
  }
};

struct BtVoice {
  static constexpr uint16_t kNone = 0xffff;
  static constexpr unsigned kAcls = 8, kLinks = 4, kDepth = 4;
  enum Event : uint8_t {
    Negotiating = 1, Open, Change, Sent, Completed, Closed, End, UnconfirmedAtClose,
    BadLength = 0x80, Full, Expired, BadStatus, TransportError, NoSlot, UnexpectedCredit, BadHeader
  };
  // Only this type is exported. No identities, payloads or absolute times.
  struct Summary {
    uint64_t serial = 0, recent = 0, sent = 0, completed = 0, dropped = 0;
    uint64_t returned = 0, cancelled = 0, outstandingAtClose = 0, failedSends = 0;
    uint64_t maxWaitUs = 0, maxGapUs = 0, ambiguous = 0;
    uint32_t firstError = 0;
    // Counts from fully delivered H4 packets only. No SCO samples, ACL
    // payloads or identifiers are needed to diagnose a one-way link.
    uint64_t txBytes = 0, received = 0, rxBytes = 0, cleanRxBytes = 0, maxRxGapUs = 0;
    uint64_t possiblyInvalid = 0, missing = 0, partial = 0, empty = 0;
    uint64_t oddPcm = 0, invalidHeader = 0, inconsistent = 0;
    // A session can include several overlapping links. Only compare
    // aggregate counters while the same single-link epoch is active.
    uint64_t mediaEpoch = 0;
    unsigned live = 0;
    uint32_t routeMask = 0, opened = 0;
    uint32_t intervalUs = 0;
    uint16_t rxAirBytes = 0, txAirBytes = 0;
    uint16_t hostPackets = 0;
    uint8_t hostMtu = 0;
    uint8_t airMode = 0, linkType = 0;
    BtScoFormat lastFormat{};
  } current{}, previous{};

  // The first healthy controller observation is meaningful even before a
  // voice link has ever existed. Advance only after the registry accepted it.
  struct Publication {
    uint64_t sessionNumber = 0, epoch = 0;
    bool known = false;
    template <class Emit>
    void update(const Summary &active, bool refresh, Emit emit)
    {
      const uint64_t nextSession = active.live ? active.serial : 0;
      const uint64_t nextEpoch = active.live ? active.mediaEpoch : 0;
      if (known && sessionNumber == nextSession && epoch == nextEpoch && !(refresh && active.live)) return;
      if (!emit(active.live != 0)) return;
      sessionNumber = nextSession;
      epoch = nextEpoch;
      known = true;
    }
  };

  struct Acl {
    uint8_t address[6]{};
    uint16_t handle = kNone;
    uint64_t generation = 0;
    bool wide = false;
    // Command Status retires one command. Only accepted commands can
    // produce a Synchronous Connection Complete for this peer. Keep the
    // accepted formats in status order, separate from outstanding commands.
    static constexpr unsigned depth = BtVoiceReplies::kDepth;
    BtScoFormat formats[depth]{};
    unsigned head = 0, accepted = 0, excess = 0;
    bool pending() const { return accepted || excess; }
    void accept(BtScoFormat fmt)
    {
      if (accepted == depth || excess) {
        if (excess != UINT32_MAX) ++excess;
      } else formats[(head + accepted++) % depth] = fmt;
    }
    BtScoFormat takeFormat()
    {
      if (!accepted) {
        if (excess && excess != UINT32_MAX) --excess;
        return {};
      }
      const auto fmt = formats[head];
      formats[head] = {};
      head = (head + 1) % depth;
      --accepted;
      return fmt;
    }
  } acl[kAcls]{};

  struct Packet {
    uint64_t arrivalUs;
    uint8_t bytes[4 + 255];
  };
  struct Link {
    uint16_t handle = kNone, rate = 0, owed = 0;
    uint64_t generation = 0, opened = 0;
    uint32_t intervalUs = 0;
    uint64_t nextUs = 0, lastUs = 0, lastRxUs = 0, outstanding = 0;
    uint16_t rounding = 0; // excess of ceil(deadline) in units of 1/rate microseconds
    BtScoFormat format{};
    uint16_t rxAirBytes = 0, txAirBytes = 0;
    uint8_t airMode = 0, linkType = 0;
    unsigned head = 0, count = 0;
    Packet packets[kDepth]{};
    void remove()
    {
      packets[head] = {};
      head = (head + 1) % kDepth;
      --count;
    }
  } links[kLinks]{};
  unsigned cursor = 0;
  uint64_t generation = 0;
  uint64_t serial = 0;
  // Number Of Completed Packets has no generation field. Once an old
  // generation retired with unresolved sends, that handle's counts remain
  // ambiguous until a controller reset. This never changes the host event.
  uint64_t uncertain[64]{};
  // A never-observed handle may be a live link that predates this client.
  // An observed disconnect is stronger evidence. Never send its delayed
  // data or return a credit until a fresh synchronous open binds the ID.
  uint64_t retiredHandles[64]{};
  bool enhancedSetup = false, enhancedAccept = false;
  // Passive capability observation. We do not issue discovery commands
  // behind the host stack's back or advertise codecs to a headset.
  bool codecsKnown = false, hasMsbc = false;
  bool codecsV2 = false;
  uint16_t scoPackets = 0;
  uint8_t hostMtu = 0;

  static uint16_t word(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
  static bool validHandle(uint16_t h) { return h <= 0x0effu; }
  bool retired(uint16_t h) const
  {
    return validHandle(h) && (retiredHandles[h>>6] & (uint64_t(1) << (h&63)));
  }
  static bool validAddress(const uint8_t *p)
  {
    unsigned any = 0, all = 255;
    for (unsigned i = 0; i < 6; ++i) { any |= p[i]; all &= p[i]; }
    return any && all != 255;
  }
  Acl *byHandle(uint16_t h)
  {
    if (validHandle(h)) for (auto &a : acl) if (a.handle == h) return &a;
    return nullptr;
  }
  Acl *byAddress(const uint8_t *p)
  {
    if (!validAddress(p)) return nullptr;
    for (auto &a : acl) {
      if (!a.generation) continue;
      unsigned i = 0;
      while (i != 6 && p[i] == a.address[i]) ++i;
      if (i == 6) return &a;
    }
    return nullptr;
  }
  Link *link(uint16_t h)
  {
    if (validHandle(h)) for (auto &s : links) if (s.handle == h) return &s;
    return nullptr;
  }
  void note(Event e, uint8_t status = 0)
  {
    if (!current.serial) current.serial = ++serial;
    current.recent = (current.recent << 8) | e;
    if (e >= BadLength && !current.firstError)
      current.firstError = (uint32_t(e) << 8) | status;
  }
  void finish()
  {
    if (!current.serial) return;
    note(End);
    previous = current;
    current = {};
  }
  void mediaChanged(const Link *selected = nullptr)
  {
    ++current.mediaEpoch;
    current.live = 0;
    for (const auto &s : links) if (s.generation) {
      ++current.live;
      if (!selected) selected = &s;
    }
    if (!selected) return; // retain the final route for the closed-session summary
    current.intervalUs = selected->intervalUs;
    current.rxAirBytes = selected->rxAirBytes;
    current.txAirBytes = selected->txAirBytes;
    current.airMode = selected->airMode;
    current.linkType = selected->linkType;
    current.lastFormat = selected->format;
    current.hostMtu = hostMtu;
    current.hostPackets = scoPackets;
  }
  // A disconnect or client reset retires that generation's credit domain.
  // Never manufacture an HCI completion for an on-wire or retired packet.
  void retire(Link &s)
  {
    if (!s.generation) return;
    retiredHandles[s.handle>>6] |= uint64_t(1) << (s.handle&63);
    if (s.outstanding) {
      note(UnconfirmedAtClose);
      uncertain[s.handle >> 6] |= uint64_t(1) << (s.handle & 63);
    }
    current.outstandingAtClose += s.outstanding;
    current.cancelled += s.count + s.owed;
    s.owed = 0;
    current.dropped += s.count;
    while (s.count) s.remove();
    s.handle = kNone;
    s.generation = s.opened = s.intervalUs = s.rate = 0;
    ++generation;
    s.outstanding = s.lastUs = s.lastRxUs = s.nextUs = 0;
    s.rounding = 0;
    s.rxAirBytes = s.txAirBytes = s.airMode = s.linkType = 0;
    s.format = {};
    note(Closed);
    mediaChanged();
    if (!current.live) finish();
  }
  // A failed setup is an attempt, not the next successful call. Never
  // contaminate an unrelated concurrent active call with this status.
  void endAttempt(uint8_t error, BtScoFormat fmt = {})
  {
    const Summary live = current;
    current = {};
    current.lastFormat = fmt;
    current.hostMtu = hostMtu;
    current.hostPackets = scoPackets;
    note(Negotiating);
    if (error) note(BadStatus, error);
    finish();
    current = live;
  }
  void reset()
  {
    for (auto &s : links) retire(s);
    for (auto &a : acl) { if (a.pending()) endAttempt(0); a = {}; }
    cursor = 0;
    finish();
  }
  void forget(uint16_t h)
  {
    if (auto *s = link(h)) retire(*s);
    if (auto *a = byHandle(h)) {
      if (a->pending()) endAttempt(0);
      for (auto &s : links) if (s.generation == a->generation) retire(s);
      *a = {};
    }
  }
  void connect(uint16_t h, const uint8_t *addr)
  {
    if (!validHandle(h) || !validAddress(addr)) return;
    if (auto *same = byHandle(h); same && same == byAddress(addr)) return;
    forget(h);
    if (auto *old = byAddress(addr)) forget(old->handle);
    for (auto &a : acl) if (!a.generation) {
      if (!++generation) ++generation;
      a.generation = generation;
      a.handle = h;
      for (unsigned i = 0; i < 6; ++i) a.address[i] = addr[i];
      return;
    }
    note(NoSlot);
  }

  BtVoiceReplies::Entry issued(const uint8_t *params, bool accept, bool translated, uint64_t started)
  {
    Acl *a = accept ? byAddress(params) : byHandle(word(params));
    const auto fmt = BtScoFormat::inspect(params, accept ? BtScoFormat::kAccept : BtScoFormat::kSetup,
                                          accept, translated);
    return {a && a->generation <= started ? a->generation : 0, fmt};
  }
  void status(BtVoiceReplies::Entry cmd, uint8_t error)
  {
    if (!cmd.generation) return;
    for (auto &a : acl) if (cmd.generation == a.generation) {
      if (error) endAttempt(error, cmd.format);
      else a.accept(cmd.format);
      return;
    }
  }
  void connected(const uint8_t *e, bool classicSco = false)
  {
    Acl *a = byAddress(e + 6);
    if (e[3]) {
      if (!classicSco && a && a->pending()) {
        endAttempt(e[3], a->takeFormat());
      }
      return;
    }
    const uint16_t h = word(e + 4);
    if (!validHandle(h) || !a || (e[12] != 0 && e[12] != 2)) return;
    // Duplicates and delayed events must not discard a live link or consume
    // another setup. Only a disconnect can return an occupied SCO handle.
    if (link(h) || byHandle(h)) return;
    // Legacy Add SCO Connection reports Connection Complete. Its shorter
    // event has neither air mode nor eSCO timing and must never retire an
    // independently accepted Enhanced Setup/Accept on the same ACL.
    if (!classicSco && a->pending()) note(Negotiating);
    const auto fmt = classicSco ? BtScoFormat{} : a->takeFormat();
    for (auto &s : links) if (!s.generation) {
      retiredHandles[h>>6] &= ~(uint64_t(1) << (h&63));
      s.handle = h;
      s.generation = a->generation;
      s.opened = ++generation;
      s.format = fmt;
      s.linkType = e[12];
      s.airMode = classicSco ? 0xff : e[19];
      s.rate = fmt.matches(s.linkType, s.airMode) ? fmt.pcmBytesPerSecond() : 0;
      if (fmt.pcmBytesPerSecond() && !s.rate) ++current.inconsistent;
      ++current.opened;
      current.routeMask |= 1u << unsigned(fmt.path);
      if (classicSco) timing(s, 0, 0, 0);
      else timing(s, e[13], word(e + 15), word(e + 17));
      note(Open);
      return;
    }
    note(NoSlot);
  }
  void timing(Link &s, uint8_t slots, uint16_t rx, uint16_t tx)
  {
    s.intervalUs = tx && rx ? BtScoFormat::kSlotUs * slots : 0;
    s.rxAirBytes = rx;
    s.txAirBytes = tx;
    mediaChanged(&s);
  }
  // Header only, at final-byte commit. Keep packet-status indications as
  // reported by the controller. They do not establish an RF packet loss rate.
  void received(uint16_t flags, uint8_t bytes, uint64_t now)
  {
    auto *s = link(flags & 0x0fffu);
    if (!s) return;
    if (flags & 0xc000u) { ++current.invalidHeader; return; }
    ++current.received;
    current.rxBytes += bytes;
    if (!bytes) ++current.empty;
    if (s->rate && (bytes & 1u)) ++current.oddPcm;
    switch ((flags >> 12) & 3u) {
    case 0: current.cleanRxBytes += bytes; break;
    case 1: ++current.possiblyInvalid; break;
    case 2: ++current.missing; break;
    case 3: ++current.partial; break;
    default: break;
    }
    if (now && s->lastRxUs && now >= s->lastRxUs && now - s->lastRxUs > current.maxRxGapUs)
      current.maxRxGapUs = now - s->lastRxUs;
    if (now) s->lastRxUs = now;
  }
  // Only called for whole events accepted by the TTY, never from a trial parse.
  // The controller may not emit synchronous completions when flow control
  // is off. outstandingAtClose is diagnostic, never a transmit gate.
  void event(const uint8_t *e, size_t n)
  {
    if (!e || n < 3 || n != 3u + e[2]) return;
    if (e[1] == 0x03 && n == 14 && !e[3]) {
      if (e[12] == 1) connect(word(e + 4), e + 6);
      else if (e[12] == 0) connected(e, true);
    } else if (e[1] == 0x3e && n >= 7 && !e[4] &&
               ((e[3] == 1 && n == 22) || (e[3] == 0x0a && n == 34) || (e[3] == 0x29 && n == 37))) {
      forget(word(e + 5)); // successful LE reuse of a former classic handle
    } else if (e[1] == 0x05 && n == 7) {
      if (!e[3]) forget(word(e + 4));
      else if (link(word(e + 4))) note(BadStatus, e[3]);
    } else if (e[1] == 0x2c && n == 20) {
      connected(e);
    } else if (e[1] == 0x2d && n == 12) {
      if (auto *s = link(word(e + 4))) {
        if (e[3]) note(BadStatus, e[3]);
        else {
          timing(*s, e[6], word(e + 8), word(e + 10));
          s->nextUs = 0;
          s->rounding = 0;
          note(Change);
        }
      }
    } else if (e[1] == 0x13 && n >= 4 && n == 4u + 4u * e[3]) {
      for (size_t i = 4; i < n; i += 4) if (auto *s = link(word(e + i))) {
        const uint16_t count = word(e + i + 2);
        if (uncertain[s->handle >> 6] & (uint64_t(1) << (s->handle & 63))) {
          current.ambiguous += count;
          continue;
        }
        if (count > s->outstanding) note(UnexpectedCredit);
        const uint64_t used = count < s->outstanding ? count : s->outstanding;
        s->outstanding -= used;
        current.completed += used;
        if (used) note(Completed);
      }
    } else if (e[1] == 0x0e && n == 14 && word(e + 4) == 0x1005 && !e[6]) {
      if (current.live && (hostMtu != e[9] || scoPackets != word(e + 12))) ++current.mediaEpoch;
      hostMtu = e[9];
      scoPackets = word(e + 12);
      if (current.serial) {
        current.hostMtu = hostMtu;
        current.hostPackets = scoPackets;
      }
    } else if (e[1] == 0x0e && n == 71 && word(e + 4) == 0x1002) {
      enhancedSetup = !e[6] && (e[7 + 29] & 0x08);
      enhancedAccept = !e[6] && (e[7 + 29] & 0x10);
    } else if (e[1] == 0x0e && n >= 9 && !e[6] &&
               (word(e + 4) == 0x100b || word(e + 4) == 0x100d)) {
      // V2 adds a transport mask to every entry. The original list cannot
      // override a newer, transport-specific observation. Reject truncated
      // vendor entries too, before committing any capability.
      const bool v2 = e[4] == 0x0d;
      if (!v2 && codecsV2) return;
      const unsigned standards = e[7];
      const unsigned width = v2 ? 2 : 1;
      const unsigned vendorCount = 8u + width * standards;
      if (vendorCount >= n || vendorCount + 1u + (width + 3u)*e[vendorCount] != n) return;
      bool msbc = false;
      for (unsigned i=8; i<vendorCount; i+=width)
        if (e[i] == 5 && (!v2 || (e[i+1] & 2u))) msbc = true;
      codecsKnown = true;
      codecsV2 = v2;
      hasMsbc = msbc;
    }
  }

  bool queued() const
  {
    for (const auto &s : links) if (s.count || s.owed) return true;
    return false;
  }
  void sent(Link &s, uint64_t now, uint8_t bytes, bool queuedPacket)
  {
    note(Sent);
    ++current.sent;
    current.txBytes += bytes;
    if (s.rate && (bytes & 1u)) ++current.oddPcm;
    ++s.outstanding;
    if (s.lastUs && now >= s.lastUs && now - s.lastUs > current.maxGapUs)
      current.maxGapUs = now - s.lastUs;
    s.lastUs = now;
    if (queuedPacket) {
      const uint64_t at = s.packets[s.head].arrivalUs;
      if (now >= at && now - at > current.maxWaitUs) current.maxWaitUs = now - at;
      // Round the cumulative deadline, not each packet. A 94-byte packet
      // at 32000 B/s represents 2937.5 us; two half-microseconds must not
      // introduce a fresh microsecond of drift. A stall starts a new clock.
      uint64_t duration = uint64_t(bytes) * 1000000u;
      const uint64_t adjusted = duration - s.rounding;
      const uint64_t continued = (adjusted + s.rate - 1u) / s.rate;
      const bool keep = s.nextUs && now >= s.nextUs && now - s.nextUs < continued;
      if (keep) duration = adjusted;
      const uint64_t step = keep ? continued : (duration + s.rate - 1u) / s.rate;
      s.rounding = uint16_t(step * s.rate - duration);
      s.nextUs = (keep ? s.nextUs : now) + step;
      s.remove();
    }
  }
};

} // namespace sm8750bt
