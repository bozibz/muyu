// SPDX-License-Identifier: BSD-2-Clause-Patent
// Repeatable O81 link, control, multitouch and endpoint fault sequences.
#include "KeyboardRuntime.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
using namespace muyukb;

// Fixed seeds and no hardware or wall clock. This is a state-machine
// exercise, not a claim that the event mix represents a real user.
static uint64_t seed = 1;
uint32_t nextRandom() {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return uint32_t(seed);
}
unsigned pick(unsigned n) { return nextRandom() % n; }
using Frame = std::array<uint8_t, 68>;
struct Scenario {
  // The clock starts near wrap and occasionally advances across a long gap.
  CoverHidState hid{};
  CoverService service{};
  PollPlan poll{};
  uint32_t timeMs = UINT32_MAX - 700;
  unsigned steps = 0, writes = 0, inputs = 0, submitted = 0, accepted = 0, rejected = 0, released = 0,
           modes = 0, parks = 0;
  bool capsOn = false;
  uint8_t sequence = 0;
  bool needsRelease() const { return hid.releases.pending(); }
  bool irq() const { return false; }
  uint32_t now() const { return timeMs; }
  bool stopping() const { return false; }
  bool micLight() const { return true; }
  bool caps() const { return capsOn; }
  uint32_t touch() const { return 1; }
  uint32_t light() const { return 80; }
  bool recover() { return pick(7) != 0; }
  void connected(bool a) {
    if (!a) hid.wake = {};
  }
  bool submitKeyboard(const uint8_t *p) {
    assert(p[0] == 5);
    ++submitted;
    return pick(1024) != 0;
  }
  bool submitConsumer(const uint8_t *p) {
    assert(p[0] == 6 && readLe16(p + 1) <= 0x380 && readLe16(p + 3) <= 0x380);
    ++submitted;
    return pick(1024) != 0;
  }
  bool submitTrackpadBatch(const MtBatch &b) {
    assert(b.count <= 3);
    for (unsigned i = 0; i < b.count; ++i) {
      ++submitted;
      auto p = b.data[i];
      auto len = b.length[i];
      if (p[0] == 2) {
        assert(len == 8);
        assert(p[1] < 32);
      } else {
        assert(p[0] == 0x31);
        assert(len <= 4 + 6 * 9 && len >= 4 && (len - 4) % 9 == 0);
        unsigned set = 0;
        for (unsigned j = 4; j < len; j += 9) {
          unsigned id = p[j + 8] & 15;
          assert(id && !(set & (1u << id)));
          set |= 1u << id;
          auto state = p[j + 3] >> 5;
          assert(state == 3 || state == 4 || state == 7);
        }
      }
    }
    return pick(1024) != 0;
  }
  void release() {
    ++released;
    hid.release(this, now());
  }
  I2cStatus read(uint8_t *b) {
    Frame f = generate();
    std::memcpy(b, f.data(), f.size());
    return pick(40) ? I2cStatus::ok : I2cStatus::busBusy;
  }
  I2cStatus write(ControlCommand c) {
    assert(validRuntimeCommand(c.cmd, c.value));
    assert((service.attached && !service.inhibited()) || c.cmd == 0xa1);
    ++writes;
    return pick(35) ? I2cStatus::ok : I2cStatus::nackData;
  }
  void input(FrameInput &f, uint32_t timestamp) {
    assert(service.attached && !service.inhibited());
    ++inputs;
    hid.dispatch(f, timestamp, *this, true);
  }
  // Build up to four reports, including occasional inner/outer damage.
  Frame generate() {
    Frame f{uint8_t(pick(2) ? 0x57 : 0xd7), sequence++};
    unsigned pos = 3, n = 0, limit = pick(5);
    bool status = false;
    static const unsigned ids[] = {2, 5, 6, 0x19, 0x19, 0x19, 0x22, 0x22, 0x23};
    static const unsigned cmd[] = {0x25, 0x21, 0x2e, 0x2e, 0x23, 0xa1};
    static const unsigned val[] = {1, 1, 0xfd, 0xf3, 80, 1};
    static const unsigned states[] = {0x23, 0x23, 0x23, 0x23, 0x43, 0x1, 0x0};
    for (; n < limit; ++n) {
      auto id = ids[pick(9)];
      if (id == 0x23 && status) id = 5;
      auto length = reportSize(id, 64);
      if (pos + length > 67) break;
      auto *p = f.data() + pos;
      p[0] = id;
      pos += length;
      if (id == 5) {
        p[1] = pick(256);
        for (unsigned j = 3; j < 9; ++j) p[j] = pick(2) ? 0 : pick(165);
      }
      if (id == 2) {
        for (unsigned j = 1; j < 8; ++j) p[j] = pick(256);
      }
      if (id == 6) {
        writeLe16(p + 1, pick(897));
        writeLe16(p + 3, pick(897));
      }
      if (id == 0x19) {
        p[1] = pick(10) ? 0 : pick(4);
        p[20] = pick(4);
        int first = pick(16);
        for (unsigned j = 0; j < p[20]; ++j) {
          auto s = p + 2 + 6 * j;
          s[0] = pick(4) ? 7 : pick(2) ? 3 : 4;
          s[1] = (first + j) % 16;
          writeLe16(s + 2, pick(3200));
          writeLe16(s + 4, pick(2136));
        }
      }
      if (id == 0x22 || id == 0x23) {
        p[1] = 0x31;
        p[2] = 0x38;
        p[3] = 0x80;
        unsigned r = pick(6);
        if (id == 0x23) {
          status = true;
          p[4] = 0xa2;
          p[5] = 13;
          p[6] = 1;
          p[8] = 255;
          p[9] = states[pick(7)];
          p[18] = !pick(20);
        } else if (pick(2) || r == 5) {
          p[4] = 0xf0;
          p[5] = 2;
          p[6] = cmd[r];
          p[7] = pick(6);
        } else {
          p[4] = cmd[r];
          p[5] = 1;
          p[6] = val[r];
        }
        p[6 + p[5]] = sum8(p, 6 + p[5]);
      }
    }
    if (n) {
      f[2] = 0x39 + 17 * (n - 1);
      f[67] = sum8(f.data() + 2, 65);
    } else {
      f[4] = 0x33;
    }
    if (!pick(14)) {
      const auto bit = pick(8);
      f[pick(68)] ^= 1u << bit;
      if (n && pick(2)) f[67] = sum8(f.data() + 2, 65);
    }
    return f;
  }
  // Check both transaction masks and externally visible input state.
  void check() {
    auto &c = service.controls;
    assert(c.count <= Controls::kSlots);
    if (c.enabled) {
      assert(c.count == Controls::kSlots);
      assert(service.attached);
    }
    assert(!(c.confirmed & ~c.observed));
    assert(!(c.observed & ~c.written));
    assert(!(c.waiting & ~c.written));
    assert(!(c.retryDue & c.waiting));
    assert(!(c.repeated & ~c.written));
    assert(!((c.retryDue | c.waiting) & c.confirmed));
    assert(!(c.written >> c.count));
    assert(!service.inhibited() || (!c.enabled && !service.attached));
    assert(!service.checkReply || (service.attached && service.awaitingStatus && service.queryAttempts));
    assert(service.queryAttempts <= 3u);
    assert(!service.validated || service.health.healthy());
    if (!service.attached) {
      assert(!hid.keys.hasHeldInput());
      assert(!hid.pointer.mt.activeContacts());
      assert(!hid.pointer.buttons);
    }
    assert(hid.pointer.mt.activeContacts() <= 3);
    assert(!hid.pointer.staged());
    for (unsigned i = 0; i < 5; ++i) assert(c.outstanding[i] <= 2);
  }
  void run(uint64_t initial, unsigned count) {
    seed = initial;
    poll.reset(true);
    service.begin(timeMs);
    for (; steps < count; ++steps) {
      timeMs += 1 + pick(18);
      if (!pick(300)) timeMs += pick(60000);
      if (!pick(130)) capsOn = !capsOn;
      if (!pick(500)) {
        hid.wake.arm(hid.keys, hid.lastButtons | hid.pointer.suppressClick);
        release();
        service.begin(timeMs);
      }
      if (needsRelease() && !hid.releases.retry(*this)) {
        assert(hid.releases.attempts <= 3);
        if (hid.releases.attempts == 3) {
          hid = {};
          service.begin(timeMs);
        }
        continue;
      }
      if (!pick(60)) {
        MtBatch lift{};
        hid.pointer.request(!hid.pointer.requested, timeMs, lift);
        ++modes;
        if (!hid.sendPointer(this, lift, timeMs)) continue;
      }
      Frame frame = generate();
      auto d = parseFrame(frame.data(), nullptr);
      const bool injection = pick(5) != 0;
      auto before = inputs, priorWrites = writes;
      unsigned wait = service.step(*this, poll, injection ? frame.data() : nullptr, hid.holdsInput());
      if (injection) {
        if (d.usable()) {
          ++accepted;
        } else {
          ++rejected;
          assert(inputs == before);
          assert(priorWrites == writes);
        }
      }
      assert(wait <= 200 && writes - priorWrites <= 1);
      if (!wait) {
        ++parks;
        release();
        service.begin(timeMs);
      }
      check();
    }
    release();
    check();
    std::printf(
        "{\"seed\":%llu,\"passes\":%u,\"injectedValid\":%u,\"injectedRejected\":%u,\"modeRequests\":%u,"
        "\"deliveredGroups\":%u,\"emittedReports\":%u,\"releases\":%u,\"writes\":%u,\"parked\":%u}\n",
        static_cast<unsigned long long>(initial), steps, accepted, rejected, modes, inputs, submitted,
        released, writes, parks);
  }
};

}  // namespace
int main(int argc, char **argv) {
  if (argc != 1 && !(argc == 2 && std::strcmp(argv[1], "--extended") == 0)) return 2;
  const uint64_t seeds[] = {1, 118119, 312678};
  for (auto initial : seeds) {
    Scenario scenario;
    scenario.run(initial, argc == 2 ? 1000000 : 25000);
  }
}
