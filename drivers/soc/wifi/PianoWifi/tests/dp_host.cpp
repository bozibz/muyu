// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifi level 8, the data path (WifiDp.h, the level 8 parts of WifiHtt.h): the rings' registers as the chip
// reads them, the idle link list, the reorder unit's set-up, the receive ring selection message, a received MSDU read out of
// its buffer (an EAPOL frame and an Ethernet one, each delivered and its buffer posted again), the frames that must not be
// delivered (not done, errors, null data, a bad cookie, a link descriptor), the release rings' buffers given back, a frame
// sent (every field of its descriptor) and its completion, and the transmit side's limits.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. dp_host.cpp -o /tmp/dp_host && /tmp/dp_host
#include "WifiDp.h"
#include "WifiWlfw.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
static uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}

// The chip's registers: every write kept, a read gives the last value written (or what the test put there).
struct Chip {
  std::map<uint32_t, uint32_t> regs;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
};
static uint32_t chipRead(void *ctx, uint32_t address)
{
  auto &c = *static_cast<Chip *>(ctx);
  auto it = c.regs.find(address);
  return it == c.regs.end() ? 0 : it->second;
}
static void chipWrite(void *ctx, uint32_t address, uint32_t value)
{
  auto &c = *static_cast<Chip *>(ctx);
  c.regs[address] = value;
  c.writes.push_back({address, value});
}
static bool written(const Chip &c, uint32_t address) { return c.regs.count(address) != 0; }

static const uint8_t kOwn[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04};
static const uint8_t kAp[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x30};

// A received MSDU as the hardware leaves it: the descriptor's fields in the buffer, the frame after it and its padding.
static void fillRx(HttRx &rx, uint32_t cookie, const std::vector<uint8_t> &frame, uint32_t pad, uint32_t info13 = 0,
                   bool done = true, uint32_t decap = kRxDecapEthernet)
{
  uint8_t *va = rx.refillVa[cookie];
  std::memset(va, 0, kRxBufferBytes);
  put32(va + kRxDescInfo14, done ? kRxDescMsduDone : 0);
  put32(va + kRxDescInfo13, info13);
  const uint32_t info5 = (pad & kRxDescL3PadMask) << kRxDescL3PadShift | kRxDescFirstMsdu | kRxDescLastMsdu;
  va[kRxDescInfo5] = uint8_t(info5);
  va[kRxDescInfo5 + 1] = uint8_t(info5 >> 8);
  put32(va + kRxDescInfo10, uint32_t(frame.size()) & kRxDescMsduLenMask);
  put32(va + kRxDescInfo11, decap << kRxDescDecapShift);
  std::memcpy(va + kRxDescBytes + pad, frame.data(), frame.size());
}

// One REO destination entry naming refill buffer `cookie` (its address as the refill ring gave it, or a wrong one).
static void reoEntry(Dp &dp, uint32_t slot, uint64_t bus, uint32_t cookie, uint32_t length, uint32_t msdu = kDpMsduFirst | kDpMsduLast,
                     uint32_t info0 = kDpReoPushRoutingInstruction << kDpReoPushShift)
{
  uint8_t *e = dp.reo.va + slot * dp.reo.words * 4;
  std::memset(e, 0, dp.reo.words * 4);
  put32(e, uint32_t(bus));
  put32(e + 4, (uint32_t(bus >> 32) & 0xffu) | kDpRbmSw1 << 8 | cookie << 12);
  put32(e + 16, msdu | (length & kDpMsduLenMask) << kDpMsduLenShift);
  put32(e + 28, info0);
}

static std::vector<uint8_t> ethFrame(uint16_t type, uint32_t payload, uint8_t fill)
{
  std::vector<uint8_t> f(14 + payload, fill);
  std::memcpy(f.data(), kOwn, 6);
  std::memcpy(f.data() + 6, kAp, 6);
  f[12] = uint8_t(type >> 8);
  f[13] = uint8_t(type);
  return f;
}

// The raw offsets below come from kiwi_v2 HAL getters, independently of the port's descriptor constants.
static void testKiwiRx(Arena &arena, HttRx &rx, Dp &dp, const ChipIo &io, RxLayout layout, uint32_t offset)
{
  arena.used = 0;
  CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx, layout));
  if (!dp.planned) return;
  httFill(rx);
  dpProgram(dp, io);
  CHECK(dp.rxLayout == layout && rxOffsetWord(layout) == offset);
  uint8_t command[112];
  std::memset(command, 0xa5, sizeof command);
  CHECK(httBuildRxSelection(command, sizeof command, 0, dp.rxLayout) == 0);
  for (uint8_t b : command) CHECK(b == 0xa5);
  HttRing &refill = rx.ring[kHttRefill];
  refill.announced = true;
  const uint32_t before = rx.refillPosted;
  *refill.tail = 16 * 2;
  unsigned delivered = 0;
  for (unsigned i = 0; i < 16; ++i) {
    const unsigned pad = i % 4;
    const bool release = (i & 4) != 0, fits = i < 8;
    const uint32_t length = 2048 - offset - pad + (fits ? 0 : 1);
    uint8_t *va = rx.refillVa[i];
    std::memset(va, 0, 2048);
    put32(va + 48, (pad << 26) | (3u << 28));
    put32(va + 80, length);
    va[85] = 2;
    va[135] = 0x80;
    uint8_t *frame = va + offset + pad;
    frame[0] = 1;
    frame[12] = 8;
    frame[13] = 6;
    va[2047] = uint8_t(0xa0 + i);
    if (release) {
      uint8_t *entry = dp.rel3.va + dp.rel3.ours * 32;
      put32(entry, uint32_t(rx.refillBus[i]));
      put32(entry + 4, uint32_t(rx.refillBus[i] >> 32) | (6u << 8) | (i << 12));
      put32(entry + 8, 2);
      *dp.rel3.theirs = (dp.rel3.ours + 1) * 8;
    } else {
      reoEntry(dp, dp.reo.ours, rx.refillBus[i], i, length);
      *dp.reo.theirs = (dp.reo.ours + 1) * 8;
    }
    CHECK(dpPoll(dp, io, [&](uint32_t kind, const uint8_t *data, uint32_t n) {
      ++delivered;
      CHECK(fits && kind == kDpRxEthernet && data == frame && n == length);
      if (fits && data == frame && n == length) CHECK(data[n - 1] == 0xa0 + i);
    }) == 1);
    if (release) {
      const auto &rec = dp.st.rel[dp.st.relRecorded - 1];
      CHECK(rec.descRead && rec.groupAddressed == fits && rec.etherType == (fits ? 0x0806u : 0u));
    }
  }
  CHECK(delivered == 8 && dp.st.relDelivered == 4 && dp.st.rxTooLong == 8);
  CHECK(rx.refillPosted == before + 16 && !rx.returnCount);
}

// Verify httBuildRxSelection across both radios (Port vs refused Kiwi/KiwiMode4) and cross-layout offset boundary checks.
static void testRxSelectionAndLayoutPairing(Arena &arena, HttRx &rx, Dp &dp, const ChipIo &io)
{
  uint8_t msg[128];
  for (uint32_t radio = 0; radio < 2; ++radio) {
    std::memset(msg, 0xa5, sizeof msg);
    CHECK(httBuildRxSelection(msg, sizeof msg, radio, RxLayout::Port) == 72);
    CHECK(get32(msg) == (0x0cu | (radio + 1u) << 8 | 0u << 16 | 1u << 26 | 1u << 28));
    CHECK(get32(msg + 4) == kRxBufferBytes);
    CHECK(get32(msg + 8) == 0 && get32(msg + 12) == 0);
    CHECK(get32(msg + 16) == (1u << 24));
    CHECK(get32(msg + 20) == (1u << 18 | 1u << 21 | 1u << 24));
    CHECK(get32(msg + 24) == 0xdu);
    CHECK(get32(msg + 28) == 0x01100190u);
    CHECK(get32(msg + 32) == 0x00900000u);
    for (unsigned w = 9; w < 18; ++w) CHECK(get32(msg + 4 * w) == 0);
    CHECK(get32(msg + 72) == 0xa5a5a5a5u);

    // Unwritten Kiwi monitor-1.0 tail words (W12..W15, W17..W19, W21..W27) must never be fabricated by zero-fill
    // through the default Port builder.
    for (RxLayout kiwiLayout : {RxLayout::Kiwi, RxLayout::KiwiMode4}) {
      std::memset(msg, 0xa5, sizeof msg);
      CHECK(httBuildRxSelection(msg, sizeof msg, radio, kiwiLayout) == 0);
      for (uint8_t b : msg) CHECK(b == 0xa5);
    }

    // Explicit opt-in Kiwi 112 B diagnostic builder (piano-wifi-l6rxsel=2/3): exact audited W0..W11 + zeroed tail.
    for (bool mode4 : {false, true}) {
      std::memset(msg, 0xa5, sizeof msg);
      CHECK(httBuildRxSelectionKiwi(msg, 111, radio, mode4) == 0);
      for (uint8_t b : msg) CHECK(b == 0xa5);

      const uint32_t built = httBuildRxSelectionKiwi(msg, sizeof msg, radio, mode4);
      CHECK(built == 112);
      CHECK(get32(msg) == (0x0cu | (radio + 1u) << 8 | 0u << 16 | 1u << 26 | 1u << 27));
      CHECK(get32(msg + 4) == kRxBufferBytes);
      CHECK(get32(msg + 8) == 0 && get32(msg + 12) == 0);
      CHECK(get32(msg + 16) == 0x01000000u);
      CHECK(get32(msg + 20) == 0x00200000u);
      CHECK(get32(msg + 24) == 0x0000000du);
      CHECK(get32(msg + 28) == (mode4 ? 0x00000190u : 0x00000110u));
      CHECK(get32(msg + 32) == 0x00900000u);
      CHECK(get32(msg + 36) == 0 && get32(msg + 40) == 0);
      CHECK(get32(msg + 44) == 0x00000020u);
      for (unsigned w = 12; w < 28; ++w) CHECK(get32(msg + 4 * w) == 0);
      CHECK(get32(msg + 112) == 0xa5a5a5a5u);
    }
    std::memset(msg, 0xa5, sizeof msg);
    CHECK(httBuildRxSelectionMonStatusKiwi(msg, 111, radio) == 0);
    for (uint8_t b : msg) CHECK(b == 0xa5);
    CHECK(httBuildRxSelectionMonStatusKiwi(msg, sizeof msg, radio) == 112);
    CHECK(get32(msg) == (kHttMsgRxRingSelectionCfg | ((radio + 1u) << 8) | (kHttRingRxdmaMonitorStatus << 16) |
                         kHttRxSelDropThreshValid));
    CHECK(get32(msg + 4) == kRxMonStatusBufferBytes);
    CHECK(get32(msg + 44) == kHttRxSelKiwiDropThresh);
    for (unsigned w = 2; w < 28; ++w)
      if (w != 11) CHECK(get32(msg + 4 * w) == 0);
    CHECK(get32(msg + 112) == 0xa5a5a5a5u);
  }
  CHECK(httBuildRxSelectionMonStatusKiwi(msg, sizeof msg, 2) == 0);
  CHECK(httBuildRxSelectionMonStatusKiwi(nullptr, sizeof msg, 0) == 0);
  CHECK(httBuildRxSelectionKiwi(msg, sizeof msg, 2, false) == 0);
  CHECK(httBuildRxSelectionKiwi(nullptr, sizeof msg, 0, false) == 0);
  CHECK(httBuildRxSelectionForMode(msg, sizeof msg, 0, HttRxSelMode::Off) == 0);
  CHECK(httBuildRxSelectionForMode(msg, sizeof msg, 0, HttRxSelMode::Port72) == 72);
  CHECK(httBuildRxSelectionForMode(msg, sizeof msg, 0, HttRxSelMode::Kiwi112) == 112);
  CHECK(httBuildRxSelectionForMode(msg, sizeof msg, 1, HttRxSelMode::KiwiMode4) == 112);
  CHECK(rxLayoutForSelectionMode(HttRxSelMode::Off) == RxLayout::Port);
  CHECK(rxLayoutForSelectionMode(HttRxSelMode::Port72) == RxLayout::Port);
  CHECK(rxLayoutForSelectionMode(HttRxSelMode::Kiwi112) == RxLayout::Kiwi);
  CHECK(rxLayoutForSelectionMode(HttRxSelMode::KiwiMode4) == RxLayout::KiwiMode4);

  // Cross-layout pairing: a 1776 B frame (2048 - 272) fits RxLayout::Kiwi (272) but overflows RxLayout::KiwiMode4 (400).
  const uint32_t boundaryLen = kRxBufferBytes - 272u;
  for (RxLayout layout : {RxLayout::Kiwi, RxLayout::KiwiMode4}) {
    arena.used = 0;
    CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx, layout));
    if (!dp.planned) return;
    httFill(rx);
    dpProgram(dp, io);
    HttRing &refill = rx.ring[kHttRefill];
    refill.announced = true;
    *refill.tail = 4 * 2;
    uint8_t *va = rx.refillVa[0];
    std::memset(va, 0, kRxBufferBytes);
    put32(va + 48, 3u << 28);
    put32(va + 80, boundaryLen);
    va[85] = 2;
    va[135] = 0x80;
    va[272 + 12] = 0x08;
    va[272 + 13] = 0x06;
    va[kRxBufferBytes - 1] = 0x5c;
    reoEntry(dp, 0, rx.refillBus[0], 0, boundaryLen);
    *dp.reo.theirs = 8;
    unsigned delivered = 0;
    CHECK(dpPoll(dp, io, [&](uint32_t kind, const uint8_t *data, uint32_t n) {
      ++delivered;
      CHECK(layout == RxLayout::Kiwi && kind == kDpRxEthernet && data == va + 272 && n == boundaryLen);
      if (n == boundaryLen) CHECK(data[12] == 0x08 && data[13] == 0x06 && data[n - 1] == 0x5c);
    }) == 1);
    if (layout == RxLayout::Kiwi) {
      CHECK(delivered == 1 && dp.st.rxTooLong == 0);
    } else {
      CHECK(delivered == 0 && dp.st.rxTooLong == 1);
    }
  }
}

static void testReoDestinations(Arena &arena, HttRx &rx, Dp &dp, bool shadowed)
{
  arena.used = 0;
  CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx));
  if (!dp.planned) return;
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  if (shadowed) {
    uint32_t shadow[kShadowRegisters] = {};
    const auto count = shadowList(shadow, kShadowRegisters, kShadowRingsPlanned, kShadowRingsPlannedCount);
    dpBindShadow(dp, shadow, count);
  }
  httFill(rx);
  dpProgram(dp, io);
  CeRing *rings[] = {&dp.reo, &dp.reoExtra[0], &dp.reoExtra[1], &dp.reoExtra[2]};
  HttRing &refill = rx.ring[kHttRefill];
  refill.announced = true;
  const auto posted = rx.refillPosted;
  *refill.tail = 2 * 193;
  uint32_t produced[4] = {}, delivered[4] = {};
  auto enqueue = [&](unsigned index, unsigned cookie) {
    auto &r = *rings[index];
    const uint32_t slot = *r.theirs / 8;
    uint8_t *e = r.va + slot * 32;
    std::memset(e, 0, 32);
    put32(e, uint32_t(rx.refillBus[cookie]));
    put32(e + 4, uint32_t(rx.refillBus[cookie] >> 32) | (6u << 8) | (cookie << 12));
    put32(e + 16, 3u | (64u << 3));
    put32(e + 28, kDpReoPushRoutingInstruction << kDpReoPushShift);
    *r.theirs = ((slot + 1) % 2048) * 8;
  };
  unsigned cookie = 0;
  auto inject = [&](unsigned index) {
    auto frame = ethFrame(0x0800, 50, 0);
    frame[14] = uint8_t(index);
    put32(frame.data() + 15, produced[index]++);
    fillRx(rx, cookie, frame, index);
    enqueue(index, cookie++);
  };
  auto deliver = [&](uint32_t kind, const uint8_t *f, uint32_t n) {
    CHECK(kind == kDpRxEthernet && n == 64 && f[14] < 4);
    if (n == 64 && f[14] < 4) CHECK(get32(f + 15) == delivered[f[14]]++);
  };
  for (unsigned i = 0; i < 4; ++i) {
    CHECK(rings[i]->ringId == i + 1 && rings[i]->words == 8);
    CHECK(rings[i]->r0 == 0xa384e4 + i * 0x78 && rings[i]->r2 == 0xa3b048 + i * 8);
    CHECK(rings[i]->shadowReg == (shadowed ? 0x8fcu + i * 4 : 0u));
  }
  // The main ring is empty. The fourth wraps, wakes the poller and publishes only its own tail.
  rings[3]->ours = 2047;
  *rings[3]->theirs = 2047 * 8;
  inject(3);
  inject(3);
  chip.writes.clear();
  CHECK(dpTrafficPending(dp));
  CHECK(dpPoll(dp, io, deliver) == 2 && delivered[3] == 2);
  CHECK(chip.writes.size() == 1 && chip.writes[0].first == (shadowed ? 0x908u : 0xa3b064u) && chip.writes[0].second == 8);
  CHECK(!dpTrafficPending(dp));
  if (delivered[3] != 2) return;

  for (unsigned i = 0; i < 4; ++i)
    for (unsigned j = 0; j < 32; ++j) inject(i);
  chip.writes.clear();
  CHECK(dpPoll(dp, io, deliver) == 64 && dpTrafficPending(dp));
  for (unsigned i = 0; i < 4; ++i) CHECK(produced[i] - delivered[i] == 16);
  CHECK(chip.writes.size() == 4 && rx.refillPosted == posted + 66);
  CHECK(dpPoll(dp, io, deliver) == 64 && !dpTrafficPending(dp));
  for (unsigned i = 0; i < 4; ++i) CHECK(produced[i] == delivered[i]);
  // One busy ring borrows unused slots. A duplicate on another ring shares the same held queue.
  for (unsigned j = 0; j < 63; ++j) inject(1);
  enqueue(2, cookie - 1);
  CHECK(dpPoll(dp, io, deliver) == 64 && !dpTrafficPending(dp));
  CHECK(dp.st.rxHeldDuplicates == 1 && dp.st.rxFrames == 193 && rx.refillPosted == posted + 193);
  CHECK(!rx.returnCount && dp.st.rxBadCookie == 0 && dp.st.rxEntries == 194);
  CHECK(chip.regs[kDpReoDestIx2] == 0x11111111 && chip.regs[kDpReoDestIx3] == 0x11111111);

  // Wrap the deferred queue. Publish two, one and two entries while other rings return held cookies.
  CHECK(!httRefillFree(rx) && cookie == 193);
  const uint32_t start = refill.ours;
  rx.returnFirst = kRxRefillEntries - 2;
  for (unsigned i = 0; i < 4; ++i) inject(i);
  CHECK(dpPoll(dp, io, deliver) == 4 && rx.returnCount == 4 && !dpTrafficPending(dp));
  CHECK(rx.refillPosted == posted + 193 && dp.st.rxFrames == 197);
  enqueue(0, 196);
  inject(1);
  *refill.tail += 2 * refill.entryWords;
  CHECK(dpPoll(dp, io, deliver) == 2 && rx.returnCount == 3 && !rx.returnFirst);
  CHECK(!rx.held[193] && !rx.held[194] && rx.held[195] && rx.held[196] && rx.held[197]);
  enqueue(3, 195);
  *refill.tail += refill.entryWords;
  CHECK(dpPoll(dp, io, deliver) == 1 && rx.returnCount == 2 && !rx.held[195]);
  CHECK(!dpTrafficPending(dp) && dp.st.rxHeldDuplicates == 3 && dp.st.rxFrames == 198);
  *refill.tail += 2 * refill.entryWords;
  CHECK(dpTrafficPending(dp) && dpPoll(dp, io, deliver) == 0 && !dpTrafficPending(dp));
  CHECK(!rx.returnCount && rx.returnFirst == 3 && rx.refillPosted == posted + 198);
  CHECK(*refill.head == (start + 5) * refill.entryWords);
  for (unsigned i = 0; i < 5; ++i) {
    const uint8_t *entry = refill.va + (start + i) * refill.entryWords * 4;
    CHECK(!rx.held[193 + i] && dpdetail::cookieOf(entry) == 193 + i);
    CHECK(dpdetail::addrOf(entry) == rx.refillBus[193 + i]);
  }
  for (unsigned i = 0; i < 4; ++i) CHECK(produced[i] == delivered[i]);
}

// All of the old completions are visible before the first repost. A later producer advance is independent.
static void testRepostBoundary(Arena &arena, HttRx &rx, Dp &dp, const ChipIo &io)
{
  arena.used = 0;
  CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx));
  if (!dp.planned) return;
  httFill(rx);
  dpProgram(dp, io);
  auto &refill = rx.ring[kHttRefill];
  refill.announced = true;
  *refill.tail = 10 * refill.entryWords;
  const uint32_t posted = rx.refillPosted;
  uint32_t delivered = 0;
  auto deliver = [&](uint32_t, const uint8_t *, uint32_t) { ++delivered; };
  fillRx(rx, 0, ethFrame(0x0800, 50, 0), 0);
  auto inject = [&](CeRing &ring, uint32_t offset, uint32_t cookie) {
    const uint32_t slot = (ring.ours + offset) % ring.entries;
    uint8_t *entry = ring.va + slot * ring.words * 4;
    put32(entry, uint32_t(rx.refillBus[cookie]));
    put32(entry + 4, uint32_t(rx.refillBus[cookie] >> 32) | (6u << 8) | (cookie << 12));
    put32(entry + 8, kDpRelSrcRxdma);
    put32(entry + 16, 3u | (64u << 3));
    put32(entry + 28, kDpReoPushRoutingInstruction << kDpReoPushShift);
    *ring.theirs = (slot + 1) % ring.entries * ring.words;
  };
  // The first and 65th entries straddle the poll budget and the ring end. Other slots are empty descriptors.
  dp.reo.ours = dp.reo.entries - 32;
  inject(dp.reo, 0, 0);
  inject(dp.reo, 64, 0);
  inject(dp.reoExc, 64, 0);
  inject(dp.rel3, 128, 0);
  CHECK(dpPoll(dp, io, deliver) == 192 && delivered == 1 && rx.refillPosted == posted + 1);
  CHECK(dpPoll(dp, io, deliver) == 66);
  CHECK(delivered == 1 && !dp.st.excBufRecycled && rx.refillPosted == posted + 1);
  CHECK(dpPoll(dp, io, deliver) == 1);
  CHECK(!dp.st.relRecycled && !rx.returnCount && rx.refillPosted == posted + 1);
  CHECK(dp.st.rxBeforeRepost == 3 && !dp.st.rxHeldDuplicates);
  // Firmware takes the reposted buffer and produces a new completion with the very same address and cookie.
  *refill.tail = 0;
  inject(dp.reoExtra[2], 0, 0);
  CHECK(dpPoll(dp, io, deliver) == 1 && delivered == 2 && rx.refillPosted == posted + 2);

  // Maximum WBM backlog: the final old entry and the first new entry land in the same poll.
  // Cross the end of the circular history as well as the completion ring.
  CHECK(!httRefillReturn(rx, UINT32_MAX, rx.refillBus[0]));
  std::memset(dp.rel3.va, 0, dp.rel3.entries * dp.rel3.words * 4);
  inject(dp.reo, 0, 1);
  inject(dp.rel3, 16382, 1);
  CHECK(dpPoll(dp, io, deliver) == 65 && rx.refillPosted == posted + 3);
  *refill.tail = refill.ours * refill.entryWords;
  inject(dp.rel3, 16319, 1);
  for (unsigned n = 0; n < 254; ++n) CHECK(dpPoll(dp, io, deliver) == 64);
  CHECK(dp.st.rxBeforeRepost == 3 && dp.st.relRecycled == 0);
  CHECK(dpPoll(dp, io, deliver) == 64 && !dpTrafficPending(dp));
  CHECK(dp.st.rxBeforeRepost == 4 && dp.st.relRecycled == 1 && rx.refillPosted == posted + 4);
  // An old stamp that happens to index the same history slot must have expired.
  inject(dp.reoExtra[2], 0, 0);
  CHECK(dpPoll(dp, io, deliver) == 1 && delivered == 3 && rx.refillPosted == posted + 5);
  CHECK(dp.st.rxBeforeRepost == 4);
}

// Independent Kiwi REO geometry & post-repost boundary replay:
// - Stock REO selector 7 maps to REO2SW5 (SRNG ID 5, R0 0xa386c4, R2 0xa3b068) because IPA reserves REO2SW4 (sel 4).
// - PianoWifi programs only REO2SW1..4 (SRNG IDs 1..4) and writes IX2=IX3=0x11111111; REO2SW5 must stay untouched.
// - Matches stock 0-gen-bit cookie model: pre-repost duplicates across rings/wraps are suppressed, while a completion
//   that first becomes visible after repost with the same bus address and cookie is accepted as a new frame.
static void testKiwiReoGeometryAndPostRepostScope(Arena &arena, HttRx &rx, Dp &dp)
{
  arena.used = 0;
  CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx));
  if (!dp.planned) return;
  httFill(rx);
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  chip.regs[kDpReoMiscCtrl] = 0xffffffffu;
  chip.regs[kDpReoGenEnable] = 0x1u;
  dpProgram(dp, io);
  CHECK(dp.programmed);

  // Verify exact REO2SW1..4 hardware register addresses and SRNG IDs 1..4; REO2SW5 (selector 7) stays unprogrammed.
  CHECK(kDpReo2Sw1R0 == 0xa384e4u && kDpReo2Sw1R2 == 0xa3b048u);
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t r0 = kDpReo2Sw1R0 + i * 0x78u;
    const uint32_t r2 = kDpReo2Sw1R2 + i * 8u;
    CHECK(written(chip, r0) && written(chip, r2 + 4));
    CHECK(chip.regs[r0 + kRingId] == (8u | ((1u + i) << kRingIdRingIdShift)));
  }
  const uint32_t reo2Sw5R0 = kDpReo2Sw1R0 + 4u * 0x78u;   // 0xa386c4 (SRNG ID 5, stock selector 7)
  const uint32_t reo2Sw5R2 = kDpReo2Sw1R2 + 4u * 8u;      // 0xa3b068
  CHECK(reo2Sw5R0 == 0xa386c4u && reo2Sw5R2 == 0xa3b068u);
  for (uint32_t off = 0; off < 0x78u; off += 4) CHECK(!written(chip, reo2Sw5R0 + off));
  CHECK(!written(chip, reo2Sw5R2) && !written(chip, reo2Sw5R2 + 4));

  // Verify IX2/IX3 never contain selector 7 and match fragment dst 0 + aging bits 0x0c + Stage B REO remap/PN-in-dest.
  CHECK(chip.regs[kDpReoDestIx2] == 0x11111111u && chip.regs[kDpReoDestIx3] == 0x11111111u);
  for (unsigned n = 0; n < 8; ++n) {
    CHECK(((chip.regs[kDpReoDestIx2] >> (4 * n)) & 0xfu) == 1u);
    CHECK(((chip.regs[kDpReoDestIx3] >> (4 * n)) & 0xfu) == 1u);
  }
  CHECK((chip.regs[kDpReoMiscCtrl] & kDpReoMiscFragMask) == 0u);
  CHECK((chip.regs[kDpReoMiscCtrl] & kDpReoMiscBarMask) == 0u);
  CHECK((chip.regs[kDpReoGenEnable] & (kDpReoGenAgingList | kDpReoGenAgingFlush)) == 0x0cu);
  CHECK(written(chip, kDpReoErrDstRemap0) && chip.regs[kDpReoErrDstRemap0] == 0u);
  CHECK(written(chip, kDpReoErrDstRemap1) && chip.regs[kDpReoErrDstRemap1] == 0u);
  CHECK(written(chip, kDpReoPnInDest) && chip.regs[kDpReoPnInDest] == 1u);

  // Verify pre-repost duplicate rejection vs post-repost acceptance on the exact same cookie and bus address.
  auto &refill = rx.ring[kHttRefill];
  refill.announced = true;
  *refill.tail = 4 * refill.entryWords;
  const uint32_t posted0 = rx.refillPosted;
  const uint32_t cookie = 3u;
  uint32_t delivered = 0;
  auto deliver = [&](uint32_t kind, const uint8_t *, uint32_t) {
    CHECK(kind == kDpRxEthernet);
    ++delivered;
  };
  fillRx(rx, cookie, ethFrame(0x0800, 60, 0), 0);
  auto inject = [&](CeRing &ring, uint32_t offset, uint32_t c) {
    const uint32_t slot = (ring.ours + offset) % ring.entries;
    uint8_t *entry = ring.va + slot * ring.words * 4;
    put32(entry, uint32_t(rx.refillBus[c]));
    put32(entry + 4, uint32_t(rx.refillBus[c] >> 32) | (6u << 8) | (c << 12));
    put32(entry + 16, 3u | (74u << 3));
    put32(entry + 28, kDpReoPushRoutingInstruction << kDpReoPushShift);
    *ring.theirs = ((slot + 1) % ring.entries) * ring.words;
  };

  // Pre-repost: cookie visible on REO2SW1 (slot 0) and REO2SW4 (slot 64, straddling budget).
  inject(dp.reo, 0, cookie);
  inject(dp.reoExtra[2], 64, cookie);
  CHECK(dpPoll(dp, io, deliver) == 64 && delivered == 1 && rx.refillPosted == posted0 + 1);
  CHECK(dpPoll(dp, io, deliver) == 2 && delivered == 1 && rx.refillPosted == posted0 + 1);
  CHECK(dp.st.rxBeforeRepost == 1 && !dp.st.rxHeldDuplicates);

  // Post-repost: after firmware consumes the reposted slot, a new completion with the same cookie+bus is accepted.
  *refill.tail = 5 * refill.entryWords;
  inject(dp.reoExtra[0], 0, cookie);
  CHECK(dpPoll(dp, io, deliver) == 1 && delivered == 2 && rx.refillPosted == posted0 + 2);
  CHECK(dp.st.rxBeforeRepost == 1 && !dp.st.rxHeldDuplicates && !dpTrafficPending(dp));
}

// Hardware cookie conversion as the stock driver sees it: the SPT the host fills, the converted words of the three entry kinds
// (stock dp_rx_process_be 0x3bc9ac.., dp_rx_wbm_err_reap_desc_be 0x3bea38.., dp_tx_comp_get_params_from_hal_desc_be 0x3bfd40..).
static void testCookieConversion(Arena &arena, HttRx &rx)
{
  arena.used = 0;
  std::unique_ptr<Dp> owned(new Dp);
  Dp &dp = *owned;
  CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx));
  if (!dp.planned) return;
  httFill(rx);
  // every SPT slot names its own cookie, and the table is what the hardware's PPT lookup reaches
  const uint32_t slots = kDpSptPages * kDpSptEntriesPerPage;
  CHECK(slots == 65536 && dp.sptFilled == slots && kDpSptEntriesPerPage == 512);
  for (uint32_t i : {0u, 1u, 511u, 512u, 16382u, slots - 1}) {
    CHECK(get32(dp.sptVa + 8ull * i) == i && get32(dp.sptVa + 8ull * i + 4) == kDpSptVaTag);
  }
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  chip.regs[kDpReoMiscCtrl] = 0xffffffffu;
  chip.regs[kDpReoGenEnable] = 0x1;
  dpConfigureCmem(dp, 0x00100000ull, 0x10000ull, true);
  dpProgram(dp, io);
  CHECK(dp.programmed && dp.hwCcConfigured && dpCookieConversionOn(dp));
  for (uint32_t c : {0u, 5u, 511u, 512u, 2000u, 16382u}) {
    const uint64_t page = uint64_t(chip.regs[0x00100000u + 4 * (c >> 9)]) << kDpSptAlignShift;
    CHECK(page == dp.sptBus + uint64_t(c >> 9) * kDpSptPageBytes);
    const uint8_t *slot = dp.sptVa + (page - dp.sptBus) + 8 * (c & 511);
    CHECK((uint64_t(get32(slot + 4)) << 32 | get32(slot)) == (uint64_t(kDpSptVaTag) << 32 | c));
  }
  uint32_t delivered = 0;
  auto deliver = [&](uint32_t kind, const uint8_t *, uint32_t) {
    CHECK(kind == kDpRxEthernet);
    ++delivered;
  };
  auto &refill = rx.ring[kHttRefill];
  refill.announced = true;
  *refill.tail = 16 * refill.entryWords;
  auto tagged = [](uint32_t c) { return uint64_t(kDpSptVaTag) << 32 | c; };

  // REO destination entries with the push reason set: the converted value matches, is zero, or names another cookie
  {
    const uint32_t cookies[3] = {2000, 2001, 2002};
    const uint64_t values[3] = {tagged(2000), 0, tagged(2005)};
    for (unsigned i = 0; i < 3; ++i) {
      fillRx(rx, cookies[i], ethFrame(0x0800, 60, uint8_t(i)), 0);
      reoEntry(dp, i, rx.refillBus[cookies[i]], cookies[i], 74, kDpMsduFirst | kDpMsduLast, 1u << kDpReoPushShift);
      uint8_t *e = dp.reo.va + i * dp.reo.words * 4;
      put32(e + 20, uint32_t(values[i]));
      put32(e + 24, uint32_t(values[i] >> 32));
    }
    *dp.reo.theirs = 3 * dp.reo.words;
    const uint32_t posted = rx.refillPosted;
    CHECK(dpPoll(dp, io, deliver) == 3 && delivered == 3 && rx.refillPosted == posted + 3);
    CHECK(dp.st.ccReoMatch == 1 && dp.st.ccReoZero == 1 && dp.st.ccReoMismatch == 1);
    // no push reason: HWCC words unread, and push_reason=0 is filtered rather than delivered while buffer ownership returns
    fillRx(rx, 2003, ethFrame(0x0800, 60, 9), 0);
    reoEntry(dp, 3, rx.refillBus[2003], 2003, 74, kDpMsduFirst | kDpMsduLast, 0);
    *dp.reo.theirs = 4 * dp.reo.words;
    CHECK(dpPoll(dp, io, deliver) == 1 && delivered == 3 && dp.st.rxPushReasonFiltered == 1 && dp.st.rxRecycled == 4);
    CHECK(dp.st.ccReoMatch == 1 && dp.st.ccReoZero == 1 && dp.st.ccReoMismatch == 1);
  }

  // the receive release ring: a converted entry names its buffer by the SPT value, a foreign value names none
  {
    fillRx(rx, 2010, ethFrame(0x0806, 46, 0x44), 0);
    fillRx(rx, 2011, ethFrame(0x0806, 46, 0x55), 0);
    uint8_t *e = dp.rel3.va;
    std::memset(e, 0, 2 * dp.rel3.words * 4);
    put32(e, uint32_t(tagged(2010)));
    put32(e + 4, uint32_t(tagged(2010) >> 32));
    put32(e + 8, kDpRelSrcReo | kDpWbmRxCcDone | (kRxBufRbmSw1 << kDpWbmRxCcRbmShift));   // no queue: delivered
    e += dp.rel3.words * 4;
    put32(e, 2011);
    put32(e + 4, 0x1234u);
    put32(e + 8, kDpRelSrcReo | kDpWbmRxCcDone | (kRxBufRbmSw1 << kDpWbmRxCcRbmShift));
    *dp.rel3.theirs = 2 * dp.rel3.words;
    const uint32_t posted = rx.refillPosted, got = delivered;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(dp.st.relCcConverted == 1 && dp.st.relCcBadVa == 1 && dp.st.relRecycled == 1 && dp.st.relOther == 1);
    CHECK(dp.st.relDelivered == 1 && delivered == got + 1 && rx.refillPosted == posted + 1 && !rx.held[2011]);
  }

  // the transmit completion ring: converted and foreign values
  {
    std::vector<uint8_t> out = ethFrame(kEtherTypeEapol, 107, 0x77);
    HttPeerMap peer;
    peer.hasSearch = true;
    peer.hwPeerId = 58;
    peer.astHash = 0x123;
    dpTxSetupPeer(dp, io, 1, kDpPdevSingle, &peer);
    CHECK(dpSend(dp, io, out.data(), uint32_t(out.size())) && dp.tx[0].busy);
    auto complete = [&](uint64_t value, uint32_t info0) {
      const uint32_t slot = dp.txComp.ours;
      uint8_t *e = dp.txComp.va + slot * dp.txComp.words * 4;
      put32(e, uint32_t(value));
      put32(e + 4, uint32_t(value >> 32));
      put32(e + 8, info0);
      *dp.txComp.theirs = ((slot + 1) % dp.txComp.entries) * dp.txComp.words;
      return dpPoll(dp, io, deliver);
    };
    const uint32_t bad = dp.st.txBadCookie;
    CHECK(complete(0x1234ull << 32 | 0, kDpRelSrcTqm | kDpWbmTxCcDone) == 1);
    CHECK(dp.st.txBadCookie == bad + 1 && dp.tx[0].busy && dp.st.txCcConverted == 0);
    CHECK(complete(tagged(5000), kDpRelSrcTqm | kDpWbmTxCcDone) == 1);   // a cookie that is no transmit buffer
    CHECK(dp.st.txBadCookie == bad + 2 && dp.tx[0].busy);
    CHECK(complete(tagged(0), kDpRelSrcTqm | kDpWbmTxCcDone) == 1);
    CHECK(dp.st.txCcConverted == 1 && !dp.tx[0].busy);
    CHECK(complete(tagged(0), kDpRelSrcTqm | kDpWbmTxCcDone) == 1 && dp.st.txBadCookie == bad + 3);   // not in flight any more
  }
}

static void testAmsduRx()
{
  constexpr uint32_t kArenaBytes = 64u * 1024u * 1024u;
  void *mem = std::aligned_alloc(4096, kArenaBytes);
  CHECK(mem != nullptr);
  if (!mem) return;
  Arena arena{static_cast<uint8_t *>(mem), 0x10000000u, kArenaBytes, 0};
  HttRx rx;
  Dp dp;
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx));
  if (!dp.planned) {
    std::free(mem);
    return;
  }
  httFill(rx);
  dpProgram(dp, io);
  auto &refill = rx.ring[kHttRefill];
  *refill.tail = refill.ours * refill.entryWords;

  struct Got {
    uint32_t kind, length;
    std::vector<uint8_t> bytes;
  };
  std::vector<Got> got;
  auto deliver = [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
    got.push_back({kind, length, std::vector<uint8_t>(frame, frame + length)});
  };

  auto reoPush = [&](unsigned ringIdx, uint32_t &slot, uint32_t cookie, uint32_t length, uint32_t msdu,
                     uint32_t info0 = kDpReoPushRoutingInstruction << kDpReoPushShift) {
    CeRing &r = ringIdx ? dp.reoExtra[ringIdx - 1] : dp.reo;
    uint8_t *e = r.va + slot * r.words * 4;
    std::memset(e, 0, r.words * 4);
    const uint64_t bus = rx.refillBus[cookie];
    put32(e, uint32_t(bus));
    put32(e + 4, (uint32_t(bus >> 32) & 0xffu) | kDpRbmSw1 << 8 | cookie << 12);
    put32(e + 16, msdu | (length & kDpMsduLenMask) << kDpMsduLenShift);
    put32(e + 28, info0);
    slot = (slot + 1) % r.entries;
    *r.theirs = slot * r.words;
  };

  const auto single = ethFrame(0x0800, 60, 0x10);
  const auto sub0 = ethFrame(0x0800, 120, 0x21);
  const auto sub1 = ethFrame(0x0800, 140, 0x22);
  const auto sub2 = ethFrame(0x0800, 160, 0x23);
  const auto eapol = ethFrame(kEtherTypeEapol, 85, 0x33);
  auto rfc1042 = ethFrame(0x0800, 80, 0x44);
  rfc1042[0] = 0xaa;
  rfc1042[1] = 0xaa;
  rfc1042[2] = 0x03;
  rfc1042[3] = 0x00;
  rfc1042[4] = 0x00;
  rfc1042[5] = 0x00;

  uint32_t s0 = 0, s1 = 0;

  // 1. Single MSDU (first=1, last=1, cont=0)
  got.clear();
  fillRx(rx, 0, single, 0);
  reoPush(0, s0, 0, uint32_t(single.size()), kDpMsduFirst | kDpMsduLast);
  CHECK(dpPoll(dp, io, deliver) == 1);
  CHECK(got.size() == 1 && got[0].bytes == single);
  CHECK(dp.st.rxFrames == 1 && dp.st.rxAmsdu == 0 && dp.st.rxMulti == 0 && dp.st.rxMultiBuf == 0 && dp.st.rxAmsduDrop == 0);

  // 2. 3-subframe A-MSDU (first=1,last=0; first=0,last=0; first=0,last=1)
  got.clear();
  fillRx(rx, 1, sub0, 0);
  fillRx(rx, 2, sub1, 2);
  fillRx(rx, 3, sub2, 0);
  reoPush(0, s0, 1, uint32_t(sub0.size()), kDpMsduFirst);
  reoPush(0, s0, 2, uint32_t(sub1.size()), 0);
  reoPush(0, s0, 3, uint32_t(sub2.size()), kDpMsduLast);
  CHECK(dpPoll(dp, io, deliver) == 3);
  CHECK(got.size() == 3 && got[0].bytes == sub0 && got[1].bytes == sub1 && got[2].bytes == sub2);
  CHECK(dp.st.rxFrames == 4 && dp.st.rxAmsdu == 3 && dp.st.rxMulti == 0 && dp.st.rxMultiBuf == 0 && dp.st.rxAmsduDrop == 0);
  CHECK(dp.st.rxBytes == single.size() + sub0.size() + sub1.size() + sub2.size());
  CHECK(!dp.rxAmsduActive[0] && !dp.rxInContinuation[0]);

  // 3. 2-subframe A-MSDU split across two dpPoll() turns
  got.clear();
  fillRx(rx, 4, sub0, 0);
  reoPush(0, s0, 4, uint32_t(sub0.size()), kDpMsduFirst);
  CHECK(dpPoll(dp, io, deliver) == 1 && got.size() == 1 && got[0].bytes == sub0 && dp.rxAmsduActive[0]);
  fillRx(rx, 5, sub1, 0);
  reoPush(0, s0, 5, uint32_t(sub1.size()), kDpMsduLast);
  CHECK(dpPoll(dp, io, deliver) == 1 && got.size() == 2 && got[1].bytes == sub1 && !dp.rxAmsduActive[0]);
  CHECK(dp.st.rxAmsdu == 5 && dp.st.rxMulti == 0);

  // 4. Genuine continuation=1 split across two polls + tainted tail + clean next MPDU
  got.clear();
  fillRx(rx, 6, sub0, 0);
  reoPush(0, s0, 6, uint32_t(sub0.size()), kDpMsduFirst | kDpMsduContinuation);
  CHECK(dpPoll(dp, io, deliver) == 1 && got.empty() && dp.rxInContinuation[0] && !dp.rxAmsduActive[0]);
  CHECK(dp.st.rxMultiBuf == 1 && dp.st.rxAmsduDrop == 0 && dp.st.rxMulti == 1);
  fillRx(rx, 7, sub1, 0);   // trailing buffer of sub0
  fillRx(rx, 8, sub2, 0);   // tainted sub1 of same A-MSDU
  fillRx(rx, 9, single, 0); // next clean MPDU
  reoPush(0, s0, 7, uint32_t(sub1.size()), kDpMsduFirst);
  reoPush(0, s0, 8, uint32_t(sub2.size()), kDpMsduLast);
  reoPush(0, s0, 9, uint32_t(single.size()), kDpMsduFirst | kDpMsduLast);
  CHECK(dpPoll(dp, io, deliver) == 3 && got.size() == 1 && got[0].bytes == single);
  CHECK(dp.st.rxMultiBuf == 2 && dp.st.rxAmsduDrop == 1 && dp.st.rxMulti == 3);
  CHECK(!dp.rxInContinuation[0] && !dp.rxAmsduActive[0]);

  // 5. Invalid length and non-Ethernet decap inside A-MSDU taint the trailing subframe
  got.clear();
  const uint32_t notEthBefore = dp.st.rxNotEthernet, tooLongBefore = dp.st.rxTooLong, dropBefore = dp.st.rxAmsduDrop;
  // 5a: decap != kRxDecapEthernet on sub0
  fillRx(rx, 10, sub0, 0, 0, true, kRxDecapNativeWifi);
  fillRx(rx, 11, sub1, 0);
  reoPush(0, s0, 10, uint32_t(sub0.size()), kDpMsduFirst);
  reoPush(0, s0, 11, uint32_t(sub1.size()), kDpMsduLast);
  // 5b: too-short length (< 14) on sub0
  fillRx(rx, 12, sub0, 0);
  put32(rx.refillVa[12] + kRxDescInfo10, 10u);
  fillRx(rx, 13, sub1, 0);
  reoPush(0, s0, 12, 10u, kDpMsduFirst);
  reoPush(0, s0, 13, uint32_t(sub1.size()), kDpMsduLast);
  // 5c: too-long length (> kRxBufferBytes - offset) on sub0
  fillRx(rx, 14, sub0, 0);
  put32(rx.refillVa[14] + kRxDescInfo10, kRxBufferBytes);
  fillRx(rx, 15, sub1, 0);
  reoPush(0, s0, 14, kRxBufferBytes, kDpMsduFirst);
  reoPush(0, s0, 15, uint32_t(sub1.size()), kDpMsduLast);
  CHECK(dpPoll(dp, io, deliver) == 6 && got.empty());
  CHECK(dp.st.rxNotEthernet == notEthBefore + 1 && dp.st.rxTooLong == tooLongBefore + 2 && dp.st.rxAmsduDrop == dropBefore + 3);

  // 6. CVE-2020-24588 rejections: RFC 1042 DA, EAPOL, group-addressed, and orphan non-first subframe
  got.clear();
  const uint32_t cveDropBefore = dp.st.rxAmsduDrop;
  fillRx(rx, 16, rfc1042, 0);
  fillRx(rx, 17, sub1, 0);
  reoPush(0, s0, 16, uint32_t(rfc1042.size()), kDpMsduFirst);
  reoPush(0, s0, 17, uint32_t(sub1.size()), kDpMsduLast);
  fillRx(rx, 18, eapol, 0);
  fillRx(rx, 19, sub1, 0);
  reoPush(0, s0, 18, uint32_t(eapol.size()), kDpMsduFirst);
  reoPush(0, s0, 19, uint32_t(sub1.size()), kDpMsduLast);
  fillRx(rx, 20, sub0, 0, kRxDescMcbc);
  fillRx(rx, 21, sub1, 0);
  reoPush(0, s0, 20, uint32_t(sub0.size()), kDpMsduFirst);
  reoPush(0, s0, 21, uint32_t(sub1.size()), kDpMsduLast);
  fillRx(rx, 22, sub2, 0);   // orphan last
  reoPush(0, s0, 22, uint32_t(sub2.size()), kDpMsduLast);
  CHECK(dpPoll(dp, io, deliver) == 7 && got.empty());
  CHECK(dp.st.rxAmsduDrop == cveDropBefore + 7);

  // 7. WBM2SW3 release ring: allowAmsdu=false rejects A-MSDU fragment while single MSDU still delivers
  got.clear();
  const uint32_t relDropBefore = dp.st.rxAmsduDrop;
  const uint32_t relDelBefore = dp.st.relDelivered;
  auto pushRel = [&](uint32_t slot, uint32_t cookie) {
    uint8_t *e = dp.rel3.va + slot * dp.rel3.words * 4;
    std::memset(e, 0, dp.rel3.words * 4);
    const uint64_t bus = rx.refillBus[cookie];
    put32(e, uint32_t(bus));
    put32(e + 4, (uint32_t(bus >> 32) & 0xffu) | kDpRbmSw1 << 8 | cookie << 12);
    put32(e + 8, kDpRelSrcReo | (kDpWbmRelDescTypeRelMsdu << kDpWbmRelDescTypeShift));
  };
  fillRx(rx, 23, sub0, 0);
  put32(rx.refillVa[23] + kRxDescInfo5, kRxDescFirstMsdu);   // last_msdu = 0 -> A-MSDU fragment
  fillRx(rx, 24, single, 0);                                  // first=1, last=1 -> single MSDU
  pushRel(0, 23);
  pushRel(1, 24);
  *dp.rel3.theirs = 2 * dp.rel3.words;
  CHECK(dpPoll(dp, io, deliver) == 2 && got.size() == 1 && got[0].bytes == single);
  CHECK(dp.st.rxAmsduDrop == relDropBefore + 1 && dp.st.relDelivered == relDelBefore + 1);

  // 8. Per-ring isolation: continuation on ring 1 does not taint active A-MSDU on ring 0
  got.clear();
  const uint32_t multiBufBefore = dp.st.rxMultiBuf;
  fillRx(rx, 25, sub0, 0);
  fillRx(rx, 26, sub1, 0);
  reoPush(0, s0, 25, uint32_t(sub0.size()), kDpMsduFirst);
  reoPush(1, s1, 26, uint32_t(sub1.size()), kDpMsduFirst | kDpMsduContinuation);
  CHECK(dpPoll(dp, io, deliver) == 2 && got.size() == 1 && got[0].bytes == sub0);
  CHECK(dp.rxAmsduActive[0] && !dp.rxInContinuation[0]);
  CHECK(!dp.rxAmsduActive[1] && dp.rxInContinuation[1] && dp.st.rxMultiBuf == multiBufBefore + 1);
  fillRx(rx, 27, sub2, 0);
  reoPush(0, s0, 27, uint32_t(sub2.size()), kDpMsduLast);
  CHECK(dpPoll(dp, io, deliver) == 1 && got.size() == 2 && got[1].bytes == sub2);
  CHECK(!dp.rxAmsduActive[0] && dp.rxInContinuation[1]);

  std::free(mem);
}

int main()
{
  // ---- the window: one arena, as the kext's (bus addresses above 4 GiB, to see the high bits carried)
  const uint32_t bytes = 64u << 20;
  uint8_t *window = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, bytes));
  Arena arena;
  arenaInit(arena, window, 0x1'2340'0000ull, bytes);
  HttRx rx;
  CHECK(httPlan(rx, arena, true));
  const uint32_t httUsed = arena.used;
  httFill(rx);
  CHECK(rx.rbm == kRxBufRbmSw1);
  for (uint32_t i = 0; i + 1 < kRxRefillEntries; ++i) CHECK(rx.refillVa[i] && rx.refillVa[i] == window + (rx.refillBus[i] - arena.bus));
  Dp dp;
  CHECK(dpPlan(dp, arena, &rx));
  CHECK(kRxRefillEntries == 16384 && kRxMacBufEntries == 4096 && kRxErrDstEntries == 1024 && kRxMonStatusEntries == 1024);
  CHECK(kDpTclEntries == 512 && kDpTxCompEntries == 1024 && kDpReoEntries == 2048);
  CHECK(kDpReoExcEntries == 128 && kDpRelEntries == 16384 && kDpIdleEntries == 32768 && kDpTxBuffers == 1023);
  CHECK(httUsed == 36867328u && arena.used > httUsed && arena.used < bytes && arena.used < kDmaWindowBytesL5);
  CHECK(dp.sptVa && dp.sptPages == kDpSptPages && (dp.sptBus & (kDpSptPageBytes - 1)) == 0);
  CHECK(dp.planned && dp.linkDescs == kDpIdleEntries - 1);
  CHECK((dp.linkBus & 127) == 0);
  Chip chip;
  ChipIo io{&chip, chipRead, chipWrite};
  chip.regs[kDpReoMiscCtrl] = 0xffffffffu;   // what is there already: only the fragment and BAR fields change
  chip.regs[kDpReoGenEnable] = 0x1;
  dpProgram(dp, io);
  CHECK(dp.programmed);

  // ---- the rings' registers
  // the transmit ring (host -> TCL): base, size in words, entry size, no ring identifier, the tail pointer's address
  CHECK(chip.regs[kDpTcl1R0] == uint32_t(dp.tcl.bus));
  CHECK(chip.regs[kDpTcl1R0 + kRingBaseMsb] == (uint32_t(dp.tcl.bus >> 32) | (kDpTclEntries * 8) << kRingBaseMsbSizeShift));
  CHECK(chip.regs[kDpTcl1R0 + kRingId] == 8);
  CHECK(chip.regs[kDpTcl1R0 + kSrcRingTpAddrLo] == uint32_t(dp.tcl.theirsBus));
  CHECK(chip.regs[kDpTcl1R0 + kSrcRingTpAddrHi] == uint32_t(dp.tcl.theirsBus >> 32));
  CHECK(chip.regs[kDpTcl1R0 + kRingMisc] == (kRingMiscEnable | kRingMiscLoopCountDisable));
  // its completions (WBM2SW0, ring 128), the received MSDUs (REO2SW1, ring 1), the exceptions (REO2SW0, ring 0)
  CHECK(chip.regs[kDpWbm2Sw0R0 + kRingId] == (8u | 128u << kRingIdRingIdShift));
  CHECK(chip.regs[kDpWbm2Sw0R0 + kDstRingHpAddrLo] == uint32_t(dp.txComp.theirsBus));
  CHECK(chip.regs[kDpWbm2Sw0R0 + kRingMisc] == kRingMiscEnable);
  CHECK(chip.regs[kDpReo2Sw1R0] == uint32_t(dp.reo.bus));
  CHECK(chip.regs[kDpReo2Sw1R0 + kRingId] == (8u | 1u << kRingIdRingIdShift));
  CHECK(chip.regs[kDpReo2Sw1R0 + kRingBaseMsb] == (uint32_t(dp.reo.bus >> 32) | (kDpReoEntries * 8) << kRingBaseMsbSizeShift));
  CHECK(chip.regs[kDpReo2Sw0R0 + kRingId] == 8u);
  CHECK(chip.regs[kDpReo2Sw0R0 + kDstRingHpAddrLo] == uint32_t(dp.reoExc.theirsBus));
  // the receive error release ring at its stride (WBM2SW3 at +3 * 0x78, ring 131); WBM2SW1 is never touched
  CHECK(chip.regs[kDpWbm2Sw0R0 + 3 * 0x78 + kRingId] == (8u | 131u << kRingIdRingIdShift));
  CHECK(chip.regs[kDpWbm2Sw0R0 + 3 * 0x78 + kRingBaseMsb] == (uint32_t(dp.rel3.bus >> 32) | (kDpRelEntries * 8) << kRingBaseMsbSizeShift));
  for (uint32_t off = 0; off < 0x78; off += 4) CHECK(!written(chip, kDpWbm2Sw0R0 + 0x78 + off));
  CHECK(!written(chip, kDpWbm2Sw0R2 + 8) && !written(chip, kDpWbm2Sw0R2 + 12));
  CHECK(written(chip, kDpWbm2Sw0R2 + 3 * 8) && written(chip, kDpWbm2Sw0R2 + 3 * 8 + 4));
  // every ring's pointers in host memory are distinct
  const volatile uint32_t *ptrs[] = {dp.tcl.theirs, dp.txComp.theirs, dp.reo.theirs, dp.reoExc.theirs, dp.rel3.theirs,
                                     dp.idle.theirs};
  for (unsigned i = 0; i < 6; ++i)
    for (unsigned k = i + 1; k < 6; ++k) CHECK(ptrs[i] != ptrs[k]);
  // the idle link ring: no ring identifier check, no tail address, every link descriptor in it, its head after the last one
  CHECK(chip.regs[kDpIdleLinkR0 + kRingBaseMsb] == (uint32_t(dp.idle.bus >> 32) | (kDpIdleEntries * 2) << kRingBaseMsbSizeShift));
  CHECK(chip.regs[kDpIdleLinkR0 + kRingMisc] == (kRingMiscEnable | kRingMiscLoopCountDisable | kRingMiscNoRingId));
  CHECK(!written(chip, kDpIdleLinkR0 + kSrcRingTpAddrLo) && !written(chip, kDpIdleLinkR0 + kSrcRingTpAddrHi));
  CHECK(chip.regs[kDpIdleLinkR0 + kRingId] == 2);
  CHECK(chip.regs[kDpIdleLinkR2] == dp.linkDescs * 2);
  for (uint32_t i : {0u, 1u, 500u, dp.linkDescs - 1}) {
    const uint8_t *e = dp.idle.va + i * 8;
    const uint64_t bus = dp.linkBus + uint64_t(i) * kDpLinkDescBytes;
    CHECK(get32(e) == uint32_t(bus));
    CHECK(get32(e + 4) == ((uint32_t(bus >> 32) & 0xffu) | 1u << 8 | i << 12));
  }
  // the reorder unit: aging on (and what was set kept), fragments and BARs to REO2SW0, the thresholds, the hash all to SW1
  CHECK(chip.regs[kDpReoGenEnable] == (0x1u | kDpReoGenAgingList | kDpReoGenAgingFlush));
  CHECK(chip.regs[kDpReoMiscCtrl] == (0xffffffffu & ~(kDpReoMiscFragMask | kDpReoMiscBarMask)));
  CHECK(chip.regs[kDpReoAgingIx0] == 100000 && chip.regs[kDpReoAgingIx0 + 12] == 40000);
  CHECK(chip.regs[kDpReoDestIx2] == 0x11111111u && chip.regs[kDpReoDestIx3] == 0x11111111u);
  CHECK(!dpCookieConversionOn(dp));
  // the idle ring's head is written after its entries: the last write to it
  {
    size_t lastEntryWrite = 0, headWrite = 0;
    for (size_t i = 0; i < chip.writes.size(); ++i) {
      if (chip.writes[i].first == kDpIdleLinkR0 + kRingMisc) lastEntryWrite = i;
      if (chip.writes[i].first == kDpIdleLinkR2 && chip.writes[i].second) headWrite = i;
    }
    CHECK(headWrite > lastEntryWrite);
  }

  // ---- the receive ring selection for radio buffer ring 1 (the radio field 2)
  {
    uint8_t m[128] = {};
    CHECK(httBuildRxSelection(m, 8, 0) == 0);
    CHECK(httBuildRxSelection(m, sizeof m, 2) == 0);
    CHECK(httBuildRxSelection(m, sizeof m, 1) == 72);
    CHECK(get32(m) == (0x0cu | 2u << 8 | 0u << 16 | 1u << 26 | 1u << 28));
    CHECK(get32(m + 4) == 2048);
    CHECK(get32(m + 8) == 0 && get32(m + 12) == 0);
    CHECK(get32(m + 16) == 1u << 24);
    CHECK(get32(m + 20) == (1u << 18 | 1u << 21 | 1u << 24));
    CHECK(get32(m + 24) == 0xdu);
    CHECK(get32(m + 28) == 0x01100190);
    CHECK(get32(m + 32) == 0x00900000);
    CHECK(get32(m + 36) == 0);
    for (unsigned i = 10; i < 18; ++i) CHECK(get32(m + 4 * i) == 0);
  }

  // ---- the receive side: the firmware has taken 20 buffers out of the refill ring (its tail), so 20 slots are free again
  HttRing &refill = rx.ring[kHttRefill];
  refill.announced = true;
  *refill.tail = 20 * refill.entryWords;
  CHECK(httRefillFree(rx) == 20);
  const uint32_t refillBefore = refill.ours;
  std::vector<uint8_t> eapol = ethFrame(kEtherTypeEapol, 99 - 14, 0x5a);
  eapol[14] = 2;   // EAPOL version 2, type 3 (Key)
  eapol[15] = 3;
  std::vector<uint8_t> ip = ethFrame(0x0800, 300, 0x11);
  fillRx(rx, 5, eapol, 2);
  fillRx(rx, 6, ip, 0);
  reoEntry(dp, 0, rx.refillBus[5], 5, uint32_t(eapol.size()));
  reoEntry(dp, 1, rx.refillBus[6], 6, uint32_t(ip.size()));
  *dp.reo.theirs = 2 * dp.reo.words;
  struct Got {
    uint32_t kind, length;
    std::vector<uint8_t> bytes;
  };
  std::vector<Got> got;
  const uint32_t postedBefore = rx.refillPosted;
  auto deliver = [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
    got.push_back({kind, length, std::vector<uint8_t>(frame, frame + length)});
  };
  CHECK(dpPoll(dp, io, [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
    CHECK(rx.refillPosted == postedBefore && *refill.head == refillBefore * refill.entryWords);
    deliver(kind, frame, length);
  }) == 2);
  CHECK(got.size() == 2);
  CHECK(got[0].kind == kDpRxEapol && got[0].length == 99 && got[0].bytes == eapol);
  CHECK(got[1].kind == kDpRxEthernet && got[1].length == ip.size() && got[1].bytes == ip);
  CHECK(dp.st.rxEapol == 1 && dp.st.rxFrames == 2 && dp.st.lastEapolLength == 99 && dp.st.rxRecycled == 2);
  CHECK(chip.regs[kDpReo2Sw1R2 + 4] == 2 * 8);          // our tail, in words
  CHECK(refill.ours == (refillBefore + 2) % refill.entries);
  CHECK(*refill.head == refill.ours * refill.entryWords);
  // the posted entries name the same buffers with the same cookies and software ring 1
  {
    const uint8_t *e = refill.va + refillBefore * refill.entryWords * 4;
    CHECK(get32(e) == uint32_t(rx.refillBus[5]));
    CHECK(((get32(e + 4) >> kRxBufRbmShift) & 0xf) == kDpRbmSw1);
    CHECK(((get32(e + 4) >> kRxBufCookieShift) & kRxBufCookieMask) == 5);
  }
  // the frames that are not delivered, each counted, each buffer (but the unknown one) posted again
  got.clear();
  fillRx(rx, 7, ip, 0, 0, false);                       // not done
  fillRx(rx, 8, ip, 0, 1u << 31);                       // an FCS error
  fillRx(rx, 9, ip, 0, kRxDescNullData);                // null data
  fillRx(rx, 10, ip, 0, 0, true, kRxDecapNativeWifi);   // not Ethernet
  reoEntry(dp, 2, rx.refillBus[7], 7, 300);
  reoEntry(dp, 3, rx.refillBus[8], 8, 300);
  reoEntry(dp, 4, rx.refillBus[9], 9, 300);
  reoEntry(dp, 5, rx.refillBus[10], 10, 300);
  reoEntry(dp, 6, rx.refillBus[11] + 4096, 11, 300);    // an address that is not the cookie's
  reoEntry(dp, 7, rx.refillBus[12], 12, 300, kDpMsduFirst | kDpMsduContinuation);
  reoEntry(dp, 8, dp.linkBus, 0, 0, 0, kDpReoBufTypeLinkDesc);
  *dp.reo.theirs = 9 * dp.reo.words;
  fillRx(rx, 12, ip, 0);
  CHECK(dpPoll(dp, io, deliver) == 7);
  CHECK(got.empty());
  CHECK(dp.st.rxNotDone == 1 && dp.st.rxErrors == 1 && dp.st.lastErrors == 1u << 31 && dp.st.rxNullData == 1);
  CHECK(dp.st.rxNotEthernet == 1 && dp.st.rxBadCookie == 1 && dp.st.rxMulti == 1 && dp.st.rxMultiBuf == 1 &&
        dp.st.rxAmsdu == 0 && dp.st.rxAmsduDrop == 0 && dp.st.rxLinkDesc == 1 && dp.rxInContinuation[0]);
  CHECK(dp.st.rxRecycled == 2 + 5);
  // trailing buffer completes the continuation chain before the ring-wrap test below
  fillRx(rx, 13, ip, 0);
  reoEntry(dp, 9, rx.refillBus[13], 13, 300, kDpMsduFirst);
  *dp.reo.theirs = 10 * dp.reo.words;
  CHECK(dpPoll(dp, io, deliver) == 1 && got.empty());
  CHECK(dp.st.rxMulti == 2 && dp.st.rxMultiBuf == 2 && !dp.rxInContinuation[0] && dp.st.rxRecycled == 2 + 6);
  // the refill ring full: a buffer that comes back while there is no room is counted
  *refill.tail = refill.ours * refill.entryWords;       // the firmware has taken everything up to our head: all free
  CHECK(httRefillFree(rx) == refill.entries - 1);
  // the reorder ring wraps: the last entry and entry 0 read in one turn
  {
    got.clear();
    dp.reo.ours = kDpReoEntries - 1;
    fillRx(rx, 14, ip, 0);
    fillRx(rx, 15, eapol, 0);
    reoEntry(dp, kDpReoEntries - 1, rx.refillBus[14], 14, uint32_t(ip.size()));
    reoEntry(dp, 0, rx.refillBus[15], 15, uint32_t(eapol.size()));
    *dp.reo.theirs = 1 * dp.reo.words;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(got.size() == 2 && got[0].kind == kDpRxEthernet && got[1].kind == kDpRxEapol && dp.st.rxEapol == 2);
    CHECK(dp.reo.ours == 1 && chip.regs[kDpReo2Sw1R2 + 4] == 8);
  }
  // no room in the refill ring: the buffer is retained and published once firmware advances tail
  {
    *refill.tail = ((refill.ours + 1) % refill.entries) * refill.entryWords;   // the firmware has taken nothing new
    CHECK(httRefillFree(rx) == 0);
    fillRx(rx, 16, ip, 0);
    reoEntry(dp, 1, rx.refillBus[16], 16, uint32_t(ip.size()));
    *dp.reo.theirs = 2 * dp.reo.words;
    const uint32_t full = dp.st.rxRecycleFull, posted = rx.refillPosted;
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(dp.st.rxRecycleFull == full + 1 && rx.returnCount == 1 && rx.held[16] && rx.refillPosted == posted);
    CHECK(!httRefillReturn(rx, 16, rx.refillBus[16]));
    // Retry the same buffer on both completion paths while it is still waiting for refill space.
    const unsigned delivered = unsigned(got.size());
    const DpStats beforeDuplicate = dp.st;
    reoEntry(dp, dp.reo.ours, rx.refillBus[16], 16, uint32_t(ip.size()));
    *dp.reo.theirs = (dp.reo.ours + 1) * dp.reo.words;
    uint8_t *release = dp.rel3.va;
    put32(release, uint32_t(rx.refillBus[16]));
    put32(release + 4, uint32_t(rx.refillBus[16] >> 32) | 6u << 8 | 16u << 12);
    put32(release + 8, 2);
    *dp.rel3.theirs = 8;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(got.size() == delivered && rx.returnCount == 1 && rx.held[16] && rx.refillPosted == posted);
    CHECK(dp.st.rxHeldDuplicates == 2 && dp.st.rxRbm6 == beforeDuplicate.rxRbm6);
    CHECK(dp.st.rxBadCookie == beforeDuplicate.rxBadCookie);
    CHECK(dp.st.relRecorded == 1 && !dp.st.rel[0].descRead && !dp.st.relDelivered);
    // Restore the release-ring fixture for the separate accounting checks below.
    dp.rel3.ours = 0;
    *dp.rel3.theirs = 0;
    dp.st = beforeDuplicate;
    *refill.tail = refill.ours * refill.entryWords;
    CHECK(dpPoll(dp, io, deliver) == 0 && rx.refillPosted == posted + 1 && !rx.returnCount && !rx.held[16]);
  }

  // ---- the release rings: a receive buffer back on WBM2SW3 is posted again; an unknown one is only counted
  {
    uint8_t *e = dp.rel3.va;
    put32(e, uint32_t(rx.refillBus[13]));
    put32(e + 4, (uint32_t(rx.refillBus[13] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 13u << 12);
    put32(e + 8, kDpRelSrcRxdma | 4u << 19);   // released by the receive DMA, its error 4
    std::vector<uint8_t> group = ethFrame(0x0806, 50, 0x22);
    group[0] = 0xff;                          // a broadcast
    fillRx(rx, 13, group, 0, 1u << 28 | kRxDescMcbc);
    put32(e + 32, 0x12345678);   // the next entry: not a buffer of ours
    put32(e + 36, 0xffu << 12);
    put32(e + 40, kDpRelSrcReo | 1u << 24 | 7u << 26);
    *dp.rel3.theirs = 2 * dp.rel3.words;
    const uint32_t before = dp.st.rxRecycled;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(dp.st.relEntries == 2 && dp.st.relRecycled == 1 && dp.st.relOther == 1 && dp.st.rxRecycled == before);
    // why: by source and code, and the first one read out of its buffer
    CHECK(dp.st.relBySource[kDpRelSrcRxdma] == 1 && dp.st.relRxdmaError[4] == 1 && dp.st.relBySource[kDpRelSrcReo] == 1 &&
          dp.st.relReoError[7] == 1 && dp.st.relGroup == 1 && dp.st.relUnicast == 0 && dp.st.relRecorded == 2);
    CHECK(dp.st.rel[0].descRead && dp.st.rel[0].groupAddressed && dp.st.rel[0].etherType == 0x0806 &&
          (dp.st.rel[0].info13 & (1u << 28)) && dp.st.rel[0].length == group.size());
    CHECK(!dp.st.rel[1].descRead && dp.st.rel[1].reoPush == 1 && dp.st.rel[1].reoError == 7);
    // boot 10g: a group frame the reorder unit released for want of a queue (push 0, error 0), decrypted and whole, is
    // delivered; one with a descriptor error is not
    got.clear();
    std::vector<uint8_t> arp = ethFrame(0x0806, 46, 0x33);
    arp[0] = 0xff;
    fillRx(rx, 20, arp, 2, kRxDescMcbc);
    fillRx(rx, 21, arp, 0, kRxDescMcbc | 1u << 29);
    uint8_t *f = dp.rel3.va + 2 * 32;
    put32(f, uint32_t(rx.refillBus[20]));
    put32(f + 4, (uint32_t(rx.refillBus[20] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 20u << 12);
    put32(f + 8, kDpRelSrcReo);
    put32(f + 32, uint32_t(rx.refillBus[21]));
    put32(f + 36, (uint32_t(rx.refillBus[21] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 21u << 12);
    put32(f + 40, kDpRelSrcReo);
    *dp.rel3.theirs = 4 * dp.rel3.words;
    const uint32_t frames = dp.st.rxFrames;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(got.size() == 1 && got[0].kind == kDpRxEthernet && got[0].bytes == arp);
    CHECK(dp.st.relDelivered == 1 && dp.st.rxFrames == frames + 1 && dp.st.relRecycled == 3);
    CHECK(chip.regs[kDpWbm2Sw0R2 + 3 * 8 + 4] == 4 * 8);
  }
  // ---- rel3 non-coherent fallback calls dp.syncForCpu before reading kRxDescInfo*, and skips when coherent
  {
    struct RelSyncLog {
      unsigned calls = 0;
      const void *lastAddr = nullptr;
      uint32_t lastLen = 0;
      static void onCpu(void *ctx, const void *addr, uint32_t len) {
        auto *s = static_cast<RelSyncLog *>(ctx);
        ++s->calls;
        s->lastAddr = addr;
        s->lastLen = len;
      }
    } slog;
    void *const savedCtx = dp.syncCtx;
    auto *const savedFn = dp.syncForCpu;
    const bool savedCoherent = dp.coherentActive;
    dp.syncCtx = &slog;
    dp.syncForCpu = RelSyncLog::onCpu;

    // Non-coherent: REO release with no queue (delivered) syncs ONCE before descriptor read (no double-sync in deliverBufferEx).
    dp.coherentActive = false;
    std::vector<uint8_t> arpNc = ethFrame(0x0806, 46, 0x44);
    arpNc[0] = 0xff;
    fillRx(rx, 22, arpNc, 0, kRxDescMcbc);
    uint8_t *e = dp.rel3.va + 4 * 32;
    put32(e, uint32_t(rx.refillBus[22]));
    put32(e + 4, (uint32_t(rx.refillBus[22] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 22u << 12);
    put32(e + 8, kDpRelSrcReo);
    *dp.rel3.theirs = 5 * dp.rel3.words;
    const uint32_t cleansBefore = dp.st.rxCacheCleans;
    const uint32_t skipsBefore = dp.st.rxCacheSkips;
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(slog.calls == 1 && slog.lastAddr == rx.refillVa[22] && slog.lastLen == kRxBufferBytes);
    CHECK(dp.st.rxCacheCleans == cleansBefore + 1 && dp.st.rxCacheSkips == skipsBefore);

    // Coherent: skips syncForCpu and counts rxCacheSkips.
    dp.coherentActive = true;
    fillRx(rx, 23, arpNc, 0, kRxDescMcbc);
    e = dp.rel3.va + 5 * 32;
    put32(e, uint32_t(rx.refillBus[23]));
    put32(e + 4, (uint32_t(rx.refillBus[23] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 23u << 12);
    put32(e + 8, kDpRelSrcReo);
    *dp.rel3.theirs = 6 * dp.rel3.words;
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(slog.calls == 1);
    CHECK(dp.st.rxCacheCleans == cleansBefore + 1 && dp.st.rxCacheSkips == skipsBefore + 1);

    dp.syncCtx = savedCtx;
    dp.syncForCpu = savedFn;
    dp.coherentActive = savedCoherent;
  }
  // ---- the exception ring: counted, its push reason and error kept, passed over
  {
    uint8_t *e = dp.reoExc.va;
    put32(e + 28, 1u << kDpReoPushShift | 5u << kDpReoErrShift);
    *dp.reoExc.theirs = dp.reoExc.words;
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(dp.st.excEntries == 1 && dp.st.lastPushReason == 1 && dp.st.lastErrorCode == 5);
    CHECK(chip.regs[kDpReo2Sw0R2 + 4] == 8);
  }
  // ---- 2026-11-20 (WIFI-RX-STALL.md): an exception naming one of our MSDU link descriptors gives its receive buffers back
  {
    const uint32_t index = 7;
    uint8_t *link = dp.linkVa + index * kDpLinkDescBytes;
    std::memset(link, 0, kDpLinkDescBytes);
    for (uint32_t m = 0; m < 2; ++m) {
      const uint32_t cookie = 30 + m;
      uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
      put32(info, uint32_t(rx.refillBus[cookie]));
      put32(info + 4, (uint32_t(rx.refillBus[cookie] >> 32) & 0xffu) | kDpRbmSw1 << 8 | cookie << 12);
    }
    uint8_t *e = dp.reoExc.va + 1 * dp.reoExc.words * 4;
    const uint64_t bus = dp.linkBus + index * kDpLinkDescBytes;
    put32(e, uint32_t(bus));
    put32(e + 4, (uint32_t(bus >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | index << 12);
    put32(e + 28, kDpReoBufTypeLinkDesc | 2u << kDpReoPushShift);
    uint8_t *f = dp.reoExc.va + 2 * dp.reoExc.words * 4;   // a foreign link descriptor: counted, nothing taken back
    put32(f, 0x1000);
    put32(f + 4, 900u << 12);
    put32(f + 28, kDpReoBufTypeLinkDesc);
    uint8_t *g = dp.reoExc.va + 3 * dp.reoExc.words * 4;   // an MSDU buffer itself
    put32(g, uint32_t(rx.refillBus[33]));
    put32(g + 4, (uint32_t(rx.refillBus[33] >> 32) & 0xffu) | kDpRbmSw1 << 8 | 33u << 12);
    put32(g + 28, 0);
    *dp.reoExc.theirs = 4 * dp.reoExc.words;
    const uint32_t posted = rx.refillPosted;
    CHECK(dpPoll(dp, io, deliver) == 3);
    CHECK(dp.st.excEntries == 4 && dp.st.excLinks == 1 && dp.st.excLinkForeign == 1);
    CHECK(dp.st.excBufRecycled == 3 && rx.refillPosted == posted + 3);
    CHECK(dp.st.excLinksReturned == 1 && !dp.st.excLinksRelMsdu && dp.sw2wbm.ours == 1 && chip.regs[kDpSw2WbmR2] == 8);
    CHECK(get32(dp.sw2wbm.va) == uint32_t(bus));
    CHECK(get32(dp.sw2wbm.va + 4) == ((uint32_t(bus >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | index << 12));
    CHECK(get32(dp.sw2wbm.va + 8) ==
          (kDpRelSrcSw | (kDpWbmRelBmActPutInIdle << kDpWbmRelBmActShift) | (kDpWbmRelDescTypeMsduLink << kDpWbmRelDescTypeShift)));
  }

  // ---- the peer map's search entry (the second and third forms) and the first form's none
  {
    HttRx h;
    uint8_t m[16] = {};
    put32(m, kHttT2hPeerMap2 | 1u << 8 | 2u << 16);
    put32(m + 4, uint32_t(kAp[0] | kAp[1] << 8 | kAp[2] << 16 | uint32_t(kAp[3]) << 24));
    put32(m + 8, uint32_t(kAp[4] | kAp[5] << 8) | 58u << 16);
    put32(m + 12, 0x0123);
    httReceive(h, m, 16);
    const HttPeerMap *p = httPeerMapOf(h, 1, kAp);
    CHECK(p && p->hasSearch && p->hwPeerId == 58 && p->astHash == 0x123 && p->peerId == 2);
    put32(m, kHttT2hPeerMap3 | 1u << 8 | 3u << 16);
    put32(m + 12, 61u | 0x0456u << 16);
    httReceive(h, m, 16);
    p = httPeerMapOf(h, 1, kAp);
    CHECK(p && p->hasSearch && p->hwPeerId == 61 && p->astHash == 0x456 && p->peerId == 3);
    put32(m, kHttT2hPeerMap | 1u << 8 | 4u << 16);
    httReceive(h, m, 12);
    p = httPeerMapOf(h, 1, kAp);
    CHECK(p && !p->hasSearch && p->peerId == 4);
  }

  // ---- the transmit side
  std::vector<uint8_t> out = ethFrame(kEtherTypeEapol, 121 - 14, 0x77);
  CHECK(!dpSend(dp, io, out.data(), uint32_t(out.size())) && dp.st.txNotReady == 1);
  HttPeerMap peer;
  peer.hasSearch = true;
  peer.hwPeerId = 58;
  peer.astHash = 0x123;
  dpTxSetupPeer(dp, io, 1, kDpPdevSingle, &peer);
  CHECK(dp.txReady);
  CHECK(chip.regs[kDpTclBankConfig] == 0x4a04u);
  CHECK(dpSend(dp, io, out.data(), uint32_t(out.size())));
  {
    const uint8_t *e = dp.tcl.va;
    CHECK(get32(e) == uint32_t(dp.tx[0].bus));
    CHECK(get32(e + 4) == ((uint32_t(dp.tx[0].bus >> 32) & 0xffu) | 5u << 8 | 0u << 12));
    CHECK(get32(e + 8) == 0);                                        // a buffer, bank 0
    CHECK(get32(e + 12) == (1u | 1u << 3 | 0u << 11) << 16);         // vdev based, vdev 1, radio 0
    CHECK(get32(e + 16) == 121);
    CHECK(get32(e + 20) == (1u | 0u << 4 | 1u << 24));               // TID overwritten (0), vdev 1
    CHECK(get32(e + 24) == (58u | 0x3u << 20));
    CHECK(get32(e + 28) == 0);
    CHECK(std::memcmp(dp.tx[0].va, out.data(), out.size()) == 0);
    CHECK(chip.regs[kDpTcl1R2] == 8);
    CHECK(dp.tx[0].busy && dp.st.txEapol == 1 && dp.st.txFrames == 1 && dp.st.txBytes == 121);
  }
  // its completion: acknowledged, the buffer free again, our tail moved
  {
    uint8_t *e = dp.txComp.va;
    put32(e, uint32_t(dp.tx[0].bus));
    put32(e + 4, (uint32_t(dp.tx[0].bus >> 32) & 0xffu) | 5u << 8 | 0u << 12);
    put32(e + 8, kDpRelSrcTqm | 0u << kDpTqmReasonShift);
    *dp.txComp.theirs = dp.txComp.words;
    CHECK(dpPoll(dp, io, deliver) == 1);
    CHECK(dp.st.txCompletions == 1 && dp.st.txAcked == 1 && !dp.tx[0].busy);
    CHECK(chip.regs[kDpWbm2Sw0R2 + 4] == 8);
  }
  // a frame not acknowledged (reason 2), one released by the firmware, one with a cookie that is not in flight
  {
    CHECK(dpSend(dp, io, out.data(), uint32_t(out.size())));   // buffer 0 again, slot 1
    uint8_t *e = dp.txComp.va + 8 * 4;
    put32(e, uint32_t(dp.tx[0].bus));
    put32(e + 4, (uint32_t(dp.tx[0].bus >> 32) & 0xffu) | 5u << 8);
    put32(e + 8, kDpRelSrcTqm | 2u << kDpTqmReasonShift);
    e += 32;
    put32(e, uint32_t(dp.tx[3].bus));
    put32(e + 4, (uint32_t(dp.tx[3].bus >> 32) & 0xffu) | 5u << 8 | 3u << 12);
    put32(e + 8, kDpRelSrcFw);
    *dp.txComp.theirs = 3 * dp.txComp.words;
    CHECK(dpPoll(dp, io, deliver) == 2);
    CHECK(dp.st.txNotAcked == 1 && dp.st.txFwReleased == 1 && dp.st.txBadCookie == 1);
    CHECK(dp.st.lastTxSource == kDpRelSrcFw);   // the last one seen
    CHECK(!dp.tx[0].busy);
  }
  // the limits: too short, too long, every buffer in flight
  CHECK(!dpSend(dp, io, out.data(), 10) && dp.st.txTooLong == 1);
  {
    std::vector<uint8_t> big(kDpTxBufferBytes + 1, 0);
    CHECK(!dpSend(dp, io, big.data(), uint32_t(big.size())) && dp.st.txTooLong == 2);
  }
  uint32_t sent = 0;
  while (true) {
    *dp.tcl.theirs = dp.tcl.ours * dp.tcl.words;
    if (!dpSend(dp, io, out.data(), uint32_t(out.size()))) break;
    ++sent;
  }
  CHECK(sent == kDpTxBuffers && dp.st.txNoBuffer == 1);
  // inline reap inside dpSend frees a completed cookie without waiting for dpPoll
  {
    *dp.tcl.theirs = dp.tcl.ours * dp.tcl.words;
    const uint32_t compSlot = dp.txComp.ours;
    uint8_t *e = dp.txComp.va + compSlot * dp.txComp.words * 4;
    put32(e, uint32_t(dp.tx[42].bus));
    put32(e + 4, (uint32_t(dp.tx[42].bus >> 32) & 0xffu) | 5u << 8 | 42u << 12);
    put32(e + 8, kDpRelSrcTqm);
    *dp.txComp.theirs = ((compSlot + 1) % dp.txComp.entries) * dp.txComp.words;
    CHECK(dpSend(dp, io, out.data(), uint32_t(out.size())));
    CHECK(dp.tx[42].busy && dp.freeTx == kDpTxBuffers);
  }
  // stale/duplicate completions cannot corrupt the free list; full reverse-order wrap returns all kDpTxBuffers cookies
  {
    const uint32_t badBefore = dp.st.txBadCookie;
    uint32_t head = dp.txComp.ours;
    auto pushComp = [&](uint64_t bus, uint32_t cookie) {
      uint8_t *e = dp.txComp.va + head * dp.txComp.words * 4;
      put32(e, uint32_t(bus));
      put32(e + 4, (uint32_t(bus >> 32) & 0xffu) | 5u << 8 | cookie << 12);
      put32(e + 8, kDpRelSrcTqm);
      head = (head + 1) % dp.txComp.entries;
    };
    pushComp(dp.tx[1].bus + 4096, 1);
    *dp.txComp.theirs = head * dp.txComp.words;
    CHECK(dpPoll(dp, io, deliver) == 1 && dp.st.txBadCookie == badBefore + 1 && dp.tx[1].busy);
    for (uint32_t i = kDpTxBuffers; i != 0; --i) pushComp(dp.tx[i - 1].bus, i - 1);
    *dp.txComp.theirs = head * dp.txComp.words;
    CHECK(dpPoll(dp, io, deliver) == kDpTxBuffers);
    for (const DpTxBuf &b : dp.tx) CHECK(!b.busy);
    pushComp(dp.tx[1].bus, 1);
    *dp.txComp.theirs = head * dp.txComp.words;
    CHECK(dpPoll(dp, io, deliver) == 1 && dp.st.txBadCookie == badBefore + 2 && !dp.tx[1].busy);
  }
  // the TCL ring full before the buffers run out (full ring must not pop a free cookie)
  {
    *dp.tcl.theirs = dp.tcl.ours * dp.tcl.words;   // everything so far read
    uint32_t more = 0;
    while (dpSend(dp, io, out.data(), uint32_t(out.size()))) ++more;
    CHECK(more == kDpTclEntries - 1 && dp.st.txRingFull == 1);
    const uint32_t headBefore = dp.freeTx;
    CHECK(headBefore < kDpTxBuffers && !dp.tx[headBefore].busy);
    CHECK(!dpSend(dp, io, out.data(), uint32_t(out.size())));
    CHECK(dp.st.txRingFull == 2 && dp.freeTx == headBefore && !dp.tx[headBefore].busy);
    *dp.tcl.theirs = ((dp.tcl.ours + 2) % dp.tcl.entries) * dp.tcl.words;
    CHECK(dpSend(dp, io, out.data(), uint32_t(out.size())) && dp.tx[headBefore].busy);
  }
  dpTxStop(dp);
  CHECK(!dpSend(dp, io, out.data(), uint32_t(out.size())));

  // ---- block by block (boot 10c's reset): the trace comes before each block's first access, and the owner may stop early
  {
    Arena a2;
    uint8_t *w2 = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, 32u << 20));
    arenaInit(a2, w2, 0x2000'0000ull, 32u << 20);
    Dp d2;
    CHECK(dpPlan(d2, a2, &rx));
    Chip c2;
    ChipIo io2{&c2, chipRead, chipWrite};
    std::vector<std::pair<uint32_t, size_t>> traced;   // block, accesses before it
    dpProgramBlocks(d2, io2, kDpBlockTcl, [&](uint32_t block) { traced.push_back({block, c2.writes.size()}); });
    CHECK(traced.size() == 4 && traced[0].first == kDpBlockProbe && traced[3].first == kDpBlockTcl);
    CHECK(traced[0].second == 0 && traced[1].second == 0);   // block 0 only reads
    CHECK(!d2.programmed && d2.blocksDone == 4);
    CHECK(written(c2, kDpIdleLinkR0) && written(c2, kDpSw2WbmR0) && written(c2, kDpTcl1R0));
    CHECK(!written(c2, kDpWbm2Sw0R0) && !written(c2, kDpReo2Sw1R0) && !written(c2, kDpReoDestIx2));
    // each block's first write is inside the range the trace names
    for (size_t i = 1; i < traced.size(); ++i) {
      const DpBlockRange g = dpBlockRange(d2, traced[i].first);
      const uint32_t first = c2.writes[traced[i].second].first;
      CHECK(first >= g.first && first <= g.last);
    }
    a2.used = 0;
    Dp d3;
    CHECK(dpPlan(d3, a2, &rx));
    uint32_t shadow[kShadowRegisters] = {};
    const unsigned nShadow = shadowList(shadow, kShadowRegisters, kShadowRingsPlanned, kShadowRingsPlannedCount);
    CHECK(nShadow == kShadowRingsPlannedTotal);
    dpBindShadow(d3, shadow, nShadow);
    dpConfigureCmem(d3, 0x00100000ull, 0x10000ull, true);
    Chip c3;
    ChipIo io3{&c3, chipRead, chipWrite};
    uint32_t calls = 0;
    dpProgramRange(d3, io3, 0, kDpBlockReoSetup, [&](uint32_t) { ++calls; });
    CHECK(calls == kDpBlockReoSetup + 1 && !d3.programmed && d3.blocksDone == kDpBlockReoSetup + 1 && !d3.hwCcConfigured);
    CHECK(c3.regs[0x00100000u] == uint32_t(d3.sptBus >> kDpSptAlignShift));
    CHECK(get32(d3.reoCmd.va + 8) == 1u);
    CHECK(get32(d3.reoCmd.va + (kDpReoCmdEntries - 1) * kDpReoCmdEntryWords * 4 + 8) == kDpReoCmdEntries);
    CHECK(written(c3, kDpTclDscpTidMap) && (c3.regs[kDpTclCmnCtrl] & kDpTclDscpTidMapProgEn) == 0);
    CHECK(d3.idle.shadowReg >= kShadowBase && c3.regs[d3.idle.shadowReg] == d3.linkDescs * d3.idle.words);
    dpProgramRange(d3, io3, kDpBlockCc, kDpBlocks - 1, [&](uint32_t) { ++calls; });
    CHECK(calls == kDpBlocks && d3.programmed && d3.blocksDone == kDpBlocks && d3.hwCcConfigured &&
          dpCookieConversionOn(d3));
    CHECK(c3.regs[kDpReoSwCookieCfg0] == 0x00100000u);
    CHECK(c3.regs[kDpReoSwCookieCfg1] == 0x001d1310u);
    CHECK(c3.regs[kDpWbmSwCookieCfg0] == 0x00100000u);
    CHECK(c3.regs[kDpWbmSwCookieCfg1] == 0x00051310u);
    CHECK(c3.regs[kDpWbmSwCookieCfg2] == 0x0000004bu && d3.wbmCookieCfg2 == 0x0000004bu);
    CHECK(c3.regs[kDpWbmCookieConvert] == 0x000001bau && d3.wbmCookieConvert == 0x000001bau);
    CHECK(c3.regs[kDpWbmSwCookieCfg3] == 0x00020000u && d3.wbmCookieCfg3 == 0x00020000u);
    CHECK(written(c3, kDpReoErrDstRemap0) && c3.regs[kDpReoErrDstRemap0] == 0u);
    CHECK(written(c3, kDpReoErrDstRemap1) && c3.regs[kDpReoErrDstRemap1] == 0u);
    CHECK(written(c3, kDpReoPnInDest) && c3.regs[kDpReoPnInDest] == 1u);
    CHECK(c3.regs[kDpReoDestIx3] == 0x11111111u);
    // hwcc=0 (the A/B option): Stage B REO setup runs, HWCC registers stay untouched.
    a2.used = 0;
    Dp d4;
    CHECK(dpPlan(d4, a2, &rx));
    dpBindShadow(d4, shadow, nShadow);
    dpConfigureCmem(d4, 0x00100000ull, 0x10000ull, false);
    Chip c4;
    ChipIo io4{&c4, chipRead, chipWrite};
    dpProgramRange(d4, io4, 0, kDpBlocks - 1, [](uint32_t) {});
    CHECK(d4.programmed && d4.blocksDone == kDpBlocks && !d4.hwCcConfigured && !dpCookieConversionOn(d4));
    CHECK(!written(c4, kDpReoSwCookieCfg0) && !written(c4, kDpReoSwCookieCfg1));
    CHECK(!written(c4, kDpWbmSwCookieCfg0) && !written(c4, kDpWbmSwCookieCfg1) && !written(c4, kDpWbmSwCookieCfg2) &&
          !written(c4, kDpWbmSwCookieCfg3) && !written(c4, kDpWbmCookieConvert));
    CHECK(written(c4, kDpReoErrDstRemap0) && c4.regs[kDpReoErrDstRemap0] == 0u);
    CHECK(written(c4, kDpReoPnInDest) && c4.regs[kDpReoPnInDest] == 1u);
    CHECK(c4.regs[kDpReoDestIx3] == 0x11111111u);
    for (uint32_t b = 0; b < kDpBlocks; ++b) CHECK(dpBlockName(b)[0] != '?');
    std::free(w2);
  }

  // ---- a window too small for the data path: dpPlan says so
  {
    Arena tiny;
    std::vector<uint8_t> small(64 * 1024);
    arenaInit(tiny, small.data(), 0x8000'0000ull, uint32_t(small.size()));
    Dp none;
    CHECK(!dpPlan(none, tiny, &rx) && !none.planned);
  }
  testKiwiRx(arena, rx, dp, io, RxLayout::Kiwi, 272);
  testKiwiRx(arena, rx, dp, io, RxLayout::KiwiMode4, 400);
  testRxSelectionAndLayoutPairing(arena, rx, dp, io);
  testReoDestinations(arena, rx, dp, false);
  testReoDestinations(arena, rx, dp, true);
  testRepostBoundary(arena, rx, dp, io);
  testKiwiReoGeometryAndPostRepostScope(arena, rx, dp);
  testCookieConversion(arena, rx);

  // Paired OpenBSD qwz 68 B HTT 0x0c + 400 B RxLayout::Port unpack (L3 pad 0..2, Ethernet & EAPOL).
  {
    uint8_t sel[128];
    for (uint32_t radio = 0; radio < kRxRadios; ++radio) {
      std::memset(sel, 0xa5, sizeof sel);
      CHECK(httBuildRxSelectionQwz(sel, 67, radio) == 0);
      CHECK(httBuildRxSelectionForMode(sel, sizeof sel, radio, HttRxSelMode::Qwz68) == 68);
      CHECK(get32(sel) == (kHttMsgRxRingSelectionCfg | ((radio + 1u) << 8) | (kHttRingRxdmaHostBuf << 16) | kHttRxSelOffsetValid));
      CHECK(get32(sel + 4) == kRxBufferBytes);
      CHECK(get32(sel + 16) == kHttRxSelCtrlBar);
      CHECK(get32(sel + 20) == (kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull));
      CHECK(get32(sel + 24) == kHttRxSelTlvs);
      CHECK(get32(sel + 28) == 0x01100190u);
      CHECK(get32(sel + 32) == 0x00900000u);
      CHECK(get32(sel + 36) == 0u && get32(sel + 64) == 0u && sel[68] == 0xa5);
    }
    CHECK(httBuildRxSelectionQwz(sel, sizeof sel, 2) == 0 && httBuildRxSelectionQwz(nullptr, sizeof sel, 0) == 0);
    CHECK(rxLayoutForSelectionMode(HttRxSelMode::Qwz68) == RxLayout::Port);
    arena.used = 0;
    CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx, rxLayoutForSelectionMode(HttRxSelMode::Qwz68)));
    httFill(rx);
    dpProgram(dp, io);
    rx.ring[kHttRefill].announced = true;
    *rx.ring[kHttRefill].tail = 8 * rx.ring[kHttRefill].entryWords;
    for (unsigned pad = 0; pad <= 2; ++pad) {
      const auto f = (pad == 2) ? ethFrame(kEtherTypeEapol, 72, 0x3a) : ethFrame(0x0800, 60 + pad, uint8_t(0x10 + pad));
      fillRx(rx, pad, f, pad);
      reoEntry(dp, pad, rx.refillBus[pad], pad, uint32_t(f.size()));
    }
    *dp.reo.theirs = 3 * dp.reo.words;
    unsigned gotEth = 0, gotEapol = 0;
    CHECK(dpPoll(dp, io, [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
      if (kind == kDpRxEapol) ++gotEapol;
      else ++gotEth;
      CHECK(length >= 14 && (frame - rx.refillVa[gotEth + gotEapol - 1]) == int(400u + (gotEth + gotEapol - 1)));
    }) == 3);
    CHECK(gotEth == 2 && gotEapol == 1 && dp.st.rxRecycled == 3);
  }

  // REO push-reason filter, REO exception link return (PUT_IN_IDLE, REL_MSDU, SW2WBM full/wrap), and WBM validation.
  {
    arena.used = 0;
    CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx));
    httFill(rx);
    dpProgram(dp, io);
    rx.ring[kHttRefill].announced = true;
    *rx.ring[kHttRefill].tail = 128 * rx.ring[kHttRefill].entryWords;
    std::vector<uint32_t> kinds;
    auto sink = [&](uint32_t kind, const uint8_t *, uint32_t) { kinds.push_back(kind); };

    // REO DST: push_reason 0 reclaims ownership but never delivers; push_reason 1 delivers.
    fillRx(rx, 0, ethFrame(0x0800, 60, 1), 0);
    fillRx(rx, 1, ethFrame(0x0800, 60, 2), 0);
    reoEntry(dp, 0, rx.refillBus[0], 0, 74, kDpMsduFirst | kDpMsduLast, kDpReoPushErrDetected << kDpReoPushShift);
    reoEntry(dp, 1, rx.refillBus[1], 1, 74, kDpMsduFirst | kDpMsduLast, kDpReoPushRoutingInstruction << kDpReoPushShift);
    *dp.reo.theirs = 2 * dp.reo.words;
    CHECK(dpPoll(dp, io, sink) == 2 && kinds.size() == 1 && dp.st.rxPushReasonFiltered == 1 && dp.st.rxRecycled == 2);

    // REO exception: owned link with foreign MSDU RBM returns REL_MSDU without reclaiming foreign buffers;
    // SW2WBM backpressure pauses before consuming owned link entries and resumes after tail advances across wrap.
    {
      const uint32_t foreignIdx = 2;
      uint8_t *flink = dp.linkVa + foreignIdx * kDpLinkDescBytes;
      std::memset(flink, 0, kDpLinkDescBytes);
      put32(flink + kDpLinkMsduAt, uint32_t(rx.refillBus[2]));
      put32(flink + kDpLinkMsduAt + 4, (uint32_t(rx.refillBus[2] >> 32) & 0xffu) | 2u << 8 | 2u << 12);
      uint8_t *e = dp.reoExc.va;
      const uint64_t fbus = dp.linkBus + foreignIdx * kDpLinkDescBytes;
      put32(e, uint32_t(fbus));
      put32(e + 4, (uint32_t(fbus >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | foreignIdx << 12);
      put32(e + 28, kDpReoBufTypeLinkDesc);
      *dp.reoExc.theirs = dp.reoExc.words;
      const uint32_t posted0 = rx.refillPosted;
      CHECK(dpPoll(dp, io, sink) == 1 && dp.st.excLinks == 1 && dp.st.excLinksReturned == 1 &&
            dp.st.excLinksRelMsdu == 1 && rx.refillPosted == posted0);
      CHECK(get32(dp.sw2wbm.va + 8) ==
            (kDpRelSrcSw | (kDpWbmRelBmActRelMsdu << kDpWbmRelBmActShift) | (kDpWbmRelDescTypeMsduLink << kDpWbmRelDescTypeShift)));

      // Position SW2WBM near wrap with only 1 free slot, enqueue 2 owned 6-MSDU links (with duplicate/held rejection).
      dp.sw2wbm.ours = dp.sw2wbm.entries - 2;
      *dp.sw2wbm.theirs = ((dp.sw2wbm.ours + 2) % dp.sw2wbm.entries) * dp.sw2wbm.words;   // 1 free slot before tail
      for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t idx = 3 + k;
        uint8_t *link = dp.linkVa + idx * kDpLinkDescBytes;
        std::memset(link, 0, kDpLinkDescBytes);
        for (uint32_t m = 0; m < kDpMsdusPerLink; ++m) {
          const uint32_t c = 10 + k * kDpMsdusPerLink + (m == 5 && k == 0 ? 0 : m);   // k=0 slot 5 duplicates slot 0
          uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
          put32(info, uint32_t(rx.refillBus[c]));
          put32(info + 4, (uint32_t(rx.refillBus[c] >> 32) & 0xffu) | kDpRbmSw1 << 8 | c << 12);
        }
        uint8_t *ex = dp.reoExc.va + (dp.reoExc.ours + k) * dp.reoExc.words * 4;
        const uint64_t lbus = dp.linkBus + idx * kDpLinkDescBytes;
        put32(ex, uint32_t(lbus));
        put32(ex + 4, (uint32_t(lbus >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | idx << 12);
        put32(ex + 28, kDpReoBufTypeLinkDesc);
      }
      *dp.reoExc.theirs = (dp.reoExc.ours + 2) * dp.reoExc.words;
      const uint32_t posted1 = rx.refillPosted;
      CHECK(dpPoll(dp, io, sink) == 1 && dp.st.excSw2WbmFull == 1 && dp.st.excLinksReturned == 2);
      CHECK(dp.st.excBufRecycled == 5 && dp.st.rxHeldDuplicates == 1 && rx.refillPosted == posted1 + 5);
      CHECK(dp.sw2wbm.ours == dp.sw2wbm.entries - 1);
      // Advance SW2WBM tail across wrap; remaining link drains into slot 63 and wraps ours to 0.
      *dp.sw2wbm.theirs = dp.sw2wbm.ours * dp.sw2wbm.words;
      CHECK(dpPoll(dp, io, sink) == 1 && dp.st.excLinksReturned == 3 && dp.st.excBufRecycled == 11);
      CHECK(dp.sw2wbm.ours == 0 && rx.refillPosted == posted1 + 11);
    }

    // WBM2SW3: reject bad descriptor type (MSDU_LINK), bad source (TQM/FW/SW), and bad RBM (0/1) on both unconverted and CC.
    {
      const uint32_t badCases[][2] = {
          // {info1_rbm_cookie, info0}
          {(kDpRbmSw1 << 8) | (30u << 12), kDpRelSrcRxdma | (kDpWbmRelDescTypeMsduLink << kDpWbmRelDescTypeShift)},
          {(kDpRbmSw1 << 8) | (31u << 12), kDpRelSrcTqm},
          {(kDpRbmSw1 << 8) | (32u << 12), kDpRelSrcFw},
          {(kDpRbmSw1 << 8) | (33u << 12), kDpRelSrcSw},
          {(0u << 8) | (34u << 12), kDpRelSrcRxdma},
          {(kDpRbmIdleDescDev0 << 8) | (35u << 12), kDpRelSrcReo},
          {(0u << 8) | (36u << 12), kDpRelSrcReo | kDpWbmRxCcDone | (1u << kDpWbmRxCcRbmShift)},
      };
      const uint32_t n = uint32_t(sizeof badCases / sizeof badCases[0]);
      const uint32_t baseSlot = dp.rel3.ours;
      for (uint32_t i = 0; i < n; ++i) {
        uint8_t *e = dp.rel3.va + ((baseSlot + i) % dp.rel3.entries) * dp.rel3.words * 4;
        std::memset(e, 0, dp.rel3.words * 4);
        const uint32_t c = 30u + i;
        if (badCases[i][1] & kDpWbmRxCcDone) {
          const uint64_t tag = uint64_t(kDpSptVaTag) << 32 | c;
          put32(e, uint32_t(tag));
          put32(e + 4, uint32_t(tag >> 32));
        } else {
          put32(e, uint32_t(rx.refillBus[c]));
          put32(e + 4, (uint32_t(rx.refillBus[c] >> 32) & 0xffu) | badCases[i][0]);
        }
        put32(e + 8, badCases[i][1]);
      }
      *dp.rel3.theirs = ((baseSlot + n) % dp.rel3.entries) * dp.rel3.words;
      const uint32_t posted2 = rx.refillPosted, relBefore = dp.st.relRecycled;
      CHECK(dpPoll(dp, io, sink) == n && rx.refillPosted == posted2 && dp.st.relRecycled == relBefore);
      CHECK(dp.st.relBadDescType == 1 && dp.st.relBadSource == 3 && dp.st.relBadRbm == 3 && dp.st.relOther == n);
      for (uint32_t i = 0; i < n; ++i) CHECK(!rx.held[30u + i]);
    }
  }
  // ---- NAPI budget (64 entries per poll) and dpTrafficPending across full-ring bursts
  {
    arena.used = 0;
    CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx));
    CHECK(dp.rxLayout == RxLayout::Port);
    httFill(rx);
    dpProgram(dp, io);
    HttRing &burstRefill = rx.ring[kHttRefill];
    burstRefill.announced = true;
    uint32_t produced = 0, delivered = 0;
    for (unsigned burst : {200u, 2047u}) {
      const uint32_t burstPostedBefore = rx.refillPosted;
      unsigned head = dp.reo.ours;
      for (unsigned i = 0; i < burst; ++i) {
        const unsigned tail = *burstRefill.tail / burstRefill.entryWords;
        CHECK(tail != burstRefill.ours && (head + 1) % dp.reo.entries != dp.reo.ours);
        const uint8_t *entry = burstRefill.va + tail * burstRefill.entryWords * 4;
        const uint32_t cookie = dpdetail::cookieOf(entry);
        put32(ip.data() + 14, produced++);
        fillRx(rx, cookie, ip, 0);
        reoEntry(dp, head, rx.refillBus[cookie], cookie, uint32_t(ip.size()));
        head = (head + 1) % dp.reo.entries;
        *burstRefill.tail = ((tail + 1) % burstRefill.entries) * burstRefill.entryWords;
      }
      *dp.reo.theirs = head * dp.reo.words;
      for (unsigned remaining = burst; remaining;) {
        const unsigned slice = remaining < kDpRxBudget ? remaining : kDpRxBudget;
        CHECK(dpTrafficPending(dp));
        const uint32_t before = rx.refillPosted;
        CHECK(dpPoll(dp, io, [&](uint32_t kind, const uint8_t *f, uint32_t length) {
          CHECK(kind == kDpRxEthernet && length == ip.size() && get32(f + 14) == delivered);
          ++delivered;
        }) == slice);
        CHECK(rx.refillPosted == before + slice && !rx.returnCount);
        remaining -= slice;
      }
      CHECK(!dpTrafficPending(dp) && delivered == produced && rx.refillPosted == burstPostedBefore + burst);
    }
    // Deferred refill credit also wakes dpTrafficPending once firmware advances tail.
    *burstRefill.tail = ((burstRefill.ours + 1) % burstRefill.entries) * burstRefill.entryWords;
    CHECK(httRefillReturn(rx, 0, rx.refillBus[0]) && !dpTrafficPending(dp));
    *burstRefill.tail = burstRefill.ours * burstRefill.entryWords;
    CHECK(dpTrafficPending(dp) && dpPoll(dp, io, deliver) == 0 && !dpTrafficPending(dp));
  }
  // ---- Stock Android non-ring DP MMIO overrides (default off vs opt-in stockMmio)
  {
    CHECK(!dp.stockMmio);
    arena.used = 0;
    Dp dStock;
    CHECK(dpPlan(dStock, arena, &rx));
    dStock.stockMmio = true;
    Chip cStock;
    ChipIo ioStock{&cStock, chipRead, chipWrite};
    dpProgramRange(dStock, ioStock, kDpBlockReoSetup, kDpBlockReoSetup, [](uint32_t) {});
    const DpBlockRange g = dpBlockRange(dStock, kDpBlockReoSetup);
    CHECK(g.last == kDpTclMiscCtrl6C0);
    CHECK(cStock.regs[kDpTclMiscCtrlA4] == 0x00000c04u && cStock.regs[kDpTclMiscCtrl6C0] == 0x00fac688u);
    CHECK(cStock.regs[kDpReoDestIx0] == 0x66543211u && cStock.regs[kDpReoDestIx2] == 0x21987321u &&
          cStock.regs[kDpReoDestIx3] == 0x73219873u);

    arena.used = 0;
    Dp dDef;
    CHECK(dpPlan(dDef, arena, &rx));
    Chip cDef;
    ChipIo ioDef{&cDef, chipRead, chipWrite};
    dpProgramRange(dDef, ioDef, kDpBlockReoSetup, kDpBlockReoSetup, [](uint32_t) {});
    CHECK(!written(cDef, kDpTclMiscCtrlA4) && !written(cDef, kDpTclMiscCtrl6C0) && !written(cDef, kDpReoDestIx0));
    CHECK(cDef.regs[kDpReoDestIx2] == kDpReoHashAllSw1 && cDef.regs[kDpReoDestIx3] == kDpReoHashAllSw1);

    // stockSrngReset writes kRingMiscReset (0x80) to r0 + kRingMisc BEFORE r0 BASE_LSB, whereas default does not.
    CHECK(!dDef.stockSrngReset);
    dpProgramRange(dDef, ioDef, kDpBlockSw2Wbm, kDpBlockSw2Wbm, [](uint32_t) {});
    for (const auto &w : cDef.writes)
      CHECK(!(w.first == dDef.sw2wbm.r0 + kRingMisc && w.second == kRingMiscReset));

    arena.used = 0;
    Dp dReset;
    CHECK(dpPlan(dReset, arena, &rx));
    dReset.stockSrngReset = true;
    Chip cReset;
    ChipIo ioReset{&cReset, chipRead, chipWrite};
    dpProgramRange(dReset, ioReset, kDpBlockSw2Wbm, kDpBlockSw2Wbm, [](uint32_t) {});
    CHECK(cReset.writes.size() >= 3);
    CHECK(cReset.writes[0].first == dReset.sw2wbm.r0 + kRingMisc && cReset.writes[0].second == kRingMiscReset);
    CHECK(cReset.writes[1].first == dReset.sw2wbm.r0);
    CHECK(cReset.regs[dReset.sw2wbm.r0 + kRingMisc] == (kRingMiscEnable | kRingMiscLoopCountDisable));

    // dpProgramPostWmiReo writes all 11 Stock Android post-WMI_INIT REO control registers.
    dpProgramPostWmiReo(dReset, ioReset);
    CHECK(cReset.regs[kDpReoGenEnable] == 0x807bff0du);
    CHECK(cReset.regs[kDpReoMiscCtrl] == 0x0c000008u);
    CHECK(cReset.regs[kDpReoAgingIx0 + 0] == kDpReoAgingBeUs && cReset.regs[kDpReoAgingIx0 + 4] == kDpReoAgingBeUs &&
          cReset.regs[kDpReoAgingIx0 + 8] == kDpReoAgingBeUs && cReset.regs[kDpReoAgingIx0 + 12] == kDpReoAgingVoUs);
    CHECK(cReset.regs[kDpReoDestIx2] == 0x21987321u && cReset.regs[kDpReoDestIx3] == 0x73219873u);
    CHECK(cReset.regs[kDpReoErrDstRemap0] == 0u && cReset.regs[kDpReoErrDstRemap1] == 0u &&
          cReset.regs[kDpReoPnInDest] == 1u);
  }

  {
    // Read-only RXDMA 88-word control snapshot and stage snapshot (piano-wifi-rxdmadiag):
    // must never write BAR0 and must skip the 7 unmapped 0xdeadc0de decode holes (4040..50, 4070..74).
    struct DiagChip {
      Chip chip;
      unsigned readCount = 0;
      bool holeRead = false;
    } dc;
    auto isHole = [](uint32_t addr) {
      return (addr >= 0x00944040u && addr <= 0x00944050u) || addr == 0x00944070u || addr == 0x00944074u;
    };
    for (unsigned i = 0; i < 8u; ++i) dc.chip.regs[0x00944000u + i * 4u] = 0x40000000u + i;
    for (unsigned i = 0; i < 24u; ++i) dc.chip.regs[0x00944040u + i * 4u] = 0x40400000u + i;
    for (unsigned i = 0; i < 32u; ++i) dc.chip.regs[0x00945500u + i * 4u] = 0x55000000u + i;
    for (unsigned i = 0; i < 24u; ++i) dc.chip.regs[0x00946700u + i * 4u] = 0x67000000u + i;
    dc.chip.regs[0x00944090u] = 0x00070a3fu;
    dc.chip.regs[0x00944078u] = 0x00000021u;
    dc.chip.regs[0x00944054u] = 0x00000000u;
    dc.chip.regs[0x00945538u] = 0x00000002u;
    dc.chip.regs[0x00942268u] = 0x000080c0u;
    dc.chip.regs[0x00942178u] = 0x00008040u;
    dc.chip.regs[0x009424c0u] = 0x00008040u;
    dc.chip.regs[0x009426a0u] = 0x004080c0u;
    dc.chip.regs[0x00942010u] = 0x000080c2u;
    dc.chip.regs[0x00942358u] = 0x000080c2u;
    dc.chip.regs[0x009421f0u] = 0x000080c0u;
    dc.chip.regs[0x00942264u] = 0x003e0000u;
    dc.chip.regs[0x00942174u] = 0x003c0002u;
    dc.chip.regs[0x009424bcu] = 0x003c0002u;
    dc.chip.regs[0x00943070u] = 0x000000a8u;

    auto trackedRead = [](void *ctx, uint32_t addr) -> uint32_t {
      auto *d = static_cast<DiagChip *>(ctx);
      ++d->readCount;
      if ((addr >= 0x00944040u && addr <= 0x00944050u) || addr == 0x00944070u || addr == 0x00944074u)
        d->holeRead = true;
      return chipRead(&d->chip, addr);
    };
    auto trackedWrite = [](void *ctx, uint32_t addr, uint32_t val) {
      auto *d = static_cast<DiagChip *>(ctx);
      chipWrite(&d->chip, addr, val);
    };
    ChipIo ioDiag{&dc, trackedRead, trackedWrite};

    RxdmaCtl88 ctl;
    dpReadRxdmaCtl88(ioDiag, ctl);
    CHECK(!dc.holeRead);
    CHECK(dc.readCount == 81u);
    CHECK(dc.chip.writes.empty());
    for (unsigned i = 0; i < 8u; ++i) CHECK(ctl.ctl4000[i] == 0x40000000u + i);
    for (unsigned i = 0; i < 24u; ++i) {
      const uint32_t addr = 0x00944040u + i * 4u;
      if (isHole(addr)) CHECK(ctl.ctl4040[i] == kRxdmaBar0HoleSentinel);
      else if (addr == 0x00944054u) CHECK(ctl.ctl4040[i] == 0u);
      else if (addr == 0x00944078u) CHECK(ctl.ctl4040[i] == 0x00000021u);
      else if (addr == 0x00944090u) CHECK(ctl.ctl4040[i] == 0x00070a3fu);
      else CHECK(ctl.ctl4040[i] == 0x40400000u + i);
    }
    for (unsigned i = 0; i < 32u; ++i) {
      if (i == 14u) CHECK(ctl.ctl5500[i] == 0x00000002u);
      else CHECK(ctl.ctl5500[i] == 0x55000000u + i);
    }
    for (unsigned i = 0; i < 24u; ++i) CHECK(ctl.ctl6700[i] == 0x67000000u + i);

    dc.readCount = 0;
    const RxdmaStageSnap st = dpReadRxdmaStageSnap(ioDiag);
    CHECK(!dc.holeRead);
    CHECK(dc.readCount == 15u);
    CHECK(dc.chip.writes.empty());
    CHECK(st.rx0Misc == 0x000080c0u && st.rx1Misc == 0x00008040u && st.rx3Misc == 0x00008040u);
    CHECK(st.dst0Misc == 0x004080c0u && st.rx2Misc == 0x000080c2u && st.rx4Misc == 0x000080c2u &&
          st.m1Rx1Misc == 0x000080c0u);
    CHECK(st.rx0St == 0x003e0000u && st.rx1St == 0x003c0002u && st.rx3St == 0x003c0002u && st.dst0Hp == 0x000000a8u);
    CHECK(st.ctl4054 == 0u && st.ctl4078 == 0x00000021u && st.ctl4090 == 0x00070a3fu && st.ctl5538 == 0x00000002u);

    // Boot 77 read-only 18-block H2+H3 UMAC/RXOLE/0xe093/0xe095 snapshot:
    // 376 total words = 275 safe BAR0 reads + 101 skipped HWIO holes filled with kRxdmaBar0HoleSentinel.
    DiagChip h2h3Dc;
    CHECK(kUmacH2H3BlockCount == 18u);
    auto isH2H3HoleAddr = [](uint32_t addr) {
      for (unsigned bi = 0; bi < kUmacH2H3BlockCount; ++bi) {
        const UmacH2H3Block &b = kUmacH2H3Blocks[bi];
        if (addr >= b.bar0 && addr < b.bar0 + b.wordCount * 4u)
          return isUmacH2H3Hole(b, (addr - b.bar0) / 4u);
      }
      return true;
    };
    unsigned expectedTotalWords = 0;
    unsigned expectedHoles = 0;
    for (unsigned bi = 0; bi < kUmacH2H3BlockCount; ++bi) {
      const UmacH2H3Block &b = kUmacH2H3Blocks[bi];
      CHECK(b.wordCount > 0u && b.wordCount <= 32u && (b.wordCount % 8u) == 0u);
      for (unsigned i = 0; i < b.wordCount; ++i) {
        ++expectedTotalWords;
        if (isUmacH2H3Hole(b, i)) ++expectedHoles;
        h2h3Dc.chip.regs[b.bar0 + i * 4u] = (b.bar0 & 0x00ffffffu) ^ (i * 0x0101u);
      }
    }
    CHECK(expectedTotalWords == 376u);
    CHECK(expectedHoles == 101u);

    auto h2h3Read = [](void *ctx, uint32_t addr) -> uint32_t {
      auto *d = static_cast<DiagChip *>(ctx);
      ++d->readCount;
      for (unsigned bi = 0; bi < kUmacH2H3BlockCount; ++bi) {
        const UmacH2H3Block &b = kUmacH2H3Blocks[bi];
        if (addr >= b.bar0 && addr < b.bar0 + b.wordCount * 4u) {
          if (isUmacH2H3Hole(b, (addr - b.bar0) / 4u)) d->holeRead = true;
          break;
        }
      }
      return chipRead(&d->chip, addr);
    };
    ChipIo ioH2H3{&h2h3Dc, h2h3Read, trackedWrite};
    for (unsigned bi = 0; bi < kUmacH2H3BlockCount; ++bi) {
      const UmacH2H3Block &b = kUmacH2H3Blocks[bi];
      uint32_t buf[32] = {};
      dpReadUmacH2H3Block(ioH2H3, b, buf);
      for (unsigned i = 0; i < b.wordCount; ++i) {
        const uint32_t expected =
            isH2H3HoleAddr(b.bar0 + i * 4u) ? kRxdmaBar0HoleSentinel : ((b.bar0 & 0x00ffffffu) ^ (i * 0x0101u));
        CHECK(buf[i] == expected);
      }
    }
    CHECK(!h2h3Dc.holeRead);
    CHECK(h2h3Dc.readCount == 275u);
    CHECK(h2h3Dc.chip.writes.empty());

    // Boot 78 read-only 17-block H2-rem/WBM/WMAC-RXPCU snapshot:
    // 296 total words = 287 safe BAR0 reads + 9 skipped HWIO holes filled with kRxdmaBar0HoleSentinel.
    DiagChip h4Dc;
    CHECK(kBoot78H4BlockCount == 17u);
    auto isH4HoleAddr = [](uint32_t addr) {
      for (unsigned bi = 0; bi < kBoot78H4BlockCount; ++bi) {
        const UmacH2H3Block &b = kBoot78H4Blocks[bi];
        if (addr >= b.bar0 && addr < b.bar0 + b.wordCount * 4u)
          return isUmacH2H3Hole(b, (addr - b.bar0) / 4u);
      }
      return true;
    };
    unsigned h4TotalWords = 0;
    unsigned h4Holes = 0;
    for (unsigned bi = 0; bi < kBoot78H4BlockCount; ++bi) {
      const UmacH2H3Block &b = kBoot78H4Blocks[bi];
      CHECK(b.wordCount > 0u && b.wordCount <= 32u && (b.wordCount % 8u) == 0u);
      for (unsigned i = 0; i < b.wordCount; ++i) {
        ++h4TotalWords;
        if (isUmacH2H3Hole(b, i)) ++h4Holes;
        h4Dc.chip.regs[b.bar0 + i * 4u] = (b.bar0 & 0x00ffffffu) ^ (i * 0x0101u);
      }
    }
    CHECK(h4TotalWords == 296u);
    CHECK(h4Holes == 9u);

    auto h4Read = [](void *ctx, uint32_t addr) -> uint32_t {
      auto *d = static_cast<DiagChip *>(ctx);
      ++d->readCount;
      for (unsigned bi = 0; bi < kBoot78H4BlockCount; ++bi) {
        const UmacH2H3Block &b = kBoot78H4Blocks[bi];
        if (addr >= b.bar0 && addr < b.bar0 + b.wordCount * 4u) {
          if (isUmacH2H3Hole(b, (addr - b.bar0) / 4u)) d->holeRead = true;
          break;
        }
      }
      return chipRead(&d->chip, addr);
    };
    ChipIo ioH4{&h4Dc, h4Read, trackedWrite};
    for (unsigned bi = 0; bi < kBoot78H4BlockCount; ++bi) {
      const UmacH2H3Block &b = kBoot78H4Blocks[bi];
      uint32_t buf[32] = {};
      dpReadUmacH2H3Block(ioH4, b, buf);
      for (unsigned i = 0; i < b.wordCount; ++i) {
        const uint32_t expected =
            isH4HoleAddr(b.bar0 + i * 4u) ? kRxdmaBar0HoleSentinel : ((b.bar0 & 0x00ffffffu) ^ (i * 0x0101u));
        CHECK(buf[i] == expected);
      }
    }
    CHECK(!h4Dc.holeRead);
    CHECK(h4Dc.readCount == 287u);
    CHECK(h4Dc.chip.writes.empty());
  }

  // ---- opt-in piano-wifi-dp-full23=1 (+TCL4, WBM2SW5, REO2SW5..8 -> 23 host DP rings) vs default 17 rings
  {
    uint32_t shadows[kShadowRegisters] = {};
    const unsigned shadowCount = shadowList(shadows, kShadowRegisters, kShadowRingsPlanned, kShadowRingsPlannedCount);
    CHECK(shadowCount == kShadowRingsPlannedTotal);

    // Default (full23=false): TCL4, WBM2SW5, REO2SW5..8 must remain untouched.
    arena.used = 0;
    CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx, RxLayout::Port, false));
    CHECK(!dp.full23);
    Chip cDef;
    ChipIo ioDef{&cDef, chipRead, chipWrite};
    dpBindShadow(dp, shadows, shadowCount);
    dpProgram(dp, ioDef);
    CHECK(!written(cDef, 0x00a44a68u) && !written(cDef, 0x00a46018u));
    CHECK(!written(cDef, 0x00a35060u) && !written(cDef, 0x00a370f0u));
    for (uint32_t i = 0; i < 4u; ++i)
      CHECK(!written(cDef, 0x00a386c4u + i * 0x78u) && !written(cDef, 0x00a3b068u + i * 8u));

    // Opt-in full23=true: TCL4 (1024), WBM2SW5 (1024, rid 133), REO2SW5..8 (2048, rid 5..8) + block ranges + shadows.
    arena.used = 0;
    CHECK(httPlan(rx, arena, true) && dpPlan(dp, arena, &rx, RxLayout::Port, true));
    CHECK(dp.full23);
    dpBindShadow(dp, shadows, shadowCount);
    CHECK(dp.tcl4.shadowReg != 0 && dp.wbm2sw5.shadowReg != 0);
    for (const CeRing &r : dp.reoFullExtra) CHECK(r.shadowReg != 0);
    Chip cFull;
    ChipIo ioFull{&cFull, chipRead, chipWrite};
    dpProgram(dp, ioFull);

    CHECK(dpBlockRange(dp, kDpBlockTcl).last == 0x00a44a68u + kSrcRingConsumerInt1);
    CHECK(dpBlockRange(dp, kDpBlockTxComp).last == 0x00a35060u + kDstRingProducerInt);
    CHECK(dpBlockRange(dp, kDpBlockReo).last == 0x00a3882cu + kDstRingProducerInt);

    CHECK(cFull.regs[0x00a44a68u] == uint32_t(dp.tcl4.bus));
    CHECK(cFull.regs[0x00a44a68u + kRingBaseMsb] == (uint32_t(dp.tcl4.bus >> 32) | 0x200000u));
    CHECK(cFull.regs[0x00a44a68u + kRingId] == 8u);
    CHECK(cFull.regs[0x00a44a68u + kRingMisc] == (kRingMiscEnable | kRingMiscLoopCountDisable));
    CHECK(cFull.regs[0x00a44a68u + kSrcRingTpAddrLo] == uint32_t(dp.tcl4.theirsBus));

    CHECK(cFull.regs[0x00a35060u] == uint32_t(dp.wbm2sw5.bus));
    CHECK(cFull.regs[0x00a35060u + kRingBaseMsb] == (uint32_t(dp.wbm2sw5.bus >> 32) | 0x200000u));
    CHECK(cFull.regs[0x00a35060u + kRingId] == (8u | (133u << kRingIdRingIdShift)));
    CHECK(cFull.regs[0x00a35060u + kRingMisc] == kRingMiscEnable);
    CHECK(cFull.regs[0x00a35060u + kDstRingHpAddrLo] == uint32_t(dp.wbm2sw5.theirsBus));

    for (uint32_t i = 0; i < kDpFullReoExtraRings; ++i) {
      const uint32_t r0 = 0x00a386c4u + i * 0x78u;
      CHECK(cFull.regs[r0] == uint32_t(dp.reoFullExtra[i].bus));
      CHECK(cFull.regs[r0 + kRingBaseMsb] == (uint32_t(dp.reoFullExtra[i].bus >> 32) | 0x400000u));
      CHECK(cFull.regs[r0 + kRingId] == (8u | ((5u + i) << kRingIdRingIdShift)));
      CHECK(cFull.regs[r0 + kRingMisc] == kRingMiscEnable);
      CHECK(cFull.regs[r0 + kDstRingHpAddrLo] == uint32_t(dp.reoFullExtra[i].theirsBus));
    }
  }

  // ---- opt-in piano-wifi-q6peek bit1 (kQ6PeekH5Specs[15] read-only QMI 0x0030 H5 table)
  {
    CHECK(kQ6PeekH5SpecCount == 15u);
    for (unsigned i = 0; i < kQ6PeekH5SpecCount; ++i) {
      const Q6PeekH5Spec &sp = kQ6PeekH5Specs[i];
      CHECK(sp.tag != nullptr);
      CHECK(sp.length > 0u && sp.length <= 128u && (sp.length & 3u) == 0u);
      CHECK((sp.offset & 3u) == 0u);
      CHECK(sp.memType == 0x0cu || sp.memType == 0x25u);
      CHECK(sp.dispBase == (sp.memType == 0x0cu ? (0xe0000000u + sp.offset) : sp.offset));
    }
    CHECK(kQ6PeekH5Specs[0].offset == 0x00942288u && kQ6PeekH5Specs[0].length == 32u);
    CHECK(kQ6PeekH5Specs[1].offset == 0x00942198u && kQ6PeekH5Specs[1].length == 32u);
    CHECK(kQ6PeekH5Specs[2].offset == 0x009424e0u && kQ6PeekH5Specs[2].length == 32u);
    CHECK(kQ6PeekH5Specs[14].memType == 0x25u && kQ6PeekH5Specs[14].offset == 0x01564ec0u &&
          kQ6PeekH5Specs[14].length == 128u);
  }

  // ---- opt-in piano-wifi-q6peek bit2 (kQ6PeekR2Specs[8] read-only QMI 0x0030 R2 table)
  {
    CHECK(kQ6PeekR2SpecCount == 8u);
    uint32_t totalBytes = 0;
    for (unsigned i = 0; i < kQ6PeekR2SpecCount; ++i) {
      const Q6PeekH5Spec &sp = kQ6PeekR2Specs[i];
      CHECK(sp.tag != nullptr);
      CHECK(sp.length > 0u && sp.length <= 64u && (sp.length & 3u) == 0u);
      CHECK((sp.offset & 3u) == 0u);
      CHECK(sp.memType == 0x0cu);
      CHECK(sp.dispBase == 0xe0000000u + sp.offset);
      totalBytes += sp.length;
      for (unsigned j = i + 1u; j < kQ6PeekR2SpecCount; ++j) {
        const Q6PeekH5Spec &other = kQ6PeekR2Specs[j];
        const bool disjoint =
            (sp.offset + sp.length <= other.offset) || (other.offset + other.length <= sp.offset);
        CHECK(disjoint);
      }
    }
    CHECK(totalBytes == 220u);
    CHECK(kQ6PeekR2Specs[0].offset == 0x00903030u && kQ6PeekR2Specs[0].length == 4u);
    CHECK(kQ6PeekR2Specs[1].offset == 0x00903070u && kQ6PeekR2Specs[1].length == 4u);
    CHECK(kQ6PeekR2Specs[2].offset == 0x00906000u && kQ6PeekR2Specs[2].length == 64u);
    CHECK(kQ6PeekR2Specs[3].offset == 0x00906040u && kQ6PeekR2Specs[3].length == 64u);
    CHECK(kQ6PeekR2Specs[4].offset == 0x00909040u && kQ6PeekR2Specs[4].length == 64u);
    CHECK(kQ6PeekR2Specs[5].offset == 0x00b51030u && kQ6PeekR2Specs[5].length == 8u);
    CHECK(kQ6PeekR2Specs[6].offset == 0x00b9001cu && kQ6PeekR2Specs[6].length == 4u);
    CHECK(kQ6PeekR2Specs[7].offset == 0x00b900a8u && kQ6PeekR2Specs[7].length == 8u);
  }

  // ---- opt-in piano-wifi-q6peek bit3 (kQ6PeekR4Specs[4] read-only QMI 0x0030 R4 R0 table)
  {
    CHECK(kQ6PeekR4SpecCount == 4u);
    uint32_t totalBytes = 0;
    for (unsigned i = 0; i < kQ6PeekR4SpecCount; ++i) {
      const Q6PeekH5Spec &sp = kQ6PeekR4Specs[i];
      CHECK(sp.tag != nullptr);
      CHECK(sp.length == 120u && (sp.length & 3u) == 0u);
      CHECK((sp.offset & 3u) == 0u);
      CHECK(sp.memType == 0x0cu);
      CHECK(sp.dispBase == 0xe0000000u + sp.offset);
      totalBytes += sp.length;
      for (unsigned j = i + 1u; j < kQ6PeekR4SpecCount; ++j) {
        const Q6PeekH5Spec &other = kQ6PeekR4Specs[j];
        const bool disjoint =
            (sp.offset + sp.length <= other.offset) || (other.offset + other.length <= sp.offset);
        CHECK(disjoint);
      }
    }
    CHECK(totalBytes == 480u);
    CHECK(kQ6PeekR4Specs[0].offset == 0x00942438u);
    CHECK(kQ6PeekR4Specs[1].offset == 0x009425a0u);
    CHECK(kQ6PeekR4Specs[2].offset == 0x00942618u);
    CHECK(kQ6PeekR4Specs[3].offset == 0x00942690u);
  }

  testAmsduRx();

  // PR #21 (UniXNU/Ath12kWifi 24e29df): bank-profile null/bounds safety + fast-scan dwell constants.
  {
    CHECK(kWmiUse11dOffload == false);
    CHECK(kWmiScanDwellActiveMs == 30u && kWmiScanDwellPassiveMs == 105u);
    CHECK(kWmiScanMinRestMs == 25u && kWmiScanMaxRestMs == 100u);
    CHECK(dpBankValid(0u) && dpBankValid(kDpMaxBanks - 1u) && !dpBankValid(kDpMaxBanks));
    Dp nullDp;
    nullDp.txReady = true;
    nullDp.bank = 0u;
    ChipIo nullIo{};
    dpTxSetup(nullDp, nullIo, 0u, 0u, 0u, 0u);
    CHECK(!nullDp.txReady);
    dpTxPutBank(nullptr, 0u);
    nullDp.txReady = true;
    dpTxPutBank(&nullDp, kDpMaxBanks);
    CHECK(nullDp.txReady);
    dpTxPutBank(&nullDp, 0u);
    CHECK(!nullDp.txReady);
  }

  // ---- Z58: REO exception >6-MSDU multi-link chain reclaim, backpressure, cycle guard, and null guard (erhai 688ca69e, 25c95c6e)
  {
    std::memset(window, 0, bytes);
    Arena zArena;
    arenaInit(zArena, window, 0x1'2340'0000ull, bytes);
    HttRx zRx;
    Dp zDp;
    Chip zChip;
    ChipIo zIo{&zChip, chipRead, chipWrite};
    CHECK(httPlan(zRx, zArena, true) && dpPlan(zDp, zArena, &zRx));
    httFill(zRx);
    zRx.ring[kHttRefill].announced = true;
    *zRx.ring[kHttRefill].tail = 32u * 2u;   // leave room in the refill ring so returned buffers flush immediately
    dpProgram(zDp, zIo);
    auto zSink = [](uint32_t, const uint8_t *, uint32_t) {};

    const uint32_t idxA = 10, idxB = 11;
    uint8_t *linkA = zDp.linkVa + idxA * kDpLinkDescBytes;
    uint8_t *linkB = zDp.linkVa + idxB * kDpLinkDescBytes;
    std::memset(linkA, 0, kDpLinkDescBytes);
    std::memset(linkB, 0, kDpLinkDescBytes);
    auto fillMsdu = [&](uint8_t *link, uint32_t slot, uint32_t cookie) {
      uint8_t *info = link + kDpLinkMsduAt + slot * kDpLinkMsduBytes;
      put32(info, uint32_t(zRx.refillBus[cookie]));
      put32(info + 4, (uint32_t(zRx.refillBus[cookie] >> 32) & 0xffu) | kDpRbmSw1 << 8 | cookie << 12);
    };
    // Fill linkA with 6 MSDUs and linkB with 2 MSDUs (total 8 > 6); leave slot 2 null in linkB with stale entry at slot 3
    for (uint32_t m = 0; m < 6; ++m) fillMsdu(linkA, m, 40 + m);
    const uint64_t busA = zDp.linkBus + idxA * kDpLinkDescBytes;
    const uint64_t busB = zDp.linkBus + idxB * kDpLinkDescBytes;
    put32(linkA + kDpLinkNextAt + 0, uint32_t(busB));
    put32(linkA + kDpLinkNextAt + 4, (uint32_t(busB >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | idxB << 12);
    fillMsdu(linkB, 0, 46);
    fillMsdu(linkB, 1, 47);
    // Slot 2 stays zero (null guard must stop here and leave slot 3 untouched!).
    fillMsdu(linkB, 3, 48);

    uint8_t *e = zDp.reoExc.va;
    put32(e + 0, uint32_t(busA));
    put32(e + 4, (uint32_t(busA >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | idxA << 12);
    put32(e + 28, kDpReoBufTypeLinkDesc | 2u << kDpReoPushShift | 7u << kDpReoErrShift);

    // Room for only 1 of the 2 descriptors: must stall without partial reclaim.
    zDp.sw2wbm.ours = zDp.sw2wbm.entries - 2;
    *zDp.sw2wbm.theirs = 0;
    const uint32_t retStart = zDp.sw2wbm.ours;
    const uint32_t posted0 = zRx.refillPosted;
    *zDp.reoExc.theirs = zDp.reoExc.words;
    CHECK(dpPoll(zDp, zIo, zSink) == 0);
    CHECK(zDp.reoExc.ours == 0 && zDp.st.excEntries == 0 && zDp.st.excSw2WbmFull == 1);
    CHECK(zDp.st.excLinksReturned == 0 && zDp.st.excBufRecycled == 0 && zRx.refillPosted == posted0);

    // Advance SW2WBM tail to make room for both descriptors.
    *zDp.sw2wbm.theirs = zDp.sw2wbm.words;
    CHECK(dpPoll(zDp, zIo, zSink) == 1);
    CHECK(zDp.reoExc.ours == 1 && zDp.st.excEntries == 1);
    CHECK(zDp.st.excLinks == 2 && zDp.st.excLinksReturned == 2);
    // 6 from linkA + 2 from linkB (slot 3 behind null slot 2 must NOT be reclaimed).
    CHECK(zDp.st.excBufRecycled == 8 && zRx.refillPosted == posted0 + 8);
    const uint8_t *cmdA = zDp.sw2wbm.va + retStart * zDp.sw2wbm.words * 4;
    const uint8_t *cmdB = zDp.sw2wbm.va + ((retStart + 1) % zDp.sw2wbm.entries) * zDp.sw2wbm.words * 4;
    CHECK(get32(cmdA + 0) == uint32_t(busA) && get32(cmdB + 0) == uint32_t(busB));

    // Self-cycle guard in countOwnedLinkChain().
    put32(linkB + kDpLinkNextAt + 0, uint32_t(busA));
    put32(linkB + kDpLinkNextAt + 4, (uint32_t(busA >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | idxA << 12);
    CHECK(dpdetail::countOwnedLinkChain(zDp, e) == 2u);

    // Z58: silent GTK rekey failure telemetry (erhai 9ecc7cc8): countGroupMissed and groupRead.
    const uint8_t bssid[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x30};
    std::memcpy(zDp.bssid, bssid, 6);
    uint8_t *va = zRx.refillVa[50];
    std::memset(va, 0, kRxBufferBytes);
    put32(va + kRxDescInfo13, kRxDescMcbc);
    put32(va + kRxDescInfo10, kDpDot11HdrBytes + 2u + kDpCcmpHdrBytes + 16u);
    uint8_t *f = va + rxPacketOffset(zDp.rxLayout);
    f[0] = 0x88;  // QoS data
    f[4] = 0xff;  // group DA
    std::memcpy(f + 10, bssid, 6);
    f[kDpDot11HdrBytes + 2u + 3u] = 2u << 6;  // key index 2
    dpdetail::countGroupMissed(zDp, va, kDpEntrPushErrDetected, kDpRxdmaErrDecrypt);
    CHECK(zDp.st.groupMissed == 1 && zDp.st.groupMissedKey == 2);
    // Unicast or wrong push reason must not count.
    f[4] = 0x02;
    dpdetail::countGroupMissed(zDp, va, kDpEntrPushErrDetected, kDpRxdmaErrDecrypt);
    CHECK(zDp.st.groupMissed == 1);
    f[4] = 0xff;
    dpdetail::countGroupMissed(zDp, va, 1u, kDpRxdmaErrDecrypt);
    CHECK(zDp.st.groupMissed == 1);
    // Decrypted group frame from AP BSSID increments groupRead; non-BSSID (AWDL peer) group frame must NOT.
    fillRx(zRx, 51, ethFrame(0x0800, 40, 1), 0, kRxDescMcbc);
    put32(zRx.refillVa[51] + kRxDescMpduInfo4, kRxMpduAddr2Valid);
    std::memcpy(zRx.refillVa[51] + kRxDescMpduAddr2, bssid, 6);
    reoEntry(zDp, 0, zRx.refillBus[51], 51, 54);
    *zDp.reo.theirs = zDp.reo.words;
    CHECK(dpPoll(zDp, zIo, zSink) == 1 && zDp.st.groupRead == 1);

    const uint8_t awdlPeer[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    fillRx(zRx, 52, ethFrame(0x0800, 40, 1), 0, kRxDescMcbc);
    put32(zRx.refillVa[52] + kRxDescMpduInfo4, kRxMpduAddr2Valid);
    std::memcpy(zRx.refillVa[52] + kRxDescMpduAddr2, awdlPeer, 6);
    reoEntry(zDp, 1, zRx.refillBus[52], 52, 54);
    *zDp.reo.theirs = 2u * zDp.reo.words;
    CHECK(dpPoll(zDp, zIo, zSink) == 1 && zDp.st.groupRead == 1);  // unchanged!

    // CVE-2020-24588 (FragAttacks): 1-subframe A-MSDU marked by kRxDescMpduAmsduPresent rejects EAPOL, group, & RFC 1042 DA.
    const uint32_t errBefore = zDp.st.rxErrors;
    const uint32_t multiBefore = zDp.st.rxMulti;
    const uint32_t framesBefore = zDp.st.rxFrames;
    // (a) 1-subframe A-MSDU carrying EAPOL -> rejected
    fillRx(zRx, 53, ethFrame(0x888e, 40, 2), 0, 0);
    put32(zRx.refillVa[53] + kRxDescMpduInfo6, kRxDescMpduAmsduPresent);
    reoEntry(zDp, 2, zRx.refillBus[53], 53, 54);
    *zDp.reo.theirs = 3u * zDp.reo.words;
    CHECK(dpPoll(zDp, zIo, zSink) == 1 && zDp.st.rxFrames == framesBefore && zDp.st.rxMulti == multiBefore + 1);
    // (b) 1-subframe A-MSDU with RFC 1042 LLC/SNAP DA prefix -> rejected
    {
      auto rfcFrame = ethFrame(0x0800, 40, 3);
      const uint8_t rfcDa[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
      std::memcpy(rfcFrame.data(), rfcDa, 6);
      fillRx(zRx, 54, rfcFrame, 0, 0);
      put32(zRx.refillVa[54] + kRxDescMpduInfo6, kRxDescMpduAmsduPresent);
      reoEntry(zDp, 3, zRx.refillBus[54], 54, 54);
      *zDp.reo.theirs = 4u * zDp.reo.words;
      CHECK(dpPoll(zDp, zIo, zSink) == 1 && zDp.st.rxFrames == framesBefore && zDp.st.rxMulti == multiBefore + 2);
    }
    // (c) kRxDescAmsduParserErr in Kiwi kRxDescInfo7 (offset 68) -> rejected as rxErrors
    fillRx(zRx, 55, ethFrame(0x0800, 40, 4), 0, 0);
    zRx.refillVa[55][kRxDescInfo7] = uint8_t(kRxDescAmsduParserErr & 0xffu);
    zRx.refillVa[55][kRxDescInfo7 + 1] = uint8_t((kRxDescAmsduParserErr >> 8) & 0xffu);
    reoEntry(zDp, 4, zRx.refillBus[55], 55, 54);
    *zDp.reo.theirs = 5u * zDp.reo.words;
    CHECK(dpPoll(zDp, zIo, zSink) == 1 && zDp.st.rxFrames == framesBefore && zDp.st.rxErrors == errBefore + 1 &&
          (zDp.st.lastErrors & kRxDescAmsduErr) != 0);
    // (d) kRxDescAmsduAddrMismatch (bit 22) in kRxDescInfo13 -> rejected as rxErrors
    fillRx(zRx, 56, ethFrame(0x0800, 40, 5), 0, kRxDescAmsduAddrMismatch);
    reoEntry(zDp, 5, zRx.refillBus[56], 56, 54);
    *zDp.reo.theirs = 6u * zDp.reo.words;
    CHECK(dpPoll(zDp, zIo, zSink) == 1 && zDp.st.rxFrames == framesBefore && zDp.st.rxErrors == errBefore + 2);

    // Wave z84: HTT RX duplicate-in-flight refillSlot[] guard.
    {
      arena.used = 0;
      HttRx rRx;
      CHECK(httPlan(rRx, arena, true));
      httFill(rRx);
      auto &rr = rRx.ring[kHttRefill];
      rr.announced = true;
      // Initial fill populates refillSlot[i] == i for every posted cookie.
      CHECK(rRx.refillSlot[0] == 0u && rRx.refillSlot[7] == 7u && rRx.refillSlot[rr.entries - 2] == rr.entries - 2);
      // Firmware consumes slots 0..3 -> cookies 0..3 may be reposted, cookie 4 is still queued in-flight.
      *rr.tail = 4u * rr.entryWords;
      const uint32_t dupBefore = rRx.refillDupSkipped;
      const uint32_t postBefore = rRx.refillPosted;
      CHECK(!httRefillPost(rRx, 4u));
      CHECK(rRx.refillDupSkipped == dupBefore + 1 && rRx.refillPosted == postBefore);
      // Cookie 2 was consumed by firmware -> repost succeeds, updates refillSlot[2], and blocks immediate duplicate.
      const uint32_t expectedSlot = rr.ours;
      CHECK(httRefillPost(rRx, 2u));
      CHECK(rRx.refillSlot[2] == expectedSlot && rRx.refillPosted == postBefore + 1);
      CHECK(!httRefillPost(rRx, 2u) && rRx.refillDupSkipped == dupBefore + 2);
      // After wrap-around: advance tail past expectedSlot, now cookie 2 can be reposted again cleanly.
      *rr.tail = ((expectedSlot + 1u) % rr.entries) * rr.entryWords;
      CHECK(httRefillPost(rRx, 2u) && rRx.refillPosted == postBefore + 2);
    }
  }

  std::free(window);
  if (failures) {
    std::printf("dp_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("dp_host: all checks passed\n");
  return 0;
}
