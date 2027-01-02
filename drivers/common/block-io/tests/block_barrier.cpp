// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for BlockBarrier.h:
//   1. Unordered concurrent execution of normal I/O requests
//   2. Flush barrier drains all pre-barrier I/O while holding post-barrier I/O
//   3. Back-to-back barriers execute strictly in FIFO ticket order
//   4. Multi-threaded stress test verifying zero ordering violations across barriers
#include "../BlockBarrier.h"
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace {

static void testSingleThreadedBarrier ()
{
  BlockBarrier b;
  const uint64_t r1 = b.assignSeq ();
  const uint64_t r2 = b.assignSeq ();
  const uint64_t r3 = b.assignSeq ();
  assert (b.canStart (r1) && b.canStart (r2) && b.canStart (r3));

  // R1 and R2 run concurrently.
  b.startRequest ();
  b.startRequest ();
  assert (b.inFlight == 2);

  // Flush F1 arrives while R1, R2 are in flight and R3 is queued.
  const uint64_t f1 = b.takeTicket ();
  assert (!b.tryEnter (f1, true, r3));
  assert (b.waiting && b.fenceSeq == r3);

  // R4 submitted after F1 must be held, while R3 (<= fenceSeq) may still start.
  const uint64_t r4 = b.assignSeq ();
  assert (b.canStart (r3));
  assert (!b.canStart (r4));

  // R3 starts; R1, R2, R3 finish out of order (R2, R3, R1).
  b.startRequest ();
  b.finishRequest ();
  assert (!b.tryEnter (f1, true, r4));
  b.finishRequest ();
  assert (!b.tryEnter (f1, true, r4));
  b.finishRequest ();
  assert (b.inFlight == 0);

  // Now F1 enters exclusively; R4 still held.
  assert (b.tryEnter (f1, true, r4));
  assert (b.active && !b.waiting);
  assert (!b.canStart (r4));

  // Second barrier F2 arrives while F1 is active -> must wait.
  const uint64_t f2 = b.takeTicket ();
  assert (!b.tryEnter (f2, true, r4));

  // F1 leaves -> R4 may start; F2 still waits for R4 (which was assigned before F2 became head).
  b.leave ();
  assert (!b.active);
  assert (b.canStart (r4));
  assert (!b.tryEnter (f2, true, r4));
  assert (b.waiting && b.fenceSeq == r4);

  b.startRequest ();
  b.finishRequest ();
  assert (b.tryEnter (f2, false, 0));
  b.leave ();
}

static void testMultiThreadedStress ()
{
  std::mutex mu;
  std::condition_variable cvWork, cvBarrier;
  BlockBarrier b;
  struct Item { uint64_t seq; uint64_t epoch; };
  std::deque<Item> queue;
  bool stop = false;
  std::atomic<uint64_t> completedPreBarrier { 0 };
  std::atomic<uint64_t> barrierEpoch { 0 };
  std::atomic<uint64_t> maxConcurrent { 0 };
  std::atomic<uint64_t> doneCount { 0 };

  std::vector<std::thread> workers;
  for (unsigned w = 0; w < 8; ++w) {
    workers.emplace_back ([&] {
      for (;;) {
        Item item {};
        {
          std::unique_lock<std::mutex> lk (mu);
          cvWork.wait (lk, [&] {
            return (stop && queue.empty ()) || (!queue.empty () && b.canStart (queue.front ().seq));
          });
          if (stop && queue.empty ()) return;
          item = queue.front ();
          queue.pop_front ();
          b.startRequest ();
          uint64_t cur = b.inFlight;
          uint64_t prev = maxConcurrent.load ();
          while (cur > prev && !maxConcurrent.compare_exchange_weak (prev, cur)) {}
        }
        // Simulate I/O work.
        std::this_thread::yield ();
        completedPreBarrier.fetch_add (1, std::memory_order_relaxed);
        doneCount.fetch_add (1, std::memory_order_release);
        {
          std::lock_guard<std::mutex> lk (mu);
          // A barrier must never be active while any normal request is in flight.
          assert (!b.active);
          b.finishRequest ();
          if (b.waiting) cvBarrier.notify_all ();
        }
      }
    });
  }

  constexpr unsigned kTotalReqs = 1000;
  constexpr unsigned kBarriers = 25;
  unsigned barrierHits = 0;

  std::thread producer ([&] {
    for (unsigned i = 0; i < kTotalReqs; ++i) {
      {
        std::lock_guard<std::mutex> lk (mu);
        const uint64_t seq = b.assignSeq ();
        queue.push_back ({ seq, barrierEpoch.load () });
      }
      cvWork.notify_one ();
      if ((i + 1) % (kTotalReqs / kBarriers) == 0) {
        std::unique_lock<std::mutex> lk (mu);
        const uint64_t ticket = b.takeTicket ();
        cvBarrier.wait (lk, [&] {
          return b.tryEnter (ticket, !queue.empty (), queue.empty () ? 0 : queue.front ().seq);
        });
        // While barrier is active, inFlight must be 0 and all prior requests must have completed.
        assert (b.inFlight == 0);
        assert (doneCount.load () == i + 1);
        barrierEpoch.fetch_add (1);
        ++barrierHits;
        b.leave ();
        cvWork.notify_all ();
        cvBarrier.notify_all ();
      }
    }
    {
      std::lock_guard<std::mutex> lk (mu);
      stop = true;
    }
    cvWork.notify_all ();
  });

  producer.join ();
  for (auto &t : workers) t.join ();
  assert (doneCount.load () == kTotalReqs);
  assert (barrierHits == kBarriers);
  assert (maxConcurrent.load () > 1);
}

} // namespace

int main ()
{
  testSingleThreadedBarrier ();
  testMultiThreadedStress ();
  std::printf ("block-barrier: all tests passed\n");
  return 0;
}
