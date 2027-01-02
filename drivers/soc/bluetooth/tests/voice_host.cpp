// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic H4 on the same TX selection and two-pass RX path as the UART worker.
#include "ErhaiBtHciShim.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
using sm8750bt::BtVoice;
using sm8750bt::ErhaiBtHciShim;
using Bytes = std::vector<uint8_t>;

Bytes caps(uint8_t bits = 0x18)
{
  Bytes event(71);
  const uint8_t prefix[] = {4, 0x0e, 68, 1, 2, 0x10, 0};
  std::memcpy(event.data(), prefix, sizeof(prefix));
  event[36] = bits;
  return event;
}
Bytes acl(uint8_t h, uint8_t id) { return {4,3,11,0,h,0,id,2,3,4,5,6,1,0}; }
Bytes disconnect(uint8_t h, uint8_t error = 0) { return {4,5,4,error,h,0,0x13}; }
Bytes wide(uint8_t h, uint8_t on = 1) { return {1,0xd0,0xfd,5,7,4,on,h,0}; }
Bytes accept(uint8_t id, uint8_t setting = 0x60)
{
  return {1,0x29,4,21,id,2,3,4,5,6,0x40,31,0,0,0x40,31,0,0,10,0,setting,0,1,0xcf,3};
}
Bytes setup(uint8_t h)
{
  return {1,0x28,4,17,h,0,0x40,31,0,0,0x40,31,0,0,10,0,0x60,0,1,0xcf,3};
}
Bytes sync(uint8_t id, uint8_t sco, uint8_t status = 0, uint8_t air = 2)
{
  return {4,0x2c,17,status,sco,0,id,2,3,4,5,6,2,12,2,60,0,60,0,air};
}
Bytes voice(uint8_t handle, uint8_t marker)
{
  Bytes packet(124, marker);
  packet[0] = 3;
  packet[1] = handle;
  packet[2] = 0;
  packet[3] = 120;
  return packet;
}

struct Peer {
  ErhaiBtHciShim h{};
  Bytes fifo{};
  size_t offset = 0;
  uint64_t now = 1000;

  Bytes feed(const Bytes &bytes, unsigned limit = 256)
  {
    Bytes delivered;
    size_t pos = 0;
    while (pos < bytes.size() || h.rxFramer.evFlush) {
      const size_t before = delivered.size();
      const size_t take = h.forwardRealRx(bytes.data() + pos, bytes.size() - pos,
          [&](const uint8_t *p, size_t n) {
            if (n > limit) n = limit;
            delivered.insert(delivered.end(), p, p + n);
            return n;
          });
      assert(take || delivered.size() > before);
      pos += take;
    }
    return delivered;
  }
  Bytes local()
  {
    Bytes out;
    h.drainRx([&](const uint8_t *p, size_t n) { out.insert(out.end(), p, p + n); return n; });
    return out;
  }
  void append(const Bytes &in) { fifo.insert(fifo.end(), in.begin(), in.end()); }
  int next(bool blocked = false)
  {
    return h.nextPacket([this](uint8_t *p, uint32_t n) {
      if (n > fifo.size() - offset) n = uint32_t(fifo.size() - offset);
      if (n) std::memcpy(p, fifo.data() + offset, n);
      offset += n;
      return n;
    }, now, blocked);
  }
  Bytes send(const Bytes &in = {})
  {
    append(in);
    assert(next() == 1);
    Bytes out(h.outgoing(), h.outgoing() + h.outgoingBytes());
    h.consumeForwarded(now);
    return out;
  }
  void intercept(const Bytes &in)
  {
    append(in);
    assert(next() == 2);
  }
  void enable(uint8_t handle)
  {
    intercept(wide(handle));
    assert(local()[6] == 0);
  }
  void open(uint8_t id = 1, uint8_t handle = 2, uint8_t sco = 9)
  {
    feed(caps());
    feed(acl(handle, id), 1);
    auto wire = send(accept(id));
    assert(wire[1] == 0x3e && wire[18] == 2);
    assert(feed({4,15,4,0,1,0x3e,4}, 1)[5] == 0x29);
    feed(sync(id, sco), 1);
    assert(h.voice.link(sco)->rate == 16000);
  }
};

void identities()
{
  Peer p;
  p.feed(acl(2, 10));
  p.enable(2);
  // No supported-command evidence: do not issue an enhanced command.
  assert(p.send(setup(2)) == setup(2) && p.send(accept(10)) == accept(10));
  p.feed(caps(8), 1);
  assert(p.send(setup(2))[14] == 5);
  assert(p.send(accept(10)) == accept(10));
  p.feed(caps());
  p.feed(acl(4, 20));
  assert(p.send(accept(10))[18] == 5);
  assert(p.send(accept(20))[18] == 2 && p.send(accept(21))[18] == 2);
  assert(p.send(setup(4))[14] == 2 && p.send(accept(10, 0x63))[18] == 3);
  p.enable(4);
  assert(p.send(accept(10))[18] == 5 && p.send(accept(20))[18] == 5);
  p.intercept(wide(2, 0));
  p.local();
  assert(p.send(accept(10))[18] == 2 && p.send(accept(20))[18] == 5);
  p.feed(disconnect(4, 0x0c)); // failed disconnect leaves live peer
  assert(p.h.voice.byHandle(4)->wide);
  auto failed = acl(4, 30);
  failed[3] = 1;
  p.feed(failed);
  assert(p.h.voice.byHandle(4)->wide);
  const auto old = p.h.voice.byHandle(4)->generation;
  p.feed(disconnect(4));
  p.enable(4); // a stale intent before Connection Complete cannot rebind
  p.feed(acl(4, 30));
  assert(p.h.voice.byHandle(4)->generation != old && !p.h.voice.byHandle(4)->wide);
  p.enable(4);
  p.feed(acl(6, 30)); // address reused before disconnect
  assert(!p.h.voice.byHandle(4) && !p.h.voice.byHandle(6)->wide);
  p.enable(6);
  p.feed(acl(6, 40));
  assert(!p.h.voice.byHandle(6)->wide);
  p.enable(6);
  p.feed({4,0x3e,4,1,0,6,0}); // malformed LE event cannot revoke a live ACL
  assert(p.h.voice.byHandle(6)->wide);
  Bytes le{4,0x3e,19,1,0,6,0};
  le.resize(22);
  p.feed(le, 1);
  assert(!p.h.voice.byHandle(6));

  p.h.resetController();
  p.feed(caps());
  p.h.voice.generation = UINT64_MAX;
  p.feed(acl(2, 10));
  assert(p.h.voice.byHandle(2)->generation);
  p.enable(2);
  p.h.hwMsbcOverHci = false;
  assert(p.send(accept(10))[18] == 2);
  p.h.hwMsbcOverHci = true;
  auto weird = accept(10);
  weird[10] = 1;
  assert(p.send(weird)[18] == 2);
  p.intercept({1,2,0xfd,5,1,9,0,2,0});
  p.local();
  assert(p.send(accept(10))[18] == 2);
  p.intercept(wide(2, 2)); // malformed enable is not a new intent
  assert(p.local()[6] == 0x12 && !p.h.voice.byHandle(2)->wide);
}

void orderedReplies()
{
  Peer p;
  p.feed(caps());
  p.feed(acl(2, 1));
  auto native = p.send(accept(1));
  p.send(native);
  p.send(accept(1));
  const Bytes both{4,15,4,0,1,0x3e,4, 4,15,4,0,1,0x3e,4, 4,14,4,1,0x3e,4,1};
  assert(!p.h.forwardRealRx(both.data(), both.size(), [](const uint8_t *, size_t) { return size_t(0); }));
  assert(p.h.rxFramer.accept.count == 3);
  const auto out = p.feed(both, 1);
  assert(out[5] == 0x29 && out[12] == 0x3e && out[18] == 0x29);
  assert(!p.h.rxFramer.accept.count && p.h.voice.previous.firstError == (BtVoice::BadStatus << 8 | 1));
  p.send(accept(1));
  p.feed(disconnect(2));
  p.feed(acl(2, 1));
  p.feed({4,15,4,0,1,0x3e,4}); // stale successful status cannot pace a new ACL
  p.feed(sync(1,9));
  assert(!p.h.voice.link(9)->rate);
  assert(p.send(voice(9, 10)) == voice(9, 10));
  p.feed(disconnect(9));
  p.send(accept(1));
  p.feed({4,15,4,0,1,0x3e,4});
  p.feed(sync(1,9,0x0c));
  assert(!p.h.voice.link(9) && !p.h.voice.byHandle(2)->pending());
  for (unsigned n = 0; n < sm8750bt::BtVoiceReplies::kDepth; ++n) p.send(native);
  assert(p.send(accept(1)) == accept(1));
  p.send(native);
  for (unsigned n = 0; n <= sm8750bt::BtVoiceReplies::kDepth; ++n)
    assert(p.feed({4,15,4,0,1,0x3e,4})[5] == 0x3e);
  assert(p.send(accept(1))[1] == 0x3e);
}

void paced()
{
  Peer p;
  p.open();
  p.open(2, 4, 11);
  const Bytes cmd{1,1,0x10,0}, data{2,4,0,1,0,9};
  p.intercept(voice(9,1));
  assert(p.send() == voice(9,1));
  p.intercept(voice(9,2));
  p.intercept(voice(11,3));
  assert(p.send() == voice(11,3));
  p.intercept(voice(11,4));
  assert(p.send(data) == data);
  assert(p.send(cmd) == cmd);
  p.now = 8499;
  assert(!p.next() && p.h.wirePending());
  p.now = 8500;
  assert(p.next() == 1 && p.h.voiceStillDue(p.now));
  // UART cancellation before the first byte: the exact same packet remains queued.
  assert(p.h.voice.current.sent == 2);
  assert(p.send() == voice(9,2));
  assert(p.send() == voice(11,4));
  assert(!p.h.wirePending());
  assert(p.h.voice.current.sent == 4 && p.h.voice.current.maxGapUs == 7500);
  assert(p.h.voice.current.maxWaitUs == 7500);
  const Bytes completions{4,0x13,9,2,9,0,2,0,11,0,1,0};
  assert(p.feed(completions, 1) == completions);
  assert(p.h.voice.current.completed == 3);
  p.intercept(voice(11,5));
  p.feed(disconnect(11));
  assert(p.h.voice.current.cancelled == 1 && p.h.voice.current.outstandingAtClose == 1);
  assert(!p.h.voice.queued() && p.local().empty());
  p.feed(disconnect(9));
  const auto &v = p.h.voice.previous;
  assert(v.sent == v.completed + v.outstandingAtClose && v.dropped == v.cancelled && !v.returned);
  assert(!v.firstError); // absent SCO completion reporting is not proof of transport failure
  const auto serial = v.serial;
  p.h.resetSession();
  assert(v.serial == serial && !p.h.voice.current.serial);
  p.open();
  p.intercept(voice(9,7));
  assert(p.next() == 1);
  p.h.sendFailed();
  p.h.resetController();
  assert(v.serial > serial && v.failedSends == 1 && !v.sent && !v.returned);
  assert(v.firstError == BtVoice::TransportError << 8 && !p.h.voice.queued());
  assert(!p.h.voice.byHandle(2) && !p.h.voice.enhancedAccept);
}

void pressure()
{
  Peer p;
  p.open();
  p.intercept(voice(9,1));
  p.send();
  for (unsigned i = 0; i < BtVoice::kDepth; ++i) p.intercept(voice(9, uint8_t(i)));
  p.intercept(voice(9,99));
  const Bytes credit{4,0x13,5,1,9,0,1,0};
  assert(p.local() == credit);
  Bytes junk(ErhaiBtHciShim::kRxBufBytes, 0);
  assert(p.h.enqueueRx(junk.data(), junk.size()));
  p.now += 30000;
  assert(!p.next() && p.h.voice.queued() && p.h.scoCreditsReturned == 1);
  assert(p.local() == junk);
  for (unsigned i = 0; i < BtVoice::kDepth; ++i) {
    assert(p.next() == 2 && p.local() == credit);
  }
  assert(!p.next() && p.local().empty());
  p.feed({4,0x13,5,1,9,0,1,0});
  p.feed(disconnect(9));
  auto &v = p.h.voice.previous;
  assert(v.returned == BtVoice::kDepth + 1 && v.dropped == v.returned && !v.cancelled);
  assert(v.sent == v.completed && v.sent == 1 && v.firstError == BtVoice::Full << 8);
  assert(!p.h.wirePending());
}

void reusedDuringWrite()
{
  Peer p;
  p.open();
  const auto data = voice(9, 42);
  for (size_t split : {1u, 2u, 3u, 4u, 93u}) {
    p.append(Bytes(data.begin(), data.begin() + split));
    assert(!p.next());
    p.feed(disconnect(9));
    p.feed(sync(1, 9));
    p.append(Bytes(data.begin() + split, data.end()));
    assert(p.next() == 2);
    assert(!p.next() && !p.h.wirePending() && p.local().empty());
  }
  const Bytes vsc = wide(2);
  p.append(Bytes(vsc.begin(), vsc.begin() + 5));
  assert(!p.next());
  p.feed(disconnect(2));
  p.feed(acl(2, 3));
  p.intercept(Bytes(vsc.begin() + 5, vsc.end()));
  assert(!p.h.voice.byHandle(2)->wide);
}

void fragments()
{
  Peer p;
  auto c = acl(2,10);
  p.feed(Bytes(c.begin(), c.end() - 1), 1);
  assert(!p.h.voice.byHandle(2));
  p.h.resetSession();
  p.feed({0});
  assert(!p.h.voice.byHandle(2));
  p.feed(c);
  p.enable(2);
  p.h.resetSession();
  assert(!p.h.voice.byHandle(2));
  p.h.voiceAttached = false;
  p.feed(c);
  p.h.voiceAttached = true;
  assert(!p.h.voice.byHandle(2));
  p.h.coex.swallowOpcode = 0x200b;
  p.feed({4});
  p.h.resetSession();
  p.feed(Bytes(c.begin()+1,c.end()));
  assert(!p.h.voice.byHandle(2));
  p.h.coex.swallowOpcode = 0;
  p.open();
  p.intercept(voice(9,3));
  p.send();
  p.intercept(voice(9,4));
  p.feed({4,0x2d,9,1,9,0,6,0,60,0,60,0});
  assert(p.h.voice.link(9)->intervalUs == 7500 && !p.next());
  p.feed({4,0x2d,9,0,9,0,6,0,60,0,60,0});
  assert(p.h.voice.link(9)->intervalUs == 3750 && p.send() == voice(9,4));
  p.intercept(voice(9,5));
  p.feed(disconnect(2));
  assert(!p.h.wirePending() && !p.h.voice.link(9) && p.local().empty());
  assert(p.h.voice.previous.firstError == (BtVoice::BadStatus << 8 | 1));
}
void finalWireCheck()
{
  Peer p;
  p.feed(caps());
  p.feed(acl(2,1));
  p.enable(2);
  p.append(accept(1));
  assert(p.next() == 1 && p.h.outgoing()[18] == 5);
  p.feed(disconnect(2));
  p.feed(acl(2,1));
  assert(p.next() == 1 && p.h.outgoing()[18] == 2); // an unstarted retry
  assert(p.h.recheckVoice(p.now) && p.h.outgoing()[18] == 2);
  p.h.consumeForwarded(p.now);
  p.feed({4,15,4,0,1,0x3e,4});
  assert(!p.h.voice.byHandle(2)->pending());
  p.enable(2);
  p.append(setup(2));
  assert(p.next() == 1 && p.h.outgoing()[14] == 5);
  p.feed(disconnect(2)); // wakePeerForTx delivered a disconnect
  assert(p.h.recheckVoice(p.now) && p.h.outgoing()[14] == 2);
  p.h.consumeForwarded(p.now);
  p.feed(acl(2,3));
  p.feed(sync(3,9)); // no confirmed host PCM timing
  assert(!p.h.voice.link(9)->rate);
  p.append(voice(9,42));
  assert(p.next() == 1 && !p.h.sendingVoice && p.h.voiceTx());
  p.feed(disconnect(9));
  p.feed(sync(3,9));
  assert(!p.h.recheckVoice(p.now) && !p.h.wirePending() && p.local().empty());
  const auto unknown = voice(99,7);
  p.append(Bytes(unknown.begin(),unknown.begin()+2));
  assert(!p.next());
  p.feed(acl(4,42)); // unrelated ACL must not cause an uncredited drop
  assert(p.send(Bytes(unknown.begin()+2,unknown.end())) == unknown);
}

void failedAttempts()
{
  Peer p;
  p.feed(caps());
  p.feed(acl(2,1));
  p.send(accept(1));
  p.feed({4,15,4,0x0c,1,0x3e,4});
  p.feed(disconnect(2));
  const auto failed = p.h.voice.previous;
  assert(failed.serial && failed.firstError == (BtVoice::BadStatus << 8 | 0x0c));
  assert(failed.lastFormat.passive && failed.lastFormat.translated && !failed.opened);
  assert(failed.lastFormat.path == sm8750bt::BtScoFormat::Path::cvsdPcm);
  p.open(2,4,11);
  p.intercept(voice(11,1));
  p.send();
  p.feed(disconnect(11));
  assert(p.h.voice.previous.serial != failed.serial && !p.h.voice.previous.firstError);
  assert(p.h.voice.previous.outstandingAtClose == 1);
  p.open(2,4,11);
  p.intercept(voice(11,2));
  p.send();
  const Bytes late{4,0x13,5,1,11,0,1,0};
  assert(p.feed(late,1) == late);
  assert(p.h.voice.current.ambiguous == 1 && !p.h.voice.current.completed && p.local().empty());
  p.feed(acl(8,3));
  p.send(accept(3));
  p.feed({4,15,4,0,1,0x3e,4});
  p.feed(sync(3,12,9));
  assert(!p.h.voice.current.firstError && p.h.voice.previous.firstError == (BtVoice::BadStatus << 8 | 9));
  p.feed(disconnect(11));
  assert(!p.h.voice.previous.firstError && p.h.voice.previous.ambiguous == 1);
  p.h.resetController();
  p.open(2,4,11);
  p.intercept(voice(11,3));
  p.send();
  p.feed(late);
  assert(p.h.voice.current.completed == 1 && !p.h.voice.current.ambiguous);
}

void malformedAndSplit()
{
  for (uint8_t op : {0x3d, 0x3e}) {
    Peer p;
    const uint8_t legacy = op == 0x3d ? 0x28 : 0x29;
    p.feed(caps());
    p.feed(acl(2,1));
    const Bytes malformed{1,op,4,0};
    const Bytes command = op == 0x3d ? setup(2) : accept(1);
    assert(p.send(malformed) == malformed);
    assert(p.send(command)[1] == op);
    const Bytes responses{4,15,4,0x12,1,op,4, 4,15,4,0,1,op,4};
    auto out = p.feed(responses,1);
    assert(out[5] == op && out[12] == legacy);
    p.send(malformed);
    p.send(command);
    const Bytes prefix{4,14,4,1,op};
    for (const auto b : prefix) assert(p.feed({b},1) == Bytes{b});
    out = p.feed({4,0x12,4,15,4,0,1,op,4},1);
    assert(out[7] == legacy);
  }
}

void splitClientFrames()
{
  const Bytes clean{4,5,4,0,4,0,0x13};
  const Bytes frames[] = {
    {2,1,0,6,0,4,3,1,0,4,0}, {3,9,0,6,4,0x0f,4,0,0,0},
    {5,2,0,3,0,4,3,2}, {4,15,4,0,1,0x3e,4}, acl(2,1), sync(1,9)
  };
  for (const auto &f : frames) for (size_t split = 1; split < f.size(); ++split)
    for (bool coex : {false,true}) {
      Peer p;
      if (coex) p.h.coex.swallowOpcode = 0x200b;
      p.feed(Bytes(f.begin(), f.begin()+split), 1);
      p.h.resetSession();
      Bytes tail(f.begin()+split, f.end());
      tail.insert(tail.end(), clean.begin(), clean.end());
      assert(p.feed(tail,1) == clean);
      assert(!p.h.rxFramer.pos && !p.h.discardClientTail && !p.h.voice.byHandle(2));
    }
}

void blockedVoiceDoesNotBlockControl()
{
  Peer p;
  p.open();
  p.intercept(voice(9,1));
  p.send();
  for (unsigned i=0; i<BtVoice::kDepth; ++i) p.intercept(voice(9,2));
  p.now += 40000;
  const auto held = disconnect(9);
  const auto blocked = [](const uint8_t *,size_t) {return size_t(0);};
  assert(!p.h.forwardRealRx(held.data(),held.size(),blocked));
  const Bytes disconnectCmd{1,6,4,3,9,0,0x13};
  const Bytes data{2,4,0,1,0,9};
  p.append(voice(9,3));
  p.append(data);
  p.append(disconnectCmd);
  assert(p.next(true) == 2 && p.h.voice.link(9)->owed == 1);
  assert(p.next(true) == 1 && p.h.outgoing()[0] == 2);
  p.h.consumeForwarded(p.now);
  assert(p.next(true) == 1 && p.h.outgoing()[1] == 6);
  p.h.consumeForwarded(p.now);
  assert(p.feed(held) == held);
  assert(!p.next() && p.local().empty());
  assert(p.h.voice.previous.cancelled == BtVoice::kDepth + 1);
  p.open(2,4,12);
  p.intercept(voice(12,4));
  p.send();
  for (unsigned i=0; i<BtVoice::kDepth; ++i) p.intercept(voice(12,5));
  for (int n=0; n<2; ++n) {
    p.append(voice(12,6));
    assert(p.next(true) == 2);
  }
  assert(!p.next());
  const Bytes refund{4,0x13,5,1,12,0,2,0};
  assert(p.local() == refund);
  assert(!p.next() && p.local().empty());
}

void pendingClientReplies()
{
  for (uint8_t op : {0x3d, 0x3e}) {
    Peer p;
    p.feed(caps());
    p.feed(acl(2,1));
    const Bytes cmd = op == 0x3d ? setup(2) : accept(1);
    const Bytes status{4,15,4,12,1,op,4};
    const Bytes complete{4,14,4,1,op,4,0};
    auto native = p.send(cmd);
    auto &queue = op == 0x3d ? p.h.rxFramer.setup : p.h.rxFramer.accept;
    assert(native[1] == op && queue.count == 1);
    p.h.resetSession();
    p.h.resetSession(); // the next open must not forget the tombstone
    p.feed(acl(2,1));
    p.enable(2);
    // A lost status cannot delay a new connection or contaminate its account.
    for (int i = 0; i < 10; ++i) assert(p.send(cmd) == cmd);
    assert(queue.retired == 1 && !queue.count);
    assert(p.send(native) == native && queue.retired == 2);
    const auto closed = p.h.voice.previous.serial;
    assert(p.feed(status, 1) == status && queue.retired == 1);
    assert(!p.h.voice.current.firstError && p.h.voice.previous.serial == closed);
    assert(p.feed(complete, 1) == complete && !queue.retired);
    assert(!p.h.voice.byHandle(2)->pending());
    assert(p.send(cmd)[1] == op);
    assert(p.feed(status, 1)[5] == cmd[1]);
    // A response split across close is consumed once, never exposed.
    p.send(cmd);
    p.feed(Bytes(status.begin(), status.begin()+4));
    p.h.resetSession();
    assert(queue.retired == 1);
    assert(p.feed(Bytes(status.begin()+4, status.end())).empty());
    assert(!queue.retired && !p.h.rxFramer.pos);
    p.send(cmd);
    p.h.resetSession();
    p.h.voiceAttached = false;
    p.feed(complete);
    assert(!queue.retired);
    p.h.voiceAttached = true;
    p.send(cmd);
    p.h.resetSession();
    assert(queue.retired == 1);
    p.h.resetController();
    assert(!queue.retired && !queue.count);
    p.feed(caps());
    assert(p.send(cmd)[1] == op);
  }
}

void overlappingNegotiations()
{
  for (bool firstDenied : {false, true}) for (bool passive : {false, true}) {
    Peer p;
    p.feed(caps());
    p.feed(acl(2, 1));
    const auto command = passive ? accept(1) : setup(2);
    const uint8_t op = passive ? 0x3e : 0x3d;
    const Bytes ok{4,15,4,0,1,op,4}, reject{4,15,4,12,1,op,4};
    p.send(command);
    if (!firstDenied) p.feed(ok);
    p.enable(2);
    p.send(command);
    p.feed(reject, 1);
    if (firstDenied) p.feed(ok, 1);
    assert(p.h.voice.byHandle(2)->pending());
    p.feed(sync(1,9,0,firstDenied ? 3 : 2));
    assert(p.h.voice.link(9)->rate == (firstDenied ? 32000 : 16000));
    assert(!p.h.voice.byHandle(2)->pending() && !p.h.voice.current.firstError);
  }
  Peer p;
  p.feed(caps());
  p.feed(acl(2,1));
  p.send(setup(2));
  p.enable(2);
  p.send(accept(1));
  p.feed({4,15,4,0,1,0x3d,4, 4,15,4,0,1,0x3e,4},1);
  p.feed(sync(1,9));
  p.feed(sync(1,9));
  p.feed(sync(1,10,0,3));
  assert(p.h.voice.link(9)->rate == 16000 && p.h.voice.link(10)->rate == 32000);
}

void repeatAnnouncements()
{
  Peer p;
  p.open();
  p.open(2,4,11);
  p.enable(4);
  p.intercept(voice(11,1));
  p.send();
  p.intercept(voice(11,2));
  const auto generation = p.h.voice.generation;
  auto invalid = sync(2,11);
  invalid[12] = 0xff;
  auto blank = acl(4,2);
  std::memset(blank.data()+6, 0, 6);
  for (const auto &event : {sync(2,11), acl(4,2), invalid, sync(1,11), sync(3,11), sync(2,4), blank}) {
    assert(p.feed(event,1) == event);
    assert(p.h.voice.generation == generation && p.h.voice.byHandle(4)->wide);
    const auto *s = p.h.voice.link(11);
    assert(s && s->rate == 16000 && s->count == 1 && s->outstanding == 1);
    assert(!p.h.voice.current.dropped && !p.h.voice.current.cancelled);
  }
  p.now += 7500;
  assert(p.send() == voice(11,2));
}

void resetCommit()
{
  const Bytes reset{1,3,12,0}, good{4,14,4,1,3,12,0}, refused{4,14,4,1,3,12,0x12};
  for (size_t cut = 1; cut < good.size(); ++cut) {
    Peer p;
    p.open();
    p.enable(2);
    p.h.scoMtu = 120;
    p.intercept(voice(9,1));
    p.send();
    p.intercept(voice(9,2));
    for (const auto &request : {Bytes{1,3,12,1,42}, reset}) {
      p.append(request);
      assert(p.next() == 1 && p.h.voice.byHandle(2)->wide && p.h.voice.link(9)->count == 1);
      p.h.consumeForwarded(p.now);
      p.feed(refused,1);
      assert(p.h.voice.link(9)->outstanding == 1 && p.h.scoMtu == 120);
    }
    assert(p.send(reset) == reset);
    p.feed(Bytes(good.begin(), good.begin()+cut),1);
    assert(p.h.voiceRxPending() && p.h.voice.link(9)->count == 1);
    p.now += 7500;
    assert(!p.next() && p.local().empty());
    p.feed(Bytes(good.begin()+cut, good.end()),1);
    assert(!p.h.voice.link(9) && !p.h.voice.byHandle(2) && !p.h.scoMtu);
    assert(!p.h.voice.enhancedSetup && !p.h.voice.enhancedAccept);
    assert(p.h.voice.previous.cancelled == 1 && p.h.voice.previous.outstandingAtClose == 1);
    assert(!p.next() && p.local().empty());
  }
}

void deferredBadLength()
{
  const Bytes credit{4,0x13,5,1,9,0,1,0};
  for (bool empty : {false,true}) for (bool refused : {false,true}) {
    for (size_t split = 1; split < 7; ++split) {
      Peer p;
      p.open();
      auto bad = voice(9,1);
      if (empty) { bad.resize(4); bad[3] = 0; }
      else p.h.scoMtu = 60;
      const auto d = disconnect(9, refused ? 0x0c : 0);
      p.feed(Bytes(d.begin(),d.begin()+split),1);
      p.intercept(bad);
      assert(p.h.voice.link(9)->owed == 1 && !p.h.scoCreditsReturned && p.local().empty());
      assert(p.h.wirePending());
      // A deferred voice credit must leave the independent control queue live.
      const Bytes ctrl{1,6,4,3,9,0,19};
      assert(p.send(ctrl) == ctrl);
      p.feed(Bytes(d.begin()+split,d.end()),1);
      assert(!p.next());
      if (refused) {
        assert(p.local() == credit && p.h.scoCreditsReturned == 1 && !p.h.voice.link(9)->owed);
      } else {
        assert(p.local().empty() && !p.h.scoCreditsReturned && !p.h.voice.link(9));
        assert(p.h.voice.previous.cancelled == 1 && p.h.voice.previous.dropped == 1);
      }
      assert(!p.next() && p.local().empty());
    }
  }
}

void duplexLoad()
{
  // 60 s of simulated 1 ms worker wakes, interleaved with ACL and command
  // traffic. 120-byte payloads require 7.5 ms (CVSD) and 3.75 ms (mSBC).
  Peer p;
  p.open();
  p.feed(acl(4,2));
  p.enable(4);
  p.send(accept(2));
  p.feed({4,15,4,0,1,0x3e,4});
  p.feed(sync(2,11,0,3));
  const Bytes cmd{1,1,0x10,0}, data{2,4,0,1,0,9};
  unsigned sent[2]{}, due[2]{}, ctrl = 0, aclCount = 0;
  const unsigned period[] = {7500,3750};
  for (unsigned tick = 0; tick < 60000; ++tick) {
    p.now = 1000u + tick * 1000u;
    for (unsigned i = 0; i < 2; ++i) if (tick * 1000u >= due[i]) {
      p.append(voice(i ? 11 : 9, uint8_t(due[i] / period[i])));
      due[i] += period[i];
    }
    p.append(data);
    if (tick % 100 == 0) p.append(cmd);
    for (unsigned n = 0; n < 12; ++n) {
      const int action = p.next();
      if (action == 0) break;
      if (action == 2) continue;
      const uint8_t type = p.h.outgoing()[0], h = p.h.outgoing()[1];
      if (type == 3) {
        const unsigned i = h == 9 ? 0 : 1;
        assert((h == 9 || h == 11) && p.h.outgoing()[4] == uint8_t(sent[i]));
        assert(tick * 1000u >= sent[i] * period[i]);
        assert(tick * 1000u - sent[i] * period[i] < 1000);
        ++sent[i];
      } else if (type == 1) ++ctrl;
      else { assert(type == 2); ++aclCount; }
      p.h.consumeForwarded(p.now);
      if (type == 3) p.feed({4,0x13,5,1,h,0,1,0},1);
    }
    assert(p.offset == p.fifo.size() && p.local().empty());
    p.fifo.clear();
    p.offset = 0;
  }
  const auto &v = p.h.voice.current;
  assert(sent[0] == 8000 && sent[1] == 16000 && aclCount == 60000 && ctrl == 600);
  assert(v.sent == 24000 && v.sent == v.completed && !v.firstError && !v.dropped);
  assert(v.maxGapUs == 8000 && !p.h.wirePending());
}

void noBusyLoop()
{
  for (bool retained : {false, true}) {
    for (unsigned mode = 0; mode < 3; ++mode) {
      Peer p;
      p.feed(caps());
      p.feed(acl(2,1));
      Bytes frame = mode == 0 ? voice(9,7) : accept(1);
      if (mode == 2) {
        frame = p.send(frame);
        p.feed({4,15,4,0,1,0x3e,4});
      }
      const Bytes close = disconnect(2);
      if (!retained) p.feed(Bytes(close.begin(), close.begin()+4));
      p.append(frame);
      for (int i = 0; i < 100; ++i) {
        assert(p.next(retained) == 0 && p.h.txReady);
        assert(!p.h.hasTxWork(retained) && p.h.waitingForVoiceRx(retained));
        assert(p.offset == p.fifo.size());
      }
      if (retained) p.feed(close);
      else p.feed(Bytes(close.begin()+4,close.end()));
      assert(!p.h.waitingForVoiceRx(false) && p.h.hasTxWork());
      assert(p.next() == 1 && p.h.recheckVoice(p.now));
      p.h.consumeForwarded(p.now);
      assert(!p.h.wirePending());
    }
  }
}

} // namespace

int main()
{
  identities();
  orderedReplies();
  paced();
  pressure();
  fragments();
  reusedDuringWrite();
  finalWireCheck();
  failedAttempts();
  malformedAndSplit();
  splitClientFrames();
  blockedVoiceDoesNotBlockControl();
  pendingClientReplies();
  overlappingNegotiations();
  repeatAnnouncements();
  resetCommit();
  deferredBadLength();
  duplexLoad();
  noBusyLoop();
  std::puts("voice: ACL generations, SCO pacing, credits, fragments, error and reset isolation PASS");
}
