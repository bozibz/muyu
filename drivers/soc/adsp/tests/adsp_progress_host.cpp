// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AdspProgress.h"
#include "QcomGlink.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace muyuadsp;

static void replies()
{
  RpcWake w;
  unsigned blocks = 0;
  // The receive side signalled between the response check and taking the lock.
  w.signal();
  assert(!w.wait([&] { ++blocks; }));
  // Simulate delivery while the lock is atomically dropped for sleep.
  assert(w.wait([&] { ++blocks; w.signal(); }));
  assert(!w.pending && blocks == 1);
  w.signal();
  w.signal();
  assert(!w.wait([&] { ++blocks; }));
  assert(w.wait([&] { ++blocks; }));
  assert(blocks == 2);
}

static void qrtrStartup()
{
  QcomGlink link{};
  QcomQrtr q{};
  uint8_t tx[512]{}, rx[128]{};
  uint32_t th = 0, tt = 0, rh = 0, rt = 0;
  qcom_glink_init(&link, {&th, &tt, tx, sizeof tx}, {&rh, &rt, rx, sizeof rx}, nullptr, nullptr);
  link.version_sent = link.version_agreed = 1;
  const QcomGlinkClient client{};
  auto *c = qcom_glink_channel(&link, "IPCRTR", 0, 0, nullptr, &client, nullptr, 0);
  assert(c);
  c->rcid = 7;
  c->up = c->remote_open = c->open_acked = c->open_sent = 1;
  qcom_qrtr_init(&q, 1, [](void *p, const uint8_t *data, uint32_t bytes) {
    auto *g = static_cast<QcomGlink *>(p);
    return qcom_glink_send(g, &g->channel[0], data, bytes);
  }, &link);
  auto receive = [](void *, QcomQrtr *, uint32_t, uint32_t, uint32_t, const uint8_t *, uint32_t) {};
  assert(!qcom_qrtr_add_service(&q, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, 1, receive, nullptr));
  qcom_qrtr_start(&q);  // Channel up before its first peer offer.
  assert(!q.hello_sent && q.hello_pending && !q.tx_packets);
  uint8_t hello[QCOM_QRTR_HEADER + QCOM_QRTR_CTRL_BYTES]{};
  qcom_qrtr_put32(hello, QCOM_QRTR_VERSION_1);
  qcom_qrtr_put32(hello + 4, QCOM_QRTR_HELLO);
  qcom_qrtr_put32(hello + 8, 2);
  qcom_qrtr_put32(hello + 20, QCOM_QRTR_CTRL_BYTES);
  qcom_qrtr_put32(hello + QCOM_QRTR_HEADER, QCOM_QRTR_HELLO);
  assert(!qcom_qrtr_receive(&q, hello, sizeof hello) && q.hello_received);
  const auto denied = q.tx_refused;
  c->remote[0] = {42, 32, 1, 0};
  assert(!retryQrtrStartup(q, link, *c) && q.tx_refused == denied);
  c->remote[0].size = 64;
  tt = th + 32; // Insufficient room for a control payload.
  assert(!retryQrtrStartup(q, link, *c) && q.tx_refused == denied);
  tt = th;
  for (unsigned i = 0; i < 3; ++i) {
    const unsigned start = th;
    assert(retryQrtrStartup(q, link, *c) && q.tx_packets == i + 1 && q.hello_sent);
    assert(tx[start] == QCOM_GLINK_TX_DATA);
    const uint8_t *pkt = tx + start + 16;
    assert(qcom_qrtr_le32(pkt + 4) == (i ? QCOM_QRTR_NEW_SERVER : QCOM_QRTR_HELLO));
    assert(qcom_qrtr_le32(pkt + 24) == (i == 2 ? QCOM_QRTR_NODE_BROADCAST : 2u));
    assert(!retryQrtrStartup(q, link, *c)); // the single intent is still busy
    tt = th;
    const uint8_t done[] = {QCOM_GLINK_RX_DONE_W_REUSE,0,7,0,42,0,0,0};
    memcpy(rx + rh, done, sizeof done);
    rh += sizeof done;
    assert(qcom_glink_poll(&link) == 1);
  }
  assert(!retryQrtrStartup(q, link, *c) && q.tx_packets == 3);
  c->remote[0].busy = 1;
  const uint8_t payload = 0;
  assert(qcom_qrtr_send_data(&q, 1, 2, 3, &payload, 1) != 0);
  c->remote[0].busy = 0;
  assert(!retryQrtrStartup(q, link, *c) && q.tx_packets == 3); // never replay QMI data
  c->remote[0].busy = 1;
  qcom_qrtr_announce(&q, 0);
  assert(q.local[0].announce_pending && !qcom_qrtr_remove_port(&q, 1));
  assert(!qcom_qrtr_add_service(&q, 0, 0, 1, receive, nullptr));
  c->remote[0].busy = 0;
  assert(!retryQrtrStartup(q, link, *c));
  qcom_qrtr_reset_link(&q);
  c->remote[0].busy = 1;
  qcom_qrtr_start(&q);
  qcom_qrtr_reset_link(&q);
  c->remote[0].busy = 0;
  assert(!retryQrtrStartup(q, link, *c) && q.tx_packets == 3);
  qcom_glink_deinit(&link);
}

static void handshake()
{
  GlinkProgress g;
  assert(!g.nextWait(50, 0));
  g.start(100);
  assert(g.nextWait(100, 0) == 10 && g.nextWait(101, 3) == 3);
  assert(g.nextWait(2099, 0) == 1 && g.nextWait(2100, 0) == 0);
  g.beforePoll(48);
  assert(!g.unread(48, 48));
  // New head published after the worker read an empty ring, before it waits.
  assert(g.unread(56, 48));
  g.beforePoll(56);
  assert(!g.unread(56, 48)); // incomplete message, do not spin on the same prefix
  assert(g.unread(8, 48));   // wrapped publication
  assert(!g.unread(8, 8));
  g.negotiating = false;
  assert(g.nextWait(180, 0) == 0 && g.nextWait(180, 370) == 370);
}

static void controlBackpressure()
{
  QcomGlink link{};
  uint8_t tx[256]{}, rx[256]{};
  uint32_t th = 0, tt = 0, rh = 0, rt = 0;
  unsigned transitions = 0;
  const QcomGlinkClient client{[](void *ctx, QcomGlinkChannel *, int up) {
    unsigned &n = *static_cast<unsigned *>(ctx);
    assert(up == (n == 0));
    ++n;
  }, nullptr};
  qcom_glink_init(&link, {&th, &tt, tx, sizeof tx}, {&rh, &rt, rx, sizeof rx}, nullptr, nullptr);
  link.version_sent = link.version_agreed = 1;
  const char name[] = "fastrpcglink-apps-dsp";
  auto *c = qcom_glink_channel(&link, name, 0, 0, nullptr, &client, &transitions, 0);
  assert(c && sizeof name <= 24);

  // The remote OPEN's ACK consumes the last normal slot. The peer
  // must be asked to ring once its read makes room for our OPEN.
  th = 240; tt = 16;
  rx[0] = QCOM_GLINK_OPEN; rx[2] = 7; rx[4] = sizeof name;
  memcpy(rx + 8, name, sizeof name);
  rh = 32;
  assert(qcom_glink_poll(&link) == 1 && rt == rh && c->open_sent == 2);
  assert(tx[240] == QCOM_GLINK_OPEN_ACK && tx[248] == QCOM_GLINK_READ_NOTIF && th == 0);
  assert(link.notify_sent && link.retry_pending && link.tx_messages == 2);
  tt = th;
  assert(qcom_glink_poll(&link) == 0 && th == 32 && tx[0] == QCOM_GLINK_OPEN);
  assert(c->open_sent == 1 && !memcmp(tx + 8, name, sizeof name));
  rx[32] = QCOM_GLINK_OPEN_ACK; rx[34] = uint8_t(c->lcid); rh = 40;
  assert(qcom_glink_poll(&link) == 1 && c->up && transitions == 1);

  // The same pressure between CLOSE_ACK and CLOSE must retire the
  // old generation immediately and retry only the unsent second word.
  th = 248; tt = 24;
  rx[40] = QCOM_GLINK_CLOSE; rx[42] = 7; rh = 48;
  assert(qcom_glink_poll(&link) == 1 && rt == rh && !c->up && transitions == 2);
  assert(tx[248] == QCOM_GLINK_CLOSE_ACK && tx[0] == QCOM_GLINK_READ_NOTIF && th == 8);
  assert(link.reply_due && link.reply_deferred == 1);
  tt = th;
  assert(qcom_glink_poll(&link) == 0 && tx[8] == QCOM_GLINK_CLOSE && th == 16);
  assert(!link.reply_due && link.reply_retried == 1 && transitions == 2);
  assert(qcom_glink_poll(&link) == 0 && th == 16 && transitions == 2);
  qcom_glink_deinit(&link);
}

static void credit()
{
  QcomGlink link{};
  uint8_t tx[256]{}, rx[256]{}, payload[40]{};
  uint32_t th = 0, tt = 0, rh = 248, rt = 0;
  qcom_glink_init(&link, {&th, &tt, tx, sizeof tx}, {&rh, &rt, rx, sizeof rx}, nullptr, nullptr);
  rt = rh;
  link.version_sent = link.version_agreed = 1;
  QcomGlinkClient client{};
  auto *c = qcom_glink_channel(&link, "sensor", 0, 0, nullptr, &client, nullptr, 0);
  assert(c);
  c->rcid = 7;
  c->remote_open = c->up = c->open_sent = c->open_acked = 1;
  int attempts = 0, waits = 0;
  auto send = [&] { ++attempts; return qcom_glink_send(&link, c, payload, sizeof payload); };
  auto wait = [&] {
    ++waits;
    assert(waits <= 2);
    if (waits == 1) {
      assert(th == 8 && tx[0] == QCOM_GLINK_RX_INTENT_REQ);
      // The header alone must not publish a credit.
      const uint8_t hdr[] = {QCOM_GLINK_INTENT,0,7,0,1,0,0,0};
      memcpy(rx + 248, hdr, 8);
      rh = 0;
      assert(qcom_glink_poll(&link) == 0 && rt == 248);
    } else {
      const uint8_t body[] = {40,0,0,0,42,0,0,0};
      memcpy(rx, body, 8);
      rh = 8;
      assert(qcom_glink_poll(&link) == 1 && rt == 8);
    }
    return CreditWait::Woken;
  };
  // Pre-attach belongs to the RPC state machine. It can ask for an intent
  // but must not block or replay the attach before its own backoff.
  assert(sendWhenWritable(false, QcomGlinkAgain, send, wait) == QcomGlinkAgain);
  assert(attempts == 1 && waits == 0 && th == 8);
  assert(sendWhenWritable(true, QcomGlinkAgain, send, wait) == QcomGlinkOk);
  assert(attempts == 4 && waits == 2);
  assert(th == 64 && tx[8] == QCOM_GLINK_TX_DATA && tx[12] == 42);
  assert(link.tx_messages == 2 && c->remote[0].busy);
  // Cancellation cannot issue another send. An actual deadline only
  // allows one final recheck, even if the credit never arrives.
  assert(sendWhenWritable(true, QcomGlinkAgain, send, [] { return CreditWait::Cancelled; }) == QcomGlinkAgain);
  assert(attempts == 5 && th == 72 && tx[64] == QCOM_GLINK_RX_INTENT_REQ);
  unsigned timeouts = 0;
  assert(sendWhenWritable(true, QcomGlinkAgain, send, [&] {
    assert(++timeouts == 1);
    return CreditWait::Deadline;
  }) == QcomGlinkAgain);
  assert(attempts == 7 && th == 72 && c->traffic.sent == 1);
  // The timer fires before the GLINK owner processes RX_DONE, but the
  // sender reacquires the lock after the owner returned the only credit.
  assert(sendWhenWritable(true, QcomGlinkAgain, send, [&] {
    assert(++timeouts == 2);
    const uint8_t done[] = {QCOM_GLINK_RX_DONE_W_REUSE,0,7,0,42,0,0,0};
    memcpy(rx + rh, done, sizeof done);
    rh += sizeof done;
    assert(qcom_glink_poll(&link) == 1 && !c->remote[0].busy);
    return CreditWait::Deadline;
  }) == QcomGlinkOk);
  assert(attempts == 9 && th == 128 && tx[72] == QCOM_GLINK_TX_DATA && c->traffic.sent == 2);
  c->up = 0;
  assert(sendWhenWritable(true, QcomGlinkAgain, send, wait) == QcomGlinkNotOpen && waits == 2);
  assert(th == 128);
  qcom_glink_deinit(&link);
}

static void notifications()
{
  RpcProgress p;
  p.published(16, 55, 800);
  // A wrapped publication still pending at the peer. A repeated
  // notification must never re-enter the message send path.
  auto check = [&](uint64_t now, unsigned sequence, unsigned tail, unsigned inbound) {
    return p.timeout(now, 100, sequence, 16, tail, 256, inbound, 240, 256);
  };
  assert(!check(801,55,248,240).record);
  auto a=check(1800,55,248,240);
  assert(a.ring && !a.poll && a.record);
  a=check(2800,55,16,8);
  assert(!a.ring && a.poll && a.record);
  assert(!check(3800,55,16,240).record);
  assert(!check(4800,55,248,8).record && p.bells==1 && p.polls==1);
  p.published(16,59,4900);
  assert(!check(5900,60,248,240).ring);  // reused FIFO offset, different publication
  assert(!check(6900,59,256,240).record);
  assert(!check(45100,59,248,8).record);
  assert(!check(4901,59,248,8).poll);
}

// Exercise the C parser on complete messages straddling a FIFO boundary.
// A full table can discard an offer, but cannot erase a submitted message.
static void traffic()
{
  QcomGlink g{};
  uint8_t tx[1024]{}, rx[1024]{}, storage[32]{}, data[32]{};
  uint32_t th = 0, tt = 0, rh = 1008, rt = 0;
  qcom_glink_init(&g, {&th,&tt,tx,sizeof tx}, {&rh,&rt,rx,sizeof rx}, nullptr, nullptr);
  rt = rh;
  g.version_sent = g.version_agreed = 1;
  unsigned delivered = 0;
  const QcomGlinkClient client{nullptr,
      [](void *p, QcomGlinkChannel *, const uint8_t *, uint32_t n) {
        assert(n == 8);
        ++*static_cast<unsigned *>(p);
      }};
  auto *c = qcom_glink_channel(&g, "test", sizeof storage, 1, storage, &client, &delivered, 1);
  assert(c);
  c->rcid = 3;
  c->remote_open = c->up = c->open_sent = c->open_acked = c->local[0].advertised = 1;
  auto word = [&](uint32_t x) {
    for (unsigned i = 0; i < 4; ++i) {
      rx[rh] = static_cast<uint8_t>(x >> (8 * i));
      rh = (rh + 1u) % sizeof rx;
    }
  };
  auto command = [&](unsigned op, unsigned id) { word((3u << 16) | op); word(id); };
  auto poll = [&] { assert(qcom_glink_poll(&g) == 1 && rh == rt); };
  auto offer = [&](unsigned id, unsigned bytes) {
    command(QCOM_GLINK_INTENT, 1); word(bytes); word(id); poll();
  };
  const auto cap = QCOM_GLINK_INLINE_REMOTE_INTENTS;
  assert(c->remote_capacity == cap && c->remote == c->embedded);
  static_assert((cap + 17) * 8 < sizeof rx);
  command(QCOM_GLINK_INTENT, cap + 16);
  for (unsigned i = 0; i < cap + 16; ++i) { word(32); word(i + 1); }
  poll();
  assert(c->traffic.offered == cap + 16 && c->traffic.limited == 16 && g.dropped == 16);
  assert(!g.data_oversize && !g.data_bad_intent && !delivered);
  for (unsigned i = 0; i < 2; ++i) assert(qcom_glink_send(&g,c,data,sizeof data) == QcomGlinkOk);
  assert(c->traffic.sent == 2 && c->remote[0].busy && c->remote[1].busy);
  command(QCOM_GLINK_RX_DONE, 1); poll();
  // An idle slot before an already-busy ID must not admit a duplicate.
  offer(2, 8192);
  assert(!c->remote[0].valid && c->remote[1].busy && c->remote[1].size == 32);
  assert(c->traffic.duplicate == 1 && c->traffic.returned == 1);
  offer(1001,32); offer(1002,128);
  assert(c->traffic.replaced == 1 && c->remote[1].busy && c->remote[1].id == 2);
  command(QCOM_GLINK_RX_DONE_W_REUSE, 2); poll();
  command(QCOM_GLINK_RX_DONE_W_REUSE, 2); poll();
  assert(c->traffic.returned == 2 && !c->remote[1].busy && c->remote[1].valid);
  auto incoming = [&](unsigned id, unsigned left) {
    command(QCOM_GLINK_TX_DATA,id); word(8); word(left); word(0); word(0); poll();
  };
  incoming(2,0);
  incoming(1,32);
  incoming(1,0);
  assert(g.data_bad_intent == 1 && g.data_oversize == 1 && g.dropped == 18);
  assert(g.rx_data == 1 && c->traffic.received == 1 && delivered == 1);
  qcom_glink_deinit(&g);
}

// Reproduce the measured descriptor count on adsp_apps without changing
// any other channel's table. The offer sizes here are synthetic.
static void audioCredits(bool extend)
{
  QcomGlink link{};
  QcomGlinkRemoteIntent slots[QCOM_GLINK_MAX_REMOTE_INTENTS];
  memset(slots, 0xff, sizeof slots);
  uint8_t tx[2048]{}, rx[2048]{}, data[256]{};
  uint32_t th = 0, tt = 0, rh = 2032, rt = 0;
  qcom_glink_init(&link,{&th,&tt,tx,sizeof tx},{&rh,&rt,rx,sizeof rx},nullptr,nullptr);
  rt = rh;
  link.version_sent = link.version_agreed = 1;
  const QcomGlinkClient client{};
  auto *c = qcom_glink_channel(&link,"adsp_apps",0,0,nullptr,&client,nullptr,0);
  auto *other = qcom_glink_channel(&link,"sensor",0,0,nullptr,&client,nullptr,0);
  assert(c && other && c->remote == c->embedded);
  const auto cap = QCOM_GLINK_MAX_REMOTE_INTENTS;
  assert(qcom_glink_remote_storage(c,nullptr,cap) == QcomGlinkArgument);
  assert(qcom_glink_remote_storage(c,slots,cap+1) == QcomGlinkArgument);
  assert(qcom_glink_remote_storage(c,slots,QCOM_GLINK_INLINE_REMOTE_INTENTS) == QcomGlinkArgument);
  if (extend) {
    assert(qcom_glink_remote_storage(c,slots,cap) == QcomGlinkOk);
    assert(qcom_glink_remote_storage(c,slots,cap) == QcomGlinkArgument);
    for (auto &slot : slots) assert(!slot.valid && !slot.busy);
  }
  assert(other->remote == other->embedded && other->remote_capacity == QCOM_GLINK_INLINE_REMOTE_INTENTS);
  auto append = [&](uint32_t x) {
    for (unsigned i = 0; i < 4; ++i) {
      rx[rh] = static_cast<uint8_t>(x >> (8*i));
      rh = (rh+1) % sizeof rx;
    }
  };
  auto run = [&](uint32_t id) {
    c->rcid = 3;
    c->remote_open = c->up = c->open_sent = c->open_acked = 1;
    append(QCOM_GLINK_INTENT | (3u << 16)); append(116);
    for (unsigned i = 0; i < 116; ++i) {
      append(i < 64 ? 32 : i < 112 ? 64 : i < 115 ? 128 : 256);
      append(id + i);
    }
    assert(qcom_glink_poll(&link) == 1 && rt == rh);
    assert(qcom_glink_remote_storage(c,slots,cap) == QcomGlinkArgument);
    assert(qcom_glink_send(&link,c,data,sizeof data) == QcomGlinkOk);
    if (extend) assert(slots[115].id == id + 115 && slots[115].busy);
    append(QCOM_GLINK_RX_DONE_W_REUSE | (3u << 16)); append(id+115);
    assert(qcom_glink_poll(&link) == 1);
    if (extend) assert(slots[115].valid && !slots[115].busy);
    append(QCOM_GLINK_CLOSE | (3u << 16)); append(0);
    assert(qcom_glink_poll(&link) == 1 && !c->up);
    for (unsigned i=0;i<c->remote_capacity;++i) assert(!c->remote[i].valid && !c->remote[i].busy);
  };
  run(1000);
  assert(c->traffic.limited == (extend ? 0u : 16u) && c->traffic.replaced == (extend ? 0u : 52u));
  run(2000);
  assert(c->traffic.offered == 232 && c->traffic.returned == 2 && !c->traffic.duplicate);
  assert(link.dropped == (extend ? 0u : 32u) && !link.data_bad_intent && !link.data_oversize);
  qcom_glink_deinit(&link);
}

int main()
{
  audioCredits(false);
  audioCredits(true);
  traffic();
  notifications();
  replies();
  qrtrStartup();
  handshake();
  controlBackpressure();
  credit();
  std::puts("ADSP progress: early/late wake, bounded negotiation, wrapped intent, single publication and link close passed");
}
