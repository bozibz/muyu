// SPDX-License-Identifier: BSD-2-Clause-Patent
// H4 voice, bulk ACL and LE scan coexistence. Synthetic frames only.
#include "VoiceTestPeer.h"
#include <cstdio>

namespace {
using namespace voice_test;
constexpr uint8_t nb = 9, wb = 11, ble = 6;
const Bytes params{1, 11, 32, 7, 1, 48, 0, 48, 0, 0, 0};
const Bytes enable{1, 12, 32, 2, 1, 0};
const Bytes readVersion{1, 1, 16, 0};
const Bytes version{4, 14, 12, 1, 1, 16, 0, 13, 0, 0, 13, 0, 0, 0, 0};

Bytes cc(uint8_t op, uint8_t err = 0)
{
  return {4, 14, 4, 1, op, 32, err};
}
void append(Bytes &dst, const Bytes &src)
{
  dst.insert(dst.end(), src.begin(), src.end());
}

Bytes audio(uint8_t handle, unsigned index)
{
  auto b = sco(handle, 120);
  for (size_t i = 4; i < b.size(); ++i)
    b[i] = uint8_t(i * 37 + handle * 19 + index);
  return b;
}

Bytes bulk(uint8_t handle, unsigned length, unsigned marker)
{
  Bytes b(5 + length);
  b[0] = 2;
  b[1] = handle;
  b[2] = 0x20;
  put16(b, 3, length);
  for (size_t i = 5; i < b.size(); ++i)
    b[i] = uint8_t(marker + i * 23);
  const auto event = down(wb); // event-shaped ACL content must stay opaque
  std::copy(event.begin(), event.end(), b.begin() + 37);
  return b;
}

void connectWide(Peer &p, uint8_t identity)
{
  p.rx(classic(identity, 4), 1);
  auto accept = enhanced(true, 5, 4, 32000);
  accept[4] = identity;
  assert(p.tx(accept, false, 3) == accept);
  p.rx(status(true), 1);
  p.rx(complete(3, identity, wb), 1);
  const auto *s = p.shim.voice.link(wb);
  assert(s && s->rate == 32000 && s->format.path == Route::msbcPcm);
}

void connectPair(Peer &p)
{
  p.start();
  auto &s = p.open(enhanced(false, 2, 4, 16000), 2);
  assert(s.rate == 16000 && s.format.path == Route::cvsdPcm);
  connectWide(p, 2);
  p.rx({4, 0x3e, 19, 1, 0, ble, 0, 0, 0, 1, 2, 3, 4, 5, 6, 24, 0, 0, 0, 200, 0, 0}, 1);
  assert(p.shim.isLeHandle(ble));
}

void startScan(Peer &p)
{
  assert(p.tx(params, false, 2) == params);
  p.rx(cc(11), 1);
  assert(p.tx(enable, false, 1) == enable);
  p.rx(cc(12), 1);
  assert(p.shim.coex.scanActive);
}

// Never consume a queued SCO before the final wire check.
void queue(Peer &p, const Bytes &packet)
{
  size_t at = 0;
  int action = 0;
  for (unsigned i = 0; i < 128 && !action; ++i) {
    action = p.shim.nextPacket(
        [&](uint8_t *dst, uint32_t want) {
          const auto n = std::min<size_t>({want, 1u + i % 13, packet.size() - at});
          std::memcpy(dst, packet.data() + at, n);
          at += n;
          return uint32_t(n);
        },
        p.now);
  }
  assert(action == 2 && at == packet.size());
}

int poll(Peer &p)
{
  return p.shim.nextPacket([](uint8_t *, uint32_t) { return 0u; }, p.now);
}

void sendQueued(Peer &p, const Bytes &expected)
{
  auto &h = p.shim;
  assert(poll(p) == 1 && h.voiceTx() && h.recheckVoice(p.now));
  assert(Bytes(h.outgoing(), h.outgoing() + h.outgoingBytes()) == expected);
  h.consumeForwarded(p.now);
}

Bytes scanStep(Peer &p, unsigned tick)
{
  auto &c = p.shim.coex;
  if (tick % 24 == 0) c.setWifiCoex(!c.wifiCoex);
  uint8_t command[kCoexSavedCmdMax]{};
  assert(!p.shim.txPending());
  const auto size = c.buildPendingUpdate(command, sizeof command);
  const auto part = tick % 24;
  if (part >= 3) {
    assert(!size && !c.swallowOpcode);
    return {};
  }
  auto expected = part == 1 ? params : enable;
  if (part == 0) expected[4] = 0;
  if (part == 1 && c.wifiCoex) {
    expected[5] = 80;
    expected[7] = 16;
  }
  assert(Bytes(command, command + size) == expected);
  return cc(command[1]);
}

void interleaved()
{
  Peer p;
  connectPair(p);
  startScan(p);
  auto &h = p.shim;
  auto &v = h.voice;
  const uint64_t start = p.now, original = v.link(nb)->generation;
  constexpr unsigned ticks = 192;
  for (unsigned tick = 0; tick < ticks; ++tick) {
    if (tick == ticks / 2) {
      // Reuse both handles while the CVSD link remains live. The old
      // queued packet must not reach the new peer or receive a credit.
      const uint64_t old = v.link(wb)->opened;
      queue(p, audio(wb, 255));
      const auto end = down(wb);
      p.rx(Bytes(end.begin(), end.end() - 1), 1);
      p.blocked({end.back()});
      assert(v.link(wb)->count == 1 && !poll(p));
      const auto acl = bulk(2, 1021, tick);
      assert(p.tx(acl, false, 11) == acl);
      p.rx({end.back()});
      p.rx(down(4));
      assert(!v.link(wb) && !v.queued() && p.drain().empty());
      connectWide(p, 3);
      assert(v.link(wb)->opened != old && v.link(nb)->generation == original);
    }
    p.now = start + tick * 3750u;
    const auto internal = scanStep(p, tick);
    // Stall midway through an LE Data Length Change. Voice must wait
    // while a large classic ACL, a separate LE ACL and a command progress.
    const Bytes length{4, 0x3e, 11, 7, ble, 0, 251, 0, 72, 8, 251, 0, 72, 8};
    const auto cut = length.begin() + 3 + tick % 11;
    p.rx(Bytes(length.begin(), cut), 1);
    const Bytes tail(cut, length.end());
    p.blocked(tail);
    assert(h.voiceRxPending());
    const auto sent = v.current.sent;
    if (!(tick & 1u)) queue(p, audio(nb, tick));
    queue(p, audio(wb, tick));
    const auto acl = bulk(2, 1021 - tick % 23, tick);
    auto le = bulk(ble, 251, tick + 11);
    assert(p.tx(acl, false, 7 + tick % 37) == acl);
    const auto adapted = p.tx(le, false, 3 + tick % 13);
    le[2] = 0; // only LE TX boundary bits are normalized
    assert(adapted == le && p.tx(readVersion, false, 1) == readVersion);
    assert(!poll(p) && v.current.sent == sent);
    p.now += (tick % 8) * 200;
    p.rx(tail, 1);
    assert(!h.voiceRxPending());
    if (!(tick & 1u)) sendQueued(p, audio(nb, tick));
    sendQueued(p, audio(wb, tick));
    assert(!poll(p) && !v.queued());

    // Only a matching internal scan reply disappears from the stream.
    Bytes visible = version;
    append(visible, acl);
    append(visible, audio(wb, tick + 1));
    if (!(tick & 1u)) append(visible, audio(nb, tick + 1));
    Bytes wire = visible;
    append(wire, internal);
    append(wire, le);
    append(visible, le);
    assert(p.feed(wire, 1 + tick % 17) == visible);
    assert(!h.coex.swallowOpcode && p.drain().empty());
    if (tick & 1u) {
      // Aggregate completions for classic ACL, LE and both SCO links.
      const Bytes credits{4, 19, 17, 4, 2, 0, 2, 0, ble, 0, 2, 0, nb, 0, 1, 0, wb, 0, 2, 0};
      const auto before = v.current.completed;
      p.rx(Bytes(credits.begin(), credits.end() - 1), 1);
      p.blocked({credits.back()});
      assert(v.current.completed == before && v.link(nb)->outstanding == 1 && v.link(wb)->outstanding == 2);
      p.rx({credits.back()});
      assert(v.current.completed == before + 3 && !v.link(nb)->outstanding && !v.link(wb)->outstanding);
    }
  }
  const auto &s = v.current;
  assert(s.opened == 3 && s.sent == 288 && s.sent == s.received && s.sent == s.completed);
  assert(s.txBytes == 120 * s.sent && s.rxBytes == s.txBytes);
  assert(s.cancelled == 1 && s.dropped == 1 && !s.returned && !s.ambiguous && !s.firstError);
  // Simulated 0..1400 us RX holds, not a claim about device latency.
  assert(s.maxWaitUs == 1400 && s.maxGapUs <= 7500 + 1400 && s.maxRxGapUs <= 7500 + 1400);
  assert(h.coex.clamps == 4 && h.coex.restores == 4 && h.coex.reconfigs == 8 && h.coexSwallowed == 24);
  assert(!h.wirePending() && !h.rxFramer.pos);
}

// All partitions of a CC, a CC with one extra result byte, or a CS.
// Exercise each parser that can own the next controller reply. Establish
// only its wait state; no address programming or radio commands are used.
void everyReplyBoundary()
{
  using Shim = ErhaiBtHciShim;
  for (unsigned owner = 0; owner < 4; ++owner) {
    for (uint8_t error : {0, 12}) {
      for (const auto &reply :
           {cc(12, error), Bytes{4, 14, 5, 1, 12, 32, error, 0x3f}, Bytes{4, 15, 4, error, 1, 12, 32}}) {
        const auto partitions = 1u << (reply.size() - 1);
        for (unsigned mask = 0; mask < partitions; ++mask) {
          Peer p;
          connectPair(p);
          startScan(p);
          auto &h = p.shim;
          auto &c = h.coex;
          assert(scanStep(p, 0) == cc(12));
          if (owner == 1) h.suppressNext2005Cc = true;
          if (owner == 2) h.scanTrans = Shim::ScanTrans::WaitParams;
          if (owner == 3) {
            h.advRandTrans = Shim::AdvRandTrans::WaitParams;
            h.advRandOp = 0x2036;
          }
          // Unrelated command completions cannot consume the pending opcode.
          p.rx(version, 1);
          size_t from = 0;
          for (size_t end = 1; end <= reply.size(); ++end) {
            if (end != reply.size() && !(mask & (1u << (end - 1)))) continue;
            const auto n = h.forwardRealRx(
                reply.data() + from, end - from, [](const uint8_t *, size_t) { return size_t(0); }, p.now);
            assert(n == end - from);
            from = end;
            if (end < reply.size()) {
              assert(c.fsm == kCoexFsmWaitDisableCc && c.swallowOpcode == 0x200c);
              assert(!c.updatePending && !h.coexSwallowed);
            }
          }
          assert(h.coexSwallowed == 1 && !c.swallowOpcode);
          assert(c.fsm == (error ? kCoexFsmIdle : kCoexFsmSendParams));
          assert(c.updatePending == !error && !h.rxFramer.discard);
          assert((owner == 1) == h.suppressNext2005Cc);
          assert((owner == 2) == (h.scanTrans == Shim::ScanTrans::WaitParams));
          assert((owner == 3) == (h.advRandTrans == Shim::AdvRandTrans::WaitParams));
          // A split tail cannot eat the next voice indicator or payload.
          p.rx(audio(wb, 1), 1);
          p.rx(audio(nb, 2), 2);
          assert(h.voice.current.received == 2 && h.voice.current.rxBytes == 240);
          assert(!h.voice.current.firstError && p.drain().empty());
        }
      }
    }
  }
}

// Keep UART submissions distinct from unsent, locally credited and
// cancelled samples. Outstanding credits of a reused handle are ambiguous.
void retireUnderPressure()
{
  Peer p;
  connectPair(p);
  auto &h = p.shim;
  auto &v = h.voice;
  for (auto id : {nb, wb}) {
    const auto packet = audio(id, 0);
    assert(p.tx(packet, false, 7) == packet);
  }
  const auto close = down(wb);
  p.rx(Bytes(close.begin(), close.end() - 1), 1);
  p.blocked({close.back()});
  // Fill the local reply FIFO with unrelated synthetic completions.
  const Bytes event{4, 14, 5, 1, 0x5a, 12, 0, 0};
  Bytes filler;
  while (filler.size() < ErhaiBtHciShim::kRxBufBytes)
    append(filler, event);
  assert(h.enqueueRx(filler.data(), filler.size()));
  for (unsigned i = 1; i <= 6; ++i) {
    queue(p, audio(wb, i));
    queue(p, audio(nb, i));
  }
  for (auto id : {nb, wb}) {
    const auto *link = v.link(id);
    assert(link->count == 4 && link->owed == 2 && link->outstanding == 1);
  }
  const auto acl = bulk(2, 1021, 177);
  assert(p.tx(acl, false, 11) == acl && p.tx(readVersion) == readVersion);
  assert(v.current.sent == 2 && v.current.dropped == 4 && !v.current.returned);
  p.rx({close.back()});
  assert(!v.link(wb) && v.link(nb)->count == 4 && v.link(nb)->owed == 2);
  assert(v.current.cancelled == 6 && v.current.outstandingAtClose == 1);
  // Expiry is strict at four 7.5 ms intervals. A full RX FIFO denies
  // credit, so none of the expired packets can be removed yet.
  p.now += 30000;
  assert(!poll(p) && v.link(nb)->count == 4 && !h.scoCreditsReturned);
  assert(p.tx(acl, false, 13) == acl);
  assert(p.drain() == filler);
  for (unsigned i = 0; i < 4; ++i)
    assert(poll(p) == 2);
  assert(!poll(p));
  Bytes credits{4, 19, 5, 1, nb, 0, 2, 0};
  for (unsigned i = 0; i < 4; ++i)
    append(credits, {4, 19, 5, 1, nb, 0, 1, 0});
  assert(p.drain() == credits && p.drain().empty() && !h.wirePending());
  assert(v.current.firstError == uint32_t(BtVoice::Full) << 8);
  assert(h.scoCreditsReturned == 6 && v.current.returned == 6 && v.current.dropped == 12);

  p.rx(down(4));
  connectWide(p, 3);
  const auto next = audio(wb, 99);
  assert(p.tx(next, false, 5) == next);
  p.rx({4, 19, 13, 3, wb, 0, 1, 0, ble, 0, 1, 0, nb, 0, 1, 0}, 1);
  p.rx({4, 19, 5, 1, wb, 0, 1, 0}, 1);
  assert(v.current.ambiguous == 2 && v.current.completed == 1);
  assert(!v.link(nb)->outstanding && v.link(wb)->outstanding == 1);
  p.rx(down(wb));
  p.rx(down(nb));
  const auto &closed = v.previous;
  assert(closed.sent == 3 && closed.sent == closed.completed + closed.outstandingAtClose);
  assert(closed.cancelled == 6 && closed.dropped == closed.returned + closed.cancelled);
  assert(closed.failedSends == 0 && !h.wirePending() && p.drain().empty());
}
} // namespace

int main()
{
  interleaved();
  everyReplyBoundary();
  retireUnderPressure();
  std::puts("SCO coexistence passed for dual PCM, bulk ACL, LE scan replies, RX holds and peer reuse");
}
