// SPDX-License-Identifier: BSD-2-Clause-Patent
// Called under the CDSP owner's lock. No waiting or replay here.
#pragma once
#include "QcomGlink.h"

struct MuyuCdspBackpressure {
    uint64_t waiter = 0, intent = 0, fifo = 0, other = 0, rxWakes = 0;

    template <class Wake>
    int post(QcomGlink &link, QcomGlinkChannel *channel, const uint8_t (&wire)[40], Wake wake)
    {
        const uint32_t blocked = link.tx_blocked;
        const int rc = qcom_glink_send(&link, channel, wire, sizeof wire);
        if (rc == QcomGlinkOk) return rc;
        if (rc != QcomGlinkAgain) {
            ++other;
            return rc;
        }

        // tx_blocked also covers an intent request that could not fit.
        if (link.tx_blocked != blocked) ++fifo;
        else ++intent;
        // A credit return can already be in the RX FIFO. Prompt its owner
        // before the caller's existing retry window closes. The shortest
        // GLINK message is eight bytes. Only the worker consumes it.
        if (link.rx.head && link.rx.tail && qcom_glink_rx_avail(&link.rx) >= 8u) {
            ++rxWakes;
            wake();
        }
        return rc;
    }
};
