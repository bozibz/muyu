// SPDX-License-Identifier: BSD-2-Clause-Patent
// O81 wire reports through the production decoder, router and release queue.
// All reports are synthetic. This test does not start or contact an HID device.
#include "KeyboardRuntime.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

namespace {
using namespace muyukb;

struct Wire {
  uint8_t bytes[68] = {0x57};
  unsigned used = 3, reports = 0;

  uint8_t *append(uint8_t id, unsigned size) {
    assert(reports < 4 && used + size <= 67);
    ++reports;
    auto *p = bytes + used;
    used += size;
    p[0] = id;
    return p;
  }
  void mouse(uint8_t buttons, int16_t wheel = 0, int16_t x = 0, int16_t y = 0) {
    auto *p = append(2, 8);
    p[1] = buttons;
    writeLe16(p+2, uint16_t(x));
    writeLe16(p+4, uint16_t(y));
    writeLe16(p+6, uint16_t(wheel));
  }
  void keyboard(uint8_t usage) { append(5, 9)[3] = usage; }
  void consumer(uint16_t usage, uint16_t second = 0) {
    auto *p = append(6, 5);
    writeLe16(p+1, usage);
    writeLe16(p+3, second);
  }

  uint8_t *pad(uint8_t count, uint8_t buttons = 0, uint16_t y = 800) {
    auto *p = append(0x19, 21);
    p[1] = buttons;
    p[20] = count;
    for (unsigned i = 0; i < count && i < 3; ++i) {
      auto *contact = p + 2 + 6*i;
      contact[0] = 7;
      contact[1] = uint8_t(i);
      writeLe16(contact+2, 800 + i*160);
      writeLe16(contact+4, y);
    }
    return p;
  }
  FrameResult decode() {
    constexpr uint8_t types[] = {0, 0x39, 0x4a, 0x5b, 0x6c};
    bytes[2] = types[reports];
    bytes[67] = sum8(bytes+2, 65);
    return parseFrame(bytes, nullptr, sizeof bytes);
  }
};

struct Route {
  PointerStream stream{};
  MtBatch lift{}, out{};
  uint32_t now = 0;

  void deliver(Wire w) {
    auto frame = w.decode();
    assert(frame.usable() && !frame.extra);
    ++now;
    stream.prepare(frame, now, lift);
    stream.dispatchO81(frame, now, out);
  }
  void mouse(uint8_t buttons) {
    Wire w;
    w.mouse(buttons);
    deliver(w);
  }
  void pad(uint8_t count, uint8_t buttons = 0, uint16_t y = 800) {
    Wire w;
    w.pad(count, buttons, y);
    deliver(w);
  }
};

void expectMouse(const MtBatch &out, uint8_t buttons, int16_t wheel = 0, int16_t x = 0, int16_t y = 0) {
  assert(out.count == 1 && out.length[0] == 8);
  const auto *p = out.data[0];
  assert(p[0] == 2 && p[1] == buttons && int16_t(readLe16(p+2)) == x &&
         int16_t(readLe16(p+4)) == y && int16_t(readLe16(p+6)) == wheel);
}

void relativeAndMixed() {
  Route r;
  for (unsigned mask = 0; mask < 32; ++mask) {
    for (int wheel : {-32768,-256,-1,0,1,256,32767}) {
      Wire w;
      w.mouse(uint8_t(mask), int16_t(wheel), -32768, 32767);
      r.deliver(w);
      expectMouse(r.out, uint8_t(mask), int16_t(wheel), -32768, 32767);
      r.stream.release(++r.now, r.lift);
      if (mask) expectMouse(r.lift, 0);
      else assert(!r.lift.count);
    }
  }

  Wire mixed;
  mixed.pad(1, 1);
  mixed.mouse(16, -301);
  r.deliver(mixed);
  expectMouse(r.out, 16, -301); // relative wins on the mouse sink
  r.stream.request(true, ++r.now, r.lift);
  expectMouse(r.lift, 0);
  r.deliver(mixed); // newly pressed primary must survive a stale side-button mask
  assert(!r.lift.count && r.stream.native && r.stream.mt.buttonDown());
  assert(r.out.count == 2 && r.out.data[0][0] == 0x31 && r.out.data[1][0] == 0x31);
  assert(!(r.out.data[0][1] & 1) && (r.out.data[1][1] & 1));

  // On fallback, suppress the old physical switch only. The new side
  // button and signed wheel must still pass on the very first scan.
  Wire relative;
  relative.mouse(17, 257);
  r.deliver(relative);
  assert(!r.stream.native && !r.stream.mt.activeContacts());
  assert(r.lift.count && r.lift.data[0][0] == 0x31);
  expectMouse(r.out, 16, 257);
  r.deliver(relative);
  assert(!r.lift.count);
  expectMouse(r.out, 16, 257);
  r.mouse(0);
  expectMouse(r.out, 0);
  r.mouse(1);
  expectMouse(r.out, 1);

  WakeFilter wake{};
  wake.arm(KeyStateTracker{}, 16);
  auto frame = relative.decode();
  wake.filter(frame);
  assert(frame.mouse.buttons == 1 && frame.mouse.wheel == 257);
}

void physicalClicks() {
  Route r;
  r.mouse(16);
  r.pad(1, 1);
  expectMouse(r.out, 1); // side -> left is not a held drag
  r.pad(1, 2);
  expectMouse(r.out, 2); // physical left -> right with no intervening neutral
  r.pad(1, 1);
  expectMouse(r.out, 1);
  r.pad(1, 3);
  expectMouse(r.out, 3);
  r.pad(0);
  expectMouse(r.out, 0);

  r.pad(2, 1);
  expectMouse(r.out, 2); // two fingers plus primary starts a secondary drag
  r.pad(1, 1, 825);
  expectMouse(r.out, 2, 0, 0, 25); // same physical switch stays secondary
  r.pad(2, 0, 825);
  expectMouse(r.out, 0); // scrolling cannot consume the release
  r.pad(2, 0, 876);
  expectMouse(r.out, 0, -1);
  r.pad(1, 0, 1000);
  assert(!r.out.count); // no cursor jump on leaving scroll
  r.pad(1, 0, 1010);
  expectMouse(r.out, 0, 0, 0, 10);
}

void filteredContacts() {
  Route r;
  for (unsigned i = 0; i < 4; ++i) {
    Wire w;
    auto *p = w.pad(2);
    writeLe16(p+4, 100);                // stationary edge point
    writeLe16(p+10, 800 + 25*i);        // normal contact
    r.deliver(w);
    if (i) expectMouse(r.out, 0, 0, 25);
    else assert(!r.out.count);
  }
  r.pad(0);
  for (unsigned i = 0; i < 4; ++i) {
    Wire w;
    auto *p = w.pad(3, 0, uint16_t(800 + 80*i));
    writeLe16(p+4, 100);
    writeLe16(p+6, 800); // two moving contacts plus a suppressed edge
    r.deliver(w);
    assert(!r.out.count);
  }
  r.pad(0);
  r.pad(2, 0, 900);
  r.pad(2, 0, 951);
  expectMouse(r.out, 0, -1);

  r.stream.request(true, ++r.now, r.lift);
  r.pad(3);
  assert(r.stream.mt.activeContacts() == 3);
  Wire up;
  auto *p = up.pad(3);
  p[2] = 0; // the scan still contains the lifted slot
  r.deliver(up);
  assert(r.stream.mt.activeContacts() == 2);
  r.pad(0);
  assert(!r.stream.mt.activeContacts() && r.out.count == 2 && r.out.length[1] == 4);

  for (unsigned invalid = 0; invalid < 4; ++invalid) {
    Wire w;
    w.mouse(1, 7);
    auto *tp = w.pad(2);
    if (invalid == 0) tp[20] = 4;
    if (invalid == 1) tp[9] = tp[3];
    if (invalid == 2) tp[20] = 0;
    if (invalid == 3) writeLe16(tp+4, 3200);
    assert(!w.decode().usable()); // malformed suffix must invalidate the mouse prefix
  }
}

// Exercise the real CoverService loop with a failing sink. A coalesced
// key-up in a skipped second part must not leave another endpoint held.
struct FailingSink {
  KeyStateTracker held{};
  PointerStream stream{};
  ReleaseQueue pending{};
  bool failMouse = false, failKeys = false;
  unsigned deliveries = 0, releases = 0;
  uint32_t now() const { return 1; }
  bool stopping() const { return false; }
  bool irq() const { return false; }
  bool needsRelease() const { return pending.pending(); }
  bool recover() const { return true; }
  bool caps() const { return false; }
  bool micLight() const { return false; }
  uint32_t touch() const { return 1; }
  uint32_t light() const { return 0; }
  void connected(bool) {}
  I2cStatus read(uint8_t *) { assert(false); return I2cStatus::nackData; }
  I2cStatus write(ControlCommand) { return I2cStatus::ok; }

  void release() {
    ++releases;
    uint8_t keyboard[kCoverKeyboardReportBytes]{}, consumer[kCoverConsumerReportBytes]{};
    held.buildReleaseReports(keyboard, consumer);
    assert(keyboard[0] == 5 && consumer[0] == 6);
    for (unsigned i = 1; i < sizeof keyboard; ++i) assert(!keyboard[i]);
    for (unsigned i = 1; i < sizeof consumer; ++i) assert(!consumer[i]);
    MtBatch lift{};
    stream.release(now(), lift);
    if (lift.count) expectMouse(lift, 0);
  }
  void input(FrameInput &f, uint32_t t) {
    ++deliveries;
    if (f.hasKeyboard) {
      held.onKeyboard(f.keyboard);
      if (failKeys) pending.keys = true;
    }
    if (f.hasConsumer) held.onConsumer(f.consumer);
    if (f.hasMouse) {
      MtBatch out{};
      stream.dispatchO81(f, t, out);
      if (failMouse) pending.pointer(false, t);
    }
  }
  bool submitKeyboard(const uint8_t *p) {
    assert(p[0] == 5);
    for (unsigned i = 1; i < kCoverKeyboardReportBytes; ++i) assert(!p[i]);
    return true;
  }
  bool submitConsumer(const uint8_t *) { assert(false); return false; }
  bool submitTrackpadBatch(const MtBatch &b) { expectMouse(b, 0); return true; }
};

void droppedSuffix(bool failMouse) {
  CoverService service{};
  FailingSink sink{};
  PollPlan poll{};
  poll.reset(true);
  service.begin(sink.now());
  Wire first;
  if (failMouse) {
    first.keyboard(4);
    first.consumer(0xe9, 0xcd);
  } else first.mouse(16);
  auto frame = first.decode();
  assert(frame.usable() && service.step(sink, poll, first.bytes));
  assert(service.attached && (failMouse ? sink.held.hasHeldInput() : sink.stream.buttons == 16));
  if (failMouse) {
    assert(sink.held.keyboard.keys[0] == 4 && sink.held.consumer.usage == 0xe9 &&
           sink.held.consumer.secondUsage == 0xcd);
    uint8_t payload[kCoverConsumerReportBytes]{};
    packCoverConsumerReport(sink.held.consumer, payload);
    assert(payload[0] == 6 && readLe16(payload+1) == 0xe9 && readLe16(payload+3) == 0xcd);
  }
  const auto before = sink.releases;
  sink.deliveries = 0;
  sink.failMouse = failMouse;
  sink.failKeys = !failMouse;
  Wire second;
  if (failMouse) {
    second.mouse(1);
    second.mouse(0);
    second.keyboard(0);
    second.consumer(0);
  } else {
    second.keyboard(4);
    second.keyboard(0);
    second.mouse(0);
  }
  frame = second.decode();
  assert(frame.usable() && frame.extra == 1 && service.step(sink, poll, second.bytes));
  assert(sink.deliveries == 1 && sink.releases == before+1);
  assert(!sink.stream.buttons && !sink.held.hasHeldInput());
  assert(sink.needsRelease() && sink.pending.retry(sink) && !sink.needsRelease());
}
} // namespace

int main() {
  relativeAndMixed();
  physicalClicks();
  filteredContacts();
  droppedSuffix(true);
  droppedSuffix(false);
  std::puts("O81 pointer routing, combined scans, mode switches and failed delivery passed");
}
