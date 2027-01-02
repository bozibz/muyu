// SPDX-License-Identifier: BSD-2-Clause-Patent
// Boundary tests for transparent voice frames. The synthetic LC3 and mSBC
// byte strings used here exercise framing, not a software codec.
#include "HfpH2.h"
#include "VoiceTestPeer.h"
#include <array>
#include <cstdio>

namespace {
using namespace voice_test;
using Codec = HfpH2::Codec;

void fragments(Codec id)
{
  HfpH2 tx(id);
  assert(tx.pcmBytes() == (id == Codec::msbc ? 240 : 480));
  std::array<uint8_t, 60> out{};
  Bytes source(tx.audioBytes(), 0), stream, expected;
  assert(!tx.pack(nullptr, source.size(), out.data(), 60));
  assert(!tx.pack(source.data(), source.size() - 1, out.data(), 60));
  assert(!tx.pack(source.data(), source.size(), out.data(), 59));
  if (id == Codec::msbc) assert(!tx.pack(source.data(), source.size(), out.data(), 60));
  for (unsigned i = 0; i < 16; ++i) {
    source[0] = id == Codec::msbc ? 0xad : 0x12;
    for (size_t j = 1; j < source.size(); ++j)
      source[j] = uint8_t(i + 7 * j);
    source[10] = 1;
    source[11] = 8;
    source[12] = 0xad; // apparent sync inside the body
    assert(tx.pack(source.data(), source.size(), out.data(), 60));
    assert(out[0] == 1 && out[1] == HfpH2::kSequence[i % 4]);
    if (id == Codec::msbc) {
      assert(!out.back());
      out.back() = uint8_t(i); // padding has no inbound semantic value
    } else
      assert(out.back() == source.back());
    stream.insert(stream.end(), out.begin(), out.end());
    expected.insert(expected.end(), source.begin(), source.end());
  }
  for (unsigned width = 1; width <= 255; ++width) {
    HfpH2 rx(id);
    Bytes restored;
    auto push = [&](const uint8_t *data, size_t n) {
      restored.insert(restored.end(), data, data + n);
      return true;
    };
    for (size_t at = 0; at < stream.size(); at += width) {
      const size_t n = std::min<size_t>(width, stream.size() - at);
      assert(rx.feed(stream.data() + at, n, push));
      assert(rx.atBoundary() == ((at + n) % 60 == 0));
    }
    assert(restored == expected && rx.atBoundary() && rx.frames == 16);
    assert(!rx.discontinuities && !rx.rejected && !rx.interruptions);
  }
  for (unsigned cut = 1; cut < 60; ++cut) {
    HfpH2 rx(id);
    Bytes restored;
    auto push = [&](const uint8_t *data, size_t n) {
      restored.insert(restored.end(), data, data + n);
      return true;
    };
    assert(rx.feed(stream.data(), cut, push) && !rx.atBoundary() && restored.empty());
    rx.gap();
    assert(rx.atBoundary() && rx.interruptions == 1);
    assert(rx.feed(stream.data() + 60, 60, push) && rx.frames == 1 && !rx.discontinuities);
    assert(std::equal(restored.begin(), restored.end(), expected.begin() + source.size()));
  }
  HfpH2 rx(id);
  auto discard = [](const uint8_t *, size_t) { return true; };
  assert(!rx.feed(nullptr, 1, discard) && rx.feed(nullptr, 0, discard));
  assert(rx.feed(stream.data(), 60, discard));
  assert(rx.feed(stream.data() + 120, 60, discard) && rx.discontinuities == 1);
  assert(rx.feed(stream.data() + 120, 60, discard) && rx.discontinuities == 2);
  const uint8_t corrupt[]{0, 1, 0x44, 1, 0};
  assert(rx.feed(corrupt, sizeof(corrupt), discard) && rx.rejected == 3 && rx.atBoundary());
  if (id == Codec::msbc) {
    const uint8_t badSync[]{1, 0x38, 0x00};
    assert(rx.feed(badSync, sizeof(badSync), discard) && rx.rejected == 4 && rx.atBoundary());
  }
  assert(!rx.feed(stream.data(), 60, [](const uint8_t *, size_t) { return false; }));
  assert(rx.atBoundary() && rx.frames == 3);
}

void savedWidths()
{
  // Header counts only from the saved boot diagnostics. Packet ordering,
  // timing, marker bytes and payloads here are entirely synthetic.
  const unsigned tx[]{94, 98, 116, 120, 120, 120, 120, 120, 120, 120};
  Peer p;
  p.start();
  auto &s = p.open(legacy(false, 0x63), 3);
  assert(s.format.path == Route::transparent && !s.rate && s.format.latencyMs == 12);
  assert(s.format.packetTypes == 0x380 && s.format.translated);
  for (auto n : tx) {
    auto b = sco(9, n);
    for (unsigned i = 0; i < n; ++i)
      b[4 + i] = uint8_t(19 * i + n);
    assert(p.tx(b, false, 3) == b);
    p.rx(sco(9, 60), 2);
    p.rx({4, 0x13, 5, 1, 9, 0, 1, 0});
    p.now += 7500;
  }
  p.rx(down(9));
  const auto &last = p.shim.voice.previous;
  assert(last.txBytes == 1148 && last.rxBytes == 600 && last.sent == 10 && last.received == 10);
  assert(!last.oddPcm && !last.inconsistent && !last.dropped && last.completed == last.sent);
}

void pcmDuplex()
{
  // At these rates one host interval is 120 bytes for CVSD or 240 for mSBC.
  // Vary both directions independently, including a split across UART polls.
  for (bool wide : {false, true})
    for (bool accept : {false, true}) {
      Peer p;
      p.start();
      if (wide) p.wide();
      auto &s = p.open(legacy(accept), wide ? 3 : 2);
      const unsigned bytes = wide ? 240 : 120;
      assert(s.rate == (wide ? 32000 : 16000));
      assert(s.intervalUs == 7500 && s.rxAirBytes == 60 && s.txAirBytes == 60);
      constexpr unsigned ticks = 8000;
      for (unsigned i = 0; i < ticks; ++i) {
        auto outgoing = sco(9, bytes);
        auto incoming = sco(9, bytes);
        for (unsigned j = 0; j < bytes; ++j) {
          outgoing[4 + j] = uint8_t(i + 3 * j);
          incoming[4 + j] = uint8_t(255 - i - 3 * j);
        }
        assert(p.tx(outgoing, false, 1 + i % 105) == outgoing);
        const size_t cut = 1 + i % (bytes + 3);
        p.rx(Bytes(incoming.begin(), incoming.begin() + cut), 1 + i % 20);
        p.rx(Bytes(incoming.begin() + cut, incoming.end()), 1 + i % 20);
        p.rx({4, 0x13, 5, 1, 9, 0, 1, 0});
        assert(!p.shim.voice.queued());
        p.now += 7500;
      }
      p.rx(down(9));
      const auto &v = p.shim.voice.previous;
      assert(v.sent == ticks && v.received == ticks && v.completed == ticks);
      assert(v.txBytes == bytes * ticks && v.rxBytes == bytes * ticks);
      assert(!v.dropped && !v.oddPcm && !v.failedSends && !v.firstError);
      assert(v.maxGapUs == 7500 && v.maxRxGapUs == 7500 && !v.maxWaitUs);
    }
}
} // namespace

int main()
{
  fragments(Codec::msbc);
  fragments(Codec::lc3);
  savedWidths();
  pcmDuplex();
  std::puts("SCO media: 2 H2 layouts x 255 fragment widths; saved lengths; 4 x 60 s PCM duplex PASS");
}
