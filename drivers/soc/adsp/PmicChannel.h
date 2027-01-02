// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <Sm8750AdspContract.h>
#include "QcomGlink.h"

namespace muyuadsp {

// The binding is immutable after registration. PMIC policy runs on the
// ADSP worker, but FastRPC, QRTR and audio can send from other threads.
// Guard the whole FIFO transaction, never the client's service callback.
template <class TxGuard>
class PmicChannel {
  const MuyuPmicClient *client = nullptr;
  QcomGlink *link = nullptr;
  QcomGlinkChannel *channel = nullptr;

  static int send(void *context, const void *data, uint32_t length)
  {
    auto &port = *static_cast<PmicChannel *>(context);
    TxGuard guard;
    return qcom_glink_send(port.link, port.channel, data, length);
  }

 public:
  bool bind(const MuyuPmicClient *c)
  {
    if (!c || !c->client.state || !c->client.receive || !c->service || !c->deadline ||
        !c->fatal || !c->begin_stop || !c->pending || !c->end_stop) return false;
    const MuyuPmicClient *empty = nullptr;
    return __atomic_compare_exchange_n(&client, &empty, c, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }

  QcomGlinkChannel *open(QcomGlink &g, uint32_t size, uint32_t count, uint8_t *storage)
  {
    if (!__atomic_load_n(&client, __ATOMIC_ACQUIRE) || channel) return nullptr;
    const QcomGlinkClient callbacks = {
      [](void *ctx, QcomGlinkChannel *, int up) {
        const auto &c = *static_cast<PmicChannel *>(ctx)->client;
        c.client.state(c.context, up);
      },
      [](void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
        const auto &c = *static_cast<PmicChannel *>(ctx)->client;
        c.client.receive(c.context, data, len);
      }
    };
    link = &g;
    channel = qcom_glink_channel(link, "PMIC_RTR_ADSP_APPS", size, count, storage, &callbacks, this, 1);
    return channel;
  }

  void service(uint64_t now) { client->service(client->context, now, channel->up ? send : nullptr, this); }
  uint64_t deadline(uint64_t now) const { return client->deadline(client->context, now); }
  void fatal() const { client->fatal(client->context); }
  bool beginStop() const { return client->begin_stop(client->context); }
  bool pending() const { return client->pending(client->context); }
  void endStop() const { client->end_stop(client->context); }
};

}  // namespace muyuadsp
