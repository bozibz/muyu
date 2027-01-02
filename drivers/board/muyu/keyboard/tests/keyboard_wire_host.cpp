// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic O81 transfers through the same service and HID path as the kext.
// Byte vectors come from the independently documented bridge/accessory layouts.
#include "KeyboardRuntime.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace {
using namespace muyukb;
using Bytes = std::vector<uint8_t>;
using Raw = std::array<uint8_t, 68>;

uint8_t checksum(const uint8_t *p, unsigned n) {
  unsigned total = 0;
  while (n--) total += *p++;
  return uint8_t(total);
}

Raw transfer(std::initializer_list<Bytes> items) {
  constexpr uint8_t headers[] = {0, 0x39, 0x4a, 0x5b, 0x6c};
  assert(items.size() <= 4);
  Raw f{0x57, 0xff, headers[items.size()]};
  if (!items.size()) { f[4] = 0x33; return f; }
  unsigned at = 3;
  for (const auto &p : items) {
    assert(at + p.size() <= 67);
    std::memcpy(f.data() + at, p.data(), p.size());
    at += p.size();
  }
  f[67] = checksum(f.data() + 2, 65);
  return f;
}

Bytes ready() {
  Bytes p{0x23,0x31,0x38,0x80,0xa2,0x0d,1,0,0xff,0x23};
  p.resize(32);
  p[19] = 0xde;
  return p;
}
Bytes key(uint8_t code) { return {5,0,0,code,0,0,0,0,0}; }
Bytes media(uint8_t a, uint8_t b) { return {6,a,0,b,0}; }
Bytes relative() { return {2,16,0xff,0xff,0x00,0x80,0xfe,0xff}; }
Bytes scan(unsigned n, unsigned y, bool reverse = false, bool lift = false) {
  assert(n <= 3);
  Bytes b(21);
  b[0] = 0x19;
  b[20] = n;
  for (unsigned i=0; i<n; ++i) {
    const unsigned id = reverse ? n-i-1 : i;
    const unsigned x = 1000 + id * 150;
    auto *s = b.data()+2+i*6;
    s[0] = lift ? 4 : 7;
    s[1] = 15-id;
    s[2] = uint8_t(x);
    s[3] = uint8_t(x >> 8);
    s[4] = uint8_t(y);
    s[5] = uint8_t(y >> 8);
  }
  return b;
}

struct Host {
  uint32_t ms = UINT32_MAX-12;
  CoverService cover{};
  CoverHidState state{};
  PollPlan poll{};
  bool useTrackpad = true;
  uint8_t fail = 0;
  std::vector<Bytes> events, commands;
  Host() { poll.reset(true); cover.begin(ms); }
  uint32_t now() const { return ms; }
  bool irq() const { return false; }
  bool needsRelease() const { return state.releases.pending(); }
  bool stopping() const { return false; }
  bool caps() const { return false; }
  uint32_t touch() const { return useTrackpad ? 1 : 0; }
  uint32_t light() const { return 101; }
  bool micLight() const { return false; }
  bool recover() { return true; }
  void release() { state.release(this, ms); }
  void connected(bool value) { if (!value) state.wake = {}; }
  I2cStatus read(uint8_t *) { assert(false); return I2cStatus::busBusy; }
  I2cStatus write(ControlCommand c) {
    assert(validRuntimeCommand(c.cmd,c.value));
    Bytes wire(67,0x55);
    buildRuntimeCommand(c.cmd,c.value,wire.data());
    commands.push_back(wire);
    return I2cStatus::ok;
  }
  bool submit(const uint8_t *p, unsigned length) {
    if (*p == fail) { fail = 0; return false; }
    events.emplace_back(p,p+length);
    return true;
  }
  bool submitKeyboard(const uint8_t *p) { return submit(p,kCoverKeyboardReportBytes); }
  bool submitConsumer(const uint8_t *p) { return submit(p,kCoverConsumerReportBytes); }
  bool submitTrackpadBatch(const MtBatch &mt) {
    for (unsigned i=0; i<mt.count; ++i)
      if (!submit(mt.data[i],mt.length[i])) return false;
    return true;
  }
  void input(FrameInput &f, uint32_t t) { state.dispatch(f,t,*this,useTrackpad); }
  void feed(const Raw &f) {
    assert(!needsRelease());
    assert(cover.step(*this,poll,f.data()));
    ms += 4;
  }
};

void controls() {
  struct Golden { uint8_t cmd, value, tx, echo, queued; };
  constexpr Golden controls[] = {
    {0x21,1,0x5a,0x2e,0x1e}, {0x23,50,0x8d,0x61,0x20},
    {0x25,1,0x5e,0x32,0x22}, {0x2e,0xfd,0x63,0x37,0x2b},
    {0x2e,0xf3,0x59,0x2d,0x2b},
  };
  for (auto v : controls) {
    Bytes expected{0x4c,0x32,0,0x4e,0x31,0x80,0x38,v.cmd,1,v.value,v.tx};
    expected.resize(67);
    Bytes output(67,0xff);
    buildRuntimeCommand(v.cmd,v.value,output.data());
    assert(output == expected);
    Bytes echo{0x22,0x31,0x38,0x80,v.cmd,1,v.value,v.echo};
    Bytes ack{0x22,0x31,0x38,0x80,0xf0,2,v.cmd,0,v.queued};
    echo.resize(16);
    ack.resize(16);
    auto f = transfer({ack,echo,echo,ack});
    auto r = parseFrame(f.data(),nullptr);
    assert(r.usable() && r.reports == 4 && r.vendor.replyCount == 4);
    for (unsigned i=0; i<4; ++i) {
      auto reply = r.vendor.replies[i];
      const bool effect = i==1 || i==2;
      assert(reply.kind == (effect ? ReplyKind::effect : ReplyKind::bridge));
      assert(reply.cmd == v.cmd && reply.value == (effect ? v.value : 0));
    }
    // A bad final inner checksum must withhold even the valid prefix.
    ack[8] ^= 1;
    Host h;
    h.feed(transfer({ready(),echo,ack}));
    assert(h.cover.badFrames == 1 && h.commands.empty() && !h.cover.attached);
    assert(!h.cover.controls.effects && !h.cover.controls.forwarded);
  }
  Host h;
  h.feed(transfer({}));
  assert(h.commands.size() == 1 && h.commands[0][7] == 0xa1 && h.commands[0][10] == 0xda);
  h.feed(transfer({ready()}));
  h.feed(transfer({}));
  h.feed(transfer({}));
  assert(h.commands.size() == 4 && h.commands[1][7] == 0x25 && h.commands[2][7] == 0x2e);
  assert(h.commands[2][9] == 0xfc && h.commands[3][7] == 0x21 && h.commands[3][9] == 1);
  assert(h.cover.controls.written == 7 && !h.cover.controls.observed);
  Bytes e1{0x22,0x31,0x38,0x80,0x25,1,1,0x32};
  Bytes e2{0x22,0x31,0x38,0x80,0x2e,1,0xfc,0x36};
  Bytes e3{0x22,0x31,0x38,0x80,0x21,1,1,0x2e};
  Bytes ack{0x22,0x31,0x38,0x80,0xf0,2,0x2e,0,0x2b};
  for (auto *e : {&e1,&e2,&e3,&ack}) e->resize(16);
  h.feed(transfer({e3,ack,e1,e2}));
  assert(h.cover.controls.confirmed == 7 && h.cover.controls.observed == 7);
  assert(h.cover.controls.forwarded == 1 && !h.cover.controls.waiting);
  for (unsigned n=0; n<100; ++n) h.feed(transfer({}));
  assert(h.commands.size() == 4 && h.cover.validated && !h.cover.controls.timeouts);
}

void reports() {
  Host h;
  h.feed(transfer({media(0x70,0x6f),key(4),key(0),media(0,0)}));
  assert((h.events == std::vector<Bytes>{media(0x70,0x6f), key(4), key(0), media(0,0)}));
  assert(!h.state.keys.hasHeldInput());
  h.events.clear();
  h.feed(transfer({key(4),key(1),key(0),key(9)}));
  assert((h.events == std::vector<Bytes>{key(4),key(0),key(9)}));
  h.feed(transfer({media(0x70,0x6f),relative()}));
  h.state.wake.arm(h.state.keys,h.state.lastButtons);
  h.release();
  assert(!h.state.keys.hasHeldInput() && !h.state.pointer.buttons);
  h.events.clear();
  auto same = relative();
  same[1] = 17;
  h.feed(transfer({media(0x6f,0x70),key(9),same}));
  same[1] = 1;
  assert((h.events == std::vector<Bytes>{media(0,0),key(0),same}));
  h.feed(transfer({media(0x70,0xcd)}));
  assert(h.events.back() == media(0xcd,0));
  h.feed(transfer({media(0,0),key(0)}));
  h.feed(transfer({media(0,0x70),key(9)}));
  assert(h.events[h.events.size()-2] == media(0x70,0) && h.events.back() == key(9));
  auto tail = scan(3,700);
  tail[9] = tail[3];
  const size_t old = h.events.size();
  h.feed(transfer({key(20),tail}));
  assert(h.cover.badFrames == 1 && !h.state.keys.hasHeldInput());
  assert(h.events.size() == old+3 && h.events[old] == key(0) && h.events[old+1] == media(0,0));
  assert(h.events.back() == Bytes({2,0,0,0,0,0,0,0}));

  Host asleep;
  asleep.feed(transfer({key(7),media(0x70,0x6f)}));
  asleep.state.wake.arm(asleep.state.keys,0);
  asleep.release();
  asleep.cover.begin(asleep.ms);
  auto removed = ready();
  removed[9] = 0;
  removed[19] = 0xbb;
  asleep.feed(transfer({removed}));
  asleep.events.clear();
  asleep.feed(transfer({ready(),key(7),media(0x70,0x6f)}));
  assert((asleep.events == std::vector<Bytes>{key(7),media(0x70,0x6f)}));
}

void trackpad() {
  Host h;
  h.feed(transfer({scan(2,700),scan(2,751,true),key(4),key(0)}));
  const Bytes wheel{2,0,0,0,0,0,0xff,0xff};
  assert((h.events == std::vector<Bytes>{wheel,key(4),key(0)}));
  h.events.clear();
  h.feed(transfer({scan(2,803),scan(2,855),relative(),media(0x70,0x6f)}));
  assert((h.events == std::vector<Bytes>{relative(),media(0x70,0x6f)}));
  h.release();
  h.events.clear();
  MtBatch lift{};
  h.state.pointer.request(true,h.now(),lift);
  h.feed(transfer({relative(),scan(3,800),scan(3,851,true)}));
  assert(h.events.size() == 2 && h.state.pointer.mt.activeContacts() == 3);
  for (unsigned i=0;i<2;++i) {
    const auto &r = h.events[i];
    assert(r[0] == 0x31 && r.size() == 4 + 3*9);
    for (unsigned s=0;s<3;++s) {
      assert((r[7+s*9] >> 5) == (i ? 4 : 3));
      assert((r[12+s*9]&15) == (h.events[0][12+s*9]&15));
    }
  }
  h.feed(transfer({scan(3,851,false,true)}));
  assert(h.events.size() == 4 && h.events.back().size() == 4);
  assert(!h.state.pointer.mt.activeContacts());
  // Rotate slot order while holding a steady three-finger group.
  h.events.clear();
  for (unsigned i=0; i<10000; ++i) {
    auto current = scan(3,700+(i%600),i&1);
    h.feed(transfer({current}));
    assert(h.events.back().size() == 31 && h.state.pointer.mt.activeContacts() == 3);
    for (unsigned j=0; j<3; ++j) {
      assert((h.events.back()[7+j*9]>>5) == (i ? 4 : 3));
      assert(h.events.back()[12+j*9] == h.events.front()[12+j*9]);
    }
  }
  h.release();
  assert(!h.state.pointer.mt.activeContacts() && h.events.back().size() == 4);
  Host disabled;
  disabled.useTrackpad = false;
  disabled.feed(transfer({key(4),scan(1,800),relative(),media(0xe9,0)}));
  assert((disabled.events == std::vector<Bytes>{key(4),media(0xe9,0)}));
}

Bytes response(uint8_t cmd, uint8_t value, bool bridge = false) {
  Bytes p{0x22,0x31,0x38,0x80,uint8_t(bridge ? 0xf0 : cmd),uint8_t(bridge ? 2 : 1)};
  if (bridge) p.push_back(cmd);
  p.push_back(value);
  p.push_back(checksum(p.data(),p.size()));
  p.resize(16);
  return p;
}

// Same HID delivery path with a pending transfer whose IRQ pulse was missed.
struct QuietCover : Host {
  Raw next = transfer({});
  unsigned reads = 0;
  void setup(bool native) {
    ms = UINT32_MAX - 30u;
    cover.begin(ms);
    MtBatch lift{};
    state.pointer.request(native,now(),lift);
    feed(transfer({ready()}));
    feed(transfer({response(0x25,1)}));
    feed(transfer({response(0x2e,0xfc)}));
    feed(transfer({response(0x21,1)}));
    assert(cover.controls.confirmed==7 && cover.attached && !cover.controls.waiting);
  }
  I2cStatus read(uint8_t *to) {
    ++reads;
    std::memcpy(to, next.data(), next.size());
    next = transfer({});
    return I2cStatus::ok;
  }
  void tick() {
    const auto wait = cover.step(*this,poll,nullptr,state.holdsInput());
    assert(wait && wait <= PollPlan::kDetachedMs);
    ms += wait;
  }
};

void missedRelease() {
  for (unsigned endpoint=0;endpoint<6;++endpoint) {
    QuietCover h;
    h.setup(endpoint>=3);
    auto pressed = scan(1,800);
    pressed[1] = 1;
    auto modifier = key(0);
    modifier[1] = 0x08;
    const Bytes down[] = {key(4),media(0x70,0x6f),relative(),scan(3,800),pressed,modifier};
    const Bytes up[] = {key(0),media(0,0),Bytes{2,0,0,0,0,0,0,0},scan(0,0),scan(0,0),key(0)};
    const auto start = h.now();
    h.feed(transfer({down[endpoint]}));
    assert(h.state.holdsInput());
    h.next = transfer({up[endpoint]});
    while (h.now()-start < 30u) h.tick();
    assert(!h.reads && h.state.holdsInput() && h.now()-start==32);
    h.tick();
    assert(h.reads==1 && !h.state.holdsInput());
    assert(!h.state.releases.pending() && !h.cover.badFrames && !h.cover.readErrors);
  }
  QuietCover held;
  held.setup(false);
  held.feed(transfer({key(4),media(0x70,0x6f),relative()}));
  const auto t = held.now();
  while (held.now()-t < 500u) held.tick();
  // Ordinary idle does not release or repeat a held input. The shorter
  // read interval ends with the existing active window.
  assert(held.reads==10 && held.state.holdsInput() && held.events.size()==3);
  assert(!held.poll.hasLastInput);
  QuietCover movement;
  movement.setup(false);
  auto delta = relative();
  delta[1] = 0;
  movement.feed(transfer({delta}));
  for (unsigned i=0;i<45;++i) movement.tick();
  assert(!movement.state.holdsInput() && !movement.reads);
}

void disconnectReport() {
  for (bool native : {false,true}) {
    auto removed = ready();
    removed[9] = 0;
    removed[19] = 0xbb;
    const auto hint = response(0x25,2,true);
    QuietCover h;
    h.setup(native);
    h.feed(transfer({key(4),media(0x70,0x6f),native ? scan(3,800) : relative()}));
    assert(h.state.holdsInput() && !h.cover.statusQueries);
    h.feed(transfer({hint,ready()}));
    h.feed(transfer({ready(),hint}));
    assert(h.state.holdsInput() && !h.cover.statusQueries);
    h.feed(transfer({hint}));
    assert(h.cover.statusQueries==1 && h.commands.back()[7]==0xa1);
    assert(h.state.holdsInput() && h.cover.attached);
    h.next=transfer({removed,key(5)});
    const auto before = h.events.size();
    for (unsigned pass=0;pass<10 && h.cover.attached;++pass) h.tick();
    assert(!h.cover.attached && !h.state.holdsInput() && h.reads==1);
    assert(h.events[before]==key(0) && h.events[before+1]==media(0,0));
    if (native) assert(h.events.back().size()==4 && h.events.back()[0]==0x31);
    else assert(h.events.back()==Bytes({2,0,0,0,0,0,0,0}));
    const auto after=h.events.size();
    h.feed(transfer({key(5)}));
    assert(h.events.size()==after && !h.cover.attached);
    h.feed(transfer({ready(),key(6)}));
    assert(h.cover.attached && h.events.back()==key(6));
  }
}

void dropped() {
  for (uint8_t endpoint : {2,5,6,0x31}) {
    Host h;
    MtBatch lift{};
    const bool native = endpoint == 0x31;
    h.state.pointer.request(native,h.now(),lift);
    h.feed(transfer({key(4),media(0x70,0x6f),native ? scan(3,810) : relative()}));
    assert(h.state.keys.hasHeldInput());
    h.fail = endpoint;
    h.feed(transfer({key(0),media(0,0),native ? scan(0,0) : Bytes{2,0,0,0,0,0,0,0}}));
    assert(h.needsRelease() && !h.state.keys.hasHeldInput());
    assert(!h.state.pointer.buttons && !h.state.pointer.mt.activeContacts());
    assert(h.state.releases.retry(h));
    assert(h.events.back()[0] == endpoint);
    if (native) assert(h.events.back().size()==4 && !(h.events.back()[1]&1));
    else for (unsigned i=1; i<h.events.back().size(); ++i) assert(!h.events.back()[i]);
  }
}
} // namespace

int main() {
  controls();
  reports();
  trackpad();
  missedRelease();
  disconnectReport();
  dropped();
  std::puts("O81 wire-to-HID vectors, ordered input, wake, 10000 MT scans and failed endpoints passed");
}
