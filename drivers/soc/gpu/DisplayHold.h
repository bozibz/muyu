// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

enum : uint32_t {
  kDisplayHoldMaxRings = 4,
  kDisplayHoldCapacityPerClient = 32,
  kDisplayHoldMaxSlots = 64,
  kDisplayHoldMaxProcesses = 64,
  kDisplayHoldEndedHistory = 64,
  kDisplayHoldOpTakeOrEnd = 0,
  kDisplayHoldOpAbandon = 1,
  kDisplayHoldOpNoteSync = 2,
};

enum : uint32_t {
  kDisplayHoldRejNone = 0,
  kDisplayHoldRejUid = 1,
  kDisplayHoldRejSize = 2,
  kDisplayHoldRejReserved = 3,
  kDisplayHoldRejNotReady = 4,
  kDisplayHoldRejFull = 5,
  kDisplayHoldRejEndNotFound = 6,
  kDisplayHoldRejAbandonNotFound = 7,
  kDisplayHoldRejBadOp = 8,
  kDisplayHoldRejExtDispatch = 9,
  kDisplayHoldRejNonHandoffSel17 = 10,
  kDisplayHoldRejNonHandoffTunnel17 = 11,
};

struct DisplayHoldStats {
  uint64_t req;
  uint64_t ok;
  uint64_t rej;
  uint64_t ticketed;
  uint64_t sync;
  uint64_t lastWatermark;
  uint32_t active;
  uint32_t lastRej;
  uint32_t lastRejUid;
  uint32_t lastRejOp;
  uint32_t lastRejIn;
  uint32_t lastRejOut;
};

struct NativeAdrenoAbiDisplayHold {
  uint64_t ticket;
  uint32_t op;
  uint32_t reserved;
};
static_assert(sizeof(NativeAdrenoAbiDisplayHold) == 16, "display hold wire input");

struct NativeAdrenoAbiDisplayHoldReply {
  uint64_t ticket;
};
static_assert(sizeof(NativeAdrenoAbiDisplayHoldReply) == 8, "display hold wire reply");

struct DisplayHoldFence {
  uint32_t ring;
  uint64_t seqno;
};

struct DisplayHoldSnapshot {
  uint64_t watermark;
  uint32_t activeCount;
  uint32_t fenceCount;
  DisplayHoldFence fences[kDisplayHoldMaxRings];
};

// Optional third argument to native-adreno-fences. The GPU owns this permanent
// wait channel. Sample it before reading retirement, then check again after
// enqueuing the waiter. Only a fresh fence read can authorize scanout.
struct DisplayFenceSignal {
  volatile uint32_t *sequence = nullptr;
  uint32_t seen = 0;

  void sample(volatile uint32_t *channel)
  {
    sequence = channel;
    seen = channel ? __atomic_load_n(channel, __ATOMIC_ACQUIRE) : 0;
  }

  bool changed() const
  {
    return sequence && __atomic_load_n(sequence, __ATOMIC_ACQUIRE) != seen;
  }
};

struct DisplayHoldWaitResult {
  uint64_t watermark;
  uint32_t fenceCount;
  DisplayHoldFence fences[kDisplayHoldMaxRings];
  bool timedOut;
};

inline bool displayHoldFenceNewer(uint64_t a, uint64_t b)
{
  if (a <= 0xffffffffull && b <= 0xffffffffull)
    return static_cast<int32_t>(static_cast<uint32_t>(a) - static_cast<uint32_t>(b)) > 0;
  return static_cast<int64_t>(a - b) > 0;
}

struct DisplayHoldTracker {
  struct Slot {
    uint64_t ticket;
    const void *owner;
    int32_t pid;
  };
  struct ProcEntry {
    int32_t pid;
    uint64_t lastTouch;
    uint64_t ringSeqno[kDisplayHoldMaxRings];
    bool hasRing[kDisplayHoldMaxRings];
  };
  struct EndedEntry {
    uint64_t ticket;
    uint32_t fenceCount;
    DisplayHoldFence fences[kDisplayHoldMaxRings];
  };

  uint64_t nextTicket = 1;
  uint64_t touchSeq = 0;
  Slot slots[kDisplayHoldMaxSlots]{};
  uint32_t slotCount = 0;
  ProcEntry procs[kDisplayHoldMaxProcesses]{};
  uint32_t procCount = 0;
  EndedEntry ended[kDisplayHoldEndedHistory]{};
  uint32_t endedCursor = 0;

  // Writers hold the submission lock. The display work loop needs only the
  // highest active ticket. The worker still collects fences under the lock.
  uint64_t publishedWatermark = 0;
  uint64_t watermark() const { return __atomic_load_n(&publishedWatermark, __ATOMIC_ACQUIRE); }

  void noteSubmit(int32_t pid, uint32_t ring, uint64_t seqno)
  {
    if (!seqno || ring >= kDisplayHoldMaxRings) return;
    ProcEntry *entry = findOrCreateProc(pid);
    if (!entry->hasRing[ring] || displayHoldFenceNewer(seqno, entry->ringSeqno[ring])) {
      entry->ringSeqno[ring] = seqno;
      entry->hasRing[ring] = true;
    }
    entry->lastTouch = ++touchSeq;
  }

  uint64_t take(const void *owner, int32_t pid)
  {
    if (!owner || slotCount >= kDisplayHoldMaxSlots) return 0;
    uint32_t owned = 0;
    for (uint32_t i = 0; i < slotCount; ++i)
      if (slots[i].owner == owner) ++owned;
    if (owned >= kDisplayHoldCapacityPerClient) return 0;
    uint64_t ticket = nextTicket++;
    if (!ticket) ticket = nextTicket++;
    slots[slotCount++] = Slot{ticket, owner, pid};
    publishWatermark();
    return ticket;
  }

  bool end(const void *owner, int32_t pid, uint64_t ticket, uint64_t *firstSeqnoOut = nullptr)
  {
    if (!ticket || !removeSlot(owner, ticket)) return false;
    EndedEntry rec{};
    rec.ticket = ticket;
    if (const ProcEntry *p = findProc(pid)) {
      for (uint32_t r = 0; r < kDisplayHoldMaxRings; ++r) {
        if (p->hasRing[r] && p->ringSeqno[r]) {
          rec.fences[rec.fenceCount++] = DisplayHoldFence{r, p->ringSeqno[r]};
        }
      }
    }
    if (firstSeqnoOut) *firstSeqnoOut = rec.fenceCount ? rec.fences[0].seqno : 0;
    if (rec.fenceCount) {
      ended[endedCursor] = rec;
      endedCursor = (endedCursor + 1) % kDisplayHoldEndedHistory;
    }
    publishWatermark();
    return true;
  }

  bool abandon(const void *owner, uint64_t ticket)
  {
    if (!ticket || !removeSlot(owner, ticket)) return false;
    publishWatermark();
    return true;
  }

  uint32_t releaseOwner(const void *owner)
  {
    if (!owner) return 0;
    uint32_t removed = 0;
    uint32_t i = 0;
    while (i < slotCount) {
      if (slots[i].owner == owner) {
        slots[i] = slots[--slotCount];
        slots[slotCount] = Slot{};
        ++removed;
      } else {
        ++i;
      }
    }
    if (removed) publishWatermark();
    return removed;
  }

  bool drained(uint64_t targetWatermark) const
  {
    if (!targetWatermark) return true;
    for (uint32_t i = 0; i < slotCount; ++i)
      if (slots[i].ticket <= targetWatermark) return false;
    return true;
  }

  void collectFences(uint64_t targetWatermark, DisplayHoldFence *out, uint32_t *outCount) const
  {
    *outCount = 0;
    if (!targetWatermark) return;
    bool has[kDisplayHoldMaxRings]{};
    uint64_t maxSeq[kDisplayHoldMaxRings]{};
    for (uint32_t i = 0; i < kDisplayHoldEndedHistory; ++i) {
      const EndedEntry &e = ended[i];
      if (!e.ticket || e.ticket > targetWatermark) continue;
      for (uint32_t j = 0; j < e.fenceCount; ++j) {
        const uint32_t r = e.fences[j].ring;
        const uint64_t s = e.fences[j].seqno;
        if (r >= kDisplayHoldMaxRings || !s) continue;
        if (!has[r] || displayHoldFenceNewer(s, maxSeq[r])) {
          has[r] = true;
          maxSeq[r] = s;
        }
      }
    }
    for (uint32_t r = 0; r < kDisplayHoldMaxRings; ++r) {
      if (has[r]) out[(*outCount)++] = DisplayHoldFence{r, maxSeq[r]};
    }
  }

  DisplayHoldSnapshot snapshot() const
  {
    DisplayHoldSnapshot s{};
    s.watermark = activeWatermark();
    s.activeCount = slotCount;
    if (s.watermark) collectFences(s.watermark, s.fences, &s.fenceCount);
    return s;
  }

private:
  uint64_t activeWatermark() const
  {
    uint64_t wm = 0;
    for (uint32_t i = 0; i < slotCount; ++i)
      if (slots[i].ticket > wm) wm = slots[i].ticket;
    return wm;
  }

  void publishWatermark() { __atomic_store_n(&publishedWatermark, activeWatermark(), __ATOMIC_RELEASE); }

  bool removeSlot(const void *owner, uint64_t ticket)
  {
    for (uint32_t i = 0; i < slotCount; ++i) {
      if (slots[i].ticket == ticket && (!owner || slots[i].owner == owner)) {
        slots[i] = slots[--slotCount];
        slots[slotCount] = Slot{};
        return true;
      }
    }
    return false;
  }

  const ProcEntry *findProc(int32_t pid) const
  {
    for (uint32_t i = 0; i < procCount; ++i)
      if (procs[i].pid == pid) return &procs[i];
    return nullptr;
  }

  ProcEntry *findOrCreateProc(int32_t pid)
  {
    for (uint32_t i = 0; i < procCount; ++i)
      if (procs[i].pid == pid) return &procs[i];
    if (procCount < kDisplayHoldMaxProcesses) {
      procs[procCount] = ProcEntry{};
      procs[procCount].pid = pid;
      return &procs[procCount++];
    }
    uint32_t oldest = 0;
    for (uint32_t i = 1; i < procCount; ++i)
      if (procs[i].lastTouch < procs[oldest].lastTouch) oldest = i;
    procs[oldest] = ProcEntry{};
    procs[oldest].pid = pid;
    return &procs[oldest];
  }
};
