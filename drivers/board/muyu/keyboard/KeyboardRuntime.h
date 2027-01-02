// SPDX-License-Identifier: BSD-2-Clause-Patent
// Worker-owned state. Only the HID feature selector is shared with IOKit.
#pragma once
#include "Wn8030Protocol.h"
#include "HidDescriptors.h"
#include "BitI2c.h"
#include "TouchpadFilter.h"
#include "TouchpadScroll.h"

namespace muyukb {

// The boot ROM and runtime are alternative responders. A miss before the
// first valid runtime frame must not count as a failure of an active link.
struct ProbeHealth {
  uint32_t readErrors = 0, badFrames = 0, lastStatus = 0;

  bool accept(I2cStatus status, const uint8_t *frame) {
    if (status != I2cStatus::ok) {
      ++readErrors;
      lastStatus = static_cast<uint32_t>(status);
      return false;
    }
    if (!frame || !parseFrame(frame, nullptr, kFrameBytes).usable()) {
      ++badFrames;
      return false;
    }
    return true;
  }
};

inline bool advanceHalls(HallDebounce &lid, HallDebounce &table, uint32_t lidIo, uint32_t tableIo) {
  const bool lidChanged = lid.observe(lidIo);
  const bool tableChanged = table.observe(tableIo);
  return lidChanged || tableChanged;
}

// A missed IRQ must not depend on a second falling edge. Retry deadlines use
// elapsed 32-bit time, including clock wrap. Read and write faults are independent.
struct LinkHealth {
  enum class Result : uint8_t { ok, retry, recoverBus, park };
  struct Retry {
    unsigned faults = 0;
    uint32_t since = 0;
    static constexpr unsigned kLimit = 6;
    Result fail(uint32_t now) {
      since = now;
      if (faults < kLimit) ++faults;
      if (faults == kLimit) return Result::park;
      return faults == 3u ? Result::recoverBus : Result::retry;
    }
    uint32_t wait(uint32_t now) const {
      if (!faults) return 0;
      const uint32_t delay = 10u << (faults - 1u);
      return now - since >= delay ? 0u : delay - (now - since);
    }
  } reads, writes;
  uint32_t lastRead = 0;
  bool pending = false;
  bool healthy() const { return reads.faults == 0 && writes.faults == 0; }
  bool wantsRead(uint32_t now, bool irq) {
    pending |= irq;
    return !reads.wait(now) && (pending || now - lastRead >= PollPlan::kDetachedMs);
  }
  Result readComplete(bool ok, uint32_t now) {
    pending = !ok;
    if (!ok) return reads.fail(now);
    lastRead = now;
    reads = Retry{};
    return Result::ok;
  }
  Result writeComplete(bool ok, uint32_t now) {
    if (!ok) return writes.fail(now);
    writes = Retry{};
    return Result::ok;
  }
};

// O81 has two independent replies. F0 acknowledges forwarding by the
// bridge. Only the accessory's own command+value echo reports an effect.
// Neither carries our epoch, so a new connection always performs its first
// write. Never let a delayed echo confirm another value or cancel a first write.
struct Controls {
  static constexpr unsigned kSlots = 5;
  static constexpr uint32_t kReplyMs = 50;
  static constexpr uint32_t kWakeMs = 12000;
  struct Ticket {
    uint32_t epoch = 0;
    unsigned slot = 0;
    ControlCommand op{};
    bool repeat = false;
  };
  ControlCommand desired[kSlots]{}, applied[kSlots]{};
  uint32_t epoch = 0, lastPower = 0, sentAt[kSlots]{};
  unsigned count = 0;
  uint32_t written = 0, observed = 0, confirmed = 0, waiting = 0, retryDue = 0, repeated = 0;
  uint32_t ignored = 0, timeouts = 0, rejected = 0, forwarded = 0, effects = 0;
  uint32_t busy = 0, disconnected = 0, unsupported = 0, sendFailed = 0, ambiguous = 0, retries = 0;
  uint8_t lastOp = 0, lastStatus = 0;
  bool enabled = false;
  // A few hundred bytes suffice for all values actually sent by this driver.
  // Retired, unresolved effects are charged to their exact command and value.
  // A lost reply can thus undercount confirmation; it never blocks new input.
  uint8_t retired[108]{}, outstanding[kSlots]{};
  static unsigned key(ControlCommand op) {
    if (op.cmd == kCmdBacklight && op.value <= 100u) return op.value;
    if (op.cmd == kCmdTouchpadEnable && op.value <= 1u) return 101u + op.value;
    if (op.cmd == kCmdKeyboardPower && op.value == 1u) return 103;
    if (op.cmd == kCmdIndicator) {
      if (op.value == kLedCapsOn) return 104;
      if (op.value == kLedCapsOff) return 105;
      if (op.value == kLedMicOn) return 106;
      if (op.value == kLedMicOff) return 107;
    }
    return 108;
  }
  void retireSlot(unsigned i) {
    const unsigned k = key(applied[i]);
    if (k < sizeof(retired)) {
      const unsigned n = unsigned(retired[k]) + outstanding[i];
      retired[k] = uint8_t(n < 255 ? n : 255);
    }
    outstanding[i] = 0;
    const uint32_t bit = 1u << i;
    waiting &= ~bit;
    retryDue &= ~bit;
    repeated &= ~bit;
  }
  void invalidate() {
    if (++epoch == 0) ++epoch;
    for (unsigned i=0; i<count; ++i) {
      retireSlot(i);
      desired[i] = applied[i] = {};
    }
    count = written = observed = confirmed = 0;
    enabled = false;
  }
  void connect(bool caps, uint32_t touchpad, uint32_t backlight, bool micLight = false) {
    invalidate();
    count = buildAttachCommands(caps, touchpad, backlight, desired, micLight);
    enabled = true;
  }
  void caps(bool on) {
    const uint8_t next = on ? kLedCapsOn : kLedCapsOff;
    if (!enabled || desired[1].value == next) return;
    retireSlot(1);
    desired[1].value = next;
    written &= ~2u;
    observed &= ~2u;
    confirmed &= ~2u;
  }
  bool current(const Ticket &t) const {
    return enabled && t.epoch == epoch && t.slot < count &&
           desired[t.slot].cmd == t.op.cmd && desired[t.slot].value == t.op.value;
  }
  // F0 carries no generation or setting value. A disconnect indication
  // for a command we actually sent warrants an A1, not a synthetic detach.
  bool disconnectHint(ControlReply reply) const {
    if (!enabled || reply.kind != ReplyKind::bridge ||
        reply.value != static_cast<uint8_t>(BridgeStatus::disconnected)) return false;
    for (unsigned i=0; i<count; ++i)
      if ((written & (1u << i)) && applied[i].cmd == reply.cmd) return true;
    return false;
  }
  bool next(uint32_t now, bool keepAlive, Ticket &t) {
    if (!enabled) return false;
    if (keepAlive && now - lastPower >= kWakeMs && (written & 1u)) {
      retireSlot(0);
      written &= ~1u;
      observed &= ~1u;
      confirmed &= ~1u;
    }
    for (unsigned i = 0; i < count; ++i) if (!(written & (1u << i))) {
      t = Ticket{epoch, i, desired[i], false};
      return true;
    }
    for (unsigned i=0; i<count; ++i) if (retryDue & (1u << i)) {
      t = Ticket{epoch, i, desired[i], true};
      return true;
    }
    return false;
  }
  bool wrote(const Ticket &t, bool ok, uint32_t now) {
    if (!current(t) || !ok) return false;
    const uint32_t bit = 1u << t.slot;
    if (t.repeat != bool(retryDue & bit) || t.repeat != bool(written & bit)) return false;
    if (t.repeat) {
      ++retries;
      retryDue &= ~bit;
      repeated |= bit;
    }
    applied[t.slot] = t.op;
    written |= bit;
    if (!t.repeat) observed &= ~bit;
    confirmed &= ~bit;
    waiting |= bit;
    sentAt[t.slot] = now;
    ++outstanding[t.slot];
    if (!t.slot) lastPower = now;
    return true;
  }
  void receive(ControlReply reply, uint32_t now) {
    if (reply.kind == ReplyKind::bridge) {
      lastOp = reply.cmd;
      lastStatus = reply.value;
      if (!reply.value) ++forwarded;
      else {
        ++rejected;
        switch (BridgeStatus(reply.value)) {
          case BridgeStatus::unsupported: ++unsupported; break;
          case BridgeStatus::disconnected: ++disconnected; break;
          case BridgeStatus::busy: ++busy; break;
          case BridgeStatus::sendFailed: ++sendFailed; break;
          default: break;
        }
      }
      return; // no value, no session tag, never confirms a setting
    }
    ++effects;
    const unsigned k = key({reply.cmd,reply.value});
    if (k == sizeof(retired)) { ++ignored; return; }
    for (unsigned i=0; i<count; ++i) {
      const uint32_t bit = 1u << i;
      if ((waiting & bit) && key(applied[i]) == k && now - sentAt[i] < kReplyMs)
        observed |= bit; // an in-window match, even when its generation is unknowable
    }
    if (retired[k]) {
      if (retired[k] != 255) --retired[k];
      ++ambiguous;
      return;
    }
    for (unsigned i=0; i<count; ++i) {
      const uint32_t bit = 1u << i;
      if (!outstanding[i] || !(written & bit) || key(applied[i]) != k) continue;
      --outstanding[i];
      // Charge a late echo exactly once. It no longer cancels a retry, but
      // must not also consume that retry's own reply as historical debt.
      if (!(waiting & bit) || now - sentAt[i] >= kReplyMs) { ++ignored; return; }
      retireSlot(i);
      confirmed |= bit;
      return;
    }
    ++ignored;
  }
  void expire(uint32_t now) {
    for (unsigned i=0; i<count; ++i) {
      const uint32_t bit = 1u << i;
      if (!(waiting & bit) || now - sentAt[i] < kReplyMs) continue;
      ++timeouts;
      waiting &= ~bit;
      // The power keep-alive has its own slow cadence. Only idempotent
      // accessory settings have a single, nonblocking 50 ms retry.
      if (i && !(repeated & bit)) retryDue |= bit;
      else retireSlot(i);
    }
  }
  // Give a queued echo one read before the 50 ms window closes, even
  // when its IRQ pulse was entirely between polls. Coalesce nearby slots.
  bool checkInbox(uint32_t now, uint32_t lastRead) const {
    constexpr uint32_t lead = 3u * PollPlan::kActiveMs;
    if (now - lastRead < lead) return false;
    for (unsigned i=0; i<count; ++i) {
      if (!(waiting & (1u << i))) continue;
      const uint32_t age = now - sentAt[i];
      if (age >= kReplyMs - lead && age < kReplyMs) return true;
    }
    return false;
  }
  uint32_t nextWait(uint32_t now, uint32_t budget) const {
    if ((retryDue || waiting) && budget > PollPlan::kActiveMs) budget = PollPlan::kActiveMs;
    for (unsigned i=0; i<count; ++i) if (waiting & (1u << i)) {
      const uint32_t age = now - sentAt[i];
      const uint32_t left = age < kReplyMs ? kReplyMs - age : 1u;
      if (left < budget) budget = left;
    }
    const uint32_t powerAge = now - lastPower;
    if ((written & 1u) && powerAge < kWakeMs && kWakeMs - powerAge < budget)
      budget = kWakeMs - powerAge;
    return budget;
  }
};

// One bounded pass per worker wakeup. Probe and runtime consume the very
// same decoded frame, including the first key held by an already running MCU.
struct CoverService {
  Controls controls{};
  LinkHealth health{};
  bool attached = false;
  uint32_t readErrors = 0, badFrames = 0, writeErrors = 0, recoveries = 0;
  uint32_t busStuck = 0, frames = 0, lastStatus = 0, hardRestarts = 0;
  bool validated = false, haveFrame = false;
  bool replayPending = false, replaying = false;
  Attachment attachment = Attachment::unknown;
  bool statusProbe = false, awaitingStatus = false, sawStatus = false;
  bool rechecked = false, checkReply = false;
  uint32_t recheckedAt = 0;
  unsigned queryAttempts = 0;
  uint32_t lastQuery = 0, statusQueries = 0, idleFrames = 0, blockedInputs = 0, duplicates = 0;
  bool inhibited() const {
    return attachment == Attachment::pogoFault || attachment == Attachment::transportFault ||
           attachment == Attachment::overCurrent;
  }

  const char *stateName() const {
    if (!validated) return health.healthy() ? "probing" : "recovering";
    if (attachment == Attachment::pogoFault) return "pogo-fault";
    if (attachment == Attachment::transportFault) return "transport-fault";
    if (attachment == Attachment::overCurrent) return "over-current";
    return attached ? "active" : "detached";
  }

  void begin(uint32_t now) {
    health = LinkHealth{};
    health.lastRead = now;
    attached = false;
    validated = haveFrame = replayPending = replaying = false;
    controls.invalidate();
    statusProbe = true;
    awaitingStatus = sawStatus = rechecked = checkReply = false;
    queryAttempts = 0;
    lastQuery = now;
    // A restart must not bypass a reported electrical fault. Only a fresh
    // A2 can clear it. After explicit removal also insist on new evidence.
    if (!inhibited() && attachment != Attachment::removed) attachment = Attachment::unknown;
  }
  template<class IO>
  bool fault(IO &io, LinkHealth::Result result) {
    validated = false;
    if (result == LinkHealth::Result::park) return false;
    if (result == LinkHealth::Result::recoverBus && !io.stopping() && !replaying) {
      io.release();
      // Recovery may reset the MCU without producing a detach edge. Re-read
      // the runtime even for a write failure. Only replay after a valid frame.
      // A broken *later* setting must not get a fresh recovery budget every
      // time replay succeeds in writing an earlier setting.
      replaying = true;
      replayPending = controls.enabled;
      controls.invalidate();
      haveFrame = false;
      health.pending = true;
      ++recoveries;
      if (!io.recover()) ++busStuck;
    }
    return true;
  }
  // Returns zero on terminal failure. The outer worker must quiesce GPIO and
  // release inputs before any power cycle or firmware reload.
  template<class IO>
  __attribute__((noinline)) uint32_t step(IO &io, PollPlan &poll, const uint8_t *probe = nullptr,
                                         bool heldInput = false) {
    const uint32_t start = io.now();
    bool hadInput = false, received = false;
    if (io.stopping()) return 0;
    // A missed IRQ pulse can otherwise cost the entire 200 ms
    // detached interval. While recently active, recheck held input at the
    // existing 30 ms idle interval. Never infer key-up from a quiet FIFO.
    const bool heldDue = heldInput && attached && poll.hasLastInput &&
                         start - poll.lastInputMs < PollPlan::kActiveHoldMs &&
                         start - health.lastRead >= PollPlan::kIdleMs;
    const bool replyDue = checkReply && start - lastQuery >= PollPlan::kIdleMs;
    if (probe || health.wantsRead(start, io.irq() || heldDue || replyDue ||
                                        controls.checkInbox(start, health.lastRead))) {
      uint8_t previous[kFrameBytes]{};
      bool havePrevious = false;
      for (unsigned i = 0; i < PollPlan::kMaxReadAgainDrain && !io.stopping(); ++i) {
        uint8_t readBuffer[kFrameBytes]{};
        const auto rc = probe ? I2cStatus::ok : io.read(readBuffer);
        const uint8_t *raw = probe ? probe : readBuffer;
        probe = nullptr;
        if (io.stopping()) return 0;
        FrameResult fr = parseFrame(rc == I2cStatus::ok ? raw : nullptr, nullptr);
        const uint32_t now = io.now();
        if (rc != I2cStatus::ok || !fr.usable()) {
          if (rc != I2cStatus::ok) { ++readErrors; lastStatus = static_cast<uint32_t>(rc); }
          else ++badFrames;
          // A missing frame might have been the only key-up or drag end.
          // Retire held inputs on the first gap, before a later idle frame
          // can restore transport health. Ordinary idle does not release.
          if (!health.reads.faults) io.release();
          if (!fault(io, health.readComplete(false, now))) return 0;
          break;
        }
        health.readComplete(true, now);
        if (now - lastQuery >= PollPlan::kIdleMs) checkReply = false;
        ++frames;
        haveFrame = received = true;
        // Sequence alone wraps. Compare complete adjacent transfers in
        // this drain only, including an already-read first probe frame.
        bool duplicate = havePrevious;
        for (unsigned j=0; j<kFrameBytes; ++j) {
          if (raw[j] != previous[j]) duplicate = false;
          previous[j] = raw[j];
        }
        havePrevious = true;
        if (duplicate) {
          ++duplicates;
          health.pending = io.irq();
          break;
        }
        // An explicit disconnect overrides every coalesced input report.
        if (!fr.frameType) ++idleFrames;
        const bool input = fr.anyInput();
        const bool disconnect = fr.vendor.hasAttach && !fr.vendor.attached &&
                                (!sawStatus || attachment != fr.vendor.attachment);
        if (fr.vendor.hasAttach) {
          sawStatus = true;
          checkReply = false;
          // A probe never displaces a failed setting. If a valid A2
          // overtakes a failed probe, its retry is no longer needed.
          if (statusProbe) health.writes = LinkHealth::Retry{};
          statusProbe = false;
          if (attachment != fr.vendor.attachment) {
            queryAttempts = 0;
            lastQuery = now;
          }
          attachment = fr.vendor.attachment;
          awaitingStatus = inhibited();
        } else if (fr.vendor.attachment == Attachment::rejected && !attached) {
          awaitingStatus = true;
        }
        const bool next = fr.vendor.hasAttach ? fr.vendor.attached :
            (attached || (fr.anyActivity() && attachment == Attachment::unknown &&
                          fr.vendor.attachment != Attachment::rejected));
        if (input && !next) {
          ++blockedInputs;
          if (fr.anyActivity() && !fr.vendor.hasAttach) {
            if (queryAttempts >= 3 && now - lastQuery >= Controls::kWakeMs) queryAttempts = 0;
            awaitingStatus = true;
          }
        }
        // A detach during sleep also retires the wake-suppression set,
        // even though the worker was already logically disconnected.
        if (next != attached || disconnect) {
          io.release();
          attached = next;
          rechecked = false;
          if (attached) {
            statusProbe = false;
            awaitingStatus = false;
            if (!fr.vendor.hasAttach) attachment = Attachment::unknown;
            controls.connect(io.caps(), io.touch(), io.light(), io.micLight());
          } else controls.invalidate();
          health.writes = LinkHealth::Retry{};
          io.connected(attached);
        } else if (replayPending) {
          controls.connect(io.caps(), io.touch(), io.light(), io.micLight());
        }
        replayPending = false;
        for (unsigned n=0; n<fr.vendor.replyCount; ++n) {
          const auto reply = fr.vendor.replies[n];
          controls.receive(reply,now);
          // A long scheduling gap can place a retry much later than the
          // start of the burst. Its outstanding reply still owns the inbox.
          const bool finished = !awaitingStatus ||
                                (queryAttempts >= 3 && now - lastQuery >= PollPlan::kDetachedMs);
          if (attached && !fr.vendor.hasAttach && controls.disconnectHint(reply) &&
              (!rechecked || (finished && now - recheckedAt >= Controls::kWakeMs))) {
            // A missed removal notification can leave a key or drag held.
            // Coalesce stale F0s and share the existing bounded A1 budget.
            rechecked = true;
            recheckedAt = now;
            checkReply = false;
            awaitingStatus = true;
            queryAttempts = 0;
          }
        }
        if (attached && input) {
          for (unsigned n=0; n<=fr.extra && !io.needsRelease() && !io.stopping(); ++n) {
            FrameInput &set = fr.part(n);
            if (set.activeReport()) io.input(set, now);
          }
          // A failed endpoint can hide a release for a different endpoint in
          // a later part of this transfer. Neutralize the entire input set.
          if (io.needsRelease()) io.release();
          poll.lastInputMs = now;
          poll.hasLastInput = true;
          hadInput = true;
        }
        if (io.needsRelease() || !fr.readAgain || !io.irq()) break;
        if (i + 1 == PollPlan::kMaxReadAgainDrain) health.pending = true;
      }
    }
    if (io.stopping()) return 0;
    const uint32_t now = io.now();
    controls.expire(now);
    controls.caps(io.caps());
    // A lost response is independent of I2C failure. At most three query
    // writes per burst, then wait for A2 or a new activity after 12 s.
    if (awaitingStatus && queryAttempts < 3 && !health.writes.faults &&
        ((attached && !queryAttempts) ||
         now - lastQuery >= (queryAttempts < 2 ? PollPlan::kDetachedMs : 1000u)))
      statusProbe = true;
    Controls::Ticket ticket{};
    // Do not issue writes while the bus is awaiting its first good read.
    if (haveFrame && !health.reads.faults && !health.writes.wait(now) &&
        (statusProbe || controls.next(now, attached, ticket))) {
      const auto rc = io.write(statusProbe ? ControlCommand{kCmdQueryAttach,1} : ticket.op);
      if (io.stopping()) return 0;
      const bool ok = statusProbe ? rc == I2cStatus::ok : controls.wrote(ticket, rc == I2cStatus::ok, io.now());
      if (!ok) {
        ++writeErrors;
        lastStatus = static_cast<uint32_t>(rc);
        if (!fault(io, health.writeComplete(false, io.now()))) return 0;
      } else {
        if (statusProbe) {
          statusProbe = false;
          awaitingStatus = true;
          checkReply = attached;
          lastQuery = io.now();
          ++queryAttempts;
          ++statusQueries;
        }
        health.writeComplete(true, io.now());
      }
    }

    const uint32_t at = io.now();
    if (!health.healthy()) {
      poll.state = LinkState::recovering;
      poll.consecutiveProbeErrors = health.reads.faults + health.writes.faults;
      const uint32_t delay = health.reads.faults ? health.reads.wait(at) : health.writes.wait(at);
      // A control retry must not prevent servicing an incoming key.
      return delay == 0 ? PollPlan::kActiveMs :
             (attached && !health.reads.faults && delay > PollPlan::kActiveMs ? PollPlan::kActiveMs : delay);
    }
    if (!haveFrame) {
      poll.state = LinkState::probing;
      return PollPlan::kDetachedMs;
    }
    if (controls.enabled && controls.written != (1u << controls.count) - 1u) {
      validated = false;
      poll.state = LinkState::probing;
      return PollPlan::kActiveMs;
    }
    if (received || !validated) poll.noteMcuAlive(attached, hadInput, at);
    else poll.refreshActivity(attached, false, at);
    if (!controls.retryDue && !controls.waiting) replaying = false;
    validated = true;
    return controls.nextWait(at,health.pending ? PollPlan::kActiveMs : poll.nextPollMs());
  }
};

struct TrackpadMode {
  // One atomic snapshot: unique native-client registry ID, property evidence
  // and explicit host choice. A change of client invalidates all three.
  // GET has no caller identity: this is a heuristic within a stable, unique
  // client window, never equivalent to a SET of our Input Mode report.
  enum : uint64_t { Family = 1, Geometry = 2, ExplicitMouse = 4, ExplicitMt = 8, Mask = 15 };
  static constexpr uint64_t kOwner = ((uint64_t(1) << 48) - 1) & ~Mask;
  static constexpr uint64_t kNextEpoch = uint64_t(1) << 48;
  uint64_t state = 0;
  uint64_t snapshot() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE); }
  uint64_t match(uint64_t client) {
    const uint64_t owner = client <= (kOwner >> 4) ? client << 4 : 0;
    uint64_t old = snapshot();
    while ((old & kOwner) != owner) {
      const uint64_t next = ((old + kNextEpoch) & ~(kOwner | Mask)) | owner;
      if (__atomic_compare_exchange_n(&state, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return next;
    }
    return old;
  }
  // Ignore a GET that crossed a change of client while copying the report.
  void got(uint8_t id, uint64_t window) {
    const uint64_t bit = id == 0xd1 ? uint64_t(Family) : id == 0xd9 ? uint64_t(Geometry) : 0u;
    if (!bit || !(window & kOwner)) return;
    uint64_t old = snapshot();
    while ((old & ~Mask) == (window & ~Mask) &&
           !__atomic_compare_exchange_n(&state, &old, old | bit, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
  }
  bool native() const {
    const auto s = snapshot();
    if (s & (ExplicitMouse | ExplicitMt)) return (s & ExplicitMt) != 0;
    return (s & (Family | Geometry)) == (Family | Geometry);
  }
  bool explicitMode() const { return (snapshot() & (ExplicitMouse | ExplicitMt)) != 0; }
  bool set(uint8_t id, const uint8_t *p, size_t n, uint64_t window) {
    const bool prefixed = n == 2u && p && p[0] == kCoverReportIdMode &&
                          (!id || id == kCoverReportIdMode);
    if (!p || (!prefixed && !(n == 1 && id == kCoverReportIdMode)) ||
        (p[n - 1] != kMouseMode && p[n - 1] != kTouchpadMode)) return false;
    const auto selection = p[n - 1] == kTouchpadMode ? ExplicitMt : ExplicitMouse;
    uint64_t old = snapshot();
    while ((old & ~Mask) == (window & ~Mask)) {
      const auto next = (old & ~(ExplicitMouse | ExplicitMt)) | selection;
      if (__atomic_compare_exchange_n(&state, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
    }
    return false;
  }
};

// Only neutral reports can be deferred. Do not replay stale motion or
// down events. The worker drains these before routing another frame. A
// bounded failure at terminal shutdown requires detaching the HID service.
struct ReleaseQueue {
  static constexpr unsigned kLimit = 3;
  bool keys = false, consumer = false, mouse = false, touch = false;
  uint32_t timestamp = 0;
  unsigned attempts = 0;
  bool pending() const { return keys || consumer || mouse || touch; }
  void pointer(bool native, uint32_t now) {
    if (native) { touch = true; timestamp = now; }
    else mouse = true;
  }
  template<class Sink>
  bool retry(Sink &sink) {
    if (!pending()) return true;
    if (attempts == kLimit) return false;
    ++attempts;
    if (keys) {
      const uint8_t report[kCoverKeyboardReportBytes] = {kCoverReportIdKeyboard};
      if (sink.submitKeyboard(report)) keys = false;
    }
    if (consumer) {
      const uint8_t report[kCoverConsumerReportBytes] = {kCoverReportIdConsumer};
      if (sink.submitConsumer(report)) consumer = false;
    }
    if (touch || mouse) {
      MtBatch out{};
      out.count = 1;
      if (touch) {
        out.data[0][0] = kMtReportId;
        const uint32_t bits = (timestamp & 0x1fffffu) << 3;
        for (unsigned i = 0; i < 3; ++i) out.data[0][1+i] = uint8_t(bits >> (8u*i));
        out.length[0] = 4;
        if (sink.submitTrackpadBatch(out)) touch = false;
      }
      if (mouse) {
        out = MtBatch{};
        out.count = 1;
        out.data[0][0] = kCoverReportIdMtMouse;
        out.length[0] = kMouseBytes;
        if (sink.submitTrackpadBatch(out)) mouse = false;
      }
    }
    if (!pending()) attempts = 0;
    return !pending();
  }
};

// One stream per frame. A native lift/empty or mouse-up must precede a
// mode change, sleep, detach or bus reset. Keep click choice through drag.
struct PointerStream {
  // A fallback click is decided from a complete group, never its prefix.
  // Keep the leading coordinates for movement, all IDs for validation and
  // the most recent physical switch level. Do not OR a lost button-up away.
  struct MouseGroup {
    TouchpadReport first{};
    uint32_t started = 0;
    uint8_t ids[kMtMaxFingers]{};
    unsigned seen = 0;
    bool pending() const { return first.count != 0; }
    bool expired(uint32_t now) const { return pending() && now - started > kMtStageTimeoutMs; }
    enum class Result { incomplete, complete, invalid };

    Result add(const TouchpadReport &packet, uint32_t now, TouchpadReport &result) {
      if (expired(now)) return Result::invalid;
      if (pending()) {
        if (packet.count != 0) return Result::invalid;
      } else if (packet.count > 3u) {
        if (packet.count > kMtMaxFingers) return Result::invalid;
        first = packet;
        started = now;
        seen = 0;
      } else {
        if (!packet.count) for (const auto &f : packet.fingers) if (f.tip) return Result::invalid;
        result = packet;
        return Result::complete;
      }
      const unsigned remaining = first.count - seen;
      const unsigned expected = remaining > 3u ? 3u : remaining;
      const unsigned before = seen;
      for (const auto &f : packet.fingers) {
        if (!f.tip) continue;
        if (!f.valid || seen >= first.count) return Result::invalid;
        for (unsigned i = 0; i < seen; ++i) if (ids[i] == f.id) return Result::invalid;
        ids[seen++] = f.id;
      }
      if (seen - before != expected) return Result::invalid;
      if (seen < first.count) return Result::incomplete;
      result = first;
      result.buttons = packet.buttons;
      *this = MouseGroup{};
      return Result::complete;
    }
  } group{};
  bool staged() const { return mt.staged() || group.pending(); }
  bool expired(uint32_t now) const { return mt.expired(now) || group.expired(now); }
  MtTracker mt{};
  TouchpadPointer pointer{};
  TouchpadFilter edge{};
  TouchpadScroll scroll{};
  uint32_t badScans = 0, scrollReports = 0, gated = 0;
  uint8_t buttons = 0;
  bool native = false;
  bool requested = false;
  uint32_t lastMove = 0;
  uint8_t suppressClick = 0, physicalButtons = 0;
  bool absolute = false;
  static void mouse(MtBatch &out, uint8_t b, int16_t dx, int16_t dy, int16_t wheel) {
    out.count = 1;
    out.length[0] = kMouseBytes;
    uint8_t *p = out.data[0];
    p[0] = kCoverReportIdMtMouse;
    p[1] = b & 31u;
    writeLe16(p + 2, static_cast<uint16_t>(dx));
    writeLe16(p + 4, static_cast<uint16_t>(dy));
    writeLe16(p + 6, static_cast<uint16_t>(wheel));
  }
  void release(uint32_t now, MtBatch &out) {
    mt.releaseAll(now, out);
    group = MouseGroup{};
    if (!native && buttons) mouse(out, 0, 0, 0, 0);
    buttons = 0;
    suppressClick = physicalButtons = 0;
    absolute = false;
    pointer.reset();
    edge.reset();
    scroll.reset();
  }
  void select(bool useNative, uint32_t now, MtBatch &out) {
    out.count = 0;
    if (native == useNative) return;
    const uint8_t held = physicalButtons | suppressClick;
    release(now, out);
    suppressClick = held;
    native = useNative;
  }
  void request(bool useNative, uint32_t now, MtBatch &out) {
    out.count = 0;
    if (useNative == requested) return;
    requested = useNative;
    select(requested, now, out);
  }
  void prepare(const FrameInput &fr, uint32_t now, MtBatch &out) {
    // Relative-only devices may still bind the Apple personality. Switch
    // once, not once per poll. A mixed frame always has exactly one sink.
    select(requested && fr.hasTouchpad, now, out);
  }
  // O81's bridge only produces complete scans of up to three slots. The
  // generic HID tracker also supports hybrid packets, but this physical
  // path cannot promote an unverified prefix to a contact or click.
  void dispatchO81(FrameInput &fr, uint32_t now, MtBatch &out) {
    out.count = 0;
    if (!fr.hasTouchpad || (!native && fr.hasMouse)) {
      edge.reset();
      scroll.reset();
      dispatch(fr,now,out);
      return;
    }
    unsigned rawTips = 0, reliable = 0;
    for (const auto &f : fr.touchpad.fingers) if (f.tip) {
      ++rawTips;
      if (f.valid && f.inRange) ++reliable;
    }
    if (fr.hasContinuation || !edge.process(fr.touchpad,now)) {
      ++badScans;
      release(now,out);
      return;
    }
    if (rawTips != fr.touchpad.count) ++gated;
    if (native || suppressClick) {
      scroll.reset();
      dispatch(fr,now,out);
      return;
    }
    // Never scroll with a spurious two-finger subset of a palm or swipe.
    int16_t wheel = 0;
    const bool subset = fr.touchpad.count >= 2 && (rawTips != fr.touchpad.count || reliable != rawTips);
    if (subset && !fr.touchpad.buttons) scroll.reset();
    if ((subset && !fr.touchpad.buttons) || scroll.update(fr.touchpad,now,wheel)) {
      pointer.reset();
      if (buttons || wheel) mouse(out,0,0,0,wheel);
      if (wheel) ++scrollReports;
      physicalButtons = buttons = 0;
      absolute = true;
      return;
    }
    dispatch(fr,now,out);
  }
  void dispatch(FrameInput &fr, uint32_t now, MtBatch &out) {
    out.count = 0;
    if (suppressClick) {
      if ((native && !fr.hasTouchpad) || (!fr.hasMouse && !fr.hasTouchpad)) return;
      suppressClick &= !native && fr.hasMouse ? fr.mouse.buttons :
                       fr.hasContinuation ? fr.continuation.buttons : fr.touchpad.buttons;
      fr.mouse.buttons &= ~suppressClick;
      fr.touchpad.buttons &= ~suppressClick;
      fr.continuation.buttons &= ~suppressClick;
    }
    if (native) {
      if (fr.hasTouchpad) {
        absolute = true;
        physicalButtons = fr.hasContinuation ? fr.continuation.buttons : fr.touchpad.buttons;
        mt.processTouchpad(fr.touchpad, now, out);
        if (fr.hasContinuation && mt.staged())
          mt.processTouchpad(fr.continuation, now, out);
      }
      return;
    }
    // Relative packets are authoritative when both formats arrive together.
    if (fr.hasMouse) {
      group = MouseGroup{};
      pointer.reset();
      const auto &m = fr.mouse;
      absolute = false;
      physicalButtons = buttons = m.buttons & 31u;
      mouse(out, buttons, m.dx, m.dy, m.wheel);
      return;
    }
    if (!fr.hasTouchpad) return;
    TouchpadReport tp{};
    auto result = group.add(fr.touchpad, now, tp);
    if (fr.hasContinuation) {
      result = result == MouseGroup::Result::incomplete ?
               group.add(fr.continuation, now, tp) : MouseGroup::Result::invalid;
    }
    if (result == MouseGroup::Result::incomplete) return;
    if (result == MouseGroup::Result::invalid) {
      release(now, out);
      return;
    }
    unsigned tips = 0;
    for (const auto &f : tp.fingers) if (f.valid && f.tip) ++tips;
    if (now - lastMove > kMtPointerGapMs) pointer.reset();
    lastMove = now;
    PointerDelta d = pointer.update(tp);
    uint8_t next = tp.buttons & 7u;
    if (next) {
      if (absolute && physicalButtons == next) next = buttons;
      else if (next == 1u && tips >= 2u) next = 2u;
    }
    absolute = true;
    physicalButtons = tp.buttons;
    if (next != buttons) d.dx = d.dy = 0;
    if (next != buttons || d.dx || d.dy) mouse(out, next, d.dx, d.dy, 0);
    buttons = next;
  }
};

// Filter *only* usages known to have been down across this sleep. A simultaneous
// different key is delivered immediately. No key codes enter the diagnostics.
struct WakeFilter {
  KeyboardReport keys{};
  uint16_t usages[2]{};
  uint8_t mouse = 0;
  void arm(const KeyStateTracker &held, uint8_t buttons) {
    // A release synthesized for the OS was not a release by the user.
    // Merge the still-suppressed usages with new, unsuppressed usages.
    keys.modifiers |= held.keyboard.modifiers;
    for (uint8_t k : held.keyboard.keys) {
      if (!k) continue;
      bool present = false;
      for (uint8_t tracked : keys.keys) if (tracked == k) present = true;
      if (!present) for (auto &tracked : keys.keys) if (!tracked) { tracked = k; break; }
    }
    const uint16_t heldUsages[] = {held.consumer.usage, held.consumer.secondUsage};
    for (const auto v : heldUsages) {
      if (!v || v == usages[0] || v == usages[1]) continue;
      for (auto &old : usages) if (!old) { old = v; break; }
    }
    mouse |= buttons;
  }
  void filter(FrameInput &f) {
    if (f.hasKeyboard && !f.errorRollOver) {
      auto &kb = f.keyboard;
      keys.modifiers &= kb.modifiers;
      kb.modifiers &= ~keys.modifiers;
      for (uint8_t &old : keys.keys) {
        if (!old) continue;
        bool seen = false;
        for (uint8_t &v : kb.keys) {
          if (v == old) { v = 0; seen = true; }
        }
        if (!seen) old = 0;
      }
      unsigned n = 0;
      for (uint8_t key : kb.keys) if (key) kb.keys[n++] = key;
      while (n < 6u) kb.keys[n++] = 0;
    }
    if (f.hasConsumer) {
      auto &c = f.consumer;
      for (auto &old : usages) {
        if (!old) continue;
        if (old != c.usage && old != c.secondUsage) old = 0;
        if (old == c.usage) c.usage = 0;
        if (old == c.secondUsage) c.secondUsage = 0;
      }
      if (!c.usage) { c.usage = c.secondUsage; c.secondUsage = 0; }
    }
    if (f.hasMouse || f.hasTouchpad) {
      mouse &= (f.hasTouchpad ? f.touchpad.buttons : 0u) | (f.hasMouse ? f.mouse.buttons : 0u);
      f.mouse.buttons &= ~mouse;
      f.touchpad.buttons &= ~mouse;
      f.continuation.buttons &= ~mouse;
    }
  }
};

// Shared by the worker and the host wire-to-HID tests. A malformed suffix
// prevents the entire transfer from getting here. Every valid input report
// is handled in wire order, with a single pointer source per transfer.
struct CoverHidState {
  KeyStateTracker keys{};
  PointerStream pointer{};
  WakeFilter wake{};
  ReleaseQueue releases{};
  uint8_t lastButtons = 0;
  bool holdsInput() const {
    return keys.hasHeldInput() || pointer.buttons || pointer.mt.buttonDown() || pointer.mt.activeContacts();
  }

  template<class Sink>
  bool sendPointer(Sink *sink, const MtBatch &batch, uint32_t now) {
    if (!batch.count) return true;
    if (sink && sink->submitTrackpadBatch(batch)) return true;
    releases.pointer(batch.data[0][0] == kMtReportId, now + 1u);
    MtBatch ignored{};
    pointer.release(now, ignored);
    lastButtons = 0;
    return false;
  }

  template<class Sink>
  bool release(Sink *sink, uint32_t now) {
    uint8_t kb[kCoverKeyboardReportBytes]{}, media[kCoverConsumerReportBytes]{};
    MtBatch mt{};
    const bool held = keys.buildReleaseReports(kb, media);
    pointer.release(now, mt);
    lastButtons = 0;
    if (sink) {
      if (held) {
        if (!sink->submitKeyboard(kb)) releases.keys = true;
        if (!sink->submitConsumer(media)) releases.consumer = true;
      }
      (void)sendPointer(sink, mt, now);
    }
    return held || mt.count;
  }

  template<class Sink>
  // Keep the temporary MT batch out of the transport's kernel stack frame.
  __attribute__((noinline)) void dispatch(FrameInput &fr, uint32_t now, Sink &sink, bool useTrackpad) {
    if (fr.mixedPointers) {
      if (pointer.requested) fr.hasMouse = false;
      else fr.hasTouchpad = false;
    }
    wake.filter(fr);
    for (unsigned i=0; i<fr.inputCount && !releases.pending(); ++i) {
      const auto id = fr.order[i];
      if (id == kReportKeyboard && !fr.errorRollOver) {
        keys.onKeyboard(fr.keyboard);
        uint8_t report[kCoverKeyboardReportBytes];
        packCoverKeyboardReport(fr.keyboard, report);
        if (!sink.submitKeyboard(report)) releases.keys = true;
      } else if (id == kReportConsumer) {
        keys.onConsumer(fr.consumer);
        uint8_t report[kCoverConsumerReportBytes];
        packCoverConsumerReport(fr.consumer, report);
        if (!sink.submitConsumer(report)) releases.consumer = true;
      } else if (useTrackpad && ((id == kReportTouchpad && fr.hasTouchpad) ||
                                 (id == kReportMouse && fr.hasMouse))) {
        MtBatch batch{};
        pointer.prepare(fr, now, batch);
        if (!sendPointer(&sink, batch, now)) return;
        pointer.dispatchO81(fr, now, batch);
        lastButtons = pointer.physicalButtons;
        if (!sendPointer(&sink, batch, now)) return;
      }
    }
  }
};

}  // namespace muyukb
