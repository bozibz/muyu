// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only packet and ownership probe for wifi-qwz-rxdma.py.
#include "WifiAssoc.h"
#include "WifiDp.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
using namespace pianowifi;

static void message(const char *tag, const uint8_t *buf, unsigned n)
{
  assert(n && n % 4 == 0);
  std::printf("%s", tag);
  for (unsigned i = 0; i < n; i += 4) std::printf(" %08x", dpdetail::get32(buf + i));
  std::puts("");
}

int main(int argc, char **argv)
{
  assert(argc == 2);
  auto rx = std::make_unique<HttRx>();
  auto dp = std::make_unique<Dp>();
  std::vector<uint8_t> mem(64u << 20);
  Arena arena;
  arenaInit(arena, mem.data(), std::strtoull(argv[1], nullptr, 0), mem.size());
  assert(httPlan(*rx, arena, true));
  httFill(*rx);
  std::printf("desc %u %u %u %u %u %u %u %u %u %u %u %u %u\n", kRxDescBytes, kRxDescMsduEndTag,
              kRxDescMpduStartTag, kRxDescPktHdr, kRxDescInfo5, kRxDescInfo10, kRxDescInfo11, kRxDescInfo13,
              kRxDescInfo14, kRxDescMpduInfo2, kRxDescPeerId, kDpReoEntryWords * 4, kDpLinkDescBytes);
  uint8_t buf[128];
  const uint32_t v4[kWmiLroIpv4SeedWords] = {1u, 2u, 3u, 4u, 5u};
  const uint32_t v6[kWmiLroIpv6SeedWords] = {6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u};
  WmiWriter w;
  message("lro", buf, assocBuildLroConfig(w, buf, sizeof buf, kWmiPdevIdSoc, v4, v6));
  for (uint32_t mask : {1u, 2u}) message("ppdu", buf, httBuildPpduStatsCfg(buf, sizeof buf, mask, 0x0e67u));
  for (auto &r : rx->ring) {
    if (!r.planned) continue;
    message("htt", buf, httBuildSrngSetup(buf, sizeof buf, r));
    r.announced = true;
  }
  for (auto mode : {HttRxSelMode::Port72, HttRxSelMode::Kiwi112, HttRxSelMode::KiwiMode4, HttRxSelMode::Qwz68})
    for (unsigned mac = 0; mac < kRxRadios; ++mac)
      message("filter", buf, httBuildRxSelectionForMode(buf, sizeof buf, mac, mode));
  for (unsigned mac = 0; mac < kRxRadios; ++mac)
    message("mon", buf, httBuildRxSelectionMonStatusKiwi(buf, sizeof buf, mac));

  // The device consumes slots, without returning any buffer ownership. Check that
  // the port does not recycle an in-flight buffer merely because space opened.
  HttRing &refill = rx->ring[kHttRefill];
  *refill.tail = 8222 * refill.entryWords;
  httTurn(*rx);
  assert(httRefillFree(*rx) == 8222 && !httRefillFlush(*rx));
  assert(dpPlan(*dp, arena, rx.get(), RxLayout::Kiwi));
  ChipIo io{nullptr, [](void *, uint32_t) -> uint32_t { return 0; }, [](void *, uint32_t, uint32_t) {}};
  dpProgram(*dp, io);
  unsigned delivered = 0;
  auto sink = [&](uint32_t, const uint8_t *, uint32_t) { ++delivered; };
  assert(dpPoll(*dp, io, sink) == 0);
  std::printf("refill posted=%u free=%u held=%u\n", rx->refillPosted, httRefillFree(*rx), rx->returnCount);

  // One REO exception naming a valid link with two owned MSDUs: returns buffers AND link descriptor to SW2WBM.
  for (unsigned i = 0; i < 2; ++i)
    httdetail::putBuffer(dp->linkVa + kDpLinkMsduAt + i * kDpLinkMsduBytes, rx->refillBus[i], rx->rbm, i);
  httdetail::putBuffer(dp->reoExc.va, dp->linkBus, kDpRbmIdleDescDev0, 0);
  dpdetail::put32(dp->reoExc.va + 28, kDpReoBufTypeLinkDesc);
  *dp->reoExc.theirs = dp->reoExc.words;
  const auto before = rx->refillPosted;
  assert(dpPoll(*dp, io, sink) == 1 && dp->st.excLinks == 1 && dp->st.excLinksReturned == 1 &&
         dp->sw2wbm.ours == 1 && rx->refillPosted == before + 2);
  std::printf("exception repost=%u sw2wbm_head=%u\n", rx->refillPosted - before, dp->sw2wbm.ours * dp->sw2wbm.words);

  // Same valid single-buffer Ethernet MSDU, except for the REO push reason.
  for (unsigned reason = 0; reason <= 1; ++reason) {
    const unsigned i = 2 + reason;
    uint8_t *v = rx->refillVa[i];
    dpdetail::put32(v + 132, 1u << 31);
    dpdetail::put32(v + 80, 64);
    dpdetail::put32(v + 84, 2u << 8);
    uint8_t *e = dp->reo.va + reason * 4 * dp->reo.words;
    httdetail::putBuffer(e, rx->refillBus[i], rx->rbm, i);
    dpdetail::put32(e + 16, 3 | (64 << 3));
    dpdetail::put32(e + 28, reason << 1);
    *dp->reo.theirs = (reason + 1) * dp->reo.words;
    delivered = 0;
    assert(dpPoll(*dp, io, sink) == 1);
    std::printf("reo reason=%u delivered=%u\n", reason, delivered);
  }
  // Same address/cookie, incompatible WBM descriptor type or RBM.
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t *e = dp->rel3.va + i * 4 * dp->rel3.words;
    httdetail::putBuffer(e, rx->refillBus[4 + i], i ? 0 : rx->rbm, 4 + i);
    dpdetail::put32(e + 8, kDpRelSrcRxdma | (i ? 0 : 1u << 6));
    *dp->rel3.theirs = (i + 1) * dp->rel3.words;
    const auto posted = rx->refillPosted;
    assert(dpPoll(*dp, io, sink) == 1);
    std::printf("wbm %s repost=%u\n", i ? "rbm0" : "link_type", rx->refillPosted - posted);
  }
  assert(dp->st.relBadDescType == 1 && dp->st.relBadRbm == 1 && dp->st.rxPushReasonFiltered == 1);
  // A completion on RXDMA_DST, not a REO exception. Only test the consumer
  // index and accounting, with no claim about the firmware error code.
  HttRing &err = rx->ring[kHttErrDst0];
  *err.head = err.entryWords;
  const unsigned posted = rx->refillPosted;
  httTurn(*rx);
  assert(dpPoll(*dp, io, sink) == 0);
  std::printf("err seen=%u tail_words=%u repost=%u\n", rx->errorsSeen, *err.tail, rx->refillPosted - posted);
}
