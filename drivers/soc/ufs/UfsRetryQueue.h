// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding non-blocking delayed retry queue for async UFS store commands.
// Eliminates IODelay() busy-waiting inside the shared deferred completion delivery workers.
#pragma once

#include <stdint.h>

static constexpr unsigned kUfsBusyRetries = 50;

static inline uint32_t ufsRetryDelayUs (unsigned attempt)
{
  return attempt < 4 ? (50U << attempt) : 1000U;
}

static inline bool ufsStatusRetryable (int statusNotReady, uint32_t scsi, unsigned attempt)
{
  return statusNotReady && (scsi == 0x08 || scsi == 0x28) && attempt < kUfsBusyRetries;
}

// Intrusive singly-linked delayed retry queue keyed by monotonic tick `retryAt`.
// Item must have public fields: `uint64_t retryAt; Item *nextRetry;`.
// Caller synchronizes push() and popDue() with an external lock.
template <class Item>
class UfsDelayedRetryQueue {
  Item *head = nullptr;
  uint64_t armedAt = 0;

public:
  void reset ()
  {
    head = nullptr;
    armedAt = 0;
  }

  bool empty () const { return head == nullptr; }

  // Enqueues `item` with deadline `dueTick`. Returns true and writes *armTarget iff
  // caller must arm/re-arm the delayed timer for *armTarget.
  bool pushLocked (Item *item, uint64_t dueTick, uint64_t *armTarget)
  {
    item->retryAt = dueTick;
    item->nextRetry = head;
    head = item;
    if (!armedAt || dueTick < armedAt) {
      armedAt = dueTick;
      if (armTarget) *armTarget = dueTick;
      return true;
    }
    return false;
  }

  // Pops all items with `retryAt <= nowTick` into a null-terminated list.
  // If future items remain, writes *rearmTarget and returns true.
  Item *popDueLocked (uint64_t nowTick, bool *needRearm, uint64_t *rearmTarget)
  {
    Item *due = nullptr;
    Item *keep = nullptr;
    uint64_t earliest = 0;
    Item *cur = head;
    while (cur) {
      Item *next = cur->nextRetry;
      if (cur->retryAt <= nowTick) {
        cur->nextRetry = due;
        due = cur;
      } else {
        cur->nextRetry = keep;
        keep = cur;
        if (!earliest || cur->retryAt < earliest) earliest = cur->retryAt;
      }
      cur = next;
    }
    head = keep;
    armedAt = earliest;
    if (needRearm) *needRearm = earliest != 0;
    if (rearmTarget) *rearmTarget = earliest;
    return due;
  }
};
