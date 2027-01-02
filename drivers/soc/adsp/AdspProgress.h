// SPDX-License-Identifier: BSD-2-Clause-Patent
// Transport progress decisions shared by the ADSP worker and its host tests.
#pragma once
#include <stdint.h>
#include "QcomGlink.h"
#include "QcomQrtr.h"

namespace muyuadsp {

// The state callback can precede the first peer intent. Resume only
// unadmitted HELLO / NEW_SERVER controls under the existing transport lock.
// No timers, general data retry or repeated intent request on an idle poll.
inline bool retryQrtrStartup(QcomQrtr &q, const QcomGlink &link, const QcomGlinkChannel &c)
{
  if (!c.up || link.broken) return false;
  unsigned first = 0;
  while (first < q.local_count && !q.local[first].announce_pending) ++first;
  if (!q.hello_pending && first == q.local_count) return false;
  constexpr unsigned bytes = QCOM_QRTR_HEADER + QCOM_QRTR_CTRL_BYTES;
  if (qcom_glink_tx_avail(&link.tx) < ((16u + bytes + 7u) & ~7u)) return false;
  for (unsigned i = 0; i < c.remote_capacity; ++i) {
    const auto &r = c.remote[i];
    if (!r.valid || r.busy || r.size < bytes) continue;
    if (q.hello_pending) qcom_qrtr_start(&q);
    for (unsigned j = first; j < q.local_count; ++j) qcom_qrtr_send_announcement(&q, j);
    return true;
  }
  return false;
}

// One listener consumes all replies. The caller holds the same lock across
// checking the latch and enqueueing its wait. Response data lives in SsrCore.
struct RpcWake {
  bool pending = false;
  void signal() { pending = true; }
  template <class Wait>
  bool wait(Wait block)
  {
    const bool slept = !pending;
    if (slept) block();
    pending = false;
    return slept;
  }
};

// A published FastRPC invoke is never sent twice. During listener startup
// only, the existing wait heartbeat can re-notify a still-unread FIFO or
// ask the GLINK owner to drain an arrival whose interrupt was coalesced.
struct RpcProgress {
  uint32_t head = 0, tx = 0;
  uint64_t since = 0;
  unsigned checks = 0, bells = 0, polls = 0;
  struct Decision { bool ring, poll, record; };

  void published(uint32_t cursor, uint32_t sequence, uint64_t now)
  {
    head = cursor;
    tx = sequence;
    since = now;
    checks = 0;
  }

  Decision timeout(uint64_t now, uint64_t attached, uint32_t sequence,
                   uint32_t txHead, uint32_t txTail, uint32_t txLen,
                   uint32_t rxHead, uint32_t rxTail, uint32_t rxLen)
  {
    const Decision idle = {false, false, false};
    if (!tx || now < since || now - since < 500u || now < attached || now - attached >= 45000u ||
        checks >= 3u || txHead >= txLen || txTail >= txLen || rxHead >= rxLen || rxTail >= rxLen)
      return idle;
    // A shared FIFO can wrap while unrelated services keep making
    // progress. Only the same publication with unread bytes qualifies.
    const bool ring = tx == sequence && head == txHead && txHead != txTail;
    const bool poll = rxHead != rxTail;
    const bool record = ++checks == 1u || ring || poll;
    if (ring) ++bells;
    if (poll) ++polls;
    return {ring, poll, record};
  }
};

// Sample the producer before draining. A publication just after the last
// receive must survive the subsequent wait, even if the doorbell coalesced.
struct GlinkProgress {
  uint32_t observed = 0;
  uint64_t startMs = 0;
  bool negotiating = false;
  void start(uint64_t now)
  {
    observed = 0;
    startMs = now;
    negotiating = true;
  }
  void beforePoll(uint32_t head) { observed = head; }
  bool unread(uint32_t head, uint32_t tail) const { return head != tail && head != observed; }

  // Only the first handshake has no application deadline or other traffic.
  // Bound that window. Negotiated links and failed peers have no idle timer.
  uint32_t nextWait(uint64_t now, uint32_t existingMs) const
  {
    if (!negotiating || now < startMs || now - startMs >= 2000u) return existingMs;
    const uint32_t remaining = uint32_t(2000u - (now - startMs));
    const uint32_t slice = remaining < 10u ? remaining : 10u;
    return existingMs && existingMs < slice ? existingMs : slice;
  }
};

// Initial attach already owns a retry and backoff in SensorsRpc::attach.
// Only a live listener can wait here for an unsent GLINK payload.
// A response timeout, negative RPC result or link generation change must
// never replay a published FastRPC operation.
enum class CreditWait { Cancelled, Woken, Deadline };

template <class Send, class Wait>
int sendWhenWritable(bool attached, int again, Send send, Wait wait)
{
  int result = send();
  while (attached && result == again) {
    const auto reason = wait();
    if (reason == CreditWait::Cancelled) break;
    // The credit may have been returned after the timer fired but before
    // lock reacquisition. Recheck once under the lock, without waiting again.
    result = send();
    if (reason == CreditWait::Deadline) break;
  }
  return result;
}
} // namespace muyuadsp
