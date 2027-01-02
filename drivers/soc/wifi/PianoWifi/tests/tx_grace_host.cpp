// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic queue ownership only. No network, peer or frame contents.
#include "../WifiNet.h"
#include <cassert>
#include <cstdio>

int main()
{
  using namespace pianowifi;
  NetFrame slots[5]{};
  NetQueue q{};
  q.slot = slots;
  q.slots = 5;
  unsigned copies = 0;
  auto offer = [&](bool open, bool retry, bool control = false) {
    return netOffer(q, open, control, retry, 64, [&](NetFrame &) { ++copies; return true; });
  };
  assert(offer(false, true) == NetOffer::down && !copies);
  assert(offer(true, true) == NetOffer::queued);
  netQueuePauseData(q);
  assert(!q.dataCount && q.dropped == 1 && !q.stalled);
  assert(offer(true, false) == NetOffer::down);
  assert(offer(true, true) == NetOffer::retry);
  assert(!netQueueResume(q) && q.stalled && !q.full && copies == 1);
  assert(offer(true, true, true) == NetOffer::queued && !q.dataCount);
  netQueuePop(q, true);
  assert(!netQueueResume(q));
  q.dataPaused = false;
  assert(netQueueResume(q) && !netQueueResume(q));
  assert(offer(true, true) == NetOffer::queued && copies == 3);
  netQueuePop(q, true);
  // A full ring may already have a retry when the grace interval starts.
  while (offer(true, true) == NetOffer::queued) {}
  assert(q.full == 1 && q.stalled);
  netQueuePauseData(q);
  assert(q.stalled && !netQueueCount(q) && !netQueueResume(q));
  netQueueClear(q);
  assert(!q.stalled && !q.dataPaused && !netQueueResume(q));
  assert(offer(false, true) == NetOffer::down);
  assert(offer(true, true) == NetOffer::queued);
  assert(q.queued == q.dropped + q.sent + netQueueCount(q));
  std::puts("Wi-Fi TX grace: data held, control admitted, single resume, previous stall and final clear PASS");
}
