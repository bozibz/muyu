// SPDX-License-Identifier: BSD-2-Clause-Patent
// Simulated FIFO and worker schedule. No DSP, interrupt, service or wall-clock wait.
#include "MuyuCdspBackpressure.h"
#include <cassert>
#include <cstdio>

namespace {
struct Channel {
    QcomGlink link{};
    uint32_t txHead = 0, txTail = 0, rxHead = 0, rxTail = 0;
    uint8_t tx[256]{}, rx[256]{}, wire[40]{};
    QcomGlinkChannel *peer = nullptr;
    MuyuCdspBackpressure pressure{};
    unsigned wakeups = 0;

    void start(bool busy) {
        qcom_glink_init(&link, {&txHead, &txTail, tx, sizeof tx},
                        {&rxHead, &rxTail, rx, sizeof rx}, nullptr, nullptr);
        link.version_sent = link.version_agreed = 1;
        QcomGlinkClient client{};
        peer = qcom_glink_channel(&link, "mock", 0, 0, nullptr, &client, nullptr, 0);
        assert(peer);
        peer->remote_open = peer->open_sent = peer->open_acked = peer->up = 1;
        peer->rcid = 2;
        peer->remote[0] = {7, sizeof wire, 1, uint8_t(busy)};
        pressure = {};
        wakeups = txTail = rxHead = 0;
    }

    void returnCredit(bool wrap = false) {
        rxTail = wrap ? sizeof rx - 8 : 0;
        const uint8_t done[8] = {QCOM_GLINK_RX_DONE_W_REUSE, 0, 2, 0, 7, 0, 0, 0};
        for (unsigned j = 0; j < sizeof done; ++j) rx[rxTail + j] = done[j];
        rxHead = wrap ? 0 : 8;
    }

    int post() {
        return pressure.post(link, peer, wire, [&] { ++wakeups; });
    }
} channel;

// Model the existing listener/remotectl budget: one submission and up to
// eight additional attempts at 2 ms intervals, well before the 50 ms poll.
// Stop on success. Never issue another send for an accepted request.
unsigned run(bool withWake, unsigned creditAt, bool wrap) {
    auto &c = channel;
    c.start(true);
    for (unsigned i = 0; i <= 8; ++i) {
        if (i == creditAt) c.returnCredit(wrap);
        const unsigned before = c.wakeups;
        const int rc = withWake ? c.post() : qcom_glink_send(&c.link, c.peer, c.wire, sizeof c.wire);
        if (rc == QcomGlinkOk) {
            assert(c.peer->traffic.sent == 1 && c.peer->traffic.returned == 1);
            assert(c.pressure.rxWakes == 1 && c.pressure.intent == i && !c.pressure.fifo);
            return i;
        }
        assert(rc == QcomGlinkAgain && c.peer->traffic.sent == 0);
        if (before != c.wakeups) {
            assert(c.wakeups == 1 && i == creditAt && c.peer->remote[0].busy);
            assert(qcom_glink_poll(&c.link) == 1 && !c.peer->remote[0].busy);
        }
    }
    assert(!c.peer->traffic.sent && c.peer->intents.requests_tx == 1);
    return 9;
}
}

int main() {
    for (unsigned i = 0; i < 8; ++i) {
        assert(run(false, i, false) == 9);
        assert(run(true, i, false) == i + 1);
        assert(run(true, i, true) == i + 1);
    }
    assert(run(true, 8, false) == 9);  // last attempt never extends the budget
    assert(run(true, 9, false) == 9 && !channel.wakeups);  // no RX data
    auto &c = channel;
    c.start(false);
    assert(c.post() == QcomGlinkOk && c.peer->traffic.sent == 1 && !c.wakeups);
    assert(!c.pressure.intent && !c.pressure.fifo && !c.pressure.other);
    c.start(true);
    c.rxHead = 4; // partial header
    assert(c.post() == QcomGlinkAgain && c.pressure.intent == 1 && !c.wakeups);
    c.start(false);
    c.txHead = sizeof c.tx - 16;
    c.link.tx_blocked = UINT32_MAX;
    assert(c.post() == QcomGlinkAgain && c.pressure.fifo == 1 && !c.pressure.intent);
    assert(!c.peer->traffic.sent && !c.wakeups);
    c.start(false);
    c.peer->up = 0;
    c.returnCredit();
    assert(c.post() == QcomGlinkNotOpen && c.pressure.other == 1 && !c.wakeups);
    assert(!c.peer->traffic.sent);
    std::puts("CDSP GLINK: pending credit at t=0, BUSY 9 -> 1, DATA 0 -> 1; "
              "late/absent credit, wrap, FIFO, closed channel and no replay PASS");
}
