// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Independent scripted firmware peer: asynchronous commands, reordered PSC/FBD packets, ownership and fault injection.
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <vector>
#include <string>
#include <memory>
#include <CommonCrypto/CommonDigest.h>
#include "VideoSession.h"
#include "VideoArena.h"
#include "VideoNativeState.h"
#include "vt/PianoVideoVTContract.h"
#include "vt/PianoVideoVTSurface.h"
using namespace pianovideo;
using namespace pianovideo::session;
static unsigned failures = 0;
#define CHECK(x)                                                                                                                           \
  do {                                                                                                                                     \
    if (!(x)) {                                                                                                                            \
      std::printf("FAIL line %u: %s\n", __LINE__, #x);                                                                                     \
      ++failures;                                                                                                                          \
    }                                                                                                                                      \
  } while (0)
struct TestHw {
  uint64_t clock = 0;
  int lastStage = 0;
  bool coherent = true;
  unsigned cleans = 0;
  std::string log;
  void barrier() {}
  bool dmaCoherent() const { return coherent; }
  void cleanToPoc(const volatile void *, uint64_t) { ++cleans; }
  void stage(int n, const char *) { lastStage = n; }
  void sleepMs(unsigned n) { clock += uint64_t(n) * 1000; }
  uint64_t nowUs() { return clock; }
  void note(const char *fmt, ...)
  {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    log += "PianoVideo: ";
    log += b;
    log += '\n';
    if (std::getenv("VIDEO_SESSION_ECHO"))
      std::printf("PianoVideo: %s\n", b);
  }
  void hashActive(const volatile uint8_t *base, uint32_t codedW, uint32_t codedH, uint32_t cropL, uint32_t cropT,
                  uint32_t dispW, uint32_t dispH, char hash[65])
  {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    activeRows(base, codedW, codedH, cropL, cropT, dispW, dispH, [&](const uint8_t *p, unsigned n) { CC_SHA256_Update(&ctx, p, n); });
    uint8_t h[32];
    CC_SHA256_Final(h, &ctx);
    hexDigest(h, hash);
  }
  void hashActive(const volatile uint8_t *base, char hash[65])
  {
    hashActive(base, 320, 240, 0, 0, 320, 240, hash);
  }
};
struct TestOps {
  bool fault = false, watchdog = false;
  uint32_t rd(uint64_t pa) { return pa == kIris + kWrapperIntrStatus ? (watchdog ? 8 : 0) : (fault && (pa & 4095) == vsmmu::kFsr ? 2 : 0); }
};
struct Peer {
  TestHw hw;
  TestOps ops;
  vsmmu::Plan plan;
  hfi::Mem mem;
  hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords] = {}, rx[hfi::kBufferWords] = {};
  struct {
    volatile uint8_t *arena = nullptr;
  } dma;
  struct {
    uint32_t fsr = 0;
  } rep;
  unsigned watchdogSamples = 0, watchdogSeen = 0, rxEvents = 0;
  unsigned n = 4, inputCount = 0, dpbs = 0, partial = 0, releaseCount = 0, stops = 0, closes = 0, hostErrors = 0;
  uint32_t activeSid = 0;
  uint64_t expectedToken = kTimestamp;
  std::vector<uint8_t> expectedInput = std::vector<uint8_t>(kAccessUnit, kAccessUnit + sizeof kAccessUnit);
  bool dropPsc = false, badPixels = false, badPsc = false, badRelease = false, dropClose = false, dropStop = false, dropLast = false,
       dropDrainAck = false;
  bool wrongTimestamp = false, wrongIova = false, corrupt = false, sessionError = false, readonly = false, late = false,
       systemError = false;
  bool opened = false, input = false, raw = false, resumed = false;
  std::vector<uint32_t> uc;
  std::vector<uint8_t> arena;
  std::vector<std::vector<uint32_t>> raws, pendingReleases;
  std::vector<uint32_t> traceTypes, comvSizes, comvCounts, headers, packets;
  Peer() : uc(kUcBytes / 4), arena(kArenaBytes, 0)
  {
    mem.uc = uc.data();
    dma.arena = arena.data();
    hfi::initQueues(mem);
    plan.bank = 3;
    plan.pages = 128;
  }
  static std::vector<uint32_t> packet(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const std::vector<uint32_t> &v = {})
  {
    std::vector<uint32_t> p = {uint32_t(32 + 4 * v.size()), type, flags, payload, port, 0xeeee, 0, 0};
    p.insert(p.end(), v.begin(), v.end());
    return p;
  }
  void reply(std::vector<std::vector<uint32_t>> packets, uint32_t sid = 0)
  {
    std::vector<uint32_t> b = {32, sid ? sid : activeSid, 0xdddd, 0, 0, 0, 0, uint32_t(packets.size())};
    for (const auto &p : packets)
      b.insert(b.end(), p.begin(), p.end());
    b[0] = uint32_t(4 * b.size());
    CHECK(hfi::write(mem, hfi::kMsgq, b.data(), b[0], [] {}) == 0);
  }
  void packetTrace(const char *, unsigned, const uint32_t *, unsigned) {}
  void drainDebug() {}
  int send(unsigned bytes, const char *)
  {
    // Exercise the real ring, including wrap. The peer consumes it before responding, like the firmware owner.
    CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
    uint32_t data[hfi::kBufferWords], size = 0;
    CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &size, [] {}) == 0);
    CHECK(size == bytes);
    CHECK(data[7] == 1 && data[0] == bytes);
    const uint32_t *p = data + 8;
    const uint32_t type = p[1], flags = p[2], port = p[4], payload = p[3];
    headers.push_back(data[2]);
    packets.push_back(p[5]);
    traceTypes.push_back(type);
    if (type == 0x01000003) {
      CHECK(!data[1] && port == 0 && flags == 3 && payload == 1 && p[8] != 0);
      activeSid = p[8];
      opened = true;
      return 0;
    }
    CHECK(opened && data[1] == activeSid);
    if (type == 0x01000005) {
      CHECK(flags == 3 && payload == 0);
      if (port == 1)
        input = true;
      else
        raw = true;
      return 0;
    }
    if (type == 0x01000008) {
      CHECK(port == 1 && flags == 3 && payload == 1 && p[8] == 0x0100000c && releaseCount == 5);
      resumed = true;
      for (const auto &b : pendingReleases)
        reply({packet(0x01000009, 0, 1, 5, b)});
      pendingReleases.clear();
      return 0;
    }
    if (type == 0x03000193)
      comvCounts.push_back(p[8]);
    if (type == 0x01000009) {
      CHECK(payload == 5 && p[0] == 96);
      std::vector<uint32_t> b(p + 8, p + 24);
      const uint32_t bt = b[0];
      CHECK((b[10] & 0x200) != 0 && b[3] == 0 && b[4] == 0 && b[6] == 0);
      CHECK(b[2] >= 0x80400000 && uint64_t(b[2]) + b[5] <= 0x84400000);
      if (b[10] & 1) {
        CHECK(flags == 3);
        ++releaseCount;
        b[10] = badRelease ? 0 : 1;
        pendingReleases.push_back(b);
        return 0;
      }
      CHECK(flags == 1);
      if (bt == 10)
        comvSizes.push_back(b[5]);
      if (bt == 5) {
        CHECK(b[5] == 196608);
        ++partial;
      }
      if (bt == 6) {
        CHECK(raw && resumed && b[5] == 155648);
        ++dpbs;
      }
      if (bt == 2) {
        CHECK(raw && resumed && b[5] == 147456 && b[7] == 0);
        raws.push_back(b);
      }
      if (bt == 1) {
        CHECK(input && !raw && b[5] == 7077888 && b[7] == expectedInput.size() && b[8] == uint32_t(expectedToken) && b[9] == uint32_t(expectedToken >> 32));
        CHECK(std::memcmp(arena.data() + b[2] - kArenaBase, expectedInput.data(), expectedInput.size()) == 0);
        ++inputCount;
        b[7] = 0;
        b[8] = b[9] = 0; // input completion metadata is not an echoed-timestamp contract; RAW is correlated strictly
        reply({packet(type, 0, 1, 5, b)});
        if (!dropPsc)
          reply({packet(0x0100000c, 0, 1, 0), packet(0x03000103, 0, 1, 1, {badPsc ? 0x01400100u : 0x014000f0u}),
                 packet(0x03000105, 0, 1, 13, {0, 0}), packet(0x0300010f, 0, 1, 1, {0x00080008}), packet(0x03000120, 0, 1, 1, {1}),
                 packet(0x03000124, 0, 1, 1, {n}), packet(0x03000128, 0, 1, 1, {2}), packet(0x03000107, 0, 1, 1, {0}),
                 packet(0x03000108, 0, 1, 1, {4}), packet(0x03000155, 0, 1, 1, {0x14000003})});
      }
      return 0;
    }
    if (type == 0x01000007) {
      CHECK(port == 1 && flags == 7 && raw && resumed && inputCount == 1 && dpbs == n && raws.size() == (n < 2 ? 2 : n));
      if (!dropDrainAck)
        reply({packet(type, 1, 1, 0)});
      auto b = raws.back();
      b[7] = 147456;
      b[8] = wrongTimestamp ? 42 : uint32_t(expectedToken);
      b[9] = uint32_t(expectedToken >> 32);
      b[10] = readonly ? 0x10 : 0;
      uint8_t *base = arena.data() + b[2] - kArenaBase;
      for (unsigned y = 0; y < 240; ++y)
        for (unsigned x = 0; x < 320; ++x)
          base[y * 384 + x] = 64;
      for (unsigned y = 0; y < 120; ++y)
        for (unsigned x = 0; x < 320; x += 2) {
          base[98304 + y * 384 + x] = 96;
          base[98304 + y * 384 + x + 1] = 160;
        }
      if (badPixels)
        base[0] = 0;
      if (wrongIova)
        b[2] += 4096;
      std::vector<std::vector<uint32_t>> ps = {packet(0x01000009, 0, 2, 5, b), packet(0x03000162, 0, 2, 1, {1})};
      if (corrupt)
        ps.push_back(packet(0x06000002, 2, 2, 0));
      if (sessionError)
        ps.push_back(packet(0x04000001, 4, 0, 0));
      if (systemError)
        ps.push_back(packet(0x05000001, 8, 0, 0));
      reply(ps);
      if (!dropLast) {
        b = raws.front();
        b[10] = 0x10000000;
        reply({packet(0x01000009, 0, 2, 5, b)});
      }
      return 0;
    }
    if (type == 0x01000006) {
      CHECK(flags == 7);
      ++stops;
      if (!dropStop)
        reply({packet(type, 1, port, 0)});
      return 0;
    }
    if (type == 0x01000004) {
      CHECK(flags == 7 && !port);
      ++closes;
      if (!dropClose) {
        reply({packet(type, 1, 0, 0)});
        if (late)
          reply({packet(0x03000162, 0, 2, 1, {1})});
      }
      return 0;
    }
    // Verify every payload category of the pinned property/subscription contract independently of the implementation's builder.
    if (type == 0x0100000b) {
      CHECK(flags == 3 && payload == 11 && (p[8] == 1 || p[8] == 2));
    } else {
      CHECK(type > 0x03000000 && type < 0x03ffffff && flags == 0);
    }
    return 0;
  }
};
static void layoutTests()
{
  Layout l;
  CHECK(l.init());
  CHECK(l.used == 141 && l.bytes == 56623104 && l.bytes < kArenaBytes);
  CHECK(scratchBytes(1, 4) == 172544 && scratchBytes(1, 64) == 2753024);
  std::vector<uint64_t> words(vsmmu::kSessionTablePages * 512), pages(kArenaPages), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = 0x900000000ull + uint64_t((i * 7907) % kArenaPages) * 4096;
  for (unsigned i = 0; i < uc.size(); ++i)
    uc[i] = 0x8d0000000ull + uint64_t(i) * 4096;
  vsmmu::Tables t{words.data(), 0x8e0000000ull, vsmmu::kSessionTablePages};
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), 0x8e1000000ull));
  CHECK(buildArena(t, l, pages.data()));
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    CHECK(vsmmu::walk(t, b.iova() + b.capacity - 1) == pages[(b.off + b.capacity - 1) / 4096] + ((b.capacity - 1) & 4095));
    CHECK(vsmmu::walk(t, b.iova() + ((b.capacity + 16383) & ~16383u)) == 0);
  }
  CHECK(vsmmu::walk(t, kIovaBase + kUcRegionBytes - 1) == 0x8e1000fffull);
  CHECK(vsmmu::walk(t, kArenaBase - 1) == 0);
  CHECK(vsmmu::walk(t, kArenaBase + kArenaBytes) == 0);
  auto original = pages[0];
  pages[0] = 1;
  CHECK(!buildArena(t, l, pages.data()));
  pages[0] = original;
  // Non-contiguous table pages + mixed low-DDR and high-DDR arena pages must build and walk cleanly.
  std::vector<uint64_t> scattered(vsmmu::kSessionTablePages);
  for (unsigned i = 0; i < vsmmu::kSessionTablePages; ++i)
    scattered[i] = (i & 1) ? (0x82100000ull + uint64_t(i) * 0x3000ull) : (0x8e2000000ull + uint64_t(i) * 0x5000ull);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = (i & 1) ? (0x85000000ull + uint64_t((i * 17) % 1024) * 4096ull) : (0x910000000ull + uint64_t((i * 31) % 1024) * 4096ull);
  t.pa = scattered[0];
  t.pagePas = scattered.data();
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), 0x82000000ull));
  CHECK(buildArena(t, l, pages.data()));
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    CHECK(vsmmu::walk(t, b.iova() + b.capacity - 1) == pages[(b.off + b.capacity - 1) / 4096] + ((b.capacity - 1) & 4095));
  }
  CHECK(vsmmu::walk(t, kIovaBase + kUcRegionBytes - 1) == 0x82000fffull);
  CHECK(vsmmu::walk(t, kArenaBase + kArenaBytes) == 0);
  // Capacity, geometry and count boundaries fail before any DMA use.
  Psc p;
  CHECK(p.supported());
  p.n = 0;
  CHECK(!p.supported());
  p.n = 65;
  CHECK(!p.supported());
  p.n = 64;
  CHECK(p.supported());
  p.crop[1] = 1;
  CHECK(!p.supported());
}
static void happy(unsigned n)
{
  Peer p;
  p.n = n;
  p.readonly = true;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  CHECK(s.run() == 0);
  CHECK(!s.r.error && !s.r.close && s.r.closed && s.r.checksum && s.r.decoded == 1);
  CHECK(s.r.etb == 1 && s.r.ebd == 1 && s.r.psc == 1 && s.r.releases == 5 && s.r.last && s.r.drainAck);
  CHECK(p.partial == 2 && p.dpbs == n && p.inputCount == 1 && p.stops == 2 && p.closes == 1 && p.hw.clock < 5000000);
  CHECK(p.comvCounts == std::vector<uint32_t>({4, n}));
  CHECK(p.comvSizes == std::vector<uint32_t>({172544, 43008 * n + 512}));
  CHECK(l.find(Raw, n < 2 ? 1 : n - 1)->readonly);
  CHECK(l.find(Bin, 0)->released && l.find(Bin, 1)->queued);
  CHECK(l.find(Bin, 0)->iova() != l.find(Bin, 1)->iova());
  for (unsigned i = 0; i < p.headers.size(); ++i) {
    CHECK(p.headers[i] == i);
    CHECK(p.packets[i] == i);
  }
}
static void negative(unsigned kind)
{
  Peer p;
  Layout l;
  CHECK(l.init());
  switch (kind) {
  case 0:
    p.dropPsc = true;
    break;
  case 1:
    p.badPixels = true;
    break;
  case 2:
    p.n = 65;
    break;
  case 3:
    p.badPsc = true;
    break;
  case 4:
    p.badRelease = true;
    break;
  case 5:
    p.dropClose = true;
    break;
  case 6:
    p.dropStop = true;
    break;
  case 7:
    p.dropLast = true;
    break;
  case 8:
    p.wrongTimestamp = true;
    break;
  case 9:
    p.wrongIova = true;
    break;
  case 10:
    p.corrupt = true;
    break;
  case 11:
    p.sessionError = true;
    break;
  case 12:
    p.ops.fault = true;
    break;
  case 13:
    p.ops.watchdog = true;
    break;
  case 14:
    p.late = true;
    break;
  case 15:
    p.systemError = true;
    break;
  case 16:
    p.dropDrainAck = true;
    break;
  }
  SelfTest<Peer> s(p, l);
  CHECK(s.run() != 0);
  CHECK(s.r.error && p.hw.clock <= 8000000);
  CHECK(!s.r.checksum || kind == 5 || kind == 6 || kind == 7 || kind == 14 || kind == 16);
  // Failure never frees a buffer/arena, even after an unacknowledged STOP/CLOSE. Only ownership flags change on RELEASE_DONE.
  CHECK(p.dma.arena == p.arena.data());
  CHECK(l.find(Bitstream, 0)->capacity == 7077888);
  CHECK(p.hw.log.find("V4 PSC-raw resolution ") != std::string::npos);
  if (kind == 11)
    CHECK(s.r.errorType == 0x04000001);
  if (kind == 15)
    CHECK(s.r.error == kErrSysError);
  if (kind == 4)
    CHECK(l.find(Bin, 0)->pendingRelease && !l.find(Bin, 0)->released);
  if (kind == 5)
    CHECK(!s.r.closed && s.r.close != 0);
  // shutdown() must NOT overwrite piano_video_stage (o.hw.stage) once r.error != 0.
  CHECK(p.hw.lastStage == 60 + int(s.r.failedStage));
}
static void malformed()
{
  Peer p;
  Layout l;
  CHECK(l.init());
  SelfTest<Peer> s(p, l);
  s.deadline = 100000;
  auto pkt = Peer::packet(0x03000162, 0, 2, 1, {1});
  std::vector<uint32_t> b = {68, kSessionId, 0, 0, 0, 0, 0, 1};
  b.insert(b.end(), pkt.begin(), pkt.end());
  CHECK(s.validate(b.data(), 68));
  for (unsigned i = 0; i < 68; ++i)
    CHECK(!s.validate(b.data(), i));
  auto bad = b;
  bad[7] = 0;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[8] = 35;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[11] = 13;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[12] = 3;
  CHECK(!s.validate(bad.data(), 68));
  bad = b;
  bad[1] = 42;
  CHECK(s.receive(bad.data(), 68) != 0);
  // Wrong bank/offset/session, duplicate buffer return and unsanctioned release cannot mutate a live entry.
  Peer q;
  SelfTest<Peer> u(q, l);
  u.deadline = 100000;
  u.rawStarted = true;
  auto &raw = *l.find(Raw, 0);
  raw.queued = true;
  std::vector<uint32_t> v = {2, 0, raw.iova(), 0, 0, 147456, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
  auto bp = Peer::packet(0x01000009, 0, 2, 5, v);
  std::vector<uint32_t> bb = {128, kSessionId, 0, 0, 0, 0, 0, 1};
  bb.insert(bb.end(), bp.begin(), bp.end());
  CHECK(u.receive(bb.data(), 128) != 0 && !raw.released);
}
static void nativeTests()
{
  // Unlike the fixed V4 fixture, the native worker consumes a copied, normalized
  // external AU and correlates both words of an arbitrary caller token. Holding
  // the descriptor does not STOP/CLOSE or change any DMA ownership flags.
  for (uint64_t token : {0x1020304050607080ull, 0x55ull}) {
    Peer p; p.n = 9;
    uint8_t sample[252], normalized[287];
    vtwire::put32(sample, 248); memcpy(sample + 4, kAccessUnit + 38, 248);
    CHECK(vtcontract::normalize(sample, sizeof sample, normalized, sizeof normalized) == sizeof normalized);
    p.expectedInput.assign(normalized, normalized + sizeof normalized); p.expectedToken = token;
    Layout l; CHECK(l.init()); SelfTest<Peer> tx(p, l);
    CHECK(tx.nativeInput(0x56351234, normalized, sizeof normalized, token));
    CHECK(tx.transaction() == 0 && tx.r.decoded == 1 && tx.r.drainAck && tx.r.last);
    CHECK(p.activeSid == 0x56351234 && p.stops == 0 && p.closes == 0);
    CHECK(tx.r.rawIndex < 9 && tx.r.rawBytes == kRawBytes);
    CHECK(!tx.nativeInput(0x56350002, normalized, sizeof normalized, token + 1));
    CHECK(tx.shutdown() == 0 && p.closes == 1 && p.stops == 2);
    CHECK(p.dma.arena == p.arena.data()); // only the PAS/domain owner may free it
  }
  // Descriptor loan/worker lifetime and failed-quiesce fencing: neither close
  // while decoding nor close while a consumer holds RAW can free the owner.
  native::State st; uint32_t sid = 0, other = 0;
  CHECK(st.acquire(&sid) == 0 && sid != kSessionId);
  CHECK(st.acquire(&other) == -16 && st.begin(sid + 1, 44) == -22);
  CHECK(st.begin(sid, 0xdeadbeef01234567ull) == 0);
  CHECK(st.closing(sid) == -16); st.decoded(0);
  CHECK(st.closing(sid) == -16 && st.begin(sid, 8) == -45);
  CHECK(st.release(sid, 7) == -22 && st.release(sid, 0xdeadbeef01234567ull) == 0);
  CHECK(st.release(sid, 0xdeadbeef01234567ull) == -22 && st.finish(sid) == 0);
  CHECK(st.closing(sid) == 0); st.closed(false);
  const auto old = sid; CHECK(st.acquire(&sid) == 0 && sid != old);
  CHECK(st.begin(sid, 8) == 0); st.decoded(-5);
  CHECK(st.finish(sid) == -5 && st.closing(sid) == 0); st.closed(true);
  CHECK(st.phase == native::Phase::Poisoned && st.acquire(&sid) == -16);
  native::State preInput; CHECK(preInput.acquire(&sid) == 0 && preInput.closing(sid) == 0);
  preInput.closed(false); CHECK(preInput.acquire(&other) == 0 && other != sid);
}
static void dynamicMultiCodecTests()
{
  Layout l640;
  CHECK(l640.init(Codec::Av1, 640, 368, 16, 2097152u));
  CHECK(l640.used == 45 && l640.bytes <= l640.arenaBytes && l640.arenaBytes <= kMaxArenaBytes);
  CHECK(l640.find(Persist, 0)->capacity >= 2097152u);
  CHECK(l640.find(Raw, 0)->capacity >= nv12Bytes(640, 368));
  Layout l4k;
  CHECK(l4k.init(Codec::Hevc, 3840, 2160, 12));
  CHECK(l4k.arenaBytes <= kMaxArenaBytes && l4k.bytes <= l4k.arenaBytes);
  CHECK(l4k.arenaPages / 512 + 4 <= vsmmu::kMaxSessionTablePages);
  std::vector<uint64_t> words(l640.tablePages * 512), pages(l640.arenaPages), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = 0x900000000ull + uint64_t(i) * 4096;
  for (unsigned i = 0; i < uc.size(); ++i)
    uc[i] = 0x8d0000000ull + uint64_t(i) * 4096;
  vsmmu::Tables t{words.data(), 0x8e0000000ull, l640.tablePages};
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), 0x8e1000000ull));
  CHECK(buildArena(t, l640, pages.data()));
  const auto *r0 = l640.find(Raw, 0);
  CHECK(vsmmu::walk(t, r0->iova() + r0->capacity - 1) == pages[(r0->off + r0->capacity - 1) / 4096] + ((r0->capacity - 1) & 4095));
  Psc p;
  p.resolution = (640u << 16) | 368u;
  p.crop[0] = 0;
  p.crop[1] = 8;
  CHECK(p.codedW() == 640 && p.codedH() == 368 && p.dispW() == 640 && p.dispH() == 360);
}
static void vp9InitResAndComvSkipTest()
{
  Peer p;
  p.n = 4;
  Layout l;
  CHECK(l.init(Codec::Vp9, 3840, 2160, 9));
  SelfTest<Peer> s(p, l);
  s.codec = Codec::Vp9;
  s.expectedWidth = 3840;
  s.expectedHeight = 2160;
  s.expectedCodedW = 3840;
  s.expectedCodedH = 2160;
  s.expectedProfile = 0;
  s.expectedLevel = 9;
  s.expectedBitDepth = 8;
  s.deadline = 100000;
  // Verify scratch() skips COMV_BUF_COUNT (0x03000193) when comvBytesFor == 0 (VP9).
  CHECK(comvBytesFor(Codec::Vp9, 3840, 2160, 4) == 0u);
  // Verify transaction() sends 128x128 initRes sentinel for VP9 (matching AV1) and skips COMV_BUF_COUNT.
  struct Vp9Peer : Peer {
    uint32_t seenInitRes = 0;
    bool seenComvCount = false;
    int send(unsigned bytes, const char *)
    {
      CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
      uint32_t data[hfi::kBufferWords], size = 0;
      CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &size, [] {}) == 0);
      const uint32_t *p = data + 8;
      const uint32_t type = p[1], port = p[4];
      if (type == 0x01000003 && p[0] >= 36) activeSid = p[8];
      if (type == 0x03000103 && port == 1 && p[0] >= 36) seenInitRes = p[8];
      if (type == 0x03000193) seenComvCount = true;
      return 0;
    }
  } vp;
  vp.dropPsc = true;
  SelfTest<Vp9Peer> vs(vp, l);
  vs.codec = Codec::Vp9;
  vs.expectedWidth = 3840;
  vs.expectedHeight = 2160;
  vs.expectedCodedW = 3840;
  vs.expectedCodedH = 2160;
  vs.expectedProfile = 0;
  vs.expectedLevel = 9;
  vs.expectedBitDepth = 8;
  std::vector<uint8_t> vp9Au(16, 0x80u);
  vs.accessUnit = vp9Au.data();
  vs.accessUnitBytes = uint32_t(vp9Au.size());
  vp.arena.resize(l.arenaBytes, 0);
  vp.dma.arena = vp.arena.data();
  vs.deadline = 100000;
  (void)vs.transaction();
  CHECK(vp.seenInitRes == ((128u << 16) | 128u));
  CHECK(!vp.seenComvCount);
  // And preserve hw.stage on error during shutdown().
  const int errStage = vp.hw.lastStage;
  CHECK(vs.r.error != 0 && errStage < 60 + int(StopRaw));
  (void)vs.shutdown();
  CHECK(vs.r.stage == Finished && vp.hw.lastStage == errStage);
}
static void hevc10BitHighTierReconfigureTest()
{
  // C6 / C18 regression test: HEVC 10-bit Main10 High-Tier (tier=1) PSC must send HFI_PROP_TIER (0x03000109)
  // on Port 2 Reconfigure (previously dead loop bound i <= 9 skipped i == 10 for Codec::Hevc).
  struct HevcTierPeer : Peer {
    bool resumed = false;
    bool sentPort2P010 = false;
    bool sentPort2TierAfterResume = false;
    uint32_t port2TierVal = 0;
    int send(unsigned bytes, const char *)
    {
      CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
      uint32_t data[hfi::kBufferWords], size = 0;
      CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &size, [] {}) == 0);
      const uint32_t *p = data + 8;
      const uint32_t type = p[1], port = p[4];
      if (type == 0x01000003) {
        activeSid = p[8];
        return 0;
      }
      if (type == 0x01000008) {
        resumed = true;
        return 0;
      }
      if (type == 0x01000009 && p[8] == 1) {
        std::vector<uint32_t> b(p + 8, p + 24);
        b[7] = 0;
        b[8] = b[9] = 0;
        reply({packet(type, 0, 1, 5, b)});
        // Emit HEVC Main10 (profile=2) High-Tier (tier=1) 10-bit (0x000a000a) PSC.
        reply({packet(0x0100000c, 0, 1, 0),
               packet(0x03000103, 0, 1, 1, {0x014000f0u}),
               packet(0x03000105, 0, 1, 13, {0, 0}),
               packet(0x0300010f, 0, 1, 1, {0x000a000au}),
               packet(0x03000124, 0, 1, 1, {4u}),
               packet(0x03000107, 0, 1, 1, {2u}),
               packet(0x03000108, 0, 1, 1, {150u}),
               packet(0x03000109, 0, 1, 1, {1u}),
               packet(0x03000127, 0, 1, 1, {2u}),
               packet(0x03000155, 0, 1, 1, {0x14000003u})});
        return 0;
      }
      if (type == 0x03000101 && port == 2 && p[0] >= 36 && p[8] == 3u)
        sentPort2P010 = true;
      if (resumed && type == 0x03000109 && port == 2 && p[0] >= 36) {
        sentPort2TierAfterResume = true;
        port2TierVal = p[8];
      }
      if (type == 0x01000006 || type == 0x01000004)
        reply({packet(type, 1, port, 0)});
      return 0;
    }
  } hp;
  Layout l;
  CHECK(l.init(Codec::Hevc, 320, 240, 12, 0, 0, /*isTenBit=*/true));
  hp.arena.resize(l.arenaBytes, 0);
  hp.dma.arena = hp.arena.data();
  SelfTest<HevcTierPeer> hs(hp, l);
  hs.codec = Codec::Hevc;
  hs.expectedWidth = 320;
  hs.expectedHeight = 240;
  hs.expectedCodedW = 320;
  hs.expectedCodedH = 240;
  hs.expectedProfile = 2;
  hs.expectedLevel = 150;
  hs.expectedTier = 1;  // High-Tier Main10: must be echoed on Port 2 Reconfigure after Resume!
  hs.expectedBitDepth = 10;
  std::vector<uint8_t> hevcAu(32, 0x42u);
  hs.accessUnit = hevcAu.data();
  hs.accessUnitBytes = uint32_t(hevcAu.size());
  hs.deadline = 100000;
  (void)hs.transaction();
  CHECK(hp.resumed);
  CHECK(hp.sentPort2P010);
  CHECK(hp.sentPort2TierAfterResume && hp.port2TierVal == 1u);
}

static void routedErrorRecoveryTest()
{
  // A session-scoped error routed via another session's pump must be cleared when
  // shutdown(true, true) starts recovery so STOP/CLOSE succeed instead of aborting
  // (ref: erhai aad0393f, BSD-2-Clause-Patent).
  Peer p;
  p.n = 4;
  Layout la, lb;
  CHECK(la.init(Codec::Avc, 320, 240, 4) && lb.init(Codec::Avc, 320, 240, 4));
  SelfTest<Peer> a(p, la), b(p, lb);
  a.sessionId = 0x56360001u;
  b.sessionId = 0x56360002u;
  a.streaming = b.streaming = true;
  a.deadline = b.deadline = 100000;
  ResponseDispatcher<Peer> disp;
  CHECK(disp.attach(0, a) && disp.attach(1, b));
  b.openSent = b.inputStarted = true;
  p.opened = true;
  p.activeSid = b.sessionId;
  const unsigned stopsBefore = p.stops, closesBefore = p.closes;
  p.reply({Peer::packet(0x04000001u, 4u, 1u, 0u)}, b.sessionId);
  CHECK(a.pump() == 0);
  CHECK(b.r.error == kErrHfi && b.routedError == kErrHfi && !b.coreFatal);
  CHECK(b.sessionRecoverable());
  CHECK(b.shutdown(true, true) == 0 && b.routedError == 0 && b.r.closed);
  CHECK(p.stops == stopsBefore + 1 && p.closes == closesBefore + 1);
  // A core-fatal error (system error) refuses session recovery.
  a.fail(kErrSysError);
  CHECK(a.coreFatal && !a.sessionRecoverable());
  CHECK(a.shutdown(true, true) == kErrSysError);
  disp.detach(a);
  disp.detach(b);
}

static void coherenceAndNoOutputTests()
{
  // 1. Default kSmmuDmaCoherent is safely false until muyu live FDT confirms dma-coherent.
  CHECK(kSmmuDmaCoherent == false);

  // 2. piano-video-coherent=0 (non-coherent) invokes cleanToPoc on bitstream input, RAW queue, and hash;
  //    piano-video-coherent=1 (coherent) skips all per-frame cache maintenance.
  for (bool coherentMode : {false, true}) {
    Peer p;
    p.n = 4;
    p.hw.coherent = coherentMode;
    Layout l;
    CHECK(l.init());
    SelfTest<Peer> tx(p, l);
    CHECK(tx.run() == 0 && tx.r.decoded == 1 && tx.r.closed);
    if (coherentMode) CHECK(p.hw.cleans == 0u);
    else CHECK(p.hw.cleans >= 3u);
  }

  // 3. 0x0300016a (HFI_PROP_NO_OUTPUT) on port 1 EBD marks frame completed with noOutput=true
  //    and releaseNoOutput() retires it cleanly without touching any RAW buffer.
  {
    Peer p;
    p.n = 4;
    Layout l;
    CHECK(l.init(Codec::Av1, 320, 240, 4));
    SelfTest<Peer> tx(p, l);
    tx.streaming = true;
    tx.codec = Codec::Av1;
    tx.sessionId = 0x56360044u;
    tx.r.stage = Output;
    tx.deadline = 100000;
    CHECK(tx.ledger.accept(0x777ull) != nullptr);
    CHECK(tx.ledger.submit(0x777ull, 0u));
    auto *bs = l.find(Bitstream, 0);
    CHECK(bs != nullptr);
    bs->queued = true;
    std::vector<uint32_t> ev = {Bitstream, 0, bs->iova(), 0, 0, bs->size, 0, 0, 0x777u, 0u, 0, 0, 0, 0, 0, 0};
    p.reply({Peer::packet(0x0300016au, 0, 1, 0), Peer::packet(0x01000009u, 1, 1, 5, ev)}, tx.sessionId);
    CHECK(tx.pump() == 0);
    SelfTest<Peer>::OutputFrame out;
    CHECK(tx.popOutput(out) && out.token == 0x777ull && out.index == ~0u && out.bytes == 0u);
    CHECK(tx.releaseNoOutput(out.token) == 0 && tx.ledger.pending == 0);
  }
}

static void boundedFinishAndSurfaceLockRecoveryTests()
{
  // 1. Non-fatal single-frame deviceLockSurface(0) failure recovery during streaming decode:
  //    Frame 1 locks & copies OK; Frame 2 fails deviceLockSurface transiently -> skipped with
  //    RAW buffer cleanly released and session intact; Frame 3 locks & copies OK and closes cleanly.
  {
    Peer p;
    p.n = 4;
    Layout l;
    CHECK(l.init());
    SelfTest<Peer> tx(p, l);
    tx.streaming = true;
    tx.sessionId = 0x56360088u;
    tx.openSent = tx.inputStarted = tx.rawStarted = true;
    tx.r.stage = Output;
    tx.deadline = 100000;
    p.opened = p.input = p.raw = p.resumed = true;
    p.activeSid = tx.sessionId;

    auto deliverFrame = [&](uint64_t tok, unsigned rawIdx) {
      CHECK(tx.ledger.accept(tok) != nullptr);
      CHECK(tx.ledger.submit(tok, 0u));
      CHECK(tx.ledger.ebd(0u));
      auto *raw = l.find(Raw, rawIdx);
      CHECK(raw != nullptr);
      raw->queued = true;
      std::vector<uint32_t> rb = {Raw, rawIdx, raw->iova(), 0, 0, raw->size, 0, kRawBytes,
                                  uint32_t(tok), uint32_t(tok >> 32), 0, 0, 0, 0, 0, 0};
      p.reply({Peer::packet(0x03000162u, 0, 2, 1, {2u}), Peer::packet(0x01000009u, 0, 2, 5, rb)}, tx.sessionId);
      CHECK(tx.pump() == 0);
    };

    vtsurface::DeviceLockState dl;
    vtsurface::TransientLockPolicy policy;
    unsigned unlocks = 0;
    SelfTest<Peer>::OutputFrame out;

    // Frame 1: lock succeeds -> copy OK.
    deliverFrame(1001, 0);
    CHECK(tx.popOutput(out) && out.token == 1001 && out.bytes == kRawBytes);
    CHECK(dl.lock(true, vtsurface::kLockWrite, [](uint32_t) { return 0; }));
    policy.onSuccess();
    dl.unlock([&](uint32_t) { ++unlocks; });
    CHECK(tx.releaseOutput(out.index, out.token) == 0 && unlocks == 1u);

    // Frame 2: transient deviceLockSurface(0) failure -> skip single frame, release RAW, session stays alive!
    deliverFrame(1002, 1);
    CHECK(tx.popOutput(out) && out.token == 1002 && out.bytes == kRawBytes);
    CHECK(!dl.lock(true, vtsurface::kLockWrite, [](uint32_t) { return -536870212; }));
    dl.unlock([&](uint32_t) { ++unlocks; });
    CHECK(unlocks == 1u); // no unmatched unlock on failed lock
    CHECK(policy.onLockFailure() && policy.totalSkips == 1u && policy.consecutiveSkips == 1u);
    CHECK(tx.releaseOutput(out.index, out.token) == 0);
    CHECK(tx.r.error == 0 && tx.ledger.pending == 0 && tx.ledger.loansEmpty());

    // Frame 3: subsequent frame decodes & locks cleanly -> consecutiveSkips resets, session healthy!
    deliverFrame(1003, 2);
    CHECK(tx.popOutput(out) && out.token == 1003 && out.bytes == kRawBytes);
    CHECK(dl.lock(true, vtsurface::kLockWrite, [](uint32_t) { return 0; }));
    policy.onSuccess();
    dl.unlock([&](uint32_t) { ++unlocks; });
    CHECK(tx.releaseOutput(out.index, out.token) == 0);
    CHECK(unlocks == 2u && policy.totalSkips == 1u && policy.consecutiveSkips == 0u);
    CHECK(tx.r.error == 0 && tx.ledger.pending == 0 && tx.ledger.loansEmpty());
    CHECK(tx.shutdown() == 0 && tx.r.closed);
  }

  // 2. Bounded join-only dfin timeout & raised dfrm deferred-admission ceiling (3000 ms).
  {
    CHECK(stream::kJoinFinishTimeoutMs == 3000u);
    CHECK(stream::kDeferredAdmissionTimeoutMs == 3000u);
    CHECK(!stream::deferredAdmissionExpired(1u, 1000u + stream::kDeferredAdmissionTimeoutMs, 1000u + 900u));
    CHECK(stream::deferredAdmissionExpired(1u, 1000u + stream::kDeferredAdmissionTimeoutMs, 1000u + 3000u));
    CHECK(!stream::joinFinishExpired(true, 1000u + stream::kJoinFinishTimeoutMs, 1000u + 2999u));
    CHECK(stream::joinFinishExpired(true, 1000u + stream::kJoinFinishTimeoutMs, 1000u + 3000u));
  }
}

int main()
{
  nativeTests();
  layoutTests();
  dynamicMultiCodecTests();
  vp9InitResAndComvSkipTest();
  hevc10BitHighTierReconfigureTest();
  routedErrorRecoveryTest();
  coherenceAndNoOutputTests();
  boundedFinishAndSurfaceLockRecoveryTests();
  for (unsigned n : {1u, 4u, 7u, 64u})
    happy(n);
  for (unsigned i = 0; i < 17; ++i)
    negative(i);
  malformed();
  std::printf("V4 host: %s (scripted firmware, never hardware evidence)\n", failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}
