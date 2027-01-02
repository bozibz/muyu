// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic TTY and controller. Exercise real SCO admission during unrelated
// command waits, including byte boundaries, finite budgets and link changes.
#include "Sm8750BtTtyState.h"
#include "VoiceTestPeer.h"
#include <array>
#include <cstdio>

namespace {
using namespace voice_test;
using Shim = ErhaiBtHciShim;
const Bytes readVersion{1, 1, 16, 0};
const Bytes ack{4, 19, 5, 1, 9, 0, 1, 0};
enum class Wait { injected, scan, advertising };
constexpr Wait waits[]{Wait::injected, Wait::scan, Wait::advertising};

struct Tty {
  std::array<uint8_t, 521> bytes{};
  uint32_t head = bytes.size() - 2, used = 0;
  void write(const Bytes &data)
  {
    assert(used + data.size() <= bytes.size());
    for (auto b : data) {
      bytes[(head + used) % bytes.size()] = b;
      ++used;
    }
  }
  int next(Peer &p, uint32_t budget = 32768, bool blocked = false)
  {
    auto take = [&](uint8_t *out, uint32_t max) {
      const auto n = std::min({max, used, budget});
      for (unsigned i = 0; i < n; ++i) out[i] = bytes[(head + i) % bytes.size()];
      head = (head + n) % bytes.size();
      used -= n;
      budget -= n;
      return n;
    };
    return p.shim.nextPacket(take, p.now, blocked, [&](uint8_t *out, uint32_t max, bool *prefix) {
      return take(out, sm8750_bt_tty_sco_bytes(bytes.data(), bytes.size(), head, used, std::min(budget, max), prefix));
    });
  }
  Bytes send(Peer &p)
  {
    auto &h = p.shim;
    assert(next(p) == 1 && (!h.voiceTx() || h.recheckVoice(p.now)));
    Bytes out(h.outgoing(), h.outgoing() + h.outgoingBytes());
    h.consumeForwarded(p.now);
    return out;
  }
};

void hold(Shim &h, Wait w)
{
  if (w == Wait::injected) h.suppressNext2005Cc = true;
  if (w == Wait::scan) h.scanTrans = Shim::ScanTrans::WaitParams;
  if (w == Wait::advertising) {
    h.advRandTrans = Shim::AdvRandTrans::WaitParams;
    h.advRandOp = 0x2036;
  }
}

void finish(Peer &p, Wait w)
{
  auto &h = p.shim;
  if (w == Wait::injected) assert(p.feed({4,14,4,1,5,32,0}, 1).empty());
  if (w == Wait::scan) {
    assert(p.feed({4,14,4,1,0x41,32,12}, 1).empty());
    auto response = p.drain();
    assert(response.size() == 9 && response[6] == 12);
  }
  if (w == Wait::advertising) p.rx({4,14,5,1,0x36,32,0,4}, 1);
  assert(!h.suppressNext2005Cc && h.scanTrans == Shim::ScanTrans::Idle && h.advRandTrans == Shim::AdvRandTrans::Idle);
}

void headBoundaries()
{
  // All SCO payload widths and every placement of the header in a wrapping FIFO.
  Tty q;
  auto &buf = q.bytes;
  bool prefix = true;
  assert(!sm8750_bt_tty_sco_bytes(nullptr, 0, 0, 0, 260, &prefix) && !prefix);
  for (unsigned i = 0; i < buf.size(); ++i) {
    for (unsigned n = 0; n <= 255; ++n) {
      const unsigned total = 4 + n;
      buf[i] = 3;
      buf[(i + 3) % buf.size()] = uint8_t(n);
      auto inspect = [&](unsigned have, unsigned budget) {
        return sm8750_bt_tty_sco_bytes(buf.data(), buf.size(), i, have, budget, &prefix);
      };
      assert(!inspect(0, 260) && !prefix);
      assert(!inspect(1, 260) && prefix);
      assert(!inspect(total - 1, 260) && prefix);
      assert(!inspect(total, total - 1) && prefix);
      assert(inspect(total, total) == total && prefix);
      assert(inspect(total + 4, 260) == total && prefix);
    }
  }
}

void duplex()
{
  for (auto w : waits) for (unsigned mode = 0; mode < 3; ++mode) {
    Peer p;
    p.start();
    const bool narrow = mode == 0, transparent = mode == 2;
    auto &s = p.open(transparent ? enhanced(false, 3, 3, 8000) :
                     enhanced(false, narrow ? 2 : 5, 4, narrow ? 16000 : 32000), narrow ? 2 : 3);
    assert(bool(s.rate) == !transparent);
    const unsigned width = transparent ? 60 : narrow ? 120 : 240;
    hold(p.shim, w);
    Tty tty;
    for (unsigned i = 0; i < 4; ++i) {
      auto packet = sco(9, width);
      for (unsigned k = 4; k < packet.size(); ++k) packet[k] = uint8_t(i + 47 * k);
      tty.write(packet);
      assert(tty.next(p, uint32_t(packet.size() - 1)) == 0 && tty.used == packet.size());
      assert(p.shim.scoPrefixPending && !p.shim.hasTxWork());
      if (!transparent) assert(tty.next(p) == 2);
      assert(tty.send(p) == packet && !tty.used);
      assert(!p.shim.scoPrefixPending);
      p.rx(sco(9, width), 1);
      p.rx(ack, 1);
      p.now += 7500;
    }
    // A held command, ACL or ISO cannot be bypassed even if its payload
    // resembles an SCO header. Use only the very first H4 indicator.
    for (const auto &front : {readVersion, Bytes{2,2,0,4,0,3,9,0,0}, Bytes{5,1,0,4,0,3,9,0,0}}) {
      Tty other;
      other.write(front);
      other.write(sco(9, width));
      const auto bytes = other.used;
      assert(!other.next(p) && other.used == bytes && !p.shim.txHave);
    }
    const auto &v = p.shim.voice.current;
    assert(v.sent == 4 && v.received == 4 && v.completed == 4 && !v.dropped);
    assert(v.txBytes == v.rxBytes && v.rxBytes == 4 * width && v.maxGapUs == 7500 && v.maxRxGapUs == 7500);
    finish(p, w);
    tty.write(readVersion);
    assert(tty.send(p) == readVersion);
    assert(!p.shim.wirePending());
  }
}

void partialAndReuse()
{
  auto packet = sco(9, 120);
  for (auto w : waits) for (unsigned mode = 0; mode < 3; ++mode) {
    for (unsigned cut = 1; cut < packet.size(); ++cut) {
      Peer p;
      p.start();
      p.open(legacy(false), 2);
      hold(p.shim, w);
      Tty tty;
      tty.write(Bytes(packet.begin(), packet.begin() + cut));
      assert(tty.next(p) == 0 && tty.used == cut && p.shim.scoPrefixPending);
      if (mode) {
        p.rx(down(9));
        p.rx(complete(2)); // same numeric handle, new link
      }
      if (mode != 2) finish(p, w);
      tty.write(Bytes(packet.begin() + cut, packet.end()));
      assert(tty.next(p) == 2 && !tty.used);
      if (!mode) assert(tty.send(p) == packet);
      else assert(!tty.next(p) && !p.shim.voice.queued() && p.shim.scoTxDropped == 1);
      if (mode == 2) finish(p, w);
      assert(!p.shim.scoCreditsReturned && p.drain().empty());
    }
  }
}

void stagedControl()
{
  Peer p;
  p.start();
  p.open(legacy(false), 2);
  hold(p.shim, Wait::scan);
  Tty tty;
  auto pkt = sco(9,120);
  tty.write({3,9});
  assert(!tty.next(p) && tty.used == 2);
  assert(p.feed({4,14,4,1,0x41,32,0}).empty() && p.shim.synthTxLen);
  tty.write(Bytes(pkt.begin()+2,pkt.end()));
  auto next = tty.send(p);
  assert(next.size()==10 && next[1]==0x42 && next[2]==32);
  assert(tty.used==pkt.size() && p.shim.scoPrefixPending);
  assert(tty.next(p)==2 && tty.send(p)==pkt);
  assert(p.feed({4,14,4,1,0x42,32,0}).empty() && !p.drain().empty());
  assert(!p.shim.wirePending());
}

void blocked()
{
  Peer p;
  p.start();
  auto &s = p.open(legacy(false),2);
  hold(p.shim,Wait::injected);
  Tty tty;
  for (unsigned n=0; n<5; ++n) {
    tty.write(sco(9,120));
    assert(tty.next(p, 32768, true)==2 && !tty.used);
  }
  assert(s.count==4 && s.owed==1 && !p.shim.scoCreditsReturned);
  p.now+=30500;
  for (unsigned n=0; n<4; ++n) assert(tty.next(p)==2);
  const auto credits=p.drain();
  assert(credits.size()==5*ack.size());
  for (size_t i=0;i<credits.size();i+=ack.size()) assert(std::equal(ack.begin(),ack.end(),credits.begin()+i));
  assert(!s.count && !s.owed && p.shim.scoCreditsReturned==5 && p.shim.scoTxDropped==5);
  tty.write(sco(9,120));
  assert(tty.next(p)==2 && tty.next(p)==1);
  p.rx(mtu(60));
  assert(!p.shim.recheckVoice(p.now) && p.drain()==ack && !s.count);
  tty.write(sco(9,60));
  assert(tty.next(p)==2 && tty.send(p)==sco(9,60));
  tty.write({3});
  assert(!tty.next(p) && p.shim.scoPrefixPending);
  p.shim.resetSession();
  assert(!p.shim.scoPrefixPending && !p.shim.wirePending());
}

// Two overlapping headsets share a session until the last one closes.
// One-way traffic on each must be distinguishable from true duplex.
void mediaEpochs()
{
  Peer p;
  p.start();
  p.open(legacy(false), 2);
  const auto &v = p.shim.voice.current;
  const auto serial = v.serial;
  assert(serial && v.opened == 1 && v.live == 1 && v.mediaEpoch == 1);
  p.rx(classic(2, 4));
  auto other = enhanced(true, 5, 4, 32000);
  other[4] = 2;
  assert(p.tx(other) == other);
  p.rx(status(true));
  p.rx(complete(3, 2, 11));
  assert(v.serial == serial && v.opened == 2 && v.live == 2 && v.mediaEpoch == 2);
  assert(v.lastFormat.path == Route::msbcPcm);
  const auto tx = sco(9, 120);
  assert(p.tx(tx) == tx);
  p.rx(ack);
  p.rx(sco(11, 240));
  assert(v.sent == 1 && v.received == 1 && v.live == 2);
  p.rx(down(11), 1);
  assert(v.live == 1 && v.serial == serial && v.mediaEpoch == 3 && v.opened == 2);
  assert(v.lastFormat.path == Route::cvsdPcm && v.airMode == 2 && v.intervalUs == 7500);
  p.rx({4, 0x2d, 9, 1, 9, 0, 6, 0, 30, 0, 30, 0});
  assert(v.mediaEpoch == 3 && v.intervalUs == 7500);
  p.rx({4, 0x2d, 9, 0, 9, 0, 6, 0, 30, 0, 30, 0}, 1);
  assert(v.mediaEpoch == 4 && v.intervalUs == 3750);
  p.rx(mtu());
  assert(v.mediaEpoch == 4);
  p.rx(mtu(120));
  assert(v.mediaEpoch == 5);
  p.now += 7500;
  assert(p.tx(tx) == tx);
  p.rx(ack);
  p.rx(sco(9, 120));
  assert(v.mediaEpoch == 5 && v.live == 1 && v.sent == 2 && v.received == 2);
  p.rx(down(9));
  const auto &prev = p.shim.voice.previous;
  assert(prev.serial == serial && prev.mediaEpoch == 6 && !prev.live && prev.opened == 2);
  assert(!v.serial && !v.mediaEpoch && !v.opened && !v.live);
}
void mediaPublication()
{
  BtVoice::Publication pub;
  BtVoice::Summary active;
  bool accept = false, live = false;
  unsigned attempts = 0;
  auto write = [&](bool value) {
    ++attempts;
    if (accept) live = value;
    return accept;
  };
  pub.update(active, false, write);
  assert(!pub.known && attempts == 1);
  accept = true;
  pub.update(active, false, write);
  assert(pub.known && !pub.sessionNumber && !live && attempts == 2);
  active.serial = 1; // negotiation alone has no media
  pub.update(active, true, write);
  assert(attempts == 2);
  active.live = 1;
  active.mediaEpoch = 1;
  pub.update(active, true, write);
  pub.update(active, false, write);
  assert(live && attempts == 3 && pub.sessionNumber == 1 && pub.epoch == 1);
  pub.update(active, true, write);
  ++active.mediaEpoch;
  pub.update(active, false, write);
  assert(attempts == 5 && pub.epoch == 2);
  active = {};
  accept = false;
  pub.update(active, false, write);
  assert(live && pub.sessionNumber && attempts == 6);
  accept = true;
  pub.update(active, false, write);
  pub.update(active, true, write);
  assert(!live && !pub.sessionNumber && !pub.epoch && attempts == 7);
}
} // namespace

int main()
{
  headBoundaries();
  duplex();
  partialAndReuse();
  stagedControl();
  blocked();
  mediaEpochs();
  mediaPublication();
  std::puts("SCO during three control holds: 9 duplex cases, 133376 ring placements, 1107 split/reuse cases, credits and MTU PASS");
}
