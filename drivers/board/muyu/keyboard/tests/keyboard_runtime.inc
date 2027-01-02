// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoverService is the same implementation instantiated by the production worker.
struct FakeCover {
  uint8_t raw[kFrameBytes]{};
  uint32_t ms = 100, reads = 0, writes = 0, inputs = 0, releases = 0, resets = 0, changes = 0;
  I2cStatus r = I2cStatus::ok, w = I2cStatus::ok;
  bool interrupt = false, storm = false, paused = false, low = false, led = false;
  uint8_t heldKey = 0;
  uint8_t failOpcode = 0;
  ControlCommand last{};
  FrameInput lastInput{};
  void begin(uint8_t type = 0x39) {
    memset(raw, 0, sizeof(raw));
    raw[0] = kFrameMagic;
    raw[2] = type;
  }
  void seal() { raw[67] = sum8(raw + 2, 65); }
  void vendor(unsigned at, uint8_t kind, uint8_t len, uint8_t a, uint8_t b) {
    auto *p = raw + at;
    if (at != 3) raw[2] = 0x4a;
    p[0] = kind == kVendorAttach ? kReportVendor32 : kReportVendor16;
    memset(p + 1, 0, reportSize(p[0],0) - 1);
    p[1] = 0x31;
    p[2] = 0x38;
    p[3] = 0x80;
    p[4] = kind;
    p[5] = len;
    p[6] = a;
    p[7] = b;
    if (kind == kVendorAttach) {
      p[6] = 1;
      p[8] = 0xff;
      p[9] = a;
    }
    p[6 + len] = sum8(p, 6 + len);
    seal();
  }
  void key(uint8_t k) {
    begin();
    raw[3] = kReportKeyboard;
    raw[6] = k;
    seal();
  }
  FrameResult decoded() const { return parseFrame(raw, nullptr); }
  uint32_t now() const { return ms; }
  bool stopping() const { return paused; }
  bool needsRelease() const { return false; }
  bool irq() const { return interrupt || storm; }
  bool caps() const { return led; }
  uint32_t touch() const { return 1; }
  uint32_t light() const { return 56; }
  bool micLight() const { return true; }
  bool recover() { ++resets; CHECK(releases != 0u); return !low; }
  void release() { ++releases; heldKey = 0; }
  I2cStatus read(uint8_t *p) {
    interrupt = false;
    ++reads;
    memcpy(p, raw, sizeof(raw));
    ++raw[1]; // V209 rolls the transfer sequence even if key state is unchanged
    return r;
  }
  I2cStatus write(ControlCommand cmd) {
    ++writes;
    last = cmd;
    return failOpcode && cmd.cmd == failOpcode ? I2cStatus::nackData : w;
  }
  void connected(bool) { ++changes; }
  void input(FrameInput &f, uint32_t) {
    ++inputs;
    lastInput = f;
    if (f.hasKeyboard && !f.errorRollOver) heldKey = f.keyboard.keys[0];
  }
};

static void testInputLossAndReplay() {
  FakeCover io;
  PollPlan poll{};
  CoverService cover;
  poll.reset(true);
  cover.begin(io.ms);
  io.key(4);
  io.interrupt = true;
  for (int i=0; i<5; ++i) io.ms += cover.step(io, poll);
  CHECK(cover.validated && cover.attached && io.heldKey == 4 && io.writes == 5);
  // A quiet MCU during an ordinary long press does not imply a physical up.
  io.begin(0);
  io.seal();
  const auto before = io.releases;
  for (unsigned n = 0; n < 20; ++n) {
    io.ms += 200;
    CHECK(cover.step(io, poll));
  }
  CHECK(io.heldKey == 4 && io.releases == before);
  io.key(0);
  io.raw[67] ^= 1u;
  io.interrupt = true;
  CHECK(cover.step(io, poll) && cover.badFrames == 1 && !cover.validated);
  io.begin(0);
  io.seal();
  for (unsigned n = 0; n < 20; ++n) {
    io.ms += 200;
    CHECK(cover.step(io, poll));
  }
  CHECK(!io.heldKey && io.releases == before + 1 && cover.validated && !cover.recoveries);
  io.key(9);
  io.interrupt = true;
  CHECK(cover.step(io, poll) && io.heldKey == 9);
  const auto previousEpoch = cover.controls.epoch;
  const auto writes = io.writes;
  io.r = I2cStatus::busBusy;
  io.interrupt = true;
  for (int i=0; i<3; ++i) io.ms += cover.step(io, poll);
  CHECK(!io.heldKey && !cover.validated && cover.recoveries == 1);
  CHECK(!cover.controls.written && cover.replayPending);
  io.r = I2cStatus::ok;
  io.led = true;
  io.begin();
  io.vendor(3, kVendorAttach, 13, 0x23, 0);
  for (int i=0; i<5; ++i) {
    // First response arrives after recovery without a fresh observed IRQ.
    if (i) io.interrupt = true;
    io.ms += cover.step(io, poll);
    CHECK(io.writes == writes + unsigned(i) + 1u);
    if (i == 1) CHECK(io.last.value == kLedCapsOn);
  }
  const auto replayEpoch = cover.controls.epoch;
  CHECK(cover.validated && replayEpoch != previousEpoch && cover.controls.written == 31);
  for (unsigned i = 0; i < 10; ++i) {
    io.interrupt = true;
    CHECK(cover.step(io, poll));
  }
  CHECK(io.writes == writes + 5 && cover.controls.epoch == replayEpoch);
  // When only the last setting is broken, successful early writes in a
  // replay cannot allow another unbounded recovery/replay cycle.
  FakeCover broken;
  broken.failOpcode = kCmdBacklight;
  broken.key(4);
  broken.interrupt = true;
  CoverService svc;
  svc.begin(broken.ms);
  unsigned passes = 0;
  for (; passes < 300; ++passes) {
    const auto wait = svc.step(broken, poll);
    if (!wait) break;
    broken.ms += wait;
  }
  CHECK(passes < 300 && svc.recoveries == 1 && !svc.validated && broken.writes < 30);
}

static void testRuntimeService() {
  testInputLossAndReplay();
  PollPlan poll{};
  FakeCover io;
  CoverService s;
  poll.reset(true);
  s.begin(io.ms);
  io.key(4);
  // The first successful probe is not thrown away. During initialization,
  // reports keep flowing even though at most one write is made per pass.
  CHECK(s.step(io, poll) == PollPlan::kDetachedMs && !s.validated && !io.reads && !io.writes);
  CHECK(s.step(io, poll, io.raw) && io.reads == 0 && io.inputs == 1 && s.attached);
  for (unsigned i = 0; i < 4; ++i) {
    io.ms += 4;
    io.interrupt = true;
    CHECK(s.step(io, poll));
  }
  CHECK(io.writes == 5 && io.inputs == 5 && s.validated && s.controls.written == 31);
  CHECK(!s.controls.confirmed && poll.state == LinkState::attachedActive);
  const auto generation = s.controls.epoch;
  io.begin();
  io.vendor(3, kVendorAttach, 13, 0x23, 0);
  io.interrupt = true;
  CHECK(s.step(io, poll) && io.writes == 5 && generation == s.controls.epoch);
  io.begin();
  io.vendor(3, kVendorAck, 2, kCmdKeyboardPower, 0);
  io.interrupt = true;
  CHECK(s.step(io, poll) && io.writes == 5 && s.controls.forwarded == 1 && !s.controls.confirmed);
  io.ms = UINT32_MAX - 4u;
  io.interrupt = true;
  io.r = I2cStatus::nackAddress;
  CHECK(s.step(io, poll) == 10);
  CHECK(!io.interrupt && !s.validated && s.health.pending && s.readErrors == 1);
  const auto attempts = io.reads;
  io.ms += 8;
  CHECK(s.step(io, poll) == 2 && io.reads == attempts && poll.consecutiveProbeErrors == 1);
  io.r = I2cStatus::ok;
  io.ms += 2;
  io.key(5);
  CHECK(s.step(io, poll) && io.reads == attempts + 1 && s.validated);
  CHECK(io.lastInput.keyboard.keys[0] == 5 && !s.health.pending);
  io.storm = true;
  const auto drained = io.reads;
  CHECK(s.step(io, poll) == 4 && io.reads == drained + PollPlan::kMaxReadAgainDrain);
  io.storm = false;
  io.begin(0);
  io.seal();
  io.ms += Controls::kWakeMs;
  io.w = I2cStatus::nackData;
  CHECK(s.step(io, poll) && !s.validated && s.writeErrors == 1);
  CHECK(io.last.cmd == kCmdKeyboardPower && !(s.controls.written & 1u));
  io.ms += 5;
  io.key(7);
  io.interrupt = true;
  CHECK(s.step(io, poll) && io.lastInput.keyboard.keys[0] == 7 && s.writeErrors == 1);
  CHECK(!s.validated && s.health.writes.faults == 1);
  io.ms += 5;
  io.w = I2cStatus::ok;
  CHECK(s.step(io, poll) && s.validated && s.controls.lastPower == io.ms);
  io.led = true;
  io.w = I2cStatus::stretchTimeout;
  io.ms += 4;
  CHECK(s.step(io, poll) && !s.validated && !(s.controls.written & 2u));
  CHECK(s.controls.applied[1].value == kLedCapsOff);
  io.ms += 10;
  io.w = I2cStatus::ok;
  CHECK(s.step(io, poll) && s.controls.applied[1].value == kLedCapsOn);
  const auto epoch = s.controls.epoch, oldInputs = io.inputs;
  io.key(9);
  io.vendor(12, kVendorAttach, 13, 0, 0);
  io.raw[22] ^= 1;
  io.seal();
  io.interrupt = true;
  CHECK(s.step(io, poll) && s.badFrames == 1 && io.inputs == oldInputs);
  CHECK(s.attached && s.controls.epoch == epoch);
  io.raw[22] ^= 1;
  io.seal();
  io.ms += 10;
  const auto beforeRelease = io.releases;
  CHECK(s.step(io, poll) == PollPlan::kDetachedMs && io.releases == beforeRelease + 1);
  CHECK(!s.attached && !s.controls.enabled && io.inputs == oldInputs);
  const auto gone = s.controls.epoch;
  io.interrupt = true;
  CHECK(s.step(io, poll) == 200 && io.releases == beforeRelease + 1 && gone == s.controls.epoch);
  io.key(11);
  io.interrupt = true;
  CHECK(s.step(io, poll) && !s.attached && s.controls.epoch == gone && io.inputs == oldInputs);
  io.begin();
  io.vendor(3, kVendorAttach, 13, 0x23, 0);
  io.interrupt = true;
  CHECK(s.step(io, poll) && s.attached && s.controls.epoch != gone);
  CHECK(s.controls.written == 1 && io.last.cmd == kCmdKeyboardPower);
  io.ms += 4;
  CHECK(s.step(io, poll) && io.last.value == kLedCapsOn);
  // A permanently low bus cannot keep the worker spinning. Idle polls and
  // valid input during a failing write series cannot forgive bus faults.
  for (unsigned which = 0; which < 3; ++which) {
    FakeCover b;
    CoverService c;
    c.begin(b.ms);
    b.low = true;
    b.key(4);
    b.interrupt = true;
    if (!which) b.r = I2cStatus::busBusy;
    if (which == 1) b.raw[67] ^= 0x40;
    if (which == 2) { b.w = I2cStatus::nackAddress; b.storm = true; }
    unsigned steps = 0;
    for (; steps < 150; ++steps) {
      const auto wait = c.step(b, poll);
      if (!wait) break;
      b.ms += wait;
    }
    CHECK(steps < 150 && !c.validated && c.busStuck == 1 && b.resets == 1);
    CHECK(c.readErrors + c.badFrames + c.writeErrors == LinkHealth::Retry::kLimit);
    if (which == 2) CHECK(b.inputs && b.writes == LinkHealth::Retry::kLimit);
  }
  // Ten minutes of modeled inactivity with sporadic empty responses. No
  // incoming edge is required for a periodic read, nor for recovery.
  FakeCover idle;
  CoverService settled;
  settled.begin(idle.ms);
  idle.key(4);
  idle.interrupt = true;
  CHECK(settled.step(idle, poll));
  idle.key(0);
  idle.interrupt = true;
  CHECK(settled.step(idle, poll));
  idle.begin(0);
  idle.seal();
  while (idle.ms < 600100u) {
    const auto wait = settled.step(idle, poll);
    CHECK(wait != 0);
    if (!wait) break;
    idle.ms += wait;
  }
  CHECK(settled.validated && idle.reads > 2500 && idle.reads < 3100);
  CHECK(idle.writes >= 57 && idle.writes <= 59 && !settled.recoveries);
  idle.key(20);
  idle.interrupt = true;
  CHECK(settled.step(idle, poll) && idle.lastInput.keyboard.keys[0] == 20);
  const auto heldInputs = idle.inputs, releases = idle.releases;
  for (unsigned i = 0; i < 20; ++i) {
    idle.ms += 10;
    CHECK(settled.step(idle, poll));
  }
  CHECK(idle.inputs == heldInputs + 1 && idle.releases == releases);
  HallDebounce l, t;
  CHECK(advanceHalls(l, t, true, true) && l.initialized && t.initialized);
  CHECK(!advanceHalls(l, t, false, false));
  CHECK(advanceHalls(l, t, false, false) && l.closed && t.closed);
  CHECK(!advanceHalls(l, t, 1, 1)); // unconfirmed open
  CHECK(advanceHalls(l, t, UINT32_MAX, 1) && l.closed && !l.readable && !t.closed);
  CHECK(!advanceHalls(l, t, UINT32_MAX, 1));
  CHECK(!advanceHalls(l, t, 1, 1) && !l.readable);
  CHECK(advanceHalls(l, t, 1, 1) && l.readable && !l.closed);
  // Exercise independent signals, repeated edges, invalid reads and noise.
  constexpr unsigned settleValues[] = {0u, 1u, 2u, 3u, 16u};
  for (unsigned settle : settleValues) {
    HallDebounce h;
    h.requiredSamples = settle;
    CHECK(!h.observe(UINT32_MAX) && !h.initialized && !h.readable);
    CHECK(h.observe(1) && h.initialized && h.readable && !h.closed);
    for (unsigned j = 0; j < 300; ++j) {
      const bool target = !h.closed;
      for (unsigned n = 1; n < settle; ++n) CHECK(!h.observe(target ? 0u : 1u));
      CHECK(h.observe(target ? 0u : 1u) && h.closed == target);
      CHECK(!h.observe(target ? 0u : 1u));
    }
  }
}

static void testControlsAndWake() {
  Controls c;
  c.connect(true, 1, 63, true);
  Controls::Ticket old{}, now{};
  CHECK(c.next(10, false, old) && c.wrote(old, true, 10));
  c.invalidate();
  c.connect(false, 1, 63, true);
  CHECK(c.next(11, false, now) && !c.wrote(old, true, 12) && c.wrote(now, true, 12));
  // The old power echo could belong to either generation. Neither a bridge
  // status nor a mismatched LED value confirms any current setting.
  for (unsigned status = 0; status < 6; ++status)
    c.receive({ReplyKind::bridge, kCmdKeyboardPower, uint8_t(status)}, 13);
  CHECK(c.forwarded == 1 && c.rejected == 5 && !c.confirmed);
  CHECK(c.unsupported == 1 && c.disconnected == 1 && c.busy == 1 && c.sendFailed == 1);
  c.receive({ReplyKind::effect, kCmdKeyboardPower, 1}, 14);
  CHECK(!c.confirmed && c.ambiguous == 1 && c.observed == 1);
  c.receive({ReplyKind::effect, kCmdKeyboardPower, 1}, 15);
  CHECK(c.confirmed == 1 && !c.waiting);
  for (unsigned i=1; i<5; ++i) {
    CHECK(c.next(16+i, false, now) && now.slot == i && c.wrote(now,true,16+i));
  }
  CHECK(c.written == 31 && c.waiting == 30 && !c.next(22,false,now));
  c.receive({ReplyKind::effect, kCmdIndicator, kLedCapsOn}, 23);
  c.receive({ReplyKind::effect, kCmdIndicator, kLedMicOn}, 24);
  c.receive({ReplyKind::effect, kCmdBacklight, 64}, 25);
  CHECK(c.ignored == 3 && c.confirmed == 1);
  c.receive({ReplyKind::effect, kCmdIndicator, kLedMicOff}, 26);
  CHECK(c.confirmed == 9);
  c.receive({ReplyKind::effect, kCmdIndicator, kLedCapsOff}, 27);
  c.receive({ReplyKind::effect, kCmdTouchpadEnable, 1}, 28);
  CHECK(c.confirmed == 15 && c.waiting == 16);
  c.expire(69);
  CHECK(c.waiting == 16 && !c.retryDue && c.nextWait(69,200) == 1);
  c.receive({ReplyKind::effect, kCmdBacklight, 63}, 70); // exactly 50 ms
  c.expire(70);
  CHECK(c.ignored == 4 && c.retryDue == 16 && c.timeouts == 1);
  CHECK(c.next(71,false,now) && now.slot == 4 && now.repeat);
  CHECK(!c.wrote(now,false,71) && c.wrote(now,true,72) && !c.wrote(now,true,72));
  c.receive({ReplyKind::effect, kCmdBacklight, 63}, 73);
  CHECK(c.confirmed == 31 && !c.waiting && c.retries == 1 && !c.retired[63]);
  CHECK(!c.next(12011,true,now) && c.next(12012,true,now) && now.slot == 0);
  CHECK(c.wrote(now,true,12012) && c.confirmed == 30);
  c.expire(12062);
  CHECK(!c.next(12063,true,now) && c.timeouts == 2);
  // Missing effects cannot turn a responding device into an I2C fault.
  FakeCover io;
  CoverService svc;
  PollPlan poll;
  poll.reset(true);
  svc.begin(io.ms);
  io.key(4);
  io.storm = true;
  for (unsigned i = 0; i < 300; ++i) {
    const auto delay = svc.step(io, poll);
    CHECK(delay);
    io.ms += delay;
  }
  CHECK(io.inputs > 0 && svc.validated && svc.controls.timeouts == 9 && io.writes == 9);
  CHECK(svc.controls.retries == 4 && !svc.writeErrors && !svc.recoveries);
  const auto oldWrites = io.writes, oldReads = io.reads;
  io.paused = true;
  CHECK(!svc.step(io, poll) && oldWrites == io.writes && oldReads == io.reads);
  WakeFilter wf;
  KeyStateTracker keys;
  keys.keyboard.keys[0] = 4;
  keys.keyboard.modifiers = 2;
  keys.consumer.usage = 40;
  wf.arm(keys, 1);
  FrameResult f;
  f.hasKeyboard = f.hasConsumer = f.hasMouse = true;
  f.mouse.buttons = 1;
  f.keyboard = keys.keyboard;
  f.keyboard.keys[1] = 11;
  f.consumer.usage = 40;
  wf.filter(f);
  CHECK(!f.keyboard.modifiers && f.keyboard.keys[0] == 11 && !f.keyboard.keys[1]);
  CHECK(!f.mouse.buttons && !f.consumer.usage);
  // A second OFF arrives before the original physical release. The
  // synthetic OS release must not be mistaken for that physical release.
  wf.arm(KeyStateTracker{}, 0);
  f.keyboard = keys.keyboard;
  f.consumer.usage = 40;
  f.mouse.buttons = 1;
  wf.filter(f);
  CHECK(!f.keyboard.keys[0] && !f.keyboard.modifiers && !f.consumer.usage && !f.mouse.buttons);
  f.keyboard = {};
  wf.filter(f);
  f.keyboard.keys[0] = 4;
  wf.filter(f);
  CHECK(f.keyboard.keys[0] == 4);
  wf.arm(keys, 1);
  f.errorRollOver = true;
  f.keyboard = {};
  wf.filter(f);
  f.errorRollOver = false;
  f.keyboard.keys[0] = 4;
  wf.filter(f);
  CHECK(f.keyboard.keys[0] == 0);
  wf = WakeFilter{}; // physical detach
  f.keyboard.keys[0] = 4;
  wf.filter(f);
  CHECK(f.keyboard.keys[0] == 4);
}

// Exercise the existing generic tracker independently. No O81 packet
// with more than three contacts is accepted by the physical decoder.
static FrameInput genericPart(unsigned count, unsigned offset, unsigned buttons, bool coalesced) {
  FrameInput f{};
  f.hasTouchpad = true;
  f.hasContinuation = coalesced;
  for (unsigned p = 0; p < (coalesced ? 2u : 1u); ++p) {
    const unsigned from = offset + 3*p;
    auto &packet = p ? f.continuation : f.touchpad;
    packet.buttons = p + 1u == (coalesced ? 2u : 1u) ? buttons : 1;
    packet.count = from ? 0 : count;
    for (unsigned j=0; j<3 && from+j<count; ++j) {
      packet.fingers[j] = {true,true,true,uint8_t(from+j+1),uint16_t(from+j+8),0};
    }
  }
  return f;
}

static void testHybridMouse() {
  auto part = genericPart;
  for (unsigned count = 4; count <= 8; ++count) {
    for (unsigned coalesce = 0; coalesce < 3; ++coalesce) {
      if (coalesce == 2 && count <= 6) continue;
      PointerStream stream;
      MtBatch out;
      uint32_t now = UINT32_MAX - 9;
      const unsigned levels[] = {0, 1, 0};
      for (auto endButtons : levels) {
        const auto wasDown = stream.buttons;
        for (unsigned offset=0; offset<count;) {
          const bool pair = (coalesce == 1 && !offset) || (coalesce == 2 && offset == 3);
          const unsigned next = offset + (pair ? 6 : 3);
          auto f = part(count, offset, next < count ? 1 : endButtons, pair);
          stream.prepare(f, now, out);
          CHECK(!out.count && !stream.native);
          stream.dispatch(f, now, out);
          if (next < count) {
            CHECK(stream.staged() && !out.count && stream.buttons == wasDown);
          } else {
            CHECK(!stream.staged() && stream.buttons == (endButtons ? 2u : 0u));
            CHECK(out.count == unsigned(wasDown != stream.buttons));
            if (out.count) CHECK(out.data[0][1] == stream.buttons && out.data[0][0] == kCoverReportIdMtMouse);
          }
          now += 3;
          offset = next;
        }
      }
    }
  }
  PointerStream stream;
  MtBatch out;
  auto first = part(4, 0, 1, false);
  auto final = part(4, 3, 0, false);
  stream.dispatch(first, 0, out);
  CHECK(!out.count && !stream.buttons && stream.staged());
  stream.dispatch(final, 4, out);
  CHECK(!out.count && !stream.buttons && !stream.staged());
  auto orphan = part(4, 3, 1, false);
  stream.dispatch(orphan, 3000, out);
  CHECK(!out.count && !stream.buttons);
  auto pressed = part(4, 0, 1, true);
  stream.dispatch(pressed, 3001, out);
  CHECK(out.count == 1 && stream.buttons == 2);
  stream.dispatch(first, 3002, out);
  CHECK(stream.staged() && stream.expired(3011));
  stream.release(3011, out);
  CHECK(!stream.buttons && out.count == 1 && !out.data[0][1] && !stream.staged());
  stream.dispatch(first, 3020, out);
  stream.dispatch(orphan, 3031, out);
  CHECK(!out.count && !stream.buttons && !stream.staged());
  stream.dispatch(pressed, 3100, out);
  stream.dispatch(first, 3101, out);
  auto duplicate = part(4, 3, 1, false);
  duplicate.touchpad.fingers[0].id = 1;
  stream.dispatch(duplicate, 3102, out);
  CHECK(!stream.staged() && !stream.buttons && out.count == 1 && !out.data[0][1]);
  auto incomplete = part(5, 0, 1, false);
  stream.dispatch(incomplete, 3200, out);
  stream.dispatch(orphan, 3201, out);
  CHECK(!out.count && !stream.buttons && !stream.staged());
}

static void testPointerModes() {
  testHybridMouse();
  // Decode the actual short HID items. No fabricated wire lengths in the
  // fallback: all feature/input sizes include the ID on the numbered device.
  uint32_t bitWidth = 0, count = 0, id = 0;
  uint32_t inputs[256]{}, features[256]{};
  for (size_t i = 0; i < sizeof(kTrackpadMtDescriptor);) {
    uint8_t tag = kTrackpadMtDescriptor[i++];
    const size_t width = (tag & 3) == 3 ? 4 : (tag & 3);
    CHECK(width <= sizeof(kTrackpadMtDescriptor) - i);
    if (width > sizeof(kTrackpadMtDescriptor) - i) break;
    unsigned val = 0;
    for (size_t j = 0; j < width; ++j) val |= unsigned(kTrackpadMtDescriptor[i++]) << (8*j);
    switch (tag & ~3u) {
    case 0x74: bitWidth = val; break;
    case 0x94: count = val; break;
    case 0x84: id = val; CHECK(id < 256); break;
    case 0x80: inputs[id] += bitWidth * count; break;
    case 0xb0: features[id] += bitWidth * count; break;
    }
  }
  CHECK(inputs[kCoverReportIdMtMouse] == 8u * (kMouseBytes - 1));
  CHECK(inputs[kMtReportId] == 8u * (kMtMaxReportBytes - 1));
  CHECK(features[kCoverReportIdMode] == 8u);
  for (unsigned f = 0; f < 256; ++f) {
    size_t n = 0;
    if (lookupMtFeatureReport(uint8_t(f), nullptr, &n)) CHECK(features[f] == 8u * (n - 1));
  }
  TrackpadMode m;
  CHECK(!m.native());
  auto window = m.match(0);
  m.got(0xd1u, window);
  window = m.match(100);
  m.got(0xd9u, window);
  CHECK(!m.native());
  auto second = m.match(101);
  m.got(0xd1u, second);
  m.got(0xd9u, window);
  CHECK(!m.native());
  m.got(0xd9u, second);
  CHECK(m.native() && !m.explicitMode());
  const auto oldWindow = second;
  (void)m.match(0);
  second = m.match(101);
  m.got(0xd9u, oldWindow);
  m.got(0xd1u, second);
  CHECK(!m.native());
  m.got(0xd9u, second);
  CHECK(m.native());
  uint8_t v[2] = {kCoverReportIdMode, kMouseMode};
  CHECK(m.set(0, v, 2, second) && !m.native() && m.explicitMode());
  m.got(0xd9u, second);
  CHECK(!m.native());
  window = m.match(0);
  CHECK(!m.explicitMode() && !m.native());
  v[1] = kTouchpadMode;
  CHECK(!m.set(0, v, 2, second));
  CHECK(!m.set(0, nullptr, 0, window) && !m.set(0x7fu, v, 2, window) && !m.set(0, v, 1, window));
  CHECK(m.set(0, v, 2, window) && m.native() && m.explicitMode());
  v[1] = 2;
  CHECK(!m.set(kCoverReportIdMode, v, 2, window) && m.native());
  v[1] = kMouseMode;
  CHECK(m.set(kCoverReportIdMode, &v[1], 1, window) && !m.native());

  PointerStream stream;
  FrameResult fr{};
  fr.hasTouchpad = fr.hasMouse = true;
  fr.mouse = {2, -310, 511, -3};
  auto &tp = fr.touchpad;
  tp.count = 2;
  tp.buttons = 1;
  tp.fingers[0] = {true, true, true, 1, 20, 100};
  tp.fingers[1] = {true, true, true, 2, 90, 100};
  MtBatch batch;
  stream.dispatch(fr, 4, batch);
  CHECK(batch.count == 1 && batch.length[0] == kMouseBytes && batch.data[0][0] == kCoverReportIdMtMouse);
  CHECK(batch.data[0][1] == 2 && int16_t(readLe16(batch.data[0] + 2)) == -310);
  CHECK(readLe16(batch.data[0] + 4) == 511 && int16_t(readLe16(batch.data[0]+6)) == -3);
  stream.release(6, batch);
  CHECK(batch.count == 1 && !batch.data[0][1]);
  fr.hasMouse = false;
  stream.dispatch(fr, 10, batch);
  CHECK(batch.count == 1 && batch.data[0][1] == 2);  // two fingers at click edge
  tp.count = 1;
  tp.fingers[1] = {};
  tp.fingers[0].x += 6;
  stream.dispatch(fr, 15, batch);
  CHECK(batch.count == 1 && batch.data[0][1] == 2 && readLe16(batch.data[0] + 2) == 6);
  stream.select(true, 16, batch);
  CHECK(batch.count == 1 && batch.data[0][0] == kCoverReportIdMtMouse && !batch.data[0][1]);
  stream.dispatch(fr, 17, batch);
  CHECK(batch.count == 1 && batch.data[0][0] == kMtReportId && !(batch.data[0][1] & 1u));
  tp = {};
  stream.dispatch(fr, 18, batch);
  CHECK(batch.count == 2 && batch.length[1] == 4);
  tp.count = 1;
  tp.buttons = 1;
  tp.fingers[0] = {true, true, true, 4, 320, 240};
  stream.dispatch(fr, 20, batch);
  CHECK(batch.count == 2 && !(batch.data[0][1] & 1u) && (batch.data[1][1] & 1u));
  stream.select(false, 21, batch);
  CHECK(batch.count == 2 && batch.data[0][0] == kMtReportId && batch.length[1] == 4);
  stream.release(22, batch);
  CHECK(!batch.count && !stream.mt.activeContacts());
  // Hardware switches to relative-only packets after negotiation.
  stream.request(true, 40, batch);
  fr.hasMouse = true;
  fr.hasTouchpad = false;
  fr.mouse.buttons = 1;
  stream.prepare(fr, 41, batch);
  CHECK(!stream.native && !batch.count);
  stream.dispatch(fr, 41, batch);
  CHECK(batch.count == 1 && batch.data[0][1] == 1);
  stream.request(true, 42, batch);
  CHECK(!batch.count && !stream.native);
  fr.hasTouchpad = true;
  stream.prepare(fr, 43, batch);
  CHECK(stream.native && batch.count == 1 && batch.data[0][0] == kCoverReportIdMtMouse && !batch.data[0][1]);
  stream.dispatch(fr, 43, batch);
  CHECK(batch.count == 1 && batch.data[0][0] == kMtReportId && !(batch.data[0][1] & 1u));
}

static void testReleaseQueue() {
  struct Sink {
    unsigned keys = 0, cons = 0, mouse = 0, touch = 0;
    bool never = false;
    bool submitKeyboard(const uint8_t *p) {
      CHECK(p[0] == kCoverReportIdKeyboard);
      for (unsigned i = 1; i < kCoverKeyboardReportBytes; ++i) CHECK(p[i] == 0);
      return ++keys > 1u && !never;
    }
    bool submitConsumer(const uint8_t *p) {
      CHECK(p[0] == kCoverReportIdConsumer && !p[1] && !p[2] && !p[3] && !p[4]);
      return ++cons > 2u;
    }
    bool submitTrackpadBatch(const MtBatch &b) {
      CHECK(b.count == 1u && !(b.data[0][1] & 1u));
      if (b.data[0][0] == kMtReportId) {
        CHECK(b.length[0] == 4u);
        return ++touch > 1u;
      }
      CHECK(b.data[0][0] == kCoverReportIdMtMouse && b.length[0] == kMouseBytes);
      for (unsigned i = 1; i < b.length[0]; ++i) CHECK(!b.data[0][i]);
      return ++mouse > 2u;
    }
  } sink;
  ReleaseQueue q;
  q.keys = q.consumer = true;
  q.pointer(false, 1000);
  q.pointer(true, 1000);
  CHECK(!q.retry(sink) && q.keys && q.consumer && q.mouse && q.touch);
  CHECK(!q.retry(sink) && !q.keys && q.consumer && q.mouse && !q.touch);
  CHECK(q.retry(sink) && !q.pending() && !q.attempts);
  CHECK(sink.keys == 2 && sink.cons == 3 && sink.mouse == 3 && sink.touch == 2);
  sink.never = true;
  q.keys = true;
  for (unsigned n = 0; n < 10; ++n) CHECK(!q.retry(sink));
  CHECK(q.pending() && q.attempts == ReleaseQueue::kLimit && sink.keys == 2 + ReleaseQueue::kLimit);
}

static void testFrameIntegrity() {
  FakeCover io;
  io.key(4);
  io.vendor(12, kVendorAttach, 13, 0x23, 0);
  CHECK(io.decoded().usable() && io.decoded().vendor.attached);
  io.raw[67] ^= 1;
  CHECK(!io.decoded().usable());
  io.seal();
  io.raw[22] ^= 1;
  io.seal();
  CHECK(!io.decoded().usable() && !io.decoded().vendor.hasAttach);
  io.vendor(12, kVendorAttach, 3, 1, 0);
  CHECK(!io.decoded().usable());
  io.vendor(12, kVendorAck, 1, 0x25, 0);
  CHECK(!io.decoded().usable());
  io.raw[17] = 255;
  io.seal();
  CHECK(!io.decoded().usable());
  io.key(4);
  io.raw[12] = 0xde;
  io.seal();
  CHECK(!io.decoded().usable());
  io.key(4);
  io.raw[11] = 1;
  io.seal();
  CHECK(io.decoded().errorRollOver);
  io.key(4);
  io.raw[12] = kReportConsumer;
  io.raw[13] = 40;
  io.raw[17] = kReportMouse;
  io.raw[25] = kReportTouchpad;
  io.raw[45] = 1;
  io.raw[2] = 0x6c;
  io.seal();
  auto mix = io.decoded();
  CHECK(mix.usable() && mix.hasConsumer && mix.hasMouse && mix.hasTouchpad && mix.hasKeyboard);
  // O81 caps each complete report at three slots. Do not accept a
  // hybrid prefix, even with a valid outer checksum.
  for (unsigned fingers = 4; fingers <= 255; ++fingers) {
    io.begin();
    io.raw[3] = kReportTouchpad;
    io.raw[23] = fingers;
    io.seal();
    CHECK(!io.decoded().usable());
  }
  // Check the transport count code against the number of actual reports.
  const uint8_t types[] = {0, 0x39, 0x4a, 0x5b, 0x6c};
  for (unsigned n=0; n<5; ++n) {
    io.begin(types[n]);
    io.raw[0] |= 0x80;
    for (unsigned i=0; i<n; ++i) io.raw[3 + 9*i] = kReportKeyboard;
    io.seal();
    const auto evt = io.decoded();
    CHECK(evt.usable() && evt.reports == n && evt.extra == (n ? n-1 : 0));
    for (unsigned i = 0; i < kFrameBytes; ++i) CHECK(!parseFrame(io.raw, nullptr, i).usable());
    io.raw[67] ^= 1;
    CHECK(!io.decoded().usable());
    io.raw[2] = types[(n+1)%5];
    io.seal();
    CHECK(!io.decoded().usable());
  }
  const uint8_t reportIds[] = {kReportVendor16, kReportVendor32, kReportVendorTail24, kReportVendorTail26};
  for (const auto rid : reportIds) {
    io.begin();
    io.vendor(3, kVendorAttach, 13, 0x23, 0);
    io.raw[3] = rid;
    io.raw[22] = sum8(io.raw+3,19);
    io.seal();
    CHECK(io.decoded().usable() == (rid == kReportVendor32));
    io.begin();
    io.raw[3] = rid;
    io.raw[4] = 0x30;
    io.raw[5] = 0x18;
    io.raw[6] = 0x80;
    io.raw[7] = kVendorAttach; // same opcode, unrelated version channel
    io.raw[9] = sum8(io.raw+3,6);
    io.seal();
    CHECK(io.decoded().usable() && !io.decoded().vendor.hasAttach);
  }
  io.begin();
  io.vendor(3, kVendorAttach, 13, 0x23, 0);
  io.vendor(35, kVendorAck, 2, kCmdBacklight, 1);
  CHECK(io.decoded().usable() && io.decoded().vendor.hasAttach && io.decoded().vendor.isAck);
  io.raw[13] ^= 1;
  io.seal();
  CHECK(!io.decoded().usable());

  for (unsigned fingers = 4; fingers <= 8; ++fingers) {
    PointerStream stream;
    MtBatch batch;
    stream.select(true, 0, batch);
    for (unsigned n = 0; n < fingers; n += 3) {
      auto f = genericPart(fingers, n, 0, false);
      stream.dispatch(f, 40 + n, batch);
      if (n + 3 < fingers) CHECK(!batch.count);
    }
    CHECK(batch.count == 1 && batch.length[0] == 4 + 9*fingers && stream.mt.activeContacts() == fingers);
  }
  auto hybrid = genericPart(4,0,0,true);
  PointerStream split;
  MtBatch packets;
  split.select(true, 80, packets);
  split.dispatch(hybrid, 81, packets);
  CHECK(packets.count == 1 && split.mt.activeContacts() == 4);
  hybrid.hasContinuation = false;
  split.dispatch(hybrid, 90, packets);
  CHECK(split.mt.staged() && split.mt.expired(100) && !packets.count);
  split.release(100, packets);
  CHECK(packets.count == 2 && !split.mt.staged() && !split.mt.activeContacts());
  // A new frame cannot commit a lost continuation.
  split.dispatch(hybrid, 120, packets);
  CHECK(split.mt.staged());
  hybrid.touchpad = {};
  split.dispatch(hybrid, 125, packets);
  CHECK(!packets.count && !split.mt.staged() && !split.mt.activeContacts());

  uint32_t seed = 8;
  for (unsigned n = 0; n < 40000; ++n) {
    for (auto &b : io.raw) {
      seed = seed * 1664525u + 1013904223u;
      b = uint8_t(seed >> 24);
    }
    io.raw[0] = kFrameMagic;
    io.raw[2] = 0x39;
    io.raw[3] = (n & 1u) ? kReportVendorTail24 : kReportTouchpad;
    io.seal();
    const auto f = io.decoded();
    if (f.usable()) CHECK(!f.truncatedReports && !f.unknownReports && !f.malformed);
  }
}
