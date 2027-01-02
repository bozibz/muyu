// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for PianoInput on Xiaomi Pad 7 Pro (muyu, SM8635):
//   - generated MuyuInputBoard.h constants & board mapping
//   - SPMI Arbiter v7 mock (EE 0 selection, read-only guarantee, error/denied, timeout + drain, non-v7 rejection)
//   - host-side Sm8750SpmiLock acquisition, release, nesting, and multi-thread contention counting
//   - decodeKeys (all 8 key combinations, active-high PON, active-low PMXR2230 GPIO6, unrelated bits ignored)
//   - Debounce (20 ms per-key press/release, independent timers, held-at-start arming, per-PMIC fault release)
//   - PollPlan & darkPeriod adaptive polling and display-off stretching
//   - PowerKey state machine (pass-through, Sm8750Policy taken/not-taken, 600 ms threshold, combo suppression, wake reset)
//   - HID 1.11 Consumer Control report descriptor parser (no Report ID, no Keyboard usage)
#include "SpmiObserver.h"
#include "Buttons.h"
#include "HidReports.h"
#include "PowerKey.h"
#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace pianoinput;
static int failures;
#define CHECK(c)                                                          \
  do {                                                                    \
    if (!(c)) {                                                           \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);            \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

struct Arb {
  std::map<uint32_t, uint32_t> core, cnfg, obsv;
  std::map<uint32_t, uint8_t> regs;  // PPID << 8 | register
  std::map<uint32_t, uint32_t> apidPpid;
  uint32_t failStatus = 0;
  bool hang = false;
  unsigned commands = 0, delays = 0, otherWrites = 0;

  Arb()
  {
    core[0] = 0x70010000u;
    core[4] = 0x80000000u | 300u;
    place(4u, 0x013u, 3u);
    place(9u, 0x013u, 0u);
    place(200u, 0x18du, 0u);
  }
  void place(uint32_t apid, uint32_t ppid, uint32_t owner)
  {
    core[kSpmiApidMap + 4u * apid] = (1u << 31) | (ppid << 8);
    cnfg[4u * apid] = owner;
    apidPpid[apid] = ppid;
  }
  static uint32_t rd(void *c, Window w, uint32_t o)
  {
    Arb &a = *static_cast<Arb *>(c);
    return (w == Window::core ? a.core : w == Window::cnfg ? a.cnfg : a.obsv)[o];
  }
  static void wr(void *c, Window w, uint32_t o, uint32_t v)
  {
    Arb &a = *static_cast<Arb *>(c);
    if (w != Window::obsv || o % kObsvStride != kObsvCmd) {
      ++a.otherWrites;
      return;
    }
    ++a.commands;
    const uint32_t apid = o / kObsvStride, opcode = v >> 27, reg = (v >> 4) & 0xffu, count = (v & 7u) + 1u;
    CHECK(opcode == kOpExtReadL && count == 1u);
    if (a.hang) {
      a.obsv[o + kObsvStatus] = 0u;
      return;
    }
    a.obsv[o + kObsvStatus] = kStatusDone | a.failStatus;
    a.obsv[o + kObsvData] = a.regs[(a.apidPpid[apid] << 8) | reg];
  }
  static void delay(void *c, unsigned) { ++static_cast<Arb *>(c)->delays; }
  Io io() { return {this, rd, wr, delay}; }
};

struct HostLockEnv {
  Sm8750SpmiWords words = {};
  std::atomic<uint64_t> clockUs{100};
  std::atomic<unsigned> masks{0};

  static uintptr_t mask(void *ctx)
  {
    auto *e = static_cast<HostLockEnv *>(ctx);
    e->masks.fetch_add(1u, std::memory_order_relaxed);
    return 1u;
  }
  static void unmask(void *, uintptr_t) {}
  static uint64_t self(void *) { return uint64_t(std::hash<std::thread::id>{}(std::this_thread::get_id())) | 1ULL; }
  static void spin(void *ctx)
  {
    auto *e = static_cast<HostLockEnv *>(ctx);
    e->clockUs.fetch_add(1u, std::memory_order_relaxed);
    std::this_thread::yield();
  }
  static uint64_t nowUs(void *ctx) { return static_cast<HostLockEnv *>(ctx)->clockUs.fetch_add(1u, std::memory_order_relaxed); }

  Sm8750SpmiLockOps ops = {this, mask, unmask, self, spin, nowUs};

  Sm8750SpmiLock makeLock(uint32_t tag)
  {
    Sm8750SpmiLock l = {};
    l.words = &words;
    l.tag = tag;
    l.bound_us = 20000u;
    l.ops = &ops;
    return l;
  }
};

static void testBoardConstants()
{
  CHECK(kSpmiCore == 0x0c400000ULL);
  CHECK(kSpmiCnfg == 0x0c42d000ULL);
  CHECK(kSpmiObsv == 0x0c440000ULL);
  CHECK(kPonPpid == 0x013u);
  CHECK(kVolUpGpioPpid == 0x18du);
  CHECK(kPonPowerBit == 0x80u);
  CHECK(kPonVolUpBit == 0x00u);
  CHECK(kPonVolDownBit == 0x40u);
  CHECK(kGpioVolUpBit == 0x01u);
  CHECK(kGpioVolDownBit == 0x00u);
  CHECK(kNeedsGpio);
}

static void testSpmi()
{
  Arb m;
  const Io io = m.io();
  const Arbiter a = spmiArbiter(io);
  CHECK(a.v7 && a.count == 300u && a.version == 0x70010000u);
  const Apid pon = spmiFindApid(io, a, kPonPpid), gpio = spmiFindApid(io, a, kVolUpGpioPpid), none = spmiFindApid(io, a, 0x071u);
  CHECK(pon.apid == 9 && pon.owner == 0u);
  CHECK(gpio.apid == 200 && gpio.owner == 0u);
  CHECK(none.apid < 0);

  m.regs[(0x013u << 8) | kRegRtStatus] = 0xc0u;
  m.regs[(0x18du << 8) | kRegRtStatus] = 0x01u;
  uint8_t v = 0u;
  uint32_t st = 0u;
  CHECK(spmiRead8(io, pon.apid, kRegRtStatus, &v, &st) == ReadResult::ok && v == 0xc0u && st == kStatusDone);
  CHECK(spmiRead8(io, gpio.apid, kRegRtStatus, &v) == ReadResult::ok && v == 0x01u);
  CHECK(m.otherWrites == 0u);

  m.failStatus = 1u << 2;  // denied
  v = 0x5au;
  CHECK(spmiRead8(io, pon.apid, kRegRtStatus, &v, &st) == ReadResult::error && v == 0x5au && st == (kStatusDone | 4u));
  m.failStatus = 0u;
  m.hang = true;
  const unsigned before = m.delays;
  CHECK(spmiRead8(io, pon.apid, kRegRtStatus, &v) == ReadResult::timeout &&
        m.delays - before == sm8750spmi::kPollUs + sm8750spmi::kDrainUs);

  Arb old;
  old.core[0] = 0x50000000u;
  CHECK(!spmiArbiter(old.io()).v7);
}

static void testSpmiLock()
{
  HostLockEnv env;
  Sm8750SpmiLock inputLock = env.makeLock(sm8750_spmi_tag_of("PianoInput"));
  Sm8750SpmiLock peerLock = env.makeLock(sm8750_spmi_tag_of("PianoWifi"));
  CHECK(inputLock.tag == 0x494e5055u);  // "INPU"
  CHECK(peerLock.tag == 0x57494649u);   // "WIFI"

  sm8750_spmi_host_lock = &inputLock;

  Arb m;
  m.regs[(0x013u << 8) | kRegRtStatus] = 0x80u;
  uint8_t v = 0u;
  CHECK(spmiRead8(m.io(), 9, kRegRtStatus, &v) == ReadResult::ok && v == 0x80u);
  CHECK(inputLock.takes == 1u && env.words.takes == 1u && env.words.owner == 0u);
  CHECK(inputLock.errors == 0u && inputLock.timeouts == 0u);

  m.failStatus = 1u << 1;
  CHECK(spmiRead8(m.io(), 9, kRegRtStatus, &v) == ReadResult::error);
  CHECK(inputLock.takes == 2u && inputLock.errors == 1u);
  m.failStatus = 0u;

  {
    sm8750spmi::Hold outer(&inputLock);
    CHECK(outer.held() && env.words.owner == inputLock.tag && env.words.depth == 1u);
    {
      sm8750spmi::Hold inner(&inputLock);
      CHECK(inner.held() && env.words.depth == 2u && inputLock.nested == 1u);
    }
    CHECK(env.words.depth == 1u && env.words.owner == inputLock.tag);
  }
  CHECK(env.words.owner == 0u && env.words.depth == 0u);

  // Two-thread contention check: peer holds the lock, input thread spins and records contention.
  std::atomic<bool> peerHolding{false};
  std::atomic<bool> releasePeer{false};
  std::thread peer([&] {
    sm8750spmi::Hold hold(&peerLock);
    peerHolding.store(true, std::memory_order_release);
    while (!releasePeer.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
  });
  while (!peerHolding.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  std::thread waiter([&] {
    CHECK(spmiRead8(m.io(), 9, kRegRtStatus, &v) == ReadResult::ok && v == 0x80u);
  });
  while (env.masks.load(std::memory_order_relaxed) < 6u) {
    std::this_thread::yield();
  }
  releasePeer.store(true, std::memory_order_release);
  peer.join();
  waiter.join();

  CHECK(inputLock.contended >= 1u && env.words.contended >= 1u);
  CHECK(inputLock.last_other == peerLock.tag);
  CHECK(env.words.last_waiter == inputLock.tag && env.words.last_holder == peerLock.tag);
  CHECK(env.words.owner == 0u && inputLock.lost == 0u && inputLock.unbalanced == 0u);

  sm8750_spmi_host_lock = nullptr;
}

static void testDecode()
{
  for (uint8_t combo = 0u; combo < 8u; ++combo) {
    const uint8_t pon = uint8_t(((combo & kKeyPower) ? 0x80u : 0u) | ((combo & kKeyVolumeDown) ? 0x40u : 0u));
    const uint8_t gpio = uint8_t((combo & kKeyVolumeUp) ? 0x00u : 0x01u);
    CHECK(decodeKeys(pon, gpio) == combo);
  }
  CHECK(decodeKeys(0xffu, 0xfeu) == kKeysAll);
  CHECK(decodeKeys(0x3fu, 0xffu) == 0u);
}

static void testDebounce()
{
  {  // 20 ms press/release; 10 ms release bounce ignored
    Debounce d;
    uint64_t t = 0u;
    for (; t < 100u; t += kPollMs) CHECK(d.update(true, 0u, t) == 0u);
    CHECK(d.update(true, kKeyVolumeUp, t) == 0u);            // 0 ms
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeUp, t) == 0u);            // 10 ms < 20 ms
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeUp, t) == kKeyVolumeUp);  // 20 ms
    t += kPollMs;
    CHECK(d.update(true, 0u, t) == kKeyVolumeUp);            // 10 ms release bounce
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeUp, t) == kKeyVolumeUp);  // bounce recovered
    t += kPollMs;
    CHECK(d.update(true, 0u, t) == kKeyVolumeUp);            // release 0 ms
    t += kPollMs;
    CHECK(d.update(true, 0u, t) == kKeyVolumeUp);            // release 10 ms
    t += kPollMs;
    CHECK(d.update(true, 0u, t) == 0u);                      // release 20 ms
  }
  {  // key held at start is ignored until seen released once
    Debounce d;
    uint64_t t = 1000u;
    for (unsigned i = 0u; i < 20u; ++i, t += kPollMs) CHECK(d.update(true, kKeyPower, t) == 0u);
    for (unsigned i = 0u; i < 4u; ++i, t += kPollMs) CHECK(d.update(true, 0u, t) == 0u);
    uint8_t got = 0u;
    for (unsigned i = 0u; i < 4u; ++i, t += kPollMs) got = d.update(true, kKeyPower, t);
    CHECK(got == kKeyPower);
  }
  {  // An unreadable PON on resume must not turn a held wake key into a new press.
    Debounce d;
    for (uint64_t t = 0; t < 100; t += kPollMs) CHECK(d.update(false, 0, t) == 0);
    CHECK(d.update(true, 0, 100) == 0);
    for (uint64_t t = 110; t < 800; t += kPollMs) CHECK(d.update(true, kKeyPower, t) == 0);
    for (uint64_t t = 800; t < 850; t += kPollMs) CHECK(d.update(true, 0, t) == 0);
    CHECK(d.update(true, kKeyPower, 850) == 0);
    CHECK(d.update(true, kKeyPower, 880) == kKeyPower);
  }
  {  // sustained read error releases held keys; short error keeps state
    Debounce d;
    uint64_t t = 0u;
    for (unsigned i = 0u; i < 10u; ++i, t += kPollMs) d.update(true, 0u, t);
    for (unsigned i = 0u; i < 4u; ++i, t += kPollMs) d.update(true, kKeyVolumeDown, t);
    CHECK(d.update(true, kKeyVolumeDown, t) == kKeyVolumeDown);
    t += kPollMs;
    CHECK(d.update(false, 0u, t) == kKeyVolumeDown);
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeDown, t) == kKeyVolumeDown);
    uint8_t got = kKeyVolumeDown;
    for (unsigned i = 0u; i < 4u; ++i) got = d.update(false, kKeyVolumeDown, t += kPollMs);
    CHECK(got == 0u);
  }
  {  // per-key independence & independent PMIC failure: Vol- bounce never resets Power; GPIO failure never drops PON
    Debounce d;
    uint64_t t = 0u;
    for (; t < 100u; t += kPollMs) d.update(true, 0u, t);
    CHECK(d.update(true, kKeyPower, t) == 0u);                           // Power since=100
    t += kPollMs;
    CHECK(d.update(true, kKeyPower | kKeyVolumeDown, t) == 0u);          // Power 10ms, Vol- since=110
    t += kPollMs;
    CHECK(d.update(true, kKeyPower, t) == kKeyPower);                    // Power 20ms fires even as Vol- bounced
    for (unsigned i = 0u; i < 4u; ++i) d.update(true, kKeyPower | kKeyVolumeUp, t += kPollMs);
    CHECK(d.update(true, kKeyPower | kKeyVolumeUp, t) == (kKeyPower | kKeyVolumeUp));
    uint8_t got = 0u;
    for (unsigned i = 0u; i < 4u; ++i) got = d.updateMasked(kPonKeysMask, kKeyPower, t += kPollMs);
    CHECK(got == kKeyPower);
  }
  {  // timestamp backstep resets debounce window safely without underflow
    Debounce d;
    uint64_t t = 500u;
    for (unsigned i = 0u; i < 4u; ++i, t += kPollMs) d.update(true, 0u, t);
    CHECK(d.update(true, kKeyPower, 600u) == 0u);
    CHECK(d.update(true, kKeyPower, 610u) == 0u);
    CHECK(d.update(true, kKeyPower, 590u) == 0u);  // backstep (< 600) resets since=590
    CHECK(d.update(true, kKeyPower, 609u) == 0u);  // 19 ms < 20 ms
    CHECK(d.update(true, kKeyPower, 610u) == kKeyPower);
  }
}

struct PressRun {
  bool reported = false, released = false;
  uint64_t reportedAfter = 0u;
  unsigned samples = 0u, idleSecondSamples = 0u;
};

static PressRun runPress(uint32_t idleMs, uint64_t start, uint64_t length, uint8_t key = kKeyVolumeUp, uint32_t darkMs = 0u)
{
  PollPlan plan(idleMs);
  Debounce d;
  PressRun r;
  for (uint64_t t = 0u; t < start + length + 3000u;) {
    const uint8_t keys = (t >= start && t < start + length) ? key : 0u;
    const uint8_t down = d.update(true, keys, t);
    ++r.samples;
    if (t >= start - 1000u && t < start) ++r.idleSecondSamples;
    if ((down & key) && !r.reported) {
      r.reported = true;
      r.reportedAfter = t - start;
    }
    if (r.reported && !(down & key)) r.released = true;
    t += darkPeriod(plan.next(d, t), darkMs != 0u, darkMs);
  }
  return r;
}

static void testDarkPolling()
{
  CHECK(kDefaultDarkPollMs == 200u);
  CHECK(darkPeriod(kIdlePollMs, true, kDefaultDarkPollMs) == 200u);
  CHECK(darkPeriod(kIdlePollMs, false, 100u) == kIdlePollMs && darkPeriod(kIdlePollMs, true, 0u) == kIdlePollMs);
  CHECK(darkPeriod(kPollMs, true, 100u) == kPollMs && darkPeriod(kIdlePollMs, true, 100u) == 100u);
  CHECK(darkPeriod(kIdlePollMs, true, 20u) == kIdlePollMs && darkPeriod(kIdlePollMs, true, 5000u) == kIdlePollMaxMs);
  for (uint32_t dark : {100u, 200u}) {
    for (uint64_t phase = 0u; phase < dark; phase += 7u) {
      const uint64_t shortest = dark + kDebounceMs + kPollMs;
      const PressRun r = runPress(kIdlePollMs, 10000u + phase, shortest, kKeyPower, dark);
      CHECK(r.reported && r.released && r.reportedAfter <= dark + kDebounceMs + kPollMs);
      CHECK(r.idleSecondSamples >= 1000u / dark - 1u && r.idleSecondSamples <= 1000u / dark + 1u);
    }
  }
  bool missed = false;
  for (uint64_t phase = 0u; phase < 100u && !missed; ++phase) {
    missed = !runPress(kIdlePollMs, 10000u + phase, 60u, kKeyPower, 100u).reported;
  }
  CHECK(missed);
}

static void testAdaptivePolling()
{
  CHECK(!PollPlan(0u).adaptive() && !PollPlan(10u).adaptive() && PollPlan(25u).adaptive());
  CHECK(PollPlan(5000u).backoff.idleMs == kIdlePollMaxMs);
  {
    const PressRun r = runPress(0u, 10000u, 50u);
    CHECK(r.reported && r.released && r.idleSecondSamples == 100u);
  }
  for (uint64_t phase = 0u; phase < kIdlePollMs; ++phase) {
    const uint64_t shortest = kIdlePollMs + kDebounceMs + kPollMs;
    for (uint64_t length : {shortest, 150ull, 200ull, 300ull, 1000ull}) {
      const PressRun r = runPress(kIdlePollMs, 10000u + phase, length);
      CHECK(r.reported && r.released);
      CHECK(r.reportedAfter <= kIdlePollMs + kDebounceMs + kPollMs);
      CHECK(r.idleSecondSamples >= 1000u / kIdlePollMs - 1u && r.idleSecondSamples <= 1000u / kIdlePollMs + 1u);
    }
    const PressRun power = runPress(kIdlePollMs, 20000u + phase, shortest, kKeyPower);
    CHECK(power.reported && power.released);
  }
  {
    CHECK(!runPress(0u, 10000u, 15u).reported);
    CHECK(!runPress(kIdlePollMs, 10003u, 15u).reported);
  }
  {
    PollPlan plan(kIdlePollMs);
    Debounce d;
    uint64_t t = 0u;
    for (; t < 3000u; t += plan.next(d, t)) d.update(true, 0u, t);
    CHECK(!plan.fast(t));
    for (; t < 3200u; t += plan.next(d, t)) d.update(true, kKeyVolumeDown, t);
    CHECK(plan.fast(t));
    const uint64_t released = t;
    uint64_t lastFast = t;
    for (; t < 6000u; t += plan.next(d, t)) {
      d.update(true, 0u, t);
      if (plan.fast(t)) lastFast = t;
    }
    CHECK(lastFast + 2u * kPollMs >= released + kDebounceMs + kActiveHoldMs &&
          lastFast <= released + kDebounceMs + kActiveHoldMs + 2u * kPollMs);
    CHECK(!plan.fast(t));
  }
  {
    PollPlan plan(kIdlePollMs);
    Debounce d;
    unsigned samples = 0u;
    for (uint64_t t = 0u; t < 2000u; t += plan.next(d, t), ++samples) CHECK(d.update(true, kKeyPower, t) == 0u);
    CHECK(samples >= 199u);
  }
}

struct KeyRun {
  struct Ask {
    uint64_t at;
    uint32_t heldMs;
  };
  std::vector<std::pair<uint64_t, uint8_t>> reports;
  std::vector<Ask> asks;
  Debounce d;
  PowerKey k;
  uint8_t sent = 0u;
  bool policyThere = true, policyTakes = true;
  uint8_t mask = kKeysAll;

  void sample(uint8_t raw, uint64_t t)
  {
    const uint8_t down = d.update(true, raw, t);
    const bool power = (down & kKeyPower) != 0u;
    const bool otherKeys = (down & uint8_t(~kKeyPower & kKeysAll)) != 0u;
    const bool hold = k.starts(power) && (mask & kKeyPower) && policyThere;
    uint32_t held = 0u;
    const PowerStep step = k.update(power, hold, t, &held, otherKeys);
    const uint8_t report = k.report(down, mask);
    if (step == PowerStep::ask) {
      asks.push_back({t, held});
      if (!policyTakes) {
        reports.push_back({t, uint8_t(report | kKeyPower)});
        reports.push_back({t, report});
        sent = report;
      }
    }
    if (report != sent) {
      reports.push_back({t, report});
      sent = report;
    }
  }

  void press(uint64_t from, uint64_t length, uint64_t until, uint8_t other = 0u, uint64_t start = 0u)
  {
    for (uint64_t t = start; t < until; t += kPollMs) {
      sample(uint8_t(other | ((t >= from && t < from + length) ? kKeyPower : 0u)), t);
    }
  }
};

static void testPowerKey()
{
  {  // no Sm8750Policy: immediate pass-through
    KeyRun r;
    r.policyThere = false;
    r.press(1000u, 300u, 3000u);
    CHECK(r.asks.empty());
    CHECK(r.reports.size() == 2u && r.reports[0].second == kKeyPower && r.reports[1].second == 0u);
    CHECK(r.reports[0].first >= 1000u + kDebounceMs && r.reports[0].first <= 1000u + kDebounceMs + kPollMs);
    CHECK(r.reports[1].first >= 1300u + kDebounceMs && r.reports[1].first <= 1300u + kDebounceMs + kPollMs);
  }
  {  // Sm8750Policy takes short press
    KeyRun r;
    r.press(1000u, 300u, 3000u);
    CHECK(r.reports.empty());
    CHECK(r.asks.size() == 1u && r.asks[0].heldMs >= 290u && r.asks[0].heldMs <= 310u);
    CHECK(r.asks[0].at >= 1300u + kDebounceMs && r.asks[0].at <= 1300u + kDebounceMs + kPollMs);
    CHECK(r.k.shortPresses() == 1u && r.k.longPresses() == 0u && !r.k.reported());
  }
  {  // Sm8750Policy declines short press -> pulse to macOS
    KeyRun r;
    r.policyTakes = false;
    r.press(1000u, 200u, 3000u);
    CHECK(r.asks.size() == 1u);
    CHECK(r.reports.size() == 2u && r.reports[0].second == kKeyPower && r.reports[1].second == 0u &&
          r.reports[0].first == r.asks[0].at && r.reports[1].first == r.asks[0].at);
  }
  {  // long press (>= 600 ms)
    KeyRun r;
    r.press(1000u, 1000u, 3500u);
    CHECK(r.asks.empty());
    CHECK(r.reports.size() == 2u && r.reports[0].second == kKeyPower && r.reports[1].second == 0u);
    const uint64_t pressed = r.reports[0].first - kLongPressMs;
    CHECK(pressed >= 1000u + kDebounceMs && pressed <= 1000u + kDebounceMs + kPollMs);
    CHECK(r.reports[1].first >= 2000u + kDebounceMs && r.reports[1].first <= 2000u + kDebounceMs + kPollMs);
    CHECK(r.k.longPresses() == 1u && r.k.shortPresses() == 0u);
  }
  {  // exact 600 ms threshold
    KeyRun s;
    s.press(1000u, 590u, 2500u);
    CHECK(s.asks.size() == 1u && s.asks[0].heldMs == 590u && s.reports.empty());
    KeyRun l;
    l.press(1000u, 610u, 2500u);
    CHECK(l.asks.empty() && l.reports.size() == 2u);
  }
  {  // concurrent volume keys stay reported, and short combo with Power suppresses accidental short-press ask
    KeyRun r;
    for (uint64_t t = 0u; t < 4000u; t += kPollMs) {
      r.sample(uint8_t(((t >= 500u && t < 3000u) ? kKeyVolumeUp : 0u) | ((t >= 1000u && t < 1400u) ? kKeyPower : 0u)), t);
    }
    CHECK(r.asks.empty() && r.k.comboSuppressed() == 1u);
    CHECK(r.reports.size() == 2u && r.reports[0].second == kKeyVolumeUp && r.reports[1].second == 0u);
  }
  {  // holding combo >= 600 ms still falls through to macOS long-press Power
    KeyRun r;
    for (uint64_t t = 0u; t < 3500u; t += kPollMs) {
      r.sample(uint8_t(((t >= 500u && t < 1500u) ? kKeyVolumeDown : 0u) | ((t >= 1000u && t < 2000u) ? kKeyPower : 0u)), t);
    }
    CHECK(r.asks.empty() && r.k.longPresses() == 1u && r.k.comboSuppressed() == 0u);
  }
  {  // masked power key
    KeyRun r;
    r.mask = kKeyVolumeUp | kKeyVolumeDown;
    r.press(1000u, 300u, 3000u);
    CHECK(r.asks.empty() && r.reports.empty());
  }
  {  // policy appears mid-press -> current press stays pass-through, next press held back
    KeyRun r;
    r.policyThere = false;
    for (uint64_t t = 0u; t < 3000u; t += kPollMs) {
      if (t == 1100u) r.policyThere = true;
      r.sample((t >= 1000u && t < 1500u) ? kKeyPower : 0u, t);
    }
    CHECK(r.asks.empty() && r.reports.size() == 2u);
    r.press(3500u, 200u, 5000u, 0u, 3000u);
    CHECK(r.asks.size() == 1u && r.reports.size() == 2u);
  }
  {  // wake reset: held key across wake ignored until released once
    KeyRun r;
    r.press(1000u, 3000u, 2800u);
    CHECK(r.reports.size() == 1u && r.reports[0].second == kKeyPower);
    r.d = Debounce();
    r.k.reset();
    r.press(0u, 0u, 3200u, 0u, 2800u);
    CHECK(r.reports.size() == 2u && r.reports[1].second == 0u && r.reports[1].first == 2800u);

    KeyRun h;
    h.press(1000u, 3000u, 2800u);
    h.d = Debounce();
    h.k.reset();
    for (uint64_t t = 2800u; t < 5000u; t += kPollMs) h.sample(kKeyPower, t);
    CHECK(h.asks.empty() && h.reports.size() == 2u && h.reports[1].second == 0u);
    for (uint64_t t = 5000u; t < 6000u; t += kPollMs) h.sample(0u, t);
    CHECK(h.asks.empty() && h.reports.size() == 2u);
    h.press(6000u, 200u, 7000u, 0u, 6000u);
    CHECK(h.asks.size() == 1u);
  }
}

static void testDescriptor()
{
  struct Field {
    uint32_t page, usage;
    bool constant;
  };
  std::vector<Field> bits;
  std::vector<uint32_t> usages;
  uint32_t page = 0u, size = 0u, count = 0u, depth = 0u, appPage = 0u, appUsage = 0u;
  bool sawReportId = false;
  bool sawKeyboard = false;
  const uint8_t *p = kButtonsDescriptor, *end = p + sizeof(kButtonsDescriptor);
  while (p < end) {
    const uint8_t prefix = *p++;
    const unsigned n = (prefix & 3u) == 3u ? 4u : (prefix & 3u);
    CHECK(p + n <= end);
    uint32_t value = 0u;
    for (unsigned i = 0u; i < n; ++i) value |= uint32_t(p[i]) << (8u * i);
    p += n;
    switch (prefix & 0xfcu) {
    case 0x04u:
      page = value;
      if (page == 0x07u) sawKeyboard = true;
      break;
    case 0x74u: size = value; break;
    case 0x84u: sawReportId = true; break;
    case 0x94u: count = value; break;
    case 0x08u: usages.push_back(value); break;
    case 0xa0u:
      if (depth == 0u) {
        appPage = page;
        appUsage = usages.empty() ? 0u : usages[0];
        CHECK(value == 1u);
        if (page == 0x01u && appUsage == 0x06u) sawKeyboard = true;
      }
      ++depth;
      usages.clear();
      break;
    case 0xc0u:
      CHECK(depth > 0u);
      --depth;
      break;
    case 0x80u:
      for (uint32_t i = 0u; i < size * count; ++i) {
        bits.push_back({page, ((value & 1u) || usages.empty()) ? 0u : usages[i < usages.size() ? i : usages.size() - 1u],
                        (value & 1u) != 0u});
      }
      usages.clear();
      break;
    case 0x14u:
    case 0x24u: break;
    default:
      std::printf("FAIL: unexpected item %02x\n", prefix);
      ++failures;
    }
  }
  CHECK(depth == 0u);
  CHECK(!sawReportId);
  CHECK(!sawKeyboard);
  CHECK(appPage == 0x0cu && appUsage == 0x01u);
  CHECK(appPage == deviceInfo(Kind::buttons).usagePage && appUsage == deviceInfo(Kind::buttons).usage);
  CHECK(bits.size() == 8u * kButtonsReportBytes);
  auto bitOf = [&](uint8_t key) {
    unsigned i = 0u;
    while (!((key >> i) & 1u)) ++i;
    return bits[i];
  };
  CHECK(!bitOf(kKeyPower).constant && bitOf(kKeyPower).page == 0x0cu && bitOf(kKeyPower).usage == 0x30u);
  CHECK(!bitOf(kKeyVolumeUp).constant && bitOf(kKeyVolumeUp).page == 0x0cu && bitOf(kKeyVolumeUp).usage == 0xe9u);
  CHECK(!bitOf(kKeyVolumeDown).constant && bitOf(kKeyVolumeDown).page == 0x0cu && bitOf(kKeyVolumeDown).usage == 0xeau);
  for (unsigned i = 3u; i < bits.size(); ++i) CHECK(bits[i].constant);
  CHECK(deviceInfo(Kind::buttons).descriptor == kButtonsDescriptor &&
        deviceInfo(Kind::buttons).descriptorBytes == sizeof(kButtonsDescriptor));
}

static void testStartFailureAndBufferReuseContract()
{
#ifdef MUYU_INPUT_SOURCE
  std::ifstream in(MUYU_INPUT_SOURCE);
  CHECK(in.good());
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string src = ss.str();
  CHECK(src.find("bootArg(\"piano-input-dark\", kDefaultDarkPollMs)") != std::string::npos);
  CHECK(src.find("fReportBuf = IOBufferMemoryDescriptor::withCapacity(kButtonsReportBytes, kIODirectionNone)") != std::string::npos);
  CHECK(src.find("fButtons->handleReport(fReportBuf)") != std::string::npos);
  const auto sendPos = src.find("void PianoInput::send(");
  CHECK(sendPos != std::string::npos);
  const auto sendBody = src.substr(sendPos, src.find("\nvoid PianoInput::describe(", sendPos) - sendPos);
  CHECK(sendBody.find("withBytes(") == std::string::npos);
  // Both start() failure paths must stop provider and return false (no zombie service).
  const auto startPos = src.find("bool PianoInput::start(");
  CHECK(startPos != std::string::npos);
  const auto startBody = src.substr(startPos, src.find("\nbool PianoInput::probeKeys(", startPos) - startPos);
  CHECK(startBody.find("IOService::stop(provider);\n    return false;") != std::string::npos);
  CHECK(startBody.find("stage(-5, \"poll thread: kernel_thread_start\");\n    setProperty(\"piano-input-stage\", uint64_t(uint32_t(piano_input_stage)), 32);\n    IOService::stop(provider);\n    return false;") != std::string::npos);
#endif
}

static void testSpmiIrqHelpers()
{
  CHECK(kSpmiPeriphIntidSm8635 == 513u);
  CHECK(kSpmiPeriphIntidSm8750 == 778u);
  uint32_t words[4] = {};
  auto m0 = spmiClassifyOwnerStatus(words, 4u, 7, 35);
  CHECK(!m0.pon && !m0.gpio && !m0.foreign);

  words[0] = (1u << 7);
  auto m1 = spmiClassifyOwnerStatus(words, 4u, 7, 35);
  CHECK(m1.pon && !m1.gpio && !m1.foreign);

  words[1] = (1u << 3);
  auto m2 = spmiClassifyOwnerStatus(words, 4u, 7, 35);
  CHECK(m2.pon && m2.gpio && !m2.foreign);

  words[2] = (1u << 1);
  auto m3 = spmiClassifyOwnerStatus(words, 4u, 7, 35);
  CHECK(m3.pon && m3.gpio && m3.foreign);

  CHECK(irqWatchdogPeriodMs(false, false, false, 100u) == 100u);
  CHECK(irqWatchdogPeriodMs(true, true, false, 100u) == kPollMs);
  CHECK(irqWatchdogPeriodMs(true, false, false, 100u) == kIrqIdleWatchdogMs);
  CHECK(irqWatchdogPeriodMs(true, false, true, 200u) == kIrqDarkWatchdogMs);

  // Both PIC ACC_ENABLE and QPNPINT EN_SET must arm all button bits before stretching to 1-2 s.
  const uint8_t ponBits = uint8_t(kPonPowerBit | kPonVolUpBit | kPonVolDownBit);
  const uint8_t gpioBits = uint8_t(kGpioVolUpBit | kGpioVolDownBit);
  CHECK(spmiIrqSourcesArmed(kSpmiPicAccEnableBit, ponBits, ponBits, true, kSpmiPicAccEnableBit, gpioBits, gpioBits));
  CHECK(!spmiIrqSourcesArmed(0u, ponBits, ponBits, true, kSpmiPicAccEnableBit, gpioBits, gpioBits));
  CHECK(!spmiIrqSourcesArmed(kSpmiPicAccEnableBit, 0u, ponBits, true, kSpmiPicAccEnableBit, gpioBits, gpioBits));
  CHECK(!spmiIrqSourcesArmed(kSpmiPicAccEnableBit, ponBits, ponBits, true, 0u, gpioBits, gpioBits));
  CHECK(!spmiIrqSourcesArmed(kSpmiPicAccEnableBit, ponBits, ponBits, true, kSpmiPicAccEnableBit, 0u, gpioBits));
  CHECK(spmiIrqSourcesArmed(kSpmiPicAccEnableBit, ponBits, ponBits, false, 0u, 0u, 0u));
}

int main()
{
  testBoardConstants();
  testSpmi();
  testSpmiLock();
  testSpmiIrqHelpers();
  testDecode();
  testDebounce();
  testDarkPolling();
  testAdaptivePolling();
  testPowerKey();
  testDescriptor();
  testStartFailureAndBufferReuseContract();
  if (failures) {
    std::printf("buttons_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("buttons_host: all passed\n");
  return 0;
}
