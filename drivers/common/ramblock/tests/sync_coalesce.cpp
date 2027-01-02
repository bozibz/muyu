// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for SyncCoalesce.h (clean-cache skipping, concurrent sync
// coalescing, error dirty retention, forced suspend/shutdown flush) and fine-grained
// concurrent UNMAP range scheduling.
#include "../SyncCoalesce.h"
#include "../DirectUnmap.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {

struct FakeSyncOps {
  std::mutex mu;
  std::atomic<unsigned> barriers { 0 };
  std::atomic<unsigned> flushes { 0 };
  std::atomic<bool> online { true };
  std::atomic<bool> dirty { false };
  std::atomic<bool> failFlush { false };
  unsigned sleepInFlushMs = 0;

  void lockSync () { mu.lock (); }
  void unlockSync () { mu.unlock (); }
  bool beginBarrier () { barriers.fetch_add (1, std::memory_order_relaxed); return true; }
  void endBarrier () {}
  bool isOnline () { return online.load (std::memory_order_acquire); }
  bool hasDirty () { return dirty.load (std::memory_order_acquire); }
  bool flush ()
  {
    flushes.fetch_add (1, std::memory_order_relaxed);
    if (sleepInFlushMs) {
      std::this_thread::sleep_for (std::chrono::milliseconds (sleepInFlushMs));
    }
    if (failFlush.exchange (false, std::memory_order_acq_rel)) return false;
    dirty.store (false, std::memory_order_release);
    return true;
  }
};

void testCleanSkipAndSingleFlush ()
{
  SyncCoalescer sc;
  FakeSyncOps ops;
  bool didFlush = false;

  // Clean cache: zero barriers, zero flushes.
  assert (sc.sync (ops, false, &didFlush) == 1 && !didFlush);
  assert (ops.barriers == 0 && ops.flushes == 0 && sc.coalescedCount () == 1);

  // Dirty write (new page): marks dirty bitmap then finishes write.
  ops.dirty.store (true, std::memory_order_release);
  sc.onDirtyBitmapSet ();
  sc.onWriteFinished ();

  assert (sc.sync (ops, false, &didFlush) == 1 && didFlush);
  assert (ops.barriers == 1 && ops.flushes == 1 && sc.synced () == 1);

  // Second sync immediately after: skipped cleanly.
  assert (sc.sync (ops, false, &didFlush) == 1 && !didFlush);
  assert (ops.barriers == 1 && ops.flushes == 1 && sc.coalescedCount () == 2);

  // Overwrite of already-present page (no dirty bitmap bit, but writeGen advances).
  sc.onWriteFinished ();
  assert (sc.sync (ops, false, &didFlush) == 1 && didFlush);
  assert (ops.barriers == 2 && ops.flushes == 2 && sc.synced () == 2);

  // Forced sync (suspend/shutdown) always drains and flushes even when clean.
  assert (sc.sync (ops, true, &didFlush) == 1 && didFlush);
  assert (ops.barriers == 3 && ops.flushes == 3);
}

void testFailedFlushRetainsDirty ()
{
  SyncCoalescer sc;
  FakeSyncOps ops;
  ops.dirty.store (true, std::memory_order_release);
  sc.onDirtyBitmapSet ();
  sc.onWriteFinished ();

  ops.failFlush.store (true, std::memory_order_release);
  bool didFlush = true;
  assert (sc.sync (ops, false, &didFlush) == -1 && !didFlush);
  assert (sc.synced () == 0 && ops.hasDirty ());

  // Next sync must retry and succeed.
  assert (sc.sync (ops, false, &didFlush) == 1 && didFlush);
  assert (sc.synced () == 1 && !ops.hasDirty ());
}

void testConcurrentCoalescing ()
{
  SyncCoalescer sc;
  FakeSyncOps ops;
  ops.sleepInFlushMs = 20;
  ops.dirty.store (true, std::memory_order_release);
  sc.onDirtyBitmapSet ();
  sc.onWriteFinished ();

  constexpr unsigned kThreads = 8;
  std::vector<std::thread> ts;
  ts.reserve (kThreads);
  std::atomic<unsigned> flushWinners { 0 };
  for (unsigned i = 0; i < kThreads; ++i) {
    ts.emplace_back ([&] () {
      bool didFlush = false;
      assert (sc.sync (ops, false, &didFlush) == 1);
      if (didFlush) flushWinners.fetch_add (1, std::memory_order_relaxed);
    });
  }
  for (auto &t : ts) t.join ();

  assert (flushWinners == 1 && ops.flushes == 1 && ops.barriers == 1);
  assert (sc.coalescedCount () == kThreads - 1);
}

void testDirtyHintWithoutWriteGenBlocksSkip ()
{
  // If a write has called onDirtyBitmapSet() but not yet onWriteFinished(),
  // sync() must NOT take the clean fast path.
  SyncCoalescer sc;
  FakeSyncOps ops;
  ops.dirty.store (true, std::memory_order_release);
  sc.onDirtyBitmapSet ();
  bool didFlush = false;
  assert (sc.sync (ops, false, &didFlush) == 1 && didFlush);
  assert (ops.barriers == 1 && ops.flushes == 1);
}

void testConcurrentUnmapRangeModel ()
{
  // Model fine-grained activeRanges overlap checks: non-overlapping reads/writes must be
  // allowed concurrently with UNMAP, while overlapping ones are blocked.
  struct Range { uint64_t first, last; bool write; };
  auto conflicts = [] (const std::vector<Range> &active, bool write, uint64_t f, uint64_t l) {
    for (const auto &r : active) {
      if ((write || r.write) && f <= r.last && r.first <= l) return true;
    }
    return false;
  };
  constexpr uint64_t kPages = 1024;
  constexpr uint64_t kSectors = kPages * 8;
  const uint64_t floor = persist::pageBlock (kPages, 0);

  DirectRun run {};
  assert (directUnmapRun (kSectors, kPages, 80, 64, &run));  // pages 10..17
  const uint64_t f = run.block - floor, l = f + run.count - 1;
  assert (f == 10 && l == 17);

  std::vector<Range> active = { { f, l, true } };
  // Non-overlapping read and write succeed immediately while UNMAP runs.
  assert (!conflicts (active, false, 0, 9));
  assert (!conflicts (active, true, 18, 30));
  // Overlapping read and write conflict and wait until UNMAP completes.
  assert (conflicts (active, false, 15, 20));
  assert (conflicts (active, true, 5, 10));
}

}  // namespace

int main ()
{
  testCleanSkipAndSingleFlush ();
  testFailedFlushRetainsDirty ();
  testConcurrentCoalescing ();
  testDirtyHintWithoutWriteGenBlocksSkip ();
  testConcurrentUnmapRangeModel ();
  std::puts ("ramblock-sync-coalesce: all tests passed");
  return 0;
}
