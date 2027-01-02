// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding write-epoch cache-sync coalescing state machine for NativeRamBlock.
// Eliminates redundant blocking SYNCHRONIZE CACHE(10) barriers when the store is clean
// or when a concurrent caller has already flushed through the caller's write epoch.
#pragma once

#include <stdint.h>

class SyncCoalescer {
  uint64_t writeGen = 0;
  uint64_t syncedGen = 0;
  uint32_t dirtyHint = 0;
  uint64_t coalesced = 0;
  uint64_t flushed = 0;

public:
  void reset ()
  {
    __atomic_store_n (&writeGen, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n (&syncedGen, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n (&dirtyHint, 0U, __ATOMIC_RELEASE);
    __atomic_store_n (&coalesced, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n (&flushed, 0ULL, __ATOMIC_RELEASE);
  }

  // Called when a dirty bitmap bit is set in memory (before onWriteFinished()).
  void onDirtyBitmapSet ()
  {
    __atomic_store_n (&dirtyHint, 1U, __ATOMIC_RELEASE);
  }

  // Called after a write's data hit UFS cache and its bitmap bit (if any) is set,
  // BEFORE releasing the range slot or completing the I/O to the caller.
  void onWriteFinished ()
  {
    __atomic_fetch_add (&writeGen, 1ULL, __ATOMIC_ACQ_REL);
  }

  uint64_t snapshotNeed () const
  {
    return __atomic_load_n (&writeGen, __ATOMIC_ACQUIRE);
  }

  uint64_t synced () const
  {
    return __atomic_load_n (&syncedGen, __ATOMIC_ACQUIRE);
  }

  bool isClean (uint64_t needGen) const
  {
    const uint64_t done = __atomic_load_n (&syncedGen, __ATOMIC_ACQUIRE);
    const uint32_t dirty = __atomic_load_n (&dirtyHint, __ATOMIC_ACQUIRE);
    return needGen <= done && dirty == 0;
  }

  uint64_t coalescedCount () const { return __atomic_load_n (&coalesced, __ATOMIC_RELAXED); }
  uint64_t flushedCount () const { return __atomic_load_n (&flushed, __ATOMIC_RELAXED); }

  // Ops:
  //   void lockSync();
  //   void unlockSync();
  //   bool beginBarrier();
  //   void endBarrier();
  //   bool isOnline();     // checked before taking barrier (and inside barrier)
  //   bool flush();        // executes SYNCHRONIZE CACHE -> dirty bitmap -> SYNCHRONIZE CACHE
  //   bool hasDirty();     // true iff dirty bitmap is still non-empty after flush()
  //
  // Returns: 1 synced or coalesced clean, 0 not ready (barrier/offline), -1 flush I/O error.
  template <class Ops>
  int sync (Ops &ops, bool force, bool *didFlush = nullptr)
  {
    if (didFlush) *didFlush = false;
    const uint64_t entryNeed = snapshotNeed ();
    if (!force && isClean (entryNeed)) {
      if (!ops.isOnline ()) return 0;
      __atomic_fetch_add (&coalesced, 1ULL, __ATOMIC_RELAXED);
      return 1;
    }
    ops.lockSync ();
    if (!force && isClean (entryNeed)) {
      const bool online = ops.isOnline ();
      ops.unlockSync ();
      if (!online) return 0;
      __atomic_fetch_add (&coalesced, 1ULL, __ATOMIC_RELAXED);
      return 1;
    }
    if (!ops.beginBarrier ()) {
      ops.unlockSync ();
      return 0;
    }
    if (!ops.isOnline ()) {
      ops.endBarrier ();
      ops.unlockSync ();
      return 0;
    }
    const uint64_t flushTarget = snapshotNeed ();
    if (!force && isClean (flushTarget)) {
      ops.endBarrier ();
      ops.unlockSync ();
      __atomic_fetch_add (&coalesced, 1ULL, __ATOMIC_RELAXED);
      return 1;
    }
    const bool ok = ops.flush ();
    if (ok) {
      if (!ops.hasDirty ()) {
        __atomic_store_n (&dirtyHint, 0U, __ATOMIC_RELEASE);
      }
      const uint64_t cur = __atomic_load_n (&syncedGen, __ATOMIC_RELAXED);
      if (flushTarget > cur) {
        __atomic_store_n (&syncedGen, flushTarget, __ATOMIC_RELEASE);
      }
      __atomic_fetch_add (&flushed, 1ULL, __ATOMIC_RELAXED);
      if (didFlush) *didFlush = true;
    }
    ops.endBarrier ();
    ops.unlockSync ();
    return ok ? 1 : -1;
  }
};
