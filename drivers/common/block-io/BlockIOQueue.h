// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include "BlockBarrier.h"

namespace {
struct BlockIOResult {
  IOReturn status;
  UInt64 bytes;
  bool dmaHeld = false;
};

// Window reads may overlap. Data transfers and synchronous Data operations take
// tickets on the same FIFO. A completion may synchronously submit more I/O.
template<class Device, unsigned MaxWorkers, bool Ordered>
class BlockIOQueue {
  struct Request {
    Request *next;
    Device *device;
    IOMemoryDescriptor *buffer;
    UInt64 block, count, start, ticket;
    IOStorageCompletion completion;
    BlockIOResult result;
    bool reserved;
  };
  static constexpr unsigned Reserve = 256;
  IOLock *lock;
  thread_call_t delivery;
  Request *pool, *unused, *head, *tail, *doneHead, *doneTail;
  thread_t threads[MaxWorkers];
  unsigned count, running;
  bool closed;
  UInt64 accepted, finished;
  BlockBarrier barrier;

  static void work(void *arg, wait_result_t) {
    auto *q = static_cast<BlockIOQueue *>(arg);
    IOLockLock(q->lock);
    for (;;) {
      while (!q->head || (Ordered && q->head->ticket != q->finished + 1) ||
             (!Ordered && !q->barrier.canStart(q->head->ticket))) {
        if (q->closed && !q->head) {
          --q->running;
          IOLockWakeup(q->lock, &q->running, false);
          IOLockUnlock(q->lock);
          return;
        }
        IOLockSleep(q->lock, &q->head, THREAD_UNINT);
      }
      Request *r = q->head;
      q->head = r->next;
      if (!q->head) q->tail = nullptr;
      if (!Ordered) {
        q->barrier.startRequest();
        if (q->head && q->barrier.canStart(q->head->ticket)) {
          IOLockWakeup(q->lock, &q->head, true);
        }
      }
      IOLockUnlock(q->lock);
      r->result = r->device->transfer(r->buffer, r->block, r->count, r->start);
      IOLockLock(q->lock);
      if (Ordered) {
        ++q->finished;
        IOLockWakeup(q->lock, &q->head, false);
      } else {
        q->barrier.finishRequest();
        if (q->barrier.waiting && q->barrier.inFlight == 0 &&
            (!q->head || q->head->ticket > q->barrier.fenceSeq)) {
          IOLockWakeup(q->lock, &q->barrier, false);
        }
      }
      r->next = nullptr;
      if (q->doneTail) q->doneTail->next = r;
      else {
        q->doneHead = r;
        thread_call_enter(q->delivery);
      }
      q->doneTail = r;
    }
  }

  static void deliver(thread_call_param_t arg, thread_call_param_t) {
    auto *q = static_cast<BlockIOQueue *>(arg);
    struct ReleaseSlot {
      Device *device;
      unsigned count;
    };
    ReleaseSlot releases[16] = {};
    unsigned releaseSlots = 0;

    IOLockLock(q->lock);
    Request *batch = q->doneHead;
    q->doneHead = nullptr;
    q->doneTail = nullptr;
    if (!batch) {
      IOLockUnlock(q->lock);
      return;
    }

    Request *requeue = nullptr;
    Request *prev = nullptr;
    for (Request *cur = batch; cur; cur = cur->next) {
      unsigned slot = 0;
      while (slot < releaseSlots && releases[slot].device != cur->device) ++slot;
      if (slot == releaseSlots) {
        if (releaseSlots == 16) {
          requeue = cur;
          if (prev) prev->next = nullptr;
          else batch = nullptr;
          break;
        }
        releases[releaseSlots++] = {cur->device, 1};
      } else {
        ++releases[slot].count;
      }
      prev = cur;
    }
    if (requeue) {
      Request *rTail = requeue;
      while (rTail->next) rTail = rTail->next;
      rTail->next = q->doneHead;
      q->doneHead = requeue;
      if (!q->doneTail) q->doneTail = rTail;
      thread_call_enter(q->delivery);
    }
    IOLockUnlock(q->lock);

    // Invoke completions and release buffers outside q->lock while keeping
    // every request's device retain alive so q cannot be destroyed mid-batch.
    for (Request *r = batch; r; r = r->next) {
      // A quarantined direct DMA retains the buffer and withholds completion:
      // the controller may still own the wired pages.
      if (!r->result.dmaHeld) {
        r->completion.action(r->completion.target, r->completion.parameter,
                             r->result.status, r->result.bytes);
        r->buffer->release();
      }
    }

    // Recycle reserved nodes under q->lock while all device retains are still
    // held, unlink non-reserved nodes to free after unlocking, then release
    // devices without ever touching q again (final release may destroy q).
    Request *toFree = nullptr;
    IOLockLock(q->lock);
    for (Request *r = batch; r; ) {
      Request *next = r->next;
      if (r->reserved) {
        r->next = q->unused;
        q->unused = r;
      } else {
        r->next = toFree;
        toFree = r;
      }
      r = next;
    }
    IOLockUnlock(q->lock);

    while (toFree) {
      Request *next = toFree->next;
      IOFree(toFree, sizeof(Request));
      toFree = next;
    }
    for (unsigned i = 0; i < releaseSlots; ++i) {
      for (unsigned c = 0; c < releases[i].count; ++c) {
        releases[i].device->release();
      }
    }
  }

public:
  unsigned start(unsigned wanted, const char *name) {
    if (!(lock = IOLockAlloc())) return 0;
    pool = static_cast<Request *>(IOMallocZero(Reserve * sizeof(Request)));
    delivery = thread_call_allocate_with_priority(deliver, this, THREAD_CALL_PRIORITY_KERNEL);
    if (!pool || !delivery) { destroy(); return 0; }
    for (unsigned i = 0; i < Reserve; ++i) {
      pool[i].reserved = true;
      pool[i].next = unused;
      unused = &pool[i];
    }
    IOLockLock(lock);
    while (count < wanted && count < MaxWorkers) {
      thread_t th;
      if (kernel_thread_start(work, this, &th) != KERN_SUCCESS) break;
      thread_set_thread_name(th, name);
      threads[count++] = th;
      ++running;
    }
    IOLockUnlock(lock);
    if (!count) destroy();
    return count;
  }

  unsigned addWorkers(unsigned totalWanted, const char *name) {
    if (!lock) return 0;
    IOLockLock(lock);
    if (!closed) {
      while (count < totalWanted && count < MaxWorkers) {
        thread_t th;
        if (kernel_thread_start(work, this, &th) != KERN_SUCCESS) break;
        thread_set_thread_name(th, name);
        threads[count++] = th;
        ++running;
      }
    }
    const unsigned total = count;
    IOLockUnlock(lock);
    return total;
  }

  thread_t threadAt(unsigned i) const { return threads[i]; }

  IOReturn submit(Device *device, IOMemoryDescriptor *buffer, UInt64 block, UInt64 blocks,
                  const IOStorageCompletion &completion, UInt64 start) {
    if (!lock) return kIOReturnNotReady;
    IOLockLock(lock);
    Request *r = unused;
    if (r) unused = r->next;
    else {
      IOLockUnlock(lock);
      r = static_cast<Request *>(IOMalloc(sizeof(Request)));
      if (!r) return kIOReturnNoMemory;
      r->reserved = false;
      IOLockLock(lock);
    }
    if (closed || !running) {
      const bool reserved = r->reserved;
      if (reserved) { r->next = unused; unused = r; }
      IOLockUnlock(lock);
      if (!reserved) IOFree(r, sizeof(Request));
      return kIOReturnNotReady;
    }
    device->retain();
    buffer->retain();
    r->device = device;
    r->buffer = buffer;
    r->completion = completion;
    r->block = block;
    r->count = blocks;
    r->start = start;
    r->ticket = Ordered ? ++accepted : barrier.assignSeq();
    r->next = nullptr;
    if (tail) tail->next = r;
    else head = r;
    tail = r;
    IOLockWakeup(lock, &head, !Ordered);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
  }

  // Drain all previously accepted I/O and hold subsequent I/O until endBarrier().
  bool beginBarrier() {
    if (!lock) return false;
    if (Ordered) return beginOrdered();
    IOLockLock(lock);
    if (closed || !running) { IOLockUnlock(lock); return false; }
    const uint64_t ticket = barrier.takeTicket();
    while (!barrier.tryEnter(ticket, head != nullptr, head ? head->ticket : 0)) {
      if (closed) {
        if (!barrier.active) {
          barrier.waiting = false;
          IOLockWakeup(lock, &head, false);
        }
        IOLockUnlock(lock);
        return false;
      }
      IOLockSleep(lock, &barrier, THREAD_UNINT);
    }
    IOLockUnlock(lock);
    return true;
  }

  void endBarrier() {
    if (Ordered) { endOrdered(); return; }
    IOLockLock(lock);
    barrier.leave();
    if (head && barrier.canStart(head->ticket)) {
      IOLockWakeup(lock, &head, true);
    }
    if (barrier.nextTicket > barrier.finishedTicket) {
      IOLockWakeup(lock, &barrier, false);
    }
    IOLockUnlock(lock);
  }

  // Serialize an operation such as a flush or trim with asynchronous I/O.
  bool beginOrdered() {
    if (!Ordered) return beginBarrier();
    if (!lock) return false;
    IOLockLock(lock);
    if (closed || !running) { IOLockUnlock(lock); return false; }
    UInt64 ticket = ++accepted;
    while (ticket != finished + 1) {
      IOLockSleep(lock, &head, THREAD_UNINT);
    }
    if (closed) {
      // Fulfill our claimed ticket so later queued requests never stall across
      // a ticket gap while stop() drains the queue.
      ++finished;
      IOLockWakeup(lock, &head, false);
      IOLockUnlock(lock);
      return false;
    }
    IOLockUnlock(lock);
    return true;
  }

  void endOrdered() {
    if (!Ordered) { endBarrier(); return; }
    IOLockLock(lock);
    ++finished;
    IOLockWakeup(lock, &head, false);
    IOLockUnlock(lock);
  }

  void stop() {
    if (!lock) return;
    IOLockLock(lock);
    closed = true;
    if (!Ordered && !barrier.active) {
      barrier.waiting = false;
    }
    IOLockWakeup(lock, &head, false);
    IOLockWakeup(lock, &barrier, false);
    while (running) IOLockSleep(lock, &running, THREAD_UNINT);
    IOLockUnlock(lock);
  }

  // The device owns the queue and each accepted request retains its device
  // through delivery. Calling this from the final release is therefore safe.
  void destroy() {
    stop();
    for (unsigned i = 0; i < count; ++i) thread_deallocate(threads[i]);
    if (delivery) thread_call_free(delivery);
    if (pool) IOFree(pool, Reserve * sizeof(Request));
    if (lock) IOLockFree(lock);
    pool = unused = nullptr;
    delivery = nullptr;
    lock = nullptr;
    count = 0;
    closed = false;
  }
};
}
