// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sequence-based drain barrier for unordered concurrent block I/O queues.
// Normal I/O requests run concurrently without serialization; a barrier (flush/unmap/suspend)
// drains all requests accepted before it while holding requests accepted after it until endBarrier().
#pragma once
#include <stdint.h>

struct BlockBarrier {
  uint64_t nextSeq = 0;
  uint64_t nextTicket = 0;
  uint64_t finishedTicket = 0;
  uint64_t fenceSeq = 0;
  unsigned inFlight = 0;
  bool waiting = false;
  bool active = false;

  uint64_t assignSeq () { return ++nextSeq; }

  bool canStart (uint64_t reqSeq) const
  {
    if (active) return false;
    if (waiting && reqSeq > fenceSeq) return false;
    return true;
  }

  void startRequest () { ++inFlight; }
  void finishRequest () { if (inFlight) --inFlight; }

  uint64_t takeTicket () { return ++nextTicket; }

  // Returns true once this barrier owns exclusive quiescence.
  // Caller invokes this in a sleep loop under the queue lock.
  bool tryEnter (uint64_t ticket, bool hasQueued, uint64_t headSeq)
  {
    if (active || ticket != finishedTicket + 1) return false;
    if (!waiting) {
      waiting = true;
      fenceSeq = nextSeq;
    }
    if (inFlight > 0) return false;
    if (hasQueued && headSeq <= fenceSeq) return false;
    waiting = false;
    active = true;
    return true;
  }

  void leave ()
  {
    active = false;
    ++finishedTicket;
  }
};
