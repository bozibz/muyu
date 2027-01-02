// SPDX-License-Identifier: BSD-2-Clause-Patent
// O81 cover link regressions. Synthetic transfers and a wrapping virtual clock.
// No board, HID sink, keyboard input, or firmware files are needed.
#include "KeyboardRuntime.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

namespace {
using namespace muyukb;
using Raw = std::array<uint8_t, 68>;
static_assert(kFrameBytes == 68);

#define CHECK(test) do { \
  if (!(test)) { \
    std::fprintf(stderr, "cover link regression at line %d: %s\n", __LINE__, #test); \
    std::exit(1); \
  } \
} while (false)

uint8_t checksum(const uint8_t *data, size_t n) {
  unsigned sum = 0;
  for (size_t i = 0; i < n; ++i) sum += data[i];
  return uint8_t(sum);
}

Raw seal(Raw data) {
  data[67] = checksum(data.data() + 2, 65);
  return data;
}

Raw idle(uint8_t seq) {
  return Raw{0x57, seq, 0, 0, 0x33};
}

Raw motion(uint8_t seq, uint8_t dx = 3, uint8_t dy = 0) {
  return seal(Raw{0x57, seq, 0x39, 0x02, 0, dx, 0, dy});
}

Raw status(uint8_t seq, uint8_t bits, uint8_t current = 0, uint8_t error = 0,
           bool includeMotion = false) {
  Raw raw{0x57, seq, 0x39, 0x23, 0x31, 0x38, 0x80, 0xA2, 13, 1, error, 0xFF, bits};
  raw[21] = current;
  raw[22] = checksum(raw.data() + 3, 19);
  if (includeMotion) {
    raw[2] = 0x4A;
    raw[35] = 0x02;
    raw[37] = 3;
  }
  return seal(raw);
}

Raw bridge(uint8_t seq, uint8_t op, uint8_t result) {
  Raw raw{0x57, seq, 0x39, 0x22, 0x31, 0x38, 0x80, 0xF0, 2, op, result};
  raw[11] = checksum(raw.data() + 3, 8);
  return seal(raw);
}

Raw effect(uint8_t seq, uint8_t op, uint8_t value) {
  Raw raw{0x57, seq, 0x39, 0x22, 0x31, 0x38, 0x80, op, 1, value};
  raw[10] = checksum(raw.data() + 3, 7);
  return seal(raw);
}

struct Cover {
  CoverService service{};
  PollPlan poll{};
  std::deque<Raw> packets;
  std::vector<uint32_t> queries;
  I2cStatus writeStatus = I2cStatus::ok;
  bool missIrq = false;
  uint32_t clock, origin;
  unsigned inputs = 0, power = 0, releases = 0, recoveries = 0;
  int dx = 0, dy = 0;
  explicit Cover(uint32_t base = 0) : clock(base), origin(base) {
    poll.reset(true);
    service.begin(now());
  }
  uint32_t now() const { return clock; }
  bool irq() const { return !missIrq && !packets.empty(); }
  bool stopping() const { return false; }
  bool needsRelease() const { return false; }
  bool caps() const { return false; }
  bool micLight() const { return false; }
  uint32_t touch() const { return 1; }
  uint32_t light() const { return 50; }
  void release() { ++releases; }
  bool recover() { ++recoveries; return true; }
  void connected(bool attached) { CHECK(attached == service.attached); }
  I2cStatus read(uint8_t *p) {
    CHECK(!packets.empty());
    std::memcpy(p, packets.front().data(), kFrameBytes);
    packets.pop_front();
    return I2cStatus::ok;
  }
  I2cStatus write(ControlCommand cmd) {
    CHECK(validRuntimeCommand(cmd.cmd, cmd.value));
    if (cmd.cmd == 0xA1) queries.push_back(now() - origin);
    if (cmd.cmd == 0x25) ++power;
    return writeStatus;
  }
  void input(FrameInput &in, uint32_t time) {
    CHECK(in.hasMouse && time == now());
    ++inputs;
    dx += in.mouse.dx;
    dy += in.mouse.dy;
  }
  uint32_t step(uint32_t offset, const uint8_t *probe = nullptr) {
    clock = origin + offset;
    const uint32_t wait = service.step(*this, poll, probe);
    CHECK(wait > 0 && wait <= PollPlan::kDetachedMs);
    return wait;
  }
  uint32_t send(uint32_t offset, Raw data) {
    packets.push_back(data);
    return step(offset);
  }
  void healthy() const {
    CHECK(!service.readErrors && !service.badFrames && !service.writeErrors);
    CHECK(service.health.healthy() && !recoveries && !service.recoveries);
  }
};

void canceledQueryBackoff() {
  for (uint8_t bits : {0, 0x43, 1}) {
    Cover c;
    c.writeStatus = I2cStatus::nackData;
    c.send(0, idle(0));
    CHECK(c.queries.size() == 1 && c.service.health.writes.faults == 1);
    c.writeStatus = I2cStatus::ok;
    // This is an unsolicited valid A2 before the failed A1 is due again.
    const auto delay = c.send(1, status(1, bits));
    CHECK(!c.service.attached && !c.service.controls.enabled && c.service.validated);
    CHECK(c.service.writeErrors == 1 && !c.service.health.writes.faults);
    CHECK(c.poll.state != LinkState::recovering && delay > PollPlan::kActiveMs);
    CHECK(c.queries.size() == 1 && !c.power);
    if (bits == 0) {
      for (unsigned i = 1; i <= 150; ++i) c.send(1 + 200*i, idle(uint8_t(i + 1)));
      CHECK(c.queries.size() == 1 && c.service.validated && !c.recoveries);
    }
  }

  // A duplicate ready indication must not erase an unrelated failed setting.
  Cover c;
  c.writeStatus = I2cStatus::nackData;
  c.send(0, status(0, 0x23));
  c.writeStatus = I2cStatus::ok;
  c.send(1, status(1, 0x23));
  CHECK(c.power == 1 && c.service.health.writes.faults == 1 && !c.service.controls.written);
  c.send(10, idle(2));
  CHECK(c.power == 2 && c.service.health.healthy() && (c.service.controls.written & 1));
}

void boundedQueries() {
  Cover c(UINT32_MAX - 99);
  c.send(0, idle(1));
  c.send(1, bridge(2, 0xA1, 3));
  c.send(199, status(3, 0x23, 0, 1));
  CHECK(c.queries.size() == 1 && !c.service.attached);
  c.send(200, idle(4));
  c.send(1199, idle(5));
  CHECK(c.queries.size() == 2);
  c.send(1200, idle(6));
  for (unsigned i = 1; i <= 300; ++i) c.send(1200 + i*200, idle(uint8_t(i+6)));
  CHECK(c.queries == std::vector<uint32_t>({0, 200, 1200}));
  CHECK(c.service.statusQueries == 3 && !c.power && !c.service.attached);
  c.healthy();

  Cover removed;
  removed.send(0, status(0, 0));
  for (unsigned i = 1; i <= 50; ++i) {
    // Repeated "still absent" responses and trailing motion cannot refill
    // the three-request budget on every pass.
    removed.packets.push_back(status(uint8_t(i*2), 0));
    removed.send(i*200, motion(uint8_t(i*2 + 1)));
  }
  CHECK(removed.queries.size() == 3 && !removed.inputs && !removed.power);
  removed.send(16000, motion(120));
  CHECK(removed.queries.size() == 4 && !removed.inputs);
  removed.healthy();
}

void faultAndRemovalInterlock() {
  for (auto state : {Attachment::overCurrent, Attachment::removed,
                     Attachment::pogoFault, Attachment::transportFault}) {
    Cover c;
    c.send(0, status(0, 0x23));
    CHECK(c.service.attached && c.power == 1);
    const uint8_t bits = state == Attachment::overCurrent ? 0x23 :
                         state == Attachment::removed ? 0 :
                         state == Attachment::pogoFault ? 0x43 : 1;
    c.send(1, status(1, bits, state == Attachment::overCurrent, 0, true));
    CHECK(!c.service.attached && c.service.attachment == state && !c.inputs);
    c.send(2, motion(2));
    CHECK(!c.service.attached && !c.inputs && !c.service.controls.enabled);
    c.service.begin(c.now());
    c.send(3, motion(3));
    c.send(4, status(4, 0x23, 0, 1, true));
    CHECK(c.service.attachment == state && !c.service.attached);
    CHECK(!c.inputs && c.power == 1 && !c.queries.empty());
    c.send(5, status(5, 0x23, 0, 0, true));
    CHECK(c.service.attached && c.inputs == 1 && c.power == 2);
    CHECK(c.service.attachment == Attachment::ready && !c.service.inhibited());
    c.healthy();
  }
}

void adjacentDuplicates() {
  for (bool probe : {false, true}) {
    Cover c(UINT32_MAX - 1);
    const Raw first = motion(42, 1, 2);
    if (!probe) c.packets.push_back(first);
    c.packets.push_back(first);
    c.step(0, probe ? first.data() : nullptr);
    CHECK(c.inputs == 1 && c.service.duplicates == 1 && c.dx == 1 && c.dy == 2);
    CHECK(c.poll.hasLastInput && c.poll.lastInputMs == c.now());
    // Same sequence, same checksum and different payloads. Both are real.
    c.packets.push_back(motion(42, 2, 1));
    c.send(3, first);
    CHECK(c.inputs == 3 && c.service.duplicates == 1 && c.dx == 4 && c.dy == 5);
    CHECK(c.now() == 1 && c.poll.lastInputMs == 1);
    c.send(4, first); // no global suppression across separate drains
    CHECK(c.inputs == 4 && c.service.duplicates == 1);
    c.healthy();
  }
}

void independentReplies() {
  Cover c(UINT32_MAX - 10);
  c.send(0, status(0, 0x23));
  auto &controls = c.service.controls;
  for (unsigned i = 0; i < 6; ++i)
    c.send(1+i, bridge(uint8_t(i+1), 0x2E, i < 5 ? uint8_t(i) : uint8_t(255)));
  CHECK(controls.forwarded == 1 && controls.rejected == 5 && controls.busy == 1);
  CHECK(controls.disconnected == 1 && controls.unsupported == 1 && controls.sendFailed == 1);
  CHECK(controls.written && !controls.observed && !controls.confirmed && !controls.effects);
  CHECK(c.service.attached);
  c.send(7, effect(7, 0x2E, 0xF3)); // wrong LED for this profile
  CHECK(!controls.observed && !controls.confirmed && controls.ignored == 1);
  c.send(49, effect(8, 0x2E, 0xFC));
  CHECK(controls.observed == 2 && controls.confirmed == 2);
  CHECK(controls.waiting && !(controls.waiting & 2));
  c.send(50, effect(9, 0x25, 1)); // 50 ms exactly is outside the power reply window
  CHECK(!(controls.observed & 1) && !(controls.confirmed & 1));
  c.healthy();
}

void activeStatusQueries() {
  for (uint32_t start : {0u, UINT32_MAX - 31u}) {
    Cover c(start);
    c.send(0, status(1, 0x23));
    c.send(4, effect(2, 0x25, 1));
    c.send(8, effect(3, 0x2e, 0xfc));
    c.send(12, effect(4, 0x21, 1));
    c.send(16, effect(5, 0x23, 50));
    CHECK(c.service.controls.confirmed == 15);
    const auto epoch = c.service.controls.epoch;
    const auto releases = c.releases;
    // Other bridge statuses, unknown commands and value echoes cannot
    // schedule a query. A1 must not trigger an A1 feedback loop.
    c.send(17, bridge(6, 0xa1, 2));
    c.send(18, bridge(7, 0x77, 2));
    c.send(19, bridge(8, 0x25, 3));
    c.send(20, effect(9, 0x23, 2));
    CHECK(c.queries.empty());
    for (unsigned i = 0; i <= 1300; ++i)
      c.send(21+i, bridge(uint8_t(i), 0x25, 2));
    CHECK(c.queries == std::vector<uint32_t>({21, 221, 1221}));
    CHECK(c.service.attached && c.releases == releases && c.service.controls.epoch == epoch);
    c.send(1400, status(9, 0x23));
    c.send(1450, bridge(10, 0x25, 2)); // a delayed response, no new burst
    CHECK(c.queries.size() == 3 && c.service.attached && c.service.controls.epoch == epoch);
    c.send(12021, bridge(11, 0x25, 2));
    CHECK(c.queries.size() == 4 && c.service.checkReply && c.service.attached);
    c.missIrq = true;
    c.packets.push_back(status(12, 0));
    c.step(12050);
    CHECK(c.service.attached && !c.packets.empty());
    c.step(12051);
    CHECK(c.packets.empty() && !c.service.attached && !c.service.checkReply);
    CHECK(c.releases == releases + 1 && !c.service.controls.enabled);
    c.healthy();
  }
}

void activeQueryBackoff() {
  Cover c;
  c.send(0, status(0, 0x23));
  // The initial Caps Lock write fails. The bridge's power response
  // must not clear the setting's individual retry budget.
  c.writeStatus = I2cStatus::nackData;
  c.send(4, idle(1));
  c.send(5, bridge(2, 0x25, 2));
  CHECK(c.service.health.writes.faults == 1 && c.queries.empty());
  c.writeStatus = I2cStatus::ok;
  c.send(14, idle(3));
  CHECK(c.queries.empty() && c.service.controls.written == 3);
  c.writeStatus = I2cStatus::nackData;
  c.send(18, idle(4));
  CHECK(c.queries.size()==1 && c.service.health.writes.faults==1 && c.service.statusProbe);
  c.writeStatus = I2cStatus::ok;
  c.send(19, status(5, 0x23));
  CHECK(c.queries.size()==1 && !c.service.health.writes.faults && !c.service.statusProbe);
  CHECK(c.service.controls.written == 7 && c.service.attached);
  CHECK(!c.service.recoveries && c.service.writeErrors==2);

  // A delayed retry remains part of its first burst. A new F0 must
  // neither erase the outstanding A1 nor start another write immediately.
  Cover lag(UINT32_MAX - 100);
  lag.send(0, status(0, 0x23));
  lag.send(4, bridge(1, 0x25, 2));
  lag.send(24000, idle(2));
  CHECK(lag.service.checkReply && lag.service.queryAttempts==2);
  lag.send(24021, bridge(3, 0x25, 2));
  CHECK(lag.service.checkReply && lag.service.queryAttempts==2);
  lag.send(25000, bridge(4, 0x25, 2));
  lag.send(25011, bridge(5, 0x25, 2));
  CHECK(lag.queries == std::vector<uint32_t>({4,24000,25000}));
  lag.send(25020, status(6, 0));
  CHECK(!lag.service.attached && !lag.service.checkReply);
}

void missedIrqPulse() {
  Cover c(UINT32_MAX-20);
  c.send(0, status(1, 0x23));
  c.send(4, effect(2, 0x25, 1));
  c.send(8, effect(3, 0x2e, 0xfc));
  c.send(12, effect(4, 0x21, 1));
  const auto &cmd = c.service.controls;
  CHECK(cmd.confirmed == 7 && cmd.waiting == 8);
  c.missIrq = true;
  c.packets.push_back(effect(5, 0x23, 50));
  c.step(49);
  CHECK(c.packets.size() == 1 && cmd.confirmed == 7);
  c.step(50); // first fallback attempt 38 ms after the backlight command
  CHECK(c.packets.empty() && cmd.confirmed == 15 && !cmd.waiting);
  c.step(62);
  CHECK(!cmd.retries && !cmd.timeouts && !c.service.health.pending);
  CHECK(cmd.nextWait(c.origin + 11999, 30) == 1);
  c.healthy();
}

void retiredEffects() {
  Controls controls;
  Controls::Ticket power{}, caps{}, fresh{};
  controls.connect(false, 2, 255);
  CHECK(controls.next(0, false, power) && controls.wrote(power, true, 0));
  CHECK(controls.next(1, false, caps) && controls.wrote(caps, true, 1));
  controls.connect(false, 2, 255);
  CHECK(!controls.wrote(power, true, 2) && !controls.written);
  controls.receive({ReplyKind::effect, caps.op.cmd, caps.op.value}, 2);
  CHECK(controls.ambiguous == 1 && !controls.observed && !controls.confirmed);
  CHECK(controls.next(3, false, fresh) && controls.wrote(fresh, true, 3));
  controls.receive({ReplyKind::effect, power.op.cmd, power.op.value}, 4);
  CHECK(controls.ambiguous == 2 && controls.observed == 1 && !controls.confirmed);
  CHECK(controls.next(5, false, fresh) && controls.wrote(fresh, true, 5));
  controls.receive({ReplyKind::effect, caps.op.cmd, caps.op.value}, 6);
  CHECK(controls.observed == 3 && controls.confirmed == 2);
  controls.caps(true);
  CHECK(controls.observed == 1 && !controls.confirmed && controls.written == 1);
  CHECK(controls.next(7, false, fresh) && fresh.op.value == 0xFD && controls.wrote(fresh, true, 7));
  controls.receive({ReplyKind::effect, caps.op.cmd, 0xFC}, 8);
  CHECK(!(controls.observed & 2) && !controls.confirmed);
  controls.expire(57);
  CHECK(controls.next(57, false, fresh) && fresh.repeat && controls.wrote(fresh, true, 57));
  controls.expire(107);
  CHECK(!controls.next(107, false, fresh) && controls.retries == 1);
}
} // namespace

int main() {
  canceledQueryBackoff();
  boundedQueries();
  faultAndRemovalInterlock();
  adjacentDuplicates();
  independentReplies();
  activeStatusQueries();
  activeQueryBackoff();
  missedIrqPulse();
  retiredEffects();
  std::puts("O81 cover link: query limits, faults, recovery, duplicates and replies passed");
  return 0;
}
