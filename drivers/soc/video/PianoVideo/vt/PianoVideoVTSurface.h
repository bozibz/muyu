// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include <stdint.h>

namespace pianovideo { namespace vtsurface {
// The 27.3 lookup acquires a handle and a client-buffer reference. Its public
// framework drops these with trap4 then trap5; method56 then method1 are the
// equivalent external methods. Closing the user client also stops its task's
// creator authorization, so it is never a per-picture release operation.
constexpr uint32_t Invalidate = 56, Release = 1;
constexpr uint32_t kLockWrite = 0u, kLockReadOnly = 1u;

// IOSurface::deviceLockSurface / deviceUnlockSurface state guard (ref: erhai a75cb5c1, BSD-2-Clause-Patent).
// Propagates non-success IOReturn without setting `locked`, preventing unmatched deviceUnlockSurface().
struct DeviceLockState {
  bool locked = false;
  uint32_t options = 0u;

  template <class LockFn>
  bool lock(bool hasSurface, uint32_t opts, LockFn &&lockFn) {
    if (!hasSurface) return false;
    if (locked) return true;
    if (lockFn(opts) != 0) return false;
    options = opts;
    locked = true;
    return true;
  }

  template <class UnlockFn>
  void unlock(UnlockFn &&unlockFn) {
    if (!locked) return;
    unlockFn(options);
    locked = false;
    options = 0u;
  }
};

enum class CopyOutcome : uint8_t {
  Ok = 0,
  TransientLockFailed = 1, // deviceLockSurface failed transiently: skip single frame, keep session alive
  FatalError = 2,          // invalid layout/surface/mapping or persistent lock failures: tear down session
};

// Tracks transient IOSurface::deviceLockSurface failures so single-frame lock
// contention drops that frame cleanly instead of tearing down the whole session,
// while still escalating if lock failures are persistent across consecutive frames.
struct TransientLockPolicy {
  static constexpr uint32_t kDefaultMaxConsecutiveSkips = 16u;
  uint32_t totalSkips = 0u;
  uint32_t consecutiveSkips = 0u;
  uint32_t maxConsecutiveSkips = kDefaultMaxConsecutiveSkips;

  void onSuccess() { consecutiveSkips = 0u; }

  bool onLockFailure() {
    ++totalSkips;
    ++consecutiveSkips;
    return consecutiveSkips <= maxConsecutiveSkips;
  }
};
struct Lease {
  uint32_t id = 0;
  bool handle = false, buffer = false;
  bool held() const { return handle || buffer; }
  bool acquire(uint32_t value) {
    if (!value || held()) return false;
    id = value; handle = buffer = true; return true;
  }
  template<class Methods> bool dispose(Methods &methods) {
    // Attempt both even if invalidation fails. Keep failed obligations visible
    // until the worker's final client close; never overwrite them with a new ID.
    if (handle && methods.call(Invalidate, id) == 0) handle = false;
    if (buffer && methods.call(Release, id) == 0) buffer = false;
    if (!held()) id = 0;
    return !held();
  }
  void closed() { id = 0; handle = buffer = false; }
};

struct Accounting {
  uint32_t rootOpens = 0, rootCloses = 0;
  uint32_t surfRetains = 0, surfReleases = 0;
  uint32_t memPrepares = 0, memCompletes = 0;
  uint32_t mapsCreated = 0, mapsReleased = 0;
  uint32_t zcMaps = 0, zcUnmaps = 0;
  uint32_t staleEvicts = 0, lruEvicts = 0, busySkips = 0;
  uint32_t cacheHits = 0, cacheMisses = 0;

  bool balanced() const {
    return rootOpens == rootCloses &&
           surfRetains == surfReleases &&
           memPrepares == memCompletes &&
           mapsCreated == mapsReleased &&
           zcMaps == zcUnmaps;
  }
};

template <unsigned Capacity = 16u>
struct LruCache {
  struct Slot {
    uint32_t id = 0;
    uint64_t handleKey = 0, memKey = 0, memLen = 0, lastUsed = 0;
    bool occupied = false, prepared = false, mapped = false, zcMapped = false, zcInFlight = false, zcSpare = false;
  };

  Slot slots[Capacity] = {};
  uint8_t spareSlots[Capacity] = {};
  unsigned spareCount = 0;
  Accounting acct;
  uint64_t clock = 0;
  bool rootOpen = false;

  void ensureRootOpen() {
    if (!rootOpen) {
      rootOpen = true;
      ++acct.rootOpens;
    }
  }
  void closeRoot() {
    if (rootOpen) {
      rootOpen = false;
      ++acct.rootCloses;
    }
  }
  int findHit(uint32_t id, uint64_t handleKey, uint64_t memKey, uint64_t memLen) {
    for (unsigned i = 0; i < Capacity; ++i) {
      Slot &s = slots[i];
      if (s.occupied && s.id == id && s.handleKey == handleKey && s.memKey == memKey && s.memLen == memLen) {
        s.lastUsed = ++clock;
        ++acct.cacheHits;
        return int(i);
      }
    }
    ++acct.cacheMisses;
    return -1;
  }
  template <class UnmapFn>
  bool evictSlot(unsigned idx, bool nativeAlreadyClosed, UnmapFn unmapFn) {
    if (idx >= Capacity) return false;
    Slot &s = slots[idx];
    if (!s.occupied) return true;
    if (s.zcMapped) {
      if (!nativeAlreadyClosed && !unmapFn(idx)) return false;
      s.zcMapped = false;
      s.zcInFlight = false;
      s.zcSpare = false;
      ++acct.zcUnmaps;
    }
    if (s.mapped) { s.mapped = false; ++acct.mapsReleased; }
    if (s.prepared) { s.prepared = false; ++acct.memCompletes; }
    s.occupied = false;
    ++acct.surfReleases;
    s = Slot{};
    return true;
  }
  template <class UnmapFn>
  void evictStaleId(uint32_t id, int activeIdx, UnmapFn unmapFn) {
    for (unsigned i = 0; i < Capacity; ++i) {
      if (int(i) == activeIdx) continue;
      Slot &s = slots[i];
      if (s.occupied && s.id == id && !s.zcInFlight && !s.zcSpare) {
        if (evictSlot(i, false, unmapFn)) ++acct.staleEvicts;
      }
    }
  }
  template <class BusyFn>
  int selectVictim(int activeIdx, BusyFn isBusy) {
    int victim = -1;
    for (unsigned i = 0; i < Capacity; ++i) {
      const Slot &s = slots[i];
      if (s.zcInFlight || s.zcSpare || int(i) == activeIdx || (s.zcMapped && isBusy(i))) {
        ++acct.busySkips;
        continue;
      }
      if (!s.occupied) return int(i);
      if (victim < 0 || s.lastUsed < slots[victim].lastUsed) victim = int(i);
    }
    return victim;
  }
  template <class UnmapFn, class BusyFn>
  int insert(uint32_t id, uint64_t handleKey, uint64_t memKey, uint64_t memLen, int activeIdx,
             UnmapFn unmapFn, BusyFn isBusy) {
    evictStaleId(id, activeIdx, unmapFn);
    const int victim = selectVictim(activeIdx, isBusy);
    if (victim < 0) return -1;
    const bool wasOccupied = slots[victim].occupied;
    if (!evictSlot(unsigned(victim), false, unmapFn)) return -1;
    if (wasOccupied) ++acct.lruEvicts;
    Slot &s = slots[victim];
    s.id = id;
    s.handleKey = handleKey;
    s.memKey = memKey;
    s.memLen = memLen;
    s.lastUsed = ++clock;
    s.occupied = true;
    s.prepared = true;
    s.mapped = true;
    ++acct.surfRetains;
    ++acct.memPrepares;
    ++acct.mapsCreated;
    return victim;
  }
  void markZcMapped(unsigned idx) {
    if (idx < Capacity && slots[idx].occupied && !slots[idx].zcMapped) {
      slots[idx].zcMapped = true;
      ++acct.zcMaps;
    }
  }
  bool pushZcSpare(unsigned idx) {
    if (idx >= Capacity || !slots[idx].occupied || !slots[idx].zcMapped || slots[idx].zcSpare || spareCount >= Capacity)
      return false;
    slots[idx].zcInFlight = false;
    slots[idx].zcSpare = true;
    spareSlots[spareCount++] = uint8_t(idx);
    return true;
  }
  int popZcSpare() {
    while (spareCount > 0) {
      const unsigned idx = spareSlots[--spareCount];
      if (idx >= Capacity || !slots[idx].zcSpare) continue;
      slots[idx].zcSpare = false;
      if (!slots[idx].occupied || !slots[idx].zcMapped || slots[idx].zcInFlight) continue;
      return int(idx);
    }
    return -1;
  }
  void clearAllZcSpare() {
    spareCount = 0;
    for (unsigned i = 0; i < Capacity; ++i) slots[i].zcSpare = false;
  }
  template <class UnmapFn>
  void closeAll(bool nativeAlreadyClosed, UnmapFn unmapFn) {
    clearAllZcSpare();
    for (unsigned i = 0; i < Capacity; ++i) {
      slots[i].zcInFlight = false;
      (void)evictSlot(i, nativeAlreadyClosed, unmapFn);
    }
    closeRoot();
  }
};
} }
