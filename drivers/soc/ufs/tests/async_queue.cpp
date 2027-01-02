// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for UfsAsyncQueue.h, UfsCpuQos.h, and RootTransportLayout.h:
//   1. Slot allocation, atomic batch allocation, reclamation, and panic slot (slot 31) isolation
//   2. Non-blocking 31-slot async submission, out-of-order IRQ completion, lazy one-shot watchdog, and timing counters
//   3. Direct primary-IRQ wakeup (zero thread_call hop) and mixed direct/callback quarantine on timeout and fatal IRQ
//   4. Transient OCS=0x0F re-read after read barrier vs persistent OCS=0x0F I/O error
//   5. Timeout quarantine: no UTRLCLR/tag reuse, live=true, all in-flight failed immediately
//   6. Fatal controller interrupt handling (IE masked, fatal IS preserved, all in-flight failed)
//   7. CPU exit-latency QoS hold/linger/quiesce/resume state machine
#include "../UfsAsyncQueue.h"
#include "../UfsCpuQos.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace {
#include "../RootTransportLayout.h"

struct FakeMmio {
  std::atomic<uint32_t> is {0};
  std::atomic<uint32_t> ie {0};
  std::atomic<uint32_t> db {0};
  std::atomic<unsigned> clearCalls {0};
  std::atomic<unsigned> doorbellWrites {0};

  uint32_t read32 (unsigned offset) const
  {
    switch (offset) {
      case 0x20: return is.load (std::memory_order_acquire);
      case 0x24: return ie.load (std::memory_order_acquire);
      case 0x58: return db.load (std::memory_order_acquire);
      default: return 0;
    }
  }
  void write32 (unsigned offset, uint32_t value)
  {
    switch (offset) {
      case 0x20: is.fetch_and (~value, std::memory_order_acq_rel); break; // W1C
      case 0x24: ie.store (value, std::memory_order_release); break;
      case 0x58:
        doorbellWrites.fetch_add (1, std::memory_order_relaxed);
        db.fetch_or (value, std::memory_order_acq_rel);
        break;  // doorbell write-1-to-ring
      case 0x5C:                                                         // UTRLCLR: must not be used without device-side ABORT TASK
        clearCalls.fetch_add (1, std::memory_order_relaxed);
        db.fetch_and (value, std::memory_order_acq_rel);
        break;
      default: break;
    }
  }
};

struct DirectWakeRecord {
  unsigned slot = 0;
  int status = 99;
  uint32_t ocs = 99;
  bool live = false;
  bool woken = false;
};

struct FakePort {
  FakeMmio &mmio;
  explicit FakePort (FakeMmio &m) : mmio (m) {}
  uint64_t clockTick = 100;
  uint32_t ocs[kUfsMaxSlots] = {};
  uint32_t ocsSecond[kUfsMaxSlots] = {};
  bool useOcsSecond[kUfsMaxSlots] = {};
  unsigned ocsReads[kUfsMaxSlots] = {};
  unsigned deliveryScheduled = 0;
  unsigned lastDeliveryCount = 0;
  unsigned recoveryScheduled = 0;
  std::atomic<uint64_t> armedDeadline {0};
  std::atomic<unsigned> armCalls {0};
  std::atomic<unsigned> cancelCalls {0};
  std::mutex irqMu;
  std::mutex timeoutMu;
  std::atomic<std::thread::id> irqOwner {};
  std::atomic<std::thread::id> timeoutOwner {};
  std::function<void ()> onBeforeCancel;
  std::function<void ()> onAfterUnlockIrq;
  DirectWakeRecord directWakes[kUfsMaxSlots] = {};

  void lockIrq ()
  {
    assert (irqOwner.load (std::memory_order_acquire) != std::this_thread::get_id ());
    irqMu.lock ();
    irqOwner.store (std::this_thread::get_id (), std::memory_order_release);
  }
  void unlockIrq ()
  {
    assert (irqOwner.load (std::memory_order_acquire) == std::this_thread::get_id ());
    irqOwner.store (std::thread::id {}, std::memory_order_release);
    auto hook = std::move (onAfterUnlockIrq);
    onAfterUnlockIrq = nullptr;
    irqMu.unlock ();
    if (hook) hook ();
  }
  void lockTimeout ()
  {
    assert (timeoutOwner.load (std::memory_order_acquire) != std::this_thread::get_id ());
    timeoutMu.lock ();
    timeoutOwner.store (std::this_thread::get_id (), std::memory_order_release);
  }
  void unlockTimeout ()
  {
    assert (timeoutOwner.load (std::memory_order_acquire) == std::this_thread::get_id ());
    timeoutOwner.store (std::thread::id {}, std::memory_order_release);
    timeoutMu.unlock ();
  }
  uint64_t now () const { return clockTick; }
  uint32_t readOcs (unsigned slot)
  {
    const unsigned n = ocsReads[slot]++;
    if (n > 0 && useOcsSecond[slot]) return ocsSecond[slot];
    return ocs[slot];
  }
  void wakeDirect (unsigned slot, int status, uint32_t ocsVal, bool live)
  {
    assert (irqOwner.load (std::memory_order_acquire) != std::this_thread::get_id ());
    assert (slot < kUfsMaxSlots && !directWakes[slot].woken);
    directWakes[slot] = { slot, status, ocsVal, live, true };
  }
  void scheduleDelivery (unsigned count)
  {
    assert (irqOwner.load (std::memory_order_acquire) != std::this_thread::get_id ());
    ++deliveryScheduled;
    lastDeliveryCount = count;
  }
  void scheduleRecovery ()
  {
    assert (irqOwner.load (std::memory_order_acquire) != std::this_thread::get_id ());
    ++recoveryScheduled;
  }
  void armTimeout (uint64_t deadline)
  {
    assert (irqOwner.load (std::memory_order_acquire) != std::this_thread::get_id ());
    armedDeadline.store (deadline, std::memory_order_release);
    armCalls.fetch_add (1, std::memory_order_acq_rel);
  }
  void cancelTimeout ()
  {
    assert (irqOwner.load (std::memory_order_acquire) != std::this_thread::get_id ());
    auto hook = std::move (onBeforeCancel);
    onBeforeCancel = nullptr;
    if (hook) hook ();
    armedDeadline.store (0, std::memory_order_release);
    cancelCalls.fetch_add (1, std::memory_order_acq_rel);
  }
};

struct CompletionRecord {
  unsigned id = 0;
  int status = 99;
  uint32_t ocs = 99;
  bool live = false;
  bool called = false;
};

static std::mutex gOrderMu;
static std::vector<unsigned> gOrder;

static void recordCb (void *ctx, int status, uint32_t ocs, bool live)
{
  auto *r = static_cast<CompletionRecord *> (ctx);
  assert (!r->called);
  r->called = true;
  r->status = status;
  r->ocs = ocs;
  r->live = live;
  std::lock_guard<std::mutex> hold (gOrderMu);
  gOrder.push_back (r->id);
}

static void testTransportLayoutPrdCapacity ()
{
  // 256 PRDs per command fits a full 1 MiB transfer of completely scattered 4 KiB pages in one UFS command.
  static_assert ((kUcdStride - kPrdtOffset) / 16 == 256, "need 256 PRDs per UCD");
  static_assert (kRegionBDataOffset >= kRegionSlots * kUcdStride, "Region B overlap");
  static_assert ((kRegionBDataOffset & 4095) == 0, "Region B data not page aligned");
}

static void testRead10RangeBounds ()
{
  assert (!ufsRangeFitsRead10 (0, 0));
  assert (!ufsRangeFitsRead10 (10, 0));
  assert (ufsRangeFitsRead10 (0, 1));
  assert (ufsRangeFitsRead10 (0xffffffffULL, 1));
  assert (!ufsRangeFitsRead10 (0xffffffffULL, 2));
  assert (!ufsRangeFitsRead10 (0x100000000ULL, 1));
  assert (!ufsRangeFitsRead10 (UINT64_MAX, 1));
  assert (ufsRangeFitsRead10 (0, 0x100000000ULL));
  assert (!ufsRangeFitsRead10 (0, 0x100000001ULL));
  assert (!ufsRangeFitsRead10 (1, 0x100000000ULL));
  assert (ufsRangeFitsRead10 (0xfffffff0ULL, 16));
  assert (!ufsRangeFitsRead10 (0xfffffff1ULL, 16));
}

static void testSlotPoolAndPanicIsolation ()
{
  UfsSlotPool pool;
  pool.init (32);
  assert (pool.count == 32);
  assert (pool.poolCount () == 31);
  assert (pool.freeCount () == 31);
  assert (pool.allocPanic () == 31);
  assert (pool.poolMask == 0x7fffffffU);
  assert (pool.isIdle ());

  bool seen[32] = {};
  for (unsigned i = 0; i < 31; ++i) {
    const int s = pool.tryAlloc (false);
    assert (s >= 0 && s < 31);
    assert (!seen[s]);
    seen[s] = true;
  }
  // Panic slot 31 must never be handed out by normal allocation.
  assert (!seen[31]);
  assert (pool.tryAlloc (false) == -1);
  assert (pool.freeCount () == 0);
  assert (pool.busy == 31 && pool.peak == 31);
  assert (!pool.isIdle ());

  // Freeing panic slot 31 through normal pool must be refused.
  assert (!pool.free (31));

  // Free out of order and re-allocate.
  assert (pool.free (17));
  assert (!pool.free (17)); // double-free rejected
  assert (pool.free (0));
  assert (pool.tryAlloc (true) == -1); // held refuses allocation
  assert (pool.tryAlloc (false) == 0);
  assert (pool.tryAlloc (false) == 17);
  assert (pool.tryAlloc (false) == -1);

  for (unsigned i = 0; i < 31; ++i) assert (pool.free (i));
  assert (pool.isIdle ());
  assert (pool.allocPanic () == 31);

  // Atomic all-or-nothing batch allocation.
  unsigned batch[8] = {};
  assert (!pool.tryAllocBatch (0, batch, false));
  assert (!pool.tryAllocBatch (4, batch, true)); // held refuses
  assert (pool.freeCount () == 31);
  assert (pool.tryAllocBatch (4, batch, false));
  assert (pool.freeCount () == 27 && pool.busy == 4);
  for (unsigned i = 0; i < 4; ++i) assert (batch[i] < 31);
  // Requesting more than free must fail atomically without leaking slots.
  unsigned big[31] = {};
  assert (!pool.tryAllocBatch (28, big, false));
  assert (pool.freeCount () == 27 && pool.busy == 4);
  assert (pool.tryAllocBatch (27, big, false));
  assert (pool.freeCount () == 0 && pool.busy == 31);
  // Ensure panic slot 31 was never returned in any batch.
  for (unsigned i = 0; i < 27; ++i) assert (big[i] < 31);
  for (unsigned i = 0; i < 4; ++i) assert (pool.free (batch[i]));
  for (unsigned i = 0; i < 27; ++i) assert (pool.free (big[i]));
  assert (pool.isIdle ());
}

static void testOutOfOrderAsyncCompletion ()
{
  FakeMmio mmio;
  FakePort port { mmio };
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
  engine.reset (32);
  queue.enableInterrupts ();
  assert (mmio.ie == kUfsIrqEnableMask);

  UfsSlotPool pool;
  pool.init (32);

  CompletionRecord recs[31];
  unsigned slots[31];
  port.clockTick = 100;
  for (unsigned i = 0; i < 31; ++i) {
    const int s = pool.tryAlloc ();
    assert (s >= 0 && s < 31);
    slots[i] = static_cast<unsigned> (s);
    recs[i].id = i;
    port.ocs[s] = 0;
    assert (engine.submit (slots[i], slots[i], 1000 + i, recordCb, &recs[i]));
  }
  assert (mmio.db == 0x7fffffffU);
  assert (engine.outstandingMask () == 0x7fffffffU);
  // Lazy one-shot watchdog armed once on the earliest deadline (1000), not re-armed on later deadlines.
  assert (port.armedDeadline == 1000 && port.armCalls == 1);

  // Complete out of order in batches: {30, 5, 0}, then {17}, then all remaining.
  gOrder.clear ();
  port.clockTick = 150;
  mmio.db.fetch_and (~((1U << 30) | (1U << 5) | (1U << 0)));
  mmio.is |= kUfsIrqUtrcs;
  const unsigned r1 = engine.handleInterrupt ();
  assert (r1 == 3);
  assert ((mmio.is & kUfsIrqUtrcs) == 0);
  // Callbacks must NOT have run inside handleInterrupt().
  assert (gOrder.empty ());
  assert (port.deliveryScheduled == 1 && port.lastDeliveryCount == 3);
  port.clockTick = 165;
  assert (engine.drainCompletions () == 3);
  assert (gOrder.size () == 3);
  assert (recs[0].called && recs[5].called && recs[30].called);
  assert (recs[0].status == kUfsAsyncOk && !recs[0].live);
  assert (pool.free (0) && pool.free (5) && pool.free (30));

  // Complete slot 17 with non-zero OCS (device transfer error).
  port.clockTick = 200;
  port.ocs[17] = 3;
  mmio.db.fetch_and (~(1U << 17));
  mmio.is |= kUfsIrqUtrcs;
  assert (engine.handleInterrupt () == 1);
  assert (port.lastDeliveryCount == 1);
  port.clockTick = 210;
  assert (engine.drainCompletions () == 1);
  assert (recs[17].called && recs[17].status == kUfsAsyncIoError && recs[17].ocs == 3 && !recs[17].live);
  assert (pool.free (17));

  // Complete all remaining 27 slots in one interrupt.
  port.clockTick = 250;
  mmio.db = 0;
  mmio.is |= kUfsIrqUtrcs;
  assert (engine.handleInterrupt () == 27);
  assert (port.lastDeliveryCount == 27);
  port.clockTick = 260;
  assert (engine.drainCompletions () == 27);
  assert (engine.outstandingMask () == 0);
  // Hot completion path must NOT call cancelTimeout(); lazy timer disarms cleanly if it fires idle.
  assert (port.cancelCalls == 0);
  assert (engine.checkTimeouts (1000) == 0);
  assert (!engine.isPoisoned ());
  assert (engine.completions == 31);
  assert (engine.devTicks > 0 && engine.irq2cbCount == 31 && engine.irq2cbTicks > 0);
  for (unsigned i = 0; i < 31; ++i) assert (recs[i].called);

  // Explicit disarmTimeout() cancels an armed watchdog (suspend / stop).
  CompletionRecord rAfter { 99 };
  assert (engine.submit (0, 0, 5000, recordCb, &rAfter));
  assert (port.armedDeadline == 5000);
  mmio.db = 0;
  mmio.is |= kUfsIrqUtrcs;
  assert (engine.handleInterrupt () == 1);
  assert (engine.drainCompletions () == 1);
  engine.disarmTimeout ();
  assert (port.armedDeadline == 0 && port.cancelCalls == 1);
}

static void testDirectWaitWakeAndQuarantine ()
{
  // Case 1: Direct-wait slot wakes directly from handleInterrupt() with zero scheduleDelivery().
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();

    port.clockTick = 100;
    port.ocs[2] = 0;
    assert (engine.submitDirect (2, 2, 1000));
    port.clockTick = 140;
    mmio.db.fetch_and (~(1U << 2));
    mmio.is |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (port.deliveryScheduled == 0);
    assert (port.directWakes[2].woken && port.directWakes[2].status == kUfsAsyncOk &&
            port.directWakes[2].ocs == 0 && !port.directWakes[2].live);
    assert (engine.devTicks == 40 && engine.completions == 1 && engine.irq2cbCount == 0);
  }

  // Case 2: Mixed direct-wait and callback slots on timeout quarantine -> both fail with live=true.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();

    CompletionRecord cbRec { 1 };
    assert (engine.submitDirect (0, 0, 200));
    assert (engine.submit (1, 1, 800, recordCb, &cbRec));
    assert (engine.checkTimeouts (250) == 2);
    assert (engine.isPoisoned () && mmio.ie == 0 && mmio.clearCalls == 0);
    assert (port.directWakes[0].woken && port.directWakes[0].status == kUfsAsyncTimeout && port.directWakes[0].live);
    assert (cbRec.called && cbRec.status == kUfsAsyncFatal && cbRec.live);
  }

  // Case 3: Mixed direct-wait and callback slots on fatal IRQ -> direct woken inline, callback via drain.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();

    CompletionRecord cbRec { 3 };
    assert (engine.submitDirect (2, 2, 1000));
    assert (engine.submit (3, 3, 1000, recordCb, &cbRec));
    mmio.is |= 0x10000U;
    assert (engine.handleInterrupt () == 2);
    assert (engine.isPoisoned () && mmio.ie == 0);
    assert (port.directWakes[2].woken && port.directWakes[2].status == kUfsAsyncFatal && port.directWakes[2].live);
    assert (!cbRec.called && port.deliveryScheduled == 1);
    assert (engine.drainCompletions () == 1);
    assert (cbRec.called && cbRec.status == kUfsAsyncFatal && cbRec.live);
  }
}

static void testOcsInvalidReread ()
{
  FakeMmio mmio;
  FakePort port { mmio };
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
  engine.reset (32);
  queue.enableInterrupts ();

  // Slot 4: first OCS read sees stale 0x0F, re-read after barrier sees 0x00 -> must succeed.
  // Slot 5: both reads see 0x0F -> genuine I/O error.
  CompletionRecord r4 { 4 }, r5 { 5 };
  port.ocs[4] = kUfsOcsInvalid;
  port.ocsSecond[4] = 0;
  port.useOcsSecond[4] = true;
  port.ocs[5] = kUfsOcsInvalid;
  port.ocsSecond[5] = kUfsOcsInvalid;
  port.useOcsSecond[5] = true;

  assert (engine.submit (4, 4, 1000, recordCb, &r4));
  assert (engine.submit (5, 5, 1000, recordCb, &r5));
  mmio.db.fetch_and (~((1U << 4) | (1U << 5)));
  mmio.is |= kUfsIrqUtrcs;
  assert (engine.handleInterrupt () == 2);
  assert (engine.drainCompletions () == 2);
  assert (port.ocsReads[4] == 2 && port.ocsReads[5] == 2);
  assert (r4.called && r4.status == kUfsAsyncOk && r4.ocs == 0 && !r4.live);
  assert (r5.called && r5.status == kUfsAsyncIoError && r5.ocs == kUfsOcsInvalid && !r5.live);
  assert (!engine.isPoisoned ());
}

static void testTimeoutQuarantineAndNoTagReuse ()
{
  // Case 1: Early watchdog firing after the earliest slot already completed must NOT poison
  // and must re-arm the timeout to the next active slot's deadline.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();

    CompletionRecord r0 { 0 }, r1 { 1 };
    assert (engine.submit (0, 0, 100, recordCb, &r0));
    assert (engine.submit (1, 1, 500, recordCb, &r1));
    assert (port.armedDeadline == 100);

    // Slot 0 finishes before its deadline; watchdog still fires at t=100.
    port.ocs[0] = 0;
    mmio.db.fetch_and (~(1U << 0));
    mmio.is |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (engine.drainCompletions () == 1);
    assert (r0.called && r0.status == kUfsAsyncOk && !r0.live);

    assert (engine.checkTimeouts (100) == 0);
    assert (!engine.isPoisoned ());
    assert (mmio.ie == kUfsIrqEnableMask);
    assert (port.armedDeadline == 500);
    assert (!r1.called);

    // Slot 1 completes normally.
    port.ocs[1] = 0;
    mmio.db.fetch_and (~(1U << 1));
    mmio.is |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 1);
    assert (engine.drainCompletions () == 1);
    assert (r1.called && r1.status == kUfsAsyncOk && !r1.live);
  }

  // Case 2: Real timeout on tag 0 while tags 1 and 2 are still in flight with later deadlines.
  // Without device-side ABORT TASK, UTRLCLR must NOT be used to reopen tag 0: the transport
  // is poisoned, tag 0 cannot be reused, and tags 1 and 2 fail immediately with live=true
  // instead of waiting another 30 s each.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();

    CompletionRecord r0 { 0 }, r1 { 1 }, r2 { 2 };
    assert (engine.submit (0, 0, 100, recordCb, &r0));
    assert (engine.submit (1, 1, 500, recordCb, &r1));
    assert (engine.submit (2, 2, 900, recordCb, &r2));
    assert (port.armedDeadline == 100);

    // At t=150, tag 0 expires; tags 1 and 2 have not reached their deadlines yet.
    assert (engine.checkTimeouts (150) == 3);
    assert (mmio.clearCalls == 0);
    assert (engine.isPoisoned ());
    assert (mmio.ie == 0);
    assert (engine.outstandingMask () == 0);
    assert (port.armedDeadline == 0);
    assert (engine.timeouts == 1);

    // Expired slot fails with kUfsAsyncTimeout + live=true; other in-flight slots fail immediately
    // with kUfsAsyncFatal + live=true (do not wait for t=500 / t=900).
    assert (r0.called && r0.status == kUfsAsyncTimeout && r0.ocs == kUfsOcsInvalid && r0.live);
    assert (r1.called && r1.status == kUfsAsyncFatal && r1.ocs == kUfsOcsInvalid && r1.live);
    assert (r2.called && r2.status == kUfsAsyncFatal && r2.ocs == kUfsOcsInvalid && r2.live);

    // Tag 0 reuse and any new submission must be refused once poisoned.
    CompletionRecord reuse0 { 10 }, fresh3 { 11 };
    assert (!engine.submit (0, 0, 1000, recordCb, &reuse0));
    assert (!engine.submit (3, 3, 1000, recordCb, &fresh3));
    assert (!reuse0.called && !fresh3.called);

    // A late stale completion from the still-live device task on tag 0 must be ignored.
    mmio.db.fetch_and (~(1U << 0));
    mmio.is |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 0);
    assert (engine.drainCompletions () == 0);
  }
}

static void testFatalInterrupt ()
{
  FakeMmio mmio;
  FakePort port { mmio };
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
  engine.reset (32);
  queue.enableInterrupts ();

  CompletionRecord recs[4];
  for (unsigned i = 0; i < 4; ++i) {
    recs[i].id = i;
    assert (engine.submit (i, i, 1000, recordCb, &recs[i]));
  }
  mmio.is |= 0x10000U; // CONTROLLER_FATAL_ERROR
  assert (engine.handleInterrupt () == 4);
  assert (mmio.ie == 0);
  assert ((mmio.is & 0x10000U) != 0); // fatal evidence preserved
  assert (engine.isPoisoned ());
  assert (engine.drainCompletions () == 4);
  for (unsigned i = 0; i < 4; ++i) {
    assert (recs[i].called && recs[i].status == kUfsAsyncFatal && recs[i].live);
  }
  CompletionRecord reuse { 99 };
  assert (!engine.submit (0, 0, 2000, recordCb, &reuse));
}

struct FakeQosPort {
  uint64_t nowUs = 1000;
  bool active = true;
  bool locked = false;
  int nextHandle = 1;
  int activeHandle = -1;
  uint32_t lastLimit = 0;
  unsigned holdCalls = 0;
  unsigned releaseCalls = 0;
  unsigned lockCalls = 0;
  unsigned armCalls = 0;
  unsigned cancelCalls = 0;
  uint64_t lastDelayUs = 0;

  uint64_t now () const { return nowUs; }
  uint64_t ticks (uint32_t us) const { return us; }
  int hold (uint32_t limitUs)
  {
    assert (locked && activeHandle < 0);
    lastLimit = limitUs;
    ++holdCalls;
    activeHandle = nextHandle++;
    return activeHandle;
  }
  void release (int handle)
  {
    assert (locked && handle == activeHandle);
    ++releaseCalls;
    activeHandle = -1;
  }
  bool wanted () const { return active; }
  void arm (uint64_t delayTicks)
  {
    assert (!locked);
    ++armCalls;
    lastDelayUs = delayTicks;
  }
  void cancel ()
  {
    assert (!locked);
    ++cancelCalls;
  }
  void lock () { assert (!locked); locked = true; ++lockCalls; }
  void unlock () { assert (locked); locked = false; }
};

static void testDisarmSubmitRace ()
{
  FakeMmio mmio;
  FakePort port { mmio };
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
  engine.reset (32);
  queue.enableInterrupts ();

  CompletionRecord r0 { 0 }, r1 { 1 }, r2 { 2 };
  assert (engine.submit (0, 0, 1000, recordCb, &r0));
  mmio.db.store (0);
  mmio.is |= kUfsIrqUtrcs;
  assert (engine.handleInterrupt () == 1);
  assert (engine.drainCompletions () == 1);
  assert (port.armedDeadline.load () == 1000);

  std::thread t2;
  const unsigned callsBefore = port.armCalls.load (std::memory_order_acquire);
  port.onBeforeCancel = [&] () {
    t2 = std::thread ([&] () {
      assert (engine.submit (1, 1, 500, recordCb, &r1));
    });
    while ((mmio.db.load (std::memory_order_acquire) & (1U << 1)) == 0) {
      std::this_thread::yield ();
    }
    for (int i = 0; i < 200; ++i) {
      if (port.armCalls.load (std::memory_order_acquire) > callsBefore) break;
      std::this_thread::sleep_for (std::chrono::microseconds (100));
    }
  };

  engine.disarmTimeout ();
  t2.join ();

  // A subsequent later command must not leave the queue un-armed if slot 1's timer was lost.
  assert (engine.submit (2, 2, 600, recordCb, &r2));
  assert (port.armedDeadline.load () != 0 && port.armedDeadline.load () <= 500);
  assert (engine.checkTimeouts (500) == 2);
  assert (r1.called && r1.status == kUfsAsyncTimeout && r1.live);
  assert (r2.called && r2.status == kUfsAsyncFatal && r2.live);
}

static void testMixedDeadlineNoLaterOverwrite ()
{
  FakeMmio mmio;
  FakePort port { mmio };
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
  engine.reset (32);
  queue.enableInterrupts ();

  CompletionRecord r0 { 0 };
  std::thread t2;
  port.onAfterUnlockIrq = [&] () {
    t2 = std::thread ([&] () {
      assert (engine.submitDirect (1, 1, 200));
    });
    t2.join ();
  };

  assert (engine.submit (0, 0, 30000, recordCb, &r0));
  assert (port.armedDeadline.load () == 200);
  assert (engine.checkTimeouts (200) == 2);
  assert (port.directWakes[1].woken && port.directWakes[1].status == kUfsAsyncTimeout && port.directWakes[1].live);
  assert (r0.called && r0.status == kUfsAsyncFatal && r0.live);
}

static void testTimeoutStressConcurrency ()
{
  for (unsigned round = 0; round < 200; ++round) {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();

    CompletionRecord r0 { 0 }, r1 { 1 }, r2 { 2 };
    std::thread tDisarm ([&] () { engine.disarmTimeout (); });
    std::thread tSlow ([&] () { (void) engine.submit (0, 0, 30000, recordCb, &r0); });
    std::thread tFast ([&] () { (void) engine.submit (1, 1, 200, recordCb, &r1); });
    std::thread tMid ([&] () { (void) engine.submit (2, 2, 1500, recordCb, &r2); });
    tDisarm.join ();
    tSlow.join ();
    tFast.join ();
    tMid.join ();

    assert (engine.outstandingMask () == 0x7U);
    assert (port.armedDeadline.load () == 200);
    assert (engine.checkTimeouts (200) == 3);
    assert (r1.called && r1.status == kUfsAsyncTimeout);
    assert (r0.called && r2.called);
  }
}

static void testCpuQosLifecycle ()
{
  FakeQosPort port;
  UfsCpuQos q;

  // First command acquires latency hold; second concurrent command takes lockless fast path.
  ufsCpuQosBegin (port, q);
  assert (port.holdCalls == 1 && port.lastLimit == kUfsCpuQosLimitUs && port.activeHandle >= 0);
  const unsigned locksAfterFirst = port.lockCalls;
  ufsCpuQosBegin (port, q);
  assert (port.holdCalls == 1 && port.lockCalls == locksAfterFirst);

  // First command completes while second is still in flight -> no linger timer armed yet.
  port.nowUs += 50;
  ufsCpuQosEnd (port, q);
  assert (port.armCalls == 0 && port.activeHandle >= 0);

  // Last command completes -> arms one-shot 10 ms linger timer.
  port.nowUs += 50;
  ufsCpuQosEnd (port, q);
  assert (port.armCalls == 1 && port.lastDelayUs == kUfsCpuQosLingerUs && port.activeHandle >= 0);

  // New command runs within linger window -> fast path, no re-hold; early timer firing re-arms remaining window.
  port.nowUs += 4000;
  ufsCpuQosBegin (port, q);
  port.nowUs += 100;
  ufsCpuQosEnd (port, q);
  assert (port.holdCalls == 1 && port.armCalls == 1);
  port.nowUs += 2000; // only 2 ms idle since lastIdle, need 8 ms more
  ufsCpuQosTimer (port, q);
  assert (port.releaseCalls == 0 && port.activeHandle >= 0);
  assert (port.armCalls == 2 && port.lastDelayUs == kUfsCpuQosLingerUs - 2000);

  // Timer fires after full linger idle -> releases hold and accounts heldTicks.
  port.nowUs += kUfsCpuQosLingerUs;
  ufsCpuQosTimer (port, q);
  assert (port.releaseCalls == 1 && port.activeHandle < 0 && q.heldTicks > 0);

  // Re-acquires on next burst, then quiesce immediately releases and suppresses holds during sleep.
  port.nowUs += 50000;
  ufsCpuQosBegin (port, q);
  assert (port.holdCalls == 2 && port.activeHandle >= 0);
  ufsCpuQosEnd (port, q);
  ufsCpuQosQuiesce (port, q);
  assert (port.releaseCalls == 2 && port.activeHandle < 0 && port.cancelCalls == 1);

  ufsCpuQosBegin (port, q);
  assert (port.holdCalls == 2 && port.activeHandle < 0); // suppressed while quiesced
  ufsCpuQosEnd (port, q);

  // Resume re-enables holds.
  ufsCpuQosResume (port, q);
  ufsCpuQosBegin (port, q);
  assert (port.holdCalls == 3 && port.activeHandle >= 0);
  ufsCpuQosEnd (port, q);
  ufsCpuQosQuiesce (port, q);
  assert (port.activeHandle < 0);
}

void testSubmitBatchAtomicAndSingleDoorbell ()
{
  FakeMmio mmio;
  FakePort port (mmio);
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
  engine.reset (31);
  mmio.ie.store (kUfsIrqEnableMask);

  // Rejects duplicate slot/entry, missing callback, zero deadline, and empty/oversized count with zero doorbell writes.
  {
    UfsAsyncBatchItem bad[2] = {
      { 0, 0, 500, true, nullptr, nullptr },
      { 0, 1, 500, true, nullptr, nullptr },
    };
    assert (!engine.submitBatch (bad, 2));
    bad[1] = { 1, 0, 500, true, nullptr, nullptr };
    assert (!engine.submitBatch (bad, 2));
    bad[1] = { 1, 1, 500, false, nullptr, nullptr };
    assert (!engine.submitBatch (bad, 2));
    bad[1] = { 1, 1, 0, true, nullptr, nullptr };
    assert (!engine.submitBatch (bad, 2));
    assert (!engine.submitBatch (nullptr, 1));
    assert (!engine.submitBatch (bad, 0));
    assert (!engine.submitBatch (bad, 32));
    assert (mmio.doorbellWrites.load () == 0 && engine.outstandingMask () == 0);
  }

  // Submits 4 direct-wait items with ONE doorbell MMIO write and ONE timeout arm (earliest deadline).
  {
    UfsAsyncBatchItem items[4] = {
      { 2, 2, 900, true, nullptr, nullptr },
      { 4, 4, 500, true, nullptr, nullptr },
      { 6, 6, 700, true, nullptr, nullptr },
      { 8, 8, 600, true, nullptr, nullptr },
    };
    assert (engine.submitBatch (items, 4));
    assert (mmio.doorbellWrites.load () == 1);
    const uint32_t mask = (1U << 2) | (1U << 4) | (1U << 6) | (1U << 8);
    assert (mmio.db.load () == mask);
    assert (engine.outstandingMask () == mask);
    assert (port.armCalls.load () == 1 && port.armedDeadline.load () == 500);

    // Partial conflict rejects entire batch atomically without ringing doorbell.
    UfsAsyncBatchItem conflict[2] = {
      { 10, 10, 400, true, nullptr, nullptr },
      { 4, 11, 400, true, nullptr, nullptr },
    };
    assert (!engine.submitBatch (conflict, 2));
    assert (mmio.doorbellWrites.load () == 1 && engine.outstandingMask () == mask);

    // Complete out of order (entries 8 & 2 first, then 6 & 4).
    mmio.db.fetch_and (~((1U << 8) | (1U << 2)));
    mmio.is.store (kUfsIrqUtrcs);
    assert (engine.handleInterrupt () == 2);
    assert (port.directWakes[8].woken && port.directWakes[8].status == kUfsAsyncOk);
    assert (port.directWakes[2].woken && port.directWakes[2].status == kUfsAsyncOk);
    assert (!port.directWakes[4].woken && !port.directWakes[6].woken);

    mmio.db.fetch_and (~((1U << 6) | (1U << 4)));
    mmio.is.store (kUfsIrqUtrcs);
    assert (engine.handleInterrupt () == 2);
    assert (port.directWakes[4].woken && port.directWakes[6].woken);
    assert (engine.outstandingMask () == 0);
  }

  // Callback batch (8 x 1 MiB) submits in 1 doorbell write and delivers all 8 callbacks.
  {
    struct CbState { std::atomic<unsigned> count {0}; std::atomic<unsigned> ok {0}; } st;
    auto cb = [] (void *ctx, int status, uint32_t, bool live) {
      auto *s = static_cast<CbState *> (ctx);
      s->count.fetch_add (1, std::memory_order_relaxed);
      if (status == kUfsAsyncOk && !live) s->ok.fetch_add (1, std::memory_order_relaxed);
    };
    const unsigned beforeWrites = mmio.doorbellWrites.load ();
    UfsAsyncBatchItem items[8];
    uint32_t mask = 0;
    for (unsigned i = 0; i < 8; ++i) {
      items[i] = { i, i, 1000 + i, false, cb, &st };
      mask |= (1U << i);
    }
    assert (engine.submitBatch (items, 8));
    assert (mmio.doorbellWrites.load () == beforeWrites + 1);
    assert (mmio.db.load () == mask);
    mmio.db.store (0);
    mmio.is.store (kUfsIrqUtrcs);
    assert (engine.handleInterrupt () == 8);
    assert (engine.drainCompletions () == 8);
    assert (st.count.load () == 8 && st.ok.load () == 8);
    assert (engine.outstandingMask () == 0);
  }

  // Recovery hold + finishRecovery replays a submitted batch cleanly.
  {
    engine.reset (31);
    for (auto &w : port.directWakes) w = {};
    engine.setRecoveryEnabled (true);
    assert (engine.startRecovery ());
    assert (engine.isRecovering ());
    UfsAsyncBatchItem items[3] = {
      { 0, 0, 800, true, nullptr, nullptr },
      { 1, 1, 800, true, nullptr, nullptr },
      { 2, 2, 800, true, nullptr, nullptr },
    };
    assert (engine.submitBatch (items, 3));
    assert (engine.outstandingMask () == 0);
    assert (engine.finishRecovery (true, true) == 3);
    const uint32_t mask = (1U << 0) | (1U << 1) | (1U << 2);
    assert (engine.outstandingMask () == mask && mmio.db.load () == mask);
    mmio.db.store (0);
    mmio.is.store (kUfsIrqUtrcs);
    assert (engine.handleInterrupt () == 3);
    assert (engine.outstandingMask () == 0);
  }
}

void testForcedStartRecoveryWithRecoveryDisabled ()
{
  FakeMmio mmio;
  FakePort port (mmio);
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
  engine.reset (31);
  mmio.ie.store (kUfsIrqEnableMask);
  engine.setRecoveryEnabled (false);

  // Default startRecovery(false) must still fail when recoveryEnabled == false.
  assert (!engine.startRecovery ());
  assert (!engine.startRecovery (false));
  assert (!engine.isRecovering () && !engine.isPoisoned () && !engine.isDown ());
  assert (mmio.ie.load () == kUfsIrqEnableMask);

  // Forced startRecovery(true) (used by hostColdRebuild() across s2idle CX collapse) must succeed
  // without poisoning, mask IE, hold any concurrent submit, and re-enable IE on finishRecovery(true).
  assert (engine.startRecovery (true));
  assert (engine.isRecovering ());
  assert (!engine.isPoisoned () && !engine.isDown ());
  assert (mmio.ie.load () == 0U);
  assert (engine.submitDirect (0, 0, 900));
  assert (engine.outstandingMask () == 0U);
  assert (mmio.db.load () == 0U);
  assert (engine.finishRecovery (true, true) == 1);
  assert (!engine.isRecovering () && !engine.isPoisoned () && !engine.isDown ());
  assert (mmio.ie.load () == kUfsIrqEnableMask);
  assert (engine.outstandingMask () == 1U && mmio.db.load () == 1U);
  mmio.db.store (0U);
  mmio.is.store (kUfsIrqUtrcs);
  assert (engine.handleInterrupt () == 1);
  assert (port.directWakes[0].woken && port.directWakes[0].status == kUfsAsyncOk);
  assert (engine.outstandingMask () == 0U);

  // Forced startRecovery(true) -> finishRecovery(false, true) marks transport down cleanly.
  assert (engine.startRecovery (true));
  assert (engine.finishRecovery (false, true) == 0);
  assert (!engine.isRecovering () && engine.isDown () && engine.isPoisoned ());

  // clearProbeQuarantine() clears poisoned/down after a failed resume IRQ probe while keeping counters.
  const uint64_t prevCompletions = engine.completions;
  const uint64_t prevFatal = engine.fatalCount;
  engine.clearProbeQuarantine ();
  assert (!engine.isPoisoned () && !engine.isDown () && !engine.isRecovering ());
  assert (mmio.ie.load () == 0U);
  assert (engine.completions == prevCompletions && engine.fatalCount == prevFatal);
  assert (engine.startRecovery (true));
  assert (engine.finishRecovery (true, true) == 0);
  assert (mmio.ie.load () == kUfsIrqEnableMask);
}

void testTimeoutSkippedSpuriousIrqAndMaskedFinishRecovery ()
{
  FakeMmio mmio;
  FakePort port (mmio);
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
  engine.reset (31);
  mmio.ie.store (kUfsIrqEnableMask);

  // 1. onTimeoutSkipped() clears a stale armedDeadline so a later command with deadline > T1
  //    still arms the timeout watchdog (preventing infinite hostAsyncWaitDirect() hangs).
  assert (engine.submitDirect (0, 0, 500));
  assert (port.armCalls.load () == 1 && port.armedDeadline.load () == 500);
  mmio.db.store (0U);
  mmio.is.store (kUfsIrqUtrcs);
  assert (engine.handleInterrupt () == 1);
  // Watchdog fires during clock-blocked window and skips checkTimeouts(); armedDeadline must clear.
  engine.onTimeoutSkipped ();
  port.directWakes[0] = {};
  port.clockTick = 600;
  assert (engine.submitDirect (0, 0, 900));
  assert (port.armCalls.load () == 2 && port.armedDeadline.load () == 900);
  mmio.db.store (0U);
  mmio.is.store (kUfsIrqUtrcs);
  assert (engine.handleInterrupt () == 1);

  // 2. Spurious IRQ with unexpected extra hardware IE bit (e.g. UCCS 0x400) strips ONLY the stray
  //    bit(s) outside activeIrqMaskLocked(), while an ISR racing hostPowerMaskIrqController() when
  //    IE is already 0 MUST keep IE == 0 (never re-arming a masked controller!).
  mmio.ie.store (0U);
  mmio.is.store (0U);
  assert (engine.handleInterrupt () == 0);
  assert (engine.spuriousIrqs == 1);
  assert (mmio.ie.load () == 0U);

  mmio.ie.store (kUfsIrqEnableMask | 0x400U);
  mmio.is.store (0x400U);
  assert (engine.handleInterrupt () == 0);
  assert (engine.spuriousIrqs == 2);
  assert (mmio.ie.load () == kUfsIrqEnableMask);

  // 3. finishRecovery(true, true, false) keeps IE masked (0) during suspend/resume cold rebuild.
  assert (engine.startRecovery (true));
  assert (mmio.ie.load () == 0U);
  assert (engine.finishRecovery (true, true, false) == 0);
  assert (!engine.isRecovering () && !engine.isPoisoned () && !engine.isDown ());
  assert (mmio.ie.load () == 0U);
}

// Timeout reap-before-recover (erhai 30c03c07) + compact IRQ/timeout stack check (b2f0c9d4).
static void testTimeoutReapBeforeRecover ()
{
  // 1) Single completed callback doorbell past deadline + delayed IRQ delivers exactly once.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();
    CompletionRecord rec { 0 };
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, recordCb, &rec));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);
    assert (engine.checkTimeouts (200) == 1);
    assert (port.recoveryScheduled == 0 && engine.timeouts == 0 && !engine.isRecovering () && !engine.isPoisoned ());
    assert (engine.drainCompletions () == 1 && rec.called && rec.status == kUfsAsyncOk && rec.ocs == 0);
    mmio.is |= kUfsIrqUtrcs;
    assert (engine.handleInterrupt () == 0);
    assert ((mmio.is & kUfsIrqUtrcs) == 0 && engine.drainCompletions () == 0);
  }
  // 2) Single completed direct-wait doorbell past deadline wakes inline with Ok and no timeout.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submitDirect (0, 0, 150));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);
    assert (engine.checkTimeouts (200) == 1);
    assert (engine.timeouts == 0 && !engine.isPoisoned ());
    assert (port.directWakes[0].woken && port.directWakes[0].status == kUfsAsyncOk && !port.directWakes[0].live);
  }
  // 3) Mixed completed + expired in recovery mode: completed slot reaped Ok, expired slot recovered.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    engine.setRecoveryEnabled (true);
    queue.enableInterrupts ();
    CompletionRecord doneRec { 0 }, expRec { 0 };
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, recordCb, &doneRec));
    assert (engine.submit (1, 1, 160, recordCb, &expRec));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);
    assert (engine.checkTimeouts (200) == 1);
    assert (port.recoveryScheduled == 1 && engine.timeouts == 1 && engine.isRecovering ());
    assert (engine.drainCompletions () == 1);
    assert (doneRec.called && doneRec.status == kUfsAsyncOk && !doneRec.live);
    assert (!expRec.called);
    assert (engine.finishRecovery (false, true) == 0);
    assert (expRec.called && expRec.status == kUfsAsyncTimeout);
  }
  // 4) Mixed completed + expired in quarantine-only mode: completed reaped Ok, expired quarantined live=true.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();
    CompletionRecord doneRec { 0 }, expRec { 0 };
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, recordCb, &doneRec));
    assert (engine.submit (1, 1, 160, recordCb, &expRec));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);
    assert (engine.checkTimeouts (200) == 2);
    assert (engine.isPoisoned () && engine.timeouts == 1);
    assert (expRec.called && expRec.status == kUfsAsyncTimeout && expRec.live);
    assert (engine.drainCompletions () == 1 && doneRec.called && doneRec.status == kUfsAsyncOk && !doneRec.live);
  }
  // 5) Completed expired slot alongside a later non-expired slot: no recovery, rearm to remaining deadline.
  {
    FakeMmio mmio;
    FakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakePort> engine (queue, port);
    engine.reset (32);
    queue.enableInterrupts ();
    CompletionRecord doneRec { 0 }, liveRec { 0 };
    port.ocs[0] = 0;
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, recordCb, &doneRec));
    assert (engine.submit (1, 1, 500, recordCb, &liveRec));
    mmio.db.fetch_and (~1U, std::memory_order_acq_rel);
    assert (engine.checkTimeouts (200) == 1);
    assert (engine.timeouts == 0 && !engine.isRecovering () && !engine.isPoisoned ());
    assert (port.armedDeadline == 500);
    assert (engine.drainCompletions () == 1 && doneRec.called && doneRec.status == kUfsAsyncOk);
    assert (!liveRec.called);
  }
  // 6) finishRecovery bitmask requeue across low/mid/high slots (0, 15, 31) calls prepareRequeue
  //    for every taken-back slot and tallies requeued == popcount(prep).
  {
    struct PrepFakePort : FakePort {
      using FakePort::FakePort;
      std::vector<unsigned> requeuePrepared;
      void prepareRequeue (unsigned slot) { requeuePrepared.push_back (slot); }
    };
    FakeMmio mmio;
    PrepFakePort port { mmio };
    UfsSdbQueue<FakeMmio> queue { mmio };
    UfsAsyncEngine<UfsSdbQueue<FakeMmio>, PrepFakePort> engine (queue, port);
    engine.reset (32);
    engine.setRecoveryEnabled (true);
    queue.enableInterrupts ();
    CompletionRecord recs[3] = { { 0 }, { 15 }, { 31 } };
    port.clockTick = 100;
    assert (engine.submit (0, 0, 150, recordCb, &recs[0]));
    assert (engine.submit (15, 15, 150, recordCb, &recs[1]));
    assert (engine.submit (31, 31, 150, recordCb, &recs[2]));
    assert (engine.checkTimeouts (200) == 0);
    assert (engine.isRecovering ());
    assert (engine.finishRecovery (true, true) == 3);
    assert (engine.requeued == 3 && engine.recovered == 1);
    assert (port.requeuePrepared.size () == 3);
    assert (port.requeuePrepared[0] == 0 && port.requeuePrepared[1] == 15 && port.requeuePrepared[2] == 31);
    assert ((mmio.db.load () & ((1u << 0) | (1u << 15) | (1u << 31))) == ((1u << 0) | (1u << 15) | (1u << 31)));
  }
}

} // namespace

int main ()
{
  testTransportLayoutPrdCapacity ();
  testRead10RangeBounds ();
  testSlotPoolAndPanicIsolation ();
  testOutOfOrderAsyncCompletion ();
  testDirectWaitWakeAndQuarantine ();
  testOcsInvalidReread ();
  testTimeoutQuarantineAndNoTagReuse ();
  testFatalInterrupt ();
  testDisarmSubmitRace ();
  testMixedDeadlineNoLaterOverwrite ();
  testTimeoutStressConcurrency ();
  testCpuQosLifecycle ();
  testSubmitBatchAtomicAndSingleDoorbell ();
  testForcedStartRecoveryWithRecoveryDisabled ();
  testTimeoutSkippedSpuriousIrqAndMaskedFinishRecovery ();
  testTimeoutReapBeforeRecover ();
  std::printf ("ufs-async-queue: all tests passed\n");
  return 0;
}
