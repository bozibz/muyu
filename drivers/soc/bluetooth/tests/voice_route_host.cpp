// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "VoiceTestPeer.h"
#include <cstdio>
using namespace voice_test;

static void stockRoutes()
{
  struct Variant {
    uint8_t coding;
    unsigned latency, types;
    uint8_t effort;
  };
  const Variant stock[] = {
      {2, 65535, 0x0007, 0}, {2, 7, 0x03bf, 1},  {2, 10, 0x03bf, 1}, {2, 12, 0x03bf, 2},
      {5, 8, 0x03c8, 2},     {5, 13, 0x0388, 2}, {6, 8, 0x03c8, 2},  {6, 13, 0x0380, 2},
  };
  for (bool accept : {false, true})
    for (const auto &v : stock) {
      Peer p;
      p.start();
      const auto frequency = v.coding == 2 ? 8000 : v.coding == 5 ? 16000 : 32000;
      const auto cmd = enhanced(accept, v.coding, 4, 2 * frequency, 1, v.latency, v.types, v.effort);
      const auto expected =
          enhanced(accept, v.coding, 4, 2 * frequency, v.coding == 6 ? 1 : 0, v.latency, v.types, v.effort);
      assert(p.tx(cmd, false, 1) == expected);
      p.rx(status(accept), 1);
      auto event = complete(v.coding == 2 ? 2 : 3);
      const bool hvOnly = v.types == 7;
      if (hvOnly) {
        // A classic SCO fallback has no negotiated eSCO scheduling fields.
        for (unsigned i = 12; i <= 18; ++i)
          event[i] = 0;
      }
      p.rx(event, 1);
      auto *s = p.shim.voice.link(9);
      assert(s && s->format.passive == accept && !s->format.translated);
      assert(s->format.latencyMs == v.latency && s->format.packetTypes == v.types &&
             s->format.effort == v.effort);
      assert(s->rate == (v.coding == 6 ? 0 : 2 * frequency));
      assert(s->format.path == (v.coding == 2   ? Route::cvsdPcm
                                : v.coding == 5 ? Route::msbcPcm
                                                : Route::external));
      if (hvOnly) {
        assert(!s->rxAirBytes && !s->txAirBytes && !s->intervalUs && !s->linkType);
        const auto raw = sco(9, 48);
        assert(p.tx(raw) == raw && !s->count);
      } else {
        assert(s->rxAirBytes == 60 && s->txAirBytes == 60 && s->intervalUs == 7500);
      }
      assert(p.shim.voice.current.hostMtu == 240 && p.shim.voice.current.hostPackets == 4);
      p.rx(down(9));
      assert(p.shim.voice.previous.lastFormat.packetTypes == v.types);
    }
  for (bool accept : {false, true}) {
    const auto base = accept ? 10 : 6;
    auto m = enhanced(accept, 5, 4, 32000);
    for (size_t cut = 0; cut < m.size() - 4; ++cut)
      assert(BtScoFormat::inspect(m.data() + 4, cut, accept).path == Route::unknown);
    assert(BtScoFormat::inspect(nullptr, m.size() - 4, accept).path == Route::unknown);
    for (unsigned i = 0; i < 52; ++i) {
      Bytes bad = m;
      bad[base + i] ^= 0x80;
      assert(!BtScoFormat::inspect(bad.data() + 4, bad.size() - 4, accept).pcmBytesPerSecond());
    }
    auto offload = enhanced(accept, 6, 6, 8000, 1);
    offload[base + 44] = offload[base + 45] = 2;
    Peer p;
    p.start();
    assert(p.tx(offload) == offload);
    auto opaque = enhanced(accept, 0xff, 0xff, 8000, 2);
    opaque[base + 9] = 1;
    assert(p.tx(opaque) == opaque);
    auto swb = enhanced(accept, 6, 6, 8000);
    swb[base + 44] = swb[base + 45] = 2;
    assert(BtScoFormat::inspect(swb.data() + 4, swb.size() - 4, accept).path == Route::lc3);
    auto transparent = enhanced(accept, 3, 3, 8000);
    transparent[base + 40] = transparent[base + 42] = 16;
    transparent[base + 44] = transparent[base + 45] = 2; // Android retains its ignored PCM fields
    const auto t = BtScoFormat::inspect(transparent.data() + 4, transparent.size() - 4, accept);
    assert(!t.pcmBytesPerSecond() && t.path == Route::transparent);
  }
}

static void capabilities()
{
  const Bytes noWide{4, 14, 8, 1, 0x0b, 0x10, 0, 2, 2, 3, 0};
  const Bytes hasWide{4, 14, 12, 1, 0x0b, 0x10, 0, 2, 2, 5, 1, 0, 0, 0, 0};
  for (size_t split = 1; split < hasWide.size(); ++split) {
    Peer p;
    p.start();
    p.wide();
    p.rx(noWide, 1);
    auto &v = p.shim.voice;
    assert(v.codecsKnown && !v.hasMsbc);
    assert(p.tx(legacy(false, 0x60))[14] == 2);
    assert(p.tx(legacy(false, 0x63))[14] == 3);
    assert(p.tx(legacy(true, 0x60))[18] == 2);
    // Leave one byte uncommitted in every possible prefix.
    p.rx(Bytes(hasWide.begin(), hasWide.begin() + split), 1);
    const auto rest = Bytes(hasWide.begin() + split, hasWide.end());
    p.blocked(rest);
    assert(v.codecsKnown && !v.hasMsbc);
    p.rx(rest, 1);
    assert(v.hasMsbc);
    assert(p.tx(legacy(false, 0x63))[14] == 5);
    assert(p.tx(legacy(true, 0x63))[18] == 3);
    for (unsigned field : {6, 7, 10}) {
      Bytes bad = noWide;
      bad[field] = 255;
      p.rx(bad, 1);
      assert(v.codecsKnown && v.hasMsbc);
    }
    p.shim.resetSession();
    assert(v.codecsKnown && v.hasMsbc && v.scoPackets == 4);
    p.rx({4, 14, 4, 1, 3, 12, 0});
    assert(!v.codecsKnown && !v.hasMsbc && !v.scoPackets && !v.hostMtu);
  }
  const Bytes size = mtu(60, 257);
  for (size_t i = 1; i < size.size(); ++i) {
    Peer p;
    p.start();
    p.rx(Bytes(size.begin(), size.begin() + i));
    assert(p.shim.scoMtu == 240 && p.shim.voice.scoPackets == 4);
    p.rx(Bytes(size.begin() + i, size.end()));
    assert(p.shim.scoMtu == 60 && p.shim.voice.scoPackets == 257);
  }
}

static void airAndHost()
{
  for (bool accept : {false, true})
    for (bool wide : {false, true}) {
      Peer p;
      p.start();
      if (wide) p.wide();
      auto &s = p.open(legacy(accept), wide ? 2 : 3); // contradicts the negotiated path
      assert(s.format.translated && s.format.passive == accept && !s.rate);
      assert(p.shim.voice.current.inconsistent == 1);
      for (unsigned n : {30, 60, 120, 240}) {
        const auto frame = sco(9, n);
        assert(p.tx(frame) == frame);
        p.rx(frame);
      }
      assert(!s.count && !p.shim.voice.queued());
      p.rx(down(9));
      const auto &d = p.shim.voice.previous;
      assert(d.txBytes == 450 && d.rxBytes == 450 && d.received == 4 && d.sent == 4);
    }
  // In particular, a valid HCI input word is insufficient if the
  // output direction is opaque or an inconsistent rate.
  for (unsigned index : {26u, 28u, 35u, 42u, 45u, 47u}) {
    Peer p;
    p.start();
    auto cmd = enhanced(false, 5, 4, 32000);
    ++cmd[6 + index];
    auto &s = p.open(cmd, 3);
    assert(!s.rate && s.format.path == Route::other);
  }
}

static void committedRx()
{
  Peer p;
  p.start();
  p.open(legacy(false), 2);
  auto &s = p.shim.voice.current;
  for (unsigned state = 0; state <= 3; ++state) {
    auto f = sco(9, state == 2 ? 0 : 120, state);
    for (size_t i = 4; i < f.size(); ++i)
      f[i] = uint8_t(i * 13);
    for (size_t n = 0; n < f.size(); ++n) {
      p.blocked({f[n]});
      assert(s.received == state);
      p.rx({f[n]}, 1);
    }
    assert(s.received == state + 1);
    p.now += 7500;
  }
  assert(s.rxBytes == 360 && s.cleanRxBytes == 120 && s.possiblyInvalid == 1 && s.missing == 1 &&
         s.partial == 1 && s.empty == 1);
  assert(s.maxRxGapUs == 7500 && !s.oddPcm);
  p.rx(sco(9, 71), 2);
  p.rx(sco(9, 60, 4)); // reserved status bits
  p.rx(sco(7, 60));    // no such SCO link
  assert(s.received == 5 && s.rxBytes == 431 && s.invalidHeader == 1 && s.oddPcm == 1);
  const auto packet = sco(9, 60);
  Bytes both = packet;
  both.insert(both.end(), packet.begin(), packet.end());
  p.rx(both, 7);
  assert(s.received == 7);
  p.rx(Bytes(packet.begin(), packet.end() - 1), 1);
  p.shim.resetSession();
  const auto &closed = p.shim.voice.previous;
  assert(closed.received == 7 && closed.rxBytes == 551);
  assert(p.feed({packet.back()}).empty() && !s.received);
  p.start();
  p.open(legacy(false), 2);
  p.rx(sco(9, 240), 1);
  assert(s.received == 1 && s.rxBytes == 240 && s.cleanRxBytes == 240 && !s.missing && !s.oddPcm);
}

int main()
{
  stockRoutes();
  capabilities();
  airAndHost();
  committedRx();
  std::puts("SCO: 8 Android templates x Setup/Accept, duplex validation, capabilities, header-only RX PASS");
}
