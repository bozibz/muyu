// SPDX-License-Identifier: BSD-2-Clause-Patent
// Check SCO codec capability and transport admission across H4 assembly,
// selection, the last pre-UART check after peer wake, and handle reuse.
#include "VoiceTestPeer.h"
#include <cstdio>

namespace {
using namespace voice_test;

const Bytes oneCredit{4, 0x13, 5, 1, 9, 0, 1, 0};

void start(Peer &p, bool paced)
{
  p.start();
  if (paced)
    p.open(enhanced(false, 2, 4, 16000), 2);
  else
    p.rx(complete(2)); // no negotiated PCM format, direct forwarding
  const auto *s = p.shim.voice.link(9);
  assert(s && bool(s->rate) == paced && p.shim.scoMtu == 240);
}

int next(Peer &p, const Bytes &data = {})
{
  size_t pos = 0;
  const int action = p.shim.nextPacket(
      [&](uint8_t *to, uint32_t want) {
        const auto n = std::min<size_t>(want, data.size() - pos);
        if (n) std::memcpy(to, data.data() + pos, n);
        pos += n;
        return uint32_t(n);
      },
      p.now);
  assert(pos == data.size());
  return action;
}

void selectPacket(Peer &p, bool paced, uint8_t bytes)
{
  const auto raw = sco(9, bytes);
  int action = next(p, raw);
  if (paced) {
    assert(action == 2);
    action = next(p);
  }
  assert(action == 1 && p.shim.voiceTx());
  assert(p.shim.outgoingBytes() == raw.size());
  assert(std::equal(raw.begin(), raw.end(), p.shim.outgoing()));
}

// A refusal may consume the packet immediately or transfer its credit
// to the link. Repeated worker passes must never select it for the UART.
void expectOneReturn(Peer &p)
{
  for (unsigned pass = 0; pass < 5; ++pass)
    assert(next(p) != 1);
  assert(p.drain() == oneCredit);
  assert(!next(p) && p.drain().empty() && !p.shim.wirePending());
  const auto &s = p.shim.voice.current;
  assert(!s.sent && !s.txBytes && !s.completed && s.returned == 1 && s.dropped == 1);
  assert(s.firstError == (BtVoice::BadLength << 8));
  assert(p.shim.scoCreditsReturned == 1 && p.shim.scoTxDropped == 1);
}

void splitBufferSize()
{
  const auto size = mtu(60, 2);
  for (bool paced : {false, true}) {
    for (size_t cut = 1; cut < size.size(); ++cut) {
      Peer p;
      start(p, paced);
      p.rx(Bytes(size.begin(), size.begin() + cut), 1);
      const Bytes tail(size.begin() + cut, size.end());
      p.blocked(tail);
      assert(p.shim.scoMtu == 240 && p.shim.voice.scoPackets == 4);
      assert(next(p, sco(9, 120)) != 1);
      assert(p.shim.wirePending() && p.drain().empty());
      p.rx(tail, 1);
      assert(p.shim.scoMtu == 60 && p.shim.voice.scoPackets == 2);
      expectOneReturn(p);
    }
  }
}

void queuedBeforeShrink()
{
  Peer p;
  start(p, true);
  assert(next(p, sco(9, 120)) == 2);
  p.rx(mtu(60));
  expectOneReturn(p);

  // An oversize drop must not consume a new interval.
  assert(p.tx(sco(9, 60)) == sco(9, 60));
  p.rx(oneCredit);
  assert(p.shim.voice.current.sent == 1 && p.shim.voice.current.completed == 1);
  assert(p.shim.scoCreditsReturned == 1 && p.drain().empty());
}

void splitGrowth()
{
  const auto size = mtu(120);
  // Six bytes identify the 0x1005 opcode even if the MTU octet is still
  // unavailable. Wait for the final response byte before deciding.
  for (bool paced : {false, true}) {
    for (bool reject : {false, true}) {
      for (size_t cut = 6; cut < size.size(); ++cut) {
        Peer p;
        start(p, paced);
        p.rx(mtu(60));
        auto reply = size;
        if (reject) reply[6] = 0x0c;
        p.rx(Bytes(reply.begin(), reply.begin() + cut), 1);
        const auto raw = sco(9, 120);
        assert(next(p, raw) != 1);
        assert(p.shim.wirePending() && p.drain().empty() && !p.shim.scoTxDropped);
        p.rx(Bytes(reply.begin() + cut, reply.end()), 1);
        if (reject) {
          assert(p.shim.scoMtu == 60);
          expectOneReturn(p);
        } else {
          assert(p.shim.scoMtu == 120 && next(p) == 1 && p.shim.recheckVoice(p.now));
          assert(p.shim.outgoingBytes() == raw.size());
          assert(std::equal(raw.begin(), raw.end(), p.shim.outgoing()));
          p.shim.consumeForwarded(p.now);
          assert(!p.shim.scoCreditsReturned && !p.shim.scoTxDropped);
          assert(!next(p) && p.drain().empty());
        }
      }
    }
  }
}

void selectedBeforeShrink()
{
  for (bool paced : {false, true}) {
    for (bool full : {false, true}) {
      Peer p;
      start(p, paced);
      selectPacket(p, paced, 61);
      p.rx(mtu(60));
      const Bytes filler(ErhaiBtHciShim::kRxBufBytes, 0);
      if (full) assert(p.shim.enqueueRx(filler.data(), filler.size()));
      assert(!p.shim.recheckVoice(p.now));
      if (full) {
        for (unsigned i = 0; i < 3; ++i)
          assert(next(p) != 1);
        assert(!p.shim.scoCreditsReturned && p.drain() == filler);
      }
      expectOneReturn(p);
    }
  }
}

void disconnectWithBackpressure()
{
  for (bool paced : {false, true}) {
    Peer p;
    start(p, paced);
    selectPacket(p, paced, 120);
    p.rx(mtu(60));
    const Bytes filler(ErhaiBtHciShim::kRxBufBytes, 0);
    assert(p.shim.enqueueRx(filler.data(), filler.size()));
    assert(!p.shim.recheckVoice(p.now));
    assert(!p.shim.scoCreditsReturned && p.drain() == filler);
    // Retire handle 9 before another TX pass can flush any deferred credit.
    p.rx(down(9), 1);
    assert(!p.shim.voice.link(9));
    p.rx(complete(2), 1);
    assert(p.shim.voice.link(9));
    for (unsigned pass = 0; pass < 5; ++pass)
      assert(next(p) != 1);
    assert(!p.shim.wirePending() && p.drain().empty() && !p.shim.scoCreditsReturned);
    const auto valid = sco(9, 60);
    assert(p.tx(valid) == valid);
    assert(p.shim.voice.current.sent == 1 && !p.shim.voice.current.returned);
  }
}

void boundaryAndGrowth()
{
  for (bool paced : {false, true}) {
    Peer p;
    start(p, paced);
    p.rx(mtu(60));
    selectPacket(p, paced, 60);
    p.rx(mtu(120));
    assert(p.shim.recheckVoice(p.now) && p.shim.outgoing()[3] == 60);
    p.shim.consumeForwarded(p.now);
    p.rx(oneCredit);
    p.now += 7500;
    selectPacket(p, paced, 120);
    Bytes failed = mtu(59);
    failed[6] = 0x0c;
    p.rx(failed);
    assert(p.shim.scoMtu == 120 && p.shim.recheckVoice(p.now));
    p.shim.consumeForwarded(p.now);
    // A later size change cannot refund a packet already owned by the wire.
    p.rx(mtu(60));
    assert(!next(p) && p.drain().empty() && !p.shim.scoCreditsReturned);
    assert(p.shim.voice.link(9)->outstanding == 1);
    p.rx(oneCredit);
    const auto &s = p.shim.voice.current;
    assert(s.txBytes == 180 && s.sent == 2 && s.completed == 2 && !s.dropped && !s.returned);
  }
}

// Command Complete, Read Local Supported Codecs v2. Vendor bytes deliberately
// include 05 02 to catch parsers looking outside the standard codec list.
Bytes codecsV2(uint8_t transport)
{
  return {4, 14, 15, 1, 0x0d, 0x10, 0, 2, 2, 2, 5, transport, 1, 5, 2, 0, 0, 2};
}

void codecTransports()
{
  for (uint8_t mask : {0, 1, 2, 3, 4, 8, 10}) {
    Peer p;
    p.start();
    p.wide();
    p.rx(codecsV2(mask), 1);
    const bool scoSupported = mask & 2;
    const auto &v = p.shim.voice;
    assert(v.codecsKnown && v.hasMsbc == scoSupported);
    assert(p.tx(legacy(false, 0x60))[14] == (scoSupported ? 5 : 2));
    assert(p.tx(legacy(false, 0x63))[14] == (scoSupported ? 5 : 3));
    assert(p.tx(legacy(true, 0x60))[18] == (scoSupported ? 5 : 2));
    assert(p.tx(legacy(true, 0x63))[18] == 3);
  }
  for (const auto &report :
       {Bytes{4, 14, 6, 1, 0x0d, 0x10, 0, 0, 0}, Bytes{4, 14, 8, 1, 0x0d, 0x10, 0, 1, 2, 2, 0}}) {
    Peer p;
    p.start();
    p.wide();
    p.rx(report);
    assert(p.shim.voice.codecsKnown && !p.shim.voice.hasMsbc);
    assert(p.tx(legacy(false))[14] == 2);
  }
}

void codecPrecedence()
{
  const Bytes v1Yes{4, 14, 7, 1, 0x0b, 0x10, 0, 1, 5, 0};
  const Bytes v1No{4, 14, 7, 1, 0x0b, 0x10, 0, 1, 2, 0};
  Peer p;
  p.start();
  const auto &v = p.shim.voice;
  auto bad = codecsV2(2);
  bad[12] = 2; // incomplete vendor list must not supersede v1
  p.rx(bad);
  assert(!v.codecsKnown);
  p.rx(v1Yes);
  assert(v.codecsKnown && v.hasMsbc);
  p.rx(codecsV2(1));
  p.rx(v1Yes);
  assert(!v.hasMsbc);
  p.rx(codecsV2(2));
  p.rx(v1No);
  assert(v.hasMsbc);
  p.shim.resetSession();
  p.rx(v1No);
  assert(v.hasMsbc);
  p.rx({4, 14, 4, 1, 3, 12, 0});
  p.rx(v1No);
  assert(v.codecsKnown && !v.hasMsbc);
}

void splitCodecs()
{
  const auto yes = codecsV2(2);
  const auto no = codecsV2(1);
  for (size_t cut = 1; cut < yes.size(); ++cut) {
    Peer p;
    p.start();
    p.wide();
    p.rx(yes);
    const auto &v = p.shim.voice;
    assert(v.codecsKnown && v.hasMsbc);
    p.rx(Bytes(no.begin(), no.begin() + cut), 1);
    const Bytes tail(no.begin() + cut, no.end());
    p.blocked(tail);
    assert(v.hasMsbc && p.shim.voiceRxPending());
    // A queued legacy command must be rebuilt against the committed list.
    assert(next(p, legacy(false)) == 0);
    p.rx(tail, 1);
    assert(v.codecsKnown && !v.hasMsbc && next(p) == 1);
    assert(p.shim.recheckVoice(p.now) && p.shim.outgoing()[14] == 2);
    p.shim.consumeForwarded(p.now);
    for (size_t at : {6u, 7u, 12u}) {
      auto invalid = yes;
      invalid[at] = 255;
      p.rx(invalid, 1);
      assert(!v.hasMsbc);
    }
    auto truncated = yes;
    truncated.pop_back();
    --truncated[2];
    p.rx(truncated);
    assert(!v.hasMsbc);
    p.rx(yes, 1);
    assert(v.hasMsbc);
    p.shim.resetSession();
    assert(v.codecsKnown && v.hasMsbc);
    p.rx({4, 14, 4, 1, 3, 12, 0});
    assert(!v.codecsKnown && !v.hasMsbc);
  }

  // 9 + 122 * 2 + 1 * 5 = 258, crossing the 256-byte trial buffer.
  Peer p;
  p.start();
  Bytes largest{4, 14, 255, 1, 0x0d, 0x10, 0, 122};
  for (unsigned i = 0; i < 121; ++i)
    largest.insert(largest.end(), {2, 2});
  largest.insert(largest.end(), {5, 2, 1, 0, 0, 0, 0, 1});
  assert(largest.size() == 258);
  p.rx(largest);
  assert(p.shim.voice.codecsKnown && p.shim.voice.hasMsbc);
}

void unknownDoesNotOwnCall()
{
  Peer p;
  p.start();
  const Bytes unknownCredit{4, 0x13, 5, 1, 77, 0, 1, 0};
  const auto unknown = sco(77, 60);
  assert(p.tx(unknown) == unknown);
  assert(p.tx(sco(77, 0), true) == unknownCredit);
  p.open(legacy(false), 2);
  const auto &v = p.shim.voice;
  assert(v.current.opened == 1 && !v.current.firstError && !v.current.dropped && !v.current.returned);
  assert(p.tx(sco(77, 241), true) == unknownCredit);
  assert(!v.current.firstError && !v.current.dropped && !v.current.returned);
  p.rx(down(9));
  const auto saved = v.previous.serial;
  assert(saved && !v.previous.firstError && !v.previous.dropped && !v.previous.returned);
  assert(p.tx(sco(77, 0), true) == unknownCredit);
  assert(v.previous.serial == saved && !v.previous.firstError);
  assert(p.shim.scoCreditsReturned == 3);
}

void retiredIsNotUnknown()
{
  for (bool paced : {false, true}) {
    for (bool acl : {false, true}) {
      Peer p;
      start(p, paced);
      p.rx(down(acl ? 2 : 9), 1);
      assert(!p.shim.voice.link(9));
      if (acl) p.rx(classic(), 1);
      for (unsigned size : {0u, 60u, 241u}) {
        assert(next(p, sco(9, size)) != 1);
        assert(!next(p) && p.drain().empty() && !p.shim.scoCreditsReturned);
      }
      assert(!p.shim.voice.previous.firstError && !p.shim.voice.previous.returned);
      p.rx(complete(2), 1);
      assert(p.shim.voice.link(9));
      const auto live = sco(9, 60);
      assert(p.tx(live) == live);
      p.rx(oneCredit);
      assert(p.shim.voice.current.sent == 1 && p.shim.voice.current.completed == 1);
      assert(p.tx(sco(9, 0), true) == oneCredit);
      assert(p.shim.scoCreditsReturned == 1);
    }
  }
}

void reservedTx()
{
  for (bool paced : {false, true}) {
    Peer p;
    start(p, paced);
    for (uint8_t hi : {0x0f, 0x4f, 0xff}) {
      auto forbidden = sco(9, 60);
      forbidden[2] = hi; // handle 0xf09 is outside the permitted range
      assert(next(p, forbidden) != 1);
      assert(!next(p) && p.drain().empty() && !p.shim.scoCreditsReturned);
    }
    auto highestLegal = sco(255, 60);
    highestLegal[2] = 0x0e;
    assert(p.tx(highestLegal) == highestLegal);
    for (uint8_t flags : {4, 8, 12}) {
      assert(p.tx(sco(9, 60, flags), true) == oneCredit);
      assert(!next(p) && p.drain().empty());
      assert(!p.shim.voice.link(9)->outstanding && !p.shim.voice.current.sent);
    }
    const auto live = sco(9, 60);
    assert(p.tx(live) == live && p.shim.voice.current.sent == 1);
  }
}

Bytes classicSco(uint8_t peer = 1, uint8_t handle = 9)
{
  auto event = classic(peer, handle);
  event[12] = 0; // Link_Type = SCO, distinct from a BR/EDR ACL
  return event;
}

void addScoFallback()
{
  const Bytes request{1, 7, 4, 4, 2, 0, 0xe0, 0};
  const Bytes accepted{4, 15, 4, 0, 1, 7, 4};
  const auto up = classicSco();
  for (size_t cut = 1; cut < up.size(); ++cut) {
    Peer p;
    start(p, true);
    auto &v = p.shim.voice;
    const auto first = v.link(9)->opened;
    // An old-style completion must not replace a live, paced eSCO link.
    p.rx(up, 1);
    assert(v.link(9)->opened == first && v.link(9)->rate == 16000);
    p.rx(down(9), 1);
    assert(v.retired(9));
    assert(p.tx(request) == request);
    p.rx(accepted, 1);
    p.rx(Bytes(up.begin(), up.begin() + cut), 1);
    const Bytes tail(up.begin() + cut, up.end());
    p.blocked(tail);
    assert(!v.link(9) && v.retired(9));
    p.rx(tail, 1);
    auto *s = v.link(9);
    assert(s && !v.retired(9) && s->opened > first);
    assert(s->linkType == 0 && s->airMode == 0xff && s->format.path == Route::unknown);
    assert(!s->rate && !s->intervalUs && !s->txAirBytes && !s->rxAirBytes);
    const auto generation = s->opened;
    const auto media = sco(9, 60);
    assert(p.tx(media) == media && s->outstanding == 1 && !s->count);
    p.rx(up, 1);
    assert(s->opened == generation && s->outstanding == 1 && v.current.opened == 1);
    p.rx(oneCredit);
    p.rx(media);
    assert(v.current.completed == 1 && v.current.received == 1);
    p.rx(down(2));
    assert(v.retired(9) && !v.link(9));
    assert(next(p, media) != 1 && !next(p) && p.drain().empty());
  }
}

void classicOwnership()
{
  Peer p;
  auto &v = p.shim.voice;
  p.rx(classicSco());
  assert(!v.link(9)); // no owning ACL
  p.start();
  const auto owner = v.byHandle(2)->generation;
  const auto cmd = enhanced(false, 2, 4, 16000);
  assert(p.tx(cmd) == cmd);
  p.rx(status(false), 1);
  auto *a = v.byHandle(2);
  assert(a && a->accepted == 1);

  auto failed = classicSco();
  failed[3] = 0x0c;
  auto shortEvent = classicSco();
  shortEvent.pop_back();
  --shortEvent[2];
  auto invalid = classicSco();
  invalid[5] = 0x0f;
  auto missing = classicSco();
  std::fill(missing.begin() + 6, missing.begin() + 12, 0);
  for (const auto &event : {failed, shortEvent, invalid, missing, classicSco(3), classicSco(1, 2)}) {
    p.rx(event, 1);
    assert(!v.link(9) && !v.link(2) && v.byHandle(2) == a);
    assert(a->generation == owner && a->accepted == 1 && !v.current.opened);
  }
  p.rx(classicSco());
  assert(v.link(9) && v.link(9)->generation == owner && !v.link(9)->rate);
  assert(a->accepted == 1);
  p.rx(complete(2, 1, 10));
  assert(!a->pending() && v.link(10) && v.link(10)->rate == 16000);
  assert(v.link(9)->airMode == 0xff && v.link(9)->format.path == Route::unknown);
  p.rx(down(2));
  assert(!v.link(9) && !v.link(10));
}
} // namespace

int main()
{
  splitBufferSize();
  splitGrowth();
  queuedBeforeShrink();
  selectedBeforeShrink();
  disconnectWithBackpressure();
  boundaryAndGrowth();
  codecTransports();
  codecPrecedence();
  splitCodecs();
  unknownDoesNotOwnCall();
  retiredIsNotUnknown();
  reservedTx();
  addScoFallback();
  classicOwnership();
  std::puts("voice admission: MTU, codecs v2, TX, credits, reconnect and legacy SCO PASS");
}
