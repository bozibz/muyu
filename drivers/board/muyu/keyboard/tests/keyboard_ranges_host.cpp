// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// Synthetic O81 V209 input ranges. No file, firmware or bus access.
#include "Wn8030Protocol.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
using namespace muyukb;
using Consumer = std::array<uint8_t, 5>;
using Keyboard = std::array<uint8_t, 9>;
using Mouse = std::array<uint8_t, 8>;
using Touch = std::array<uint8_t, 21>;
static_assert(kFrameBytes == 68 && kTouchpadBytes == 21 && kContactBytes == 6);

#define CHECK(expr) do { \
  if (!(expr)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
    std::exit(1); \
  } \
} while (0)

// Assemble each report and its outer sum independently of the driver codec.
template <size_t N>
FrameResult decode(const std::array<uint8_t, N> &report,
                   const KeyboardReport *held = nullptr, uint8_t seq = 0xff) {
  static_assert(N <= kReportAreaBytes);
  std::array<uint8_t, kFrameBytes> frame{0x57, seq, 0x39};
  std::memcpy(frame.data() + 3, report.data(), N);
  unsigned sum = 0;
  for (size_t i = 2; i < frame.size() - 1; ++i) sum += frame[i];
  frame.back() = uint8_t(sum);
  const auto result = parseFrame(frame.data(), held, frame.size());
  CHECK(result.validHeader && result.frameSumOk && result.seq == seq);
  CHECK(result.reports == 1 && result.extra == 0);
  return result;
}

void checkRelease(KeyStateTracker &state, bool held) {
  CHECK(state.hasHeldInput() == held);
  Keyboard keyboard{};
  Consumer consumer{};
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    keyboard.fill(0xff);
    consumer.fill(0xff);
    CHECK(state.buildReleaseReports(keyboard.data(), consumer.data()) == (held && !attempt));
    CHECK(keyboard == Keyboard{0x05});
    CHECK(consumer == Consumer{0x06});
    CHECK(!state.hasHeldInput() && !state.dirty);
  }
}

unsigned checkConsumerPairs() {
  // Eight WN8012 combinations, no usage, the HID limit, and two invalid
  // values. Include both orders, equal words, and second-only input.
  constexpr uint16_t values[] = {0, 0x6f, 0x70, 0xb6, 0xcd, 0xb5, 0xe2, 0xea, 0xe9,
                                 0x380, 0x381, 0xffff};
  unsigned count = 0;
  for (uint16_t first : values) {
    for (uint16_t second : values) {
      const Consumer raw{0x06, uint8_t(first), uint8_t(first >> 8),
                         uint8_t(second), uint8_t(second >> 8)};
      const auto result = decode(raw);
      ++count;
      CHECK(result.usable() == (first <= 0x380 && second <= 0x380));
      if (!result.usable()) continue;
      CHECK(result.hasConsumer && result.consumer.usage == first);
      CHECK(result.consumer.secondUsage == second);
      Consumer out{};
      packCoverConsumerReport(result.consumer, out.data());
      CHECK(out == raw);
      KeyStateTracker state{};
      state.onConsumer(result.consumer);
      state.onConsumer(result.consumer);
      checkRelease(state, first || second);
    }
  }
  return count;
}

unsigned checkContactIds() {
  // One six-byte contact at (3199, 2135), with each flag value produced
  // by the WN8012 packing paths. The V209 wire ID only has four useful bits.
  unsigned count = 0;
  for (unsigned id = 0; id <= UINT8_MAX; ++id) {
    for (uint8_t flags : {0, 3, 4, 7}) {
      Touch raw{0x19, 0, flags, uint8_t(id), 0x7f, 0x0c, 0x57, 0x08};
      raw.back() = 1;
      const auto result = decode(raw);
      ++count;
      CHECK(result.usable() == (id <= 15));
      if (!result.usable()) continue;
      CHECK(result.hasTouchpad && result.touchpad.count == 1);
      const auto &finger = result.touchpad.fingers[0];
      CHECK(finger.id == id && finger.x == 3199 && finger.y == 2135);
      CHECK(finger.tip == bool(flags & 1) && finger.inRange == bool(flags & 2));
      CHECK(finger.valid == bool(flags & 4));
    }
  }
  return count;
}

unsigned checkKeyboardCodes() {
  KeyboardReport held{};
  held.modifiers = 0x04;
  held.keys[0] = 0x1e;
  unsigned count = 0;
  for (unsigned code = 0; code <= UINT8_MAX; ++code) {
    const Keyboard raw{0x05, 0, 0, uint8_t(code)};
    const auto result = decode(raw, &held);
    ++count;
    CHECK(result.usable() == (code <= 0xa4));
    if (!result.usable()) continue;
    const bool error = code >= 1 && code <= 3;
    CHECK(result.hasKeyboard && result.errorRollOver == error);
    Keyboard out{};
    packCoverKeyboardReport(result.keyboard, out.data());
    const Keyboard previous{0x05, 0x04, 0, 0x1e};
    CHECK(out == (error ? previous : raw));
    KeyStateTracker state{};
    state.onKeyboard(result.keyboard);
    checkRelease(state, code != 0);
  }
  return count;
}

unsigned checkMouseAxes() {
  unsigned count = 0;
  for (uint32_t bits = 0; bits <= UINT16_MAX; ++bits) {
    const auto lo = uint8_t(bits);
    const auto hi = uint8_t(bits >> 8);
    const Mouse raw{0x02, lo, lo, hi, lo, hi, lo, hi};
    const auto result = decode(raw);
    ++count;
    const int expected = bits <= 0x7fff ? int(bits) : int(bits) - 65536;
    CHECK(result.usable() && result.hasMouse && result.mouse.buttons == (bits & 31));
    CHECK(result.mouse.dx == expected && result.mouse.dy == expected && result.mouse.wheel == expected);
  }
  return count;
}

void checkRepeatedBoundaries() {
  // Distinct axes catch a swapped field that a uniform sweep cannot detect.
  const Mouse axes{0x02, 0x1f, 0x00, 0x80, 0xff, 0x7f, 0xff, 0xff};
  const Keyboard sixth{0x05, 0xff, 0, 4, 5, 6, 7, 8, 0xa4};
  const Consumer pair{0x06, 0x70, 0, 0x6f, 0};
  Touch contacts{0x19, 3, 7, 0, 0, 0, 0, 0, 7, 15, 0x7f, 0x0c, 0x57, 0x08};
  contacts.back() = 2;
  for (uint8_t seq : {0xff, 0x00, 0x00}) {
    const auto mouse = decode(axes, nullptr, seq);
    CHECK(mouse.usable() && mouse.mouse.dx == -32768 && mouse.mouse.dy == 32767);
    CHECK(mouse.mouse.wheel == -1 && mouse.mouse.buttons == 31);
    const auto keys = decode(sixth, nullptr, seq);
    CHECK(keys.usable() && keys.keyboard.modifiers == 0xff && keys.keyboard.keys[5] == 0xa4);
    auto badKey = sixth;
    badKey.back() = 0xa5;
    CHECK(!decode(badKey, nullptr, seq).usable());
    const auto media = decode(pair, nullptr, seq);
    CHECK(media.usable() && media.consumer.usage == 0x70 && media.consumer.secondUsage == 0x6f);
    CHECK(decode(contacts, nullptr, seq).usable());
    auto badTouch = contacts;
    badTouch[3 + kContactBytes] = badTouch[3];
    CHECK(!decode(badTouch, nullptr, seq).usable());
    badTouch = contacts;
    badTouch[2] = 5; // Tip without In Range cannot represent O81 contact
    CHECK(!decode(badTouch, nullptr, seq).usable());
    for (unsigned offset : {4u, 6u}) {
      badTouch = contacts;
      ++badTouch[offset + kContactBytes];
      CHECK(!decode(badTouch, nullptr, seq).usable());
    }
  }
}
}  // namespace

int main() {
  const unsigned count = checkConsumerPairs() + checkContactIds() + checkKeyboardCodes() + checkMouseAxes();
  CHECK(count == 66960);
  checkRepeatedBoundaries();
  std::printf("keyboard_ranges_host: %u synthetic inputs and repeated boundaries passed\n", count);
  return 0;
}
