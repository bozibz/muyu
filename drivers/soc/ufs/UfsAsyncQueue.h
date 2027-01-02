// SPDX-License-Identifier: BSD-2-Clause-Patent
// Interrupt-driven UFS async submission and completion queue.
// Separates slot allocation (UfsSlotPool) from the host submission/completion queue backend
// (UfsSdbQueue for legacy single-doorbell mode; MCQ replaces only the queue backend).
#pragma once
#include <stdint.h>

enum : uint32_t {
  kUfsIrqUtrcs = 0x1U,             // IS/IE bit 0: UTP Transfer Request Completion Status
  kUfsIrqHibern8 = 0x60U,          // UFSHCD_UIC_HIBERN8_MASK: UHXS (bit 5) | UHES (bit 6) (Linux include/ufs/ufshci.h)
  kUfsIrqFatal = 0x71880U,         // INT_FATAL_ERRORS (Linux include/ufs/ufshci.h)
  kUfsIrqNonFatalMask = 0x0000077fU,  // W1C non-fatal IS bits: UTRCS|UDEPRI|UE|UTMS|UPMS|UHXS|UHES|ULSS|UTMRCS|UCCS
  kUfsIrqRequiredBase = kUfsIrqUtrcs | 0x1880U,  // JESD223E SDB required bits: UTRCS | DFEE | HCFEE | SBFEE (bits 16..18 may be RO-0)
  kUfsIrqEnableMask = kUfsIrqUtrcs | kUfsIrqFatal,
  kUfsScsiTimeoutUs = 30000000U,   // 30 s, matching Linux SD_TIMEOUT
  kUfsOcsInvalid = 0x0FU,          // OCS_INVALID_COMMAND_STATUS (Linux include/ufs/ufshci.h)
  kUfsMaxSlots = 32U,
};
static_assert ((kUfsIrqNonFatalMask & kUfsIrqFatal) == 0U, "non-fatal IS clear mask must preserve fatal status bits");

static inline uint32_t ufsIrqRequiredMask (bool ah8Active)
{
  return kUfsIrqRequiredBase | (ah8Active ? kUfsIrqHibern8 : 0U);
}

static inline bool ufsIrqReadbackValid (uint32_t readback, bool ah8Active)
{
  const uint32_t required = ufsIrqRequiredMask (ah8Active);
  return readback != 0xffffffffU && (readback & required) == required;
}

// Linux drivers/ufs/core/ufshcd.c (ufshcd_is_auto_hibern8_error): unexpected UHES/UHXS with AH8 active
// and no manual DME_HIBERNATE_ENTER/EXIT UIC command running indicates an Auto-Hibern8 error.
static inline bool ufsAsyncAutoHibern8Error (uint32_t is, bool autoHibern8, bool manualHibern8)
{
  return autoHibern8 && !manualHibern8 && (is & kUfsIrqHibern8) != 0;
}

// Linux sd.h SD_MAX_RETRIES: maximum requeue attempts per command across error-handler resets.
static constexpr unsigned kUfsRequeueMax = 5;

enum : int {
  kUfsAsyncOk = 0,
  kUfsAsyncIoError = -1,
  kUfsAsyncTimeout = -2,
  kUfsAsyncFatal = -3,
};

// Slot allocator independent of SDB vs MCQ transport.
// When count > 1, slot (count - 1) is reserved for the panic path and never handed out
// by the normal pool (31 concurrent data slots + 1 panic slot on a 32-slot controller).
struct UfsSlotPool {
  unsigned count = 1;
  unsigned panicSlot = 0;
  uint32_t poolMask = 1;
  uint32_t freeMask = 1;
  uint32_t busy = 0;
  uint32_t peak = 0;
  uint64_t waits = 0;

  void init (unsigned slotCount)
  {
    count = slotCount < 1 ? 1 : slotCount > kUfsMaxSlots ? kUfsMaxSlots : slotCount;
    panicSlot = count - 1;
    poolMask = count > 1 ? ((1U << (count - 1)) - 1U) : 1U;
    freeMask = poolMask;
    busy = 0;
    peak = 0;
    waits = 0;
  }

  unsigned poolCount () const { return count > 1 ? count - 1 : 1; }
  unsigned allocPanic () const { return panicSlot; }
  bool isIdle () const { return freeMask == poolMask && busy == 0; }
  unsigned freeCount () const { return static_cast<unsigned> (__builtin_popcount (freeMask)); }

  // Non-blocking allocation from the normal pool. Returns -1 when held or exhausted.
  int tryAlloc (bool held = false)
  {
    if (held || !freeMask) return -1;
    const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
    freeMask &= ~(1U << idx);
    if (++busy > peak) peak = busy;
    return static_cast<int> (idx);
  }

  // Atomic all-or-nothing batch allocation of `wanted` normal slots.
  bool tryAllocBatch (unsigned wanted, unsigned *outSlots, bool held = false)
  {
    if (held || !wanted || wanted > poolCount () || freeCount () < wanted) return false;
    for (unsigned i = 0; i < wanted; ++i) {
      const unsigned idx = static_cast<unsigned> (__builtin_ctz (freeMask));
      freeMask &= ~(1U << idx);
      outSlots[i] = idx;
    }
    busy += wanted;
    if (busy > peak) peak = busy;
    return true;
  }

  bool free (unsigned slot)
  {
    if (slot >= kUfsMaxSlots) return false;
    const uint32_t bit = 1U << slot;
    if (!(poolMask & bit) || (freeMask & bit)) return false;
    freeMask |= bit;
    if (busy) --busy;
    return true;
  }
};

// Legacy Single-DoorBell (SDB) queue backend for UFSHCI.
// Mmio supplies: uint32_t read32(unsigned offset) (ordered with a read barrier, matching Linux readl/__iormb),
// void write32(unsigned offset, uint32_t value).
template <class Mmio>
struct UfsSdbQueue {
  Mmio &mmio;

  void submit (uint32_t entry) { mmio.write32 (0x58, 1U << entry); }
  void submitMask (uint32_t mask) { if (mask) mmio.write32 (0x58, mask); }
  uint32_t readInterruptStatus () { return mmio.read32 (0x20); }
  uint32_t readInterruptEnable () { return mmio.read32 (0x24); }
  void ackTransferCompletion () { mmio.write32 (0x20, kUfsIrqUtrcs); }
  void enableInterrupts (uint32_t mask = kUfsIrqEnableMask) { mmio.write32 (0x24, mask); }
  void maskInterrupts () { mmio.write32 (0x24, 0); }
  uint32_t completedMask (uint32_t outstanding) { return outstanding & ~mmio.read32 (0x58); }
};

using UfsAsyncCallback = void (*) (void *ctx, int status, uint32_t ocs, bool live);

struct UfsAsyncBatchItem {
  unsigned slot = 0;
  uint32_t entry = 0;
  uint64_t deadline = 0;
  bool directWait = false;
  UfsAsyncCallback callback = nullptr;
  void *ctx = nullptr;
};

struct UfsAsyncCompletion {
  unsigned slot = 0;
  uint32_t ocs = 15;
  int status = kUfsAsyncIoError;
  bool live = false;
  uint64_t reapTick = 0;
  UfsAsyncCallback callback = nullptr;
  void *ctx = nullptr;
};

// Manages up to kUfsMaxSlots in-flight asynchronous UFS commands.
// Supports two completion modes without altering transport or quarantine semantics:
//   - Callback mode (submit): reaped in primary IRQ, invoked in deferred delivery thread(s).
//   - Direct-wait mode (submitDirect): reaped in primary IRQ and wakes the waiting thread
//     directly via port.wakeDirect() with zero thread_call hop.
// Timeout watchdog is lazy one-shot: armed when needed (outside lockIrq) and never cancelled
// on the hot completion path; when it fires with no active slots it simply disarms.
//
// Port:
//   void lockIrq();
//   void unlockIrq();
//   uint64_t now();
//   uint32_t readOcs(unsigned slot);
//   void wakeDirect(unsigned slot, int status, uint32_t ocs, bool live);
//   void scheduleDelivery(unsigned count);
//   void armTimeout(uint64_t deadline);
//   void cancelTimeout();
//   void lockTimeout();
//   void unlockTimeout();
template <class Queue, class Port>
class UfsAsyncEngine {
  struct SlotState {
    bool active = false;
    bool directWait = false;
    bool held = false;         // held across an active recovery (not yet rung, or taken back by reset)
    bool takenBack = false;    // was rung before reset took it back; requires prepareRequeue()
    unsigned requeues = 0;
    int cause = kUfsAsyncFatal;
    uint32_t entry = 0;
    uint32_t bit = 0;
    uint64_t submitTick = 0;
    uint64_t deadline = 0;
    uint64_t timeoutTicks = 0;
    UfsAsyncCallback callback = nullptr;
    void *ctx = nullptr;
  };

  struct DirectWakeItem {
    unsigned slot = 0;
    int status = kUfsAsyncIoError;
    uint32_t ocs = kUfsOcsInvalid;
    bool live = false;
  };

  // Compact direct-wake delivery list safe for IRQ/timeout stacks.
  struct Deliveries {
    DirectWakeItem wakes[kUfsMaxSlots];
    unsigned wakeCount = 0;
  };
  // Quarantine/recovery failure callback buffer kept off IRQ/timeout stacks.
  struct FailedCalls {
    UfsAsyncCompletion items[kUfsMaxSlots];
    unsigned count = 0;
  };
  static_assert (sizeof (Deliveries) < 1024, "Deliveries must stay compact on the IRQ/timeout stack");

  static constexpr unsigned kReadyCap = 64;

  // Freestanding C++14/17/20 optional hook dispatch so legacy fake ports without recovery hooks still compile.
  template <class P> static auto callScheduleRecoveryImpl (P &p, int) -> decltype (p.scheduleRecovery (), void ())
  {
    p.scheduleRecovery ();
  }
  template <class P> static void callScheduleRecoveryImpl (P &, long) {}
  template <class P> static auto callPrepareRequeueImpl (P &p, unsigned slot, int) -> decltype (p.prepareRequeue (slot), void ())
  {
    p.prepareRequeue (slot);
  }
  template <class P> static void callPrepareRequeueImpl (P &, unsigned, long) {}
  template <class Q> static auto callSubmitMaskImpl (Q &q, uint32_t mask, int) -> decltype (q.submitMask (mask), void ())
  {
    q.submitMask (mask);
  }
  template <class Q> static void callSubmitMaskImpl (Q &q, uint32_t mask, long)
  {
    while (mask) {
      const unsigned entry = static_cast<unsigned> (__builtin_ctz (mask));
      mask &= mask - 1U;
      q.submit (entry);
    }
  }
  template <class Q> static auto callReadInterruptEnableImpl (Q &q, int) -> decltype (q.readInterruptEnable ())
  {
    return q.readInterruptEnable ();
  }
  template <class Q> static uint32_t callReadInterruptEnableImpl (Q &, long)
  {
    return 0U;
  }

  Queue &queue;
  Port &port;
  unsigned maxSlots = kUfsMaxSlots;
  uint32_t outstanding = 0;
  uint64_t armedDeadline = 0;
  bool poisoned = false;       // quarantine-only mode (recoveryEnabled == false)
  bool recoveryEnabled = false;
  bool down = false;           // recovery failed: transport is permanently down
  bool recovering = false;     // recovery active: IRQ masked, commands held until finishRecovery()
  bool autoHibern8 = false;    // AHIT != 0 with monitoring enabled: watch unexpected IS.UHES / IS.UHXS
  bool manualHibern8 = false;  // manual DME_HIBERNATE_ENTER/EXIT UIC command in progress
  int8_t entryToSlot[32];
  SlotState slots[kUfsMaxSlots];
  UfsAsyncCompletion ready[kReadyCap];
  unsigned readyHead = 0, readyTail = 0;
  // Owned exclusively by the single checkTimeouts() quarantine transition (poisoned false->true).
  FailedCalls timeoutFailedCbs;
  DirectWakeItem timeoutFailedDirect[kUfsMaxSlots];

  unsigned reapLocked (uint32_t done, uint64_t reapTick, DirectWakeItem *wakes, unsigned *wakeCount, unsigned *cbCount)
  {
    unsigned reaped = 0;
    __atomic_store_n (&outstanding, outstanding & ~done, __ATOMIC_RELEASE);
    while (done) {
      const unsigned entry = static_cast<unsigned> (__builtin_ctz (done));
      done &= done - 1U;
      const int s = entryToSlot[entry];
      if (s < 0 || !slots[s].active) continue;
      SlotState st = slots[s];
      slots[s].active = false;
      entryToSlot[entry] = -1;
      uint32_t ocs = port.readOcs (static_cast<unsigned> (s));
      if (ocs == kUfsOcsInvalid) {
        // Re-read after barrier before declaring an I/O error on a write-combined UTRD page.
        ocs = port.readOcs (static_cast<unsigned> (s));
      }
      const int status = ocs == 0 ? kUfsAsyncOk : kUfsAsyncIoError;
      if (reapTick > st.submitTick) {
        __atomic_fetch_add (&devTicks, reapTick - st.submitTick, __ATOMIC_RELAXED);
      }
      if (st.directWait) {
        wakes[(*wakeCount)++] = { static_cast<unsigned> (s), status, ocs, false };
      } else {
        pushReadyLocked ({ static_cast<unsigned> (s), ocs, status, false, reapTick, st.callback, st.ctx });
        ++(*cbCount);
      }
      __atomic_fetch_add (&completions, 1ULL, __ATOMIC_RELAXED);
      ++reaped;
    }
    return reaped;
  }

  uint32_t activeIrqMaskLocked () const
  {
    return kUfsIrqEnableMask | ((autoHibern8 && !manualHibern8) ? kUfsIrqHibern8 : 0U);
  }

  void pushReadyLocked (const UfsAsyncCompletion &item)
  {
    const unsigned next = (readyTail + 1U) % kReadyCap;
    // Admission below reserves a completion per outstanding transfer.
    if (next == readyHead) __builtin_trap (); // violated queue invariant
    ready[readyTail] = item;
    readyTail = next;
  }

  uint64_t nextEarliestLocked () const
  {
    uint64_t earliest = 0;
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (!slots[s].active || slots[s].held) continue;
      if (!earliest || slots[s].deadline < earliest) earliest = slots[s].deadline;
    }
    return earliest;
  }

  void rearmTimeout ()
  {
    port.lockTimeout ();
    uint64_t armTarget = 0;
    port.lockIrq ();
    if (!poisoned && !down && !recovering) {
      const uint64_t earliest = nextEarliestLocked ();
      if (earliest && (!armedDeadline || earliest < armedDeadline)) {
        armedDeadline = earliest;
        armTarget = earliest;
      }
    }
    port.unlockIrq ();
    if (armTarget) port.armTimeout (armTarget);
    port.unlockTimeout ();
  }

  bool submitInternal (unsigned slot, uint32_t entry, uint64_t deadline, bool directWait,
                       UfsAsyncCallback cb, void *ctx)
  {
    if (slot >= maxSlots || entry >= 32 || !deadline || (!directWait && !cb)) return false;
    const uint64_t nowTick = port.now ();
    const uint64_t timeoutTicks = deadline > nowTick ? deadline - nowTick : 1ULL;
    port.lockIrq ();
    const unsigned queued = (readyTail + kReadyCap - readyHead) % kReadyCap;
    if (queued + unsigned (__builtin_popcount (outstanding)) >= kReadyCap - 1U ||
        poisoned || down || slots[slot].active || (outstanding & (1U << entry))) {
      port.unlockIrq ();
      return false;
    }
    const uint32_t bit = 1U << entry;
    const bool hold = recovering;
    slots[slot] = { true, directWait, hold, false, 0, kUfsAsyncFatal, entry, bit, nowTick, deadline, timeoutTicks, cb, ctx };
    if (hold) {
      port.unlockIrq ();
      return true;
    }
    entryToSlot[entry] = static_cast<int8_t> (slot);
    __atomic_store_n (&outstanding, outstanding | bit, __ATOMIC_RELEASE);
    queue.submit (entry);
    const bool needArm = !armedDeadline || deadline < armedDeadline;
    port.unlockIrq ();
    if (needArm) rearmTimeout ();
    return true;
  }

  void beginRecoveryLocked (int cause, uint64_t reapTick, DirectWakeItem *wakes, unsigned *wakeCount, unsigned *cbCount,
                            bool force = false)
  {
    queue.maskInterrupts ();
    if (cause == kUfsAsyncTimeout) ++timeouts;
    else ++fatalCount;
    if (!recoveryEnabled && !force) {
      // Default quarantine-only mode: permanently poison and fail all in-flight with live=true.
      __atomic_store_n (&poisoned, true, __ATOMIC_RELEASE);
      uint32_t failMask = outstanding;
      __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
      while (failMask) {
        const unsigned entry = static_cast<unsigned> (__builtin_ctz (failMask));
        failMask &= failMask - 1U;
        const int s = entryToSlot[entry];
        if (s < 0 || !slots[s].active) continue;
        SlotState st = slots[s];
        slots[s].active = false;
        entryToSlot[entry] = -1;
        if (st.directWait) {
          wakes[(*wakeCount)++] = { static_cast<unsigned> (s), cause, kUfsOcsInvalid, true };
        } else {
          pushReadyLocked ({ static_cast<unsigned> (s), kUfsOcsInvalid, cause, true, reapTick, st.callback, st.ctx });
          ++(*cbCount);
        }
      }
      return;
    }
    __atomic_store_n (&recovering, true, __ATOMIC_RELEASE);
    uint32_t holdMask = outstanding;
    __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
    while (holdMask) {
      const unsigned entry = static_cast<unsigned> (__builtin_ctz (holdMask));
      holdMask &= holdMask - 1U;
      const int s = entryToSlot[entry];
      if (s < 0 || !slots[s].active) continue;
      entryToSlot[entry] = -1;
      slots[s].held = true;
      slots[s].takenBack = true;
      slots[s].cause = cause;
    }
  }

public:
  uint64_t irqCount = 0;
  uint64_t spuriousIrqs = 0;
  uint64_t completions = 0;
  uint64_t timeouts = 0;
  uint64_t fatalCount = 0;
  uint64_t recovered = 0;
  uint64_t requeued = 0;
  uint64_t devTicks = 0;
  uint64_t irq2cbTicks = 0;
  uint64_t irq2cbCount = 0;

  UfsAsyncEngine (Queue &q, Port &p) : queue (q), port (p) { reset (kUfsMaxSlots); }

  void reset (unsigned slotCount)
  {
    maxSlots = slotCount < 1 ? 1 : slotCount > kUfsMaxSlots ? kUfsMaxSlots : slotCount;
    __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
    armedDeadline = 0;
    __atomic_store_n (&poisoned, false, __ATOMIC_RELEASE);
    __atomic_store_n (&down, false, __ATOMIC_RELEASE);
    __atomic_store_n (&recovering, false, __ATOMIC_RELEASE);
    __atomic_store_n (&autoHibern8, false, __ATOMIC_RELEASE);
    __atomic_store_n (&manualHibern8, false, __ATOMIC_RELEASE);
    readyHead = 0;
    readyTail = 0;
    timeoutFailedCbs.count = 0;
    for (unsigned i = 0; i < 32; ++i) entryToSlot[i] = -1;
    for (unsigned s = 0; s < kUfsMaxSlots; ++s) slots[s] = {};
    irqCount = spuriousIrqs = completions = timeouts = fatalCount = recovered = requeued = 0;
    devTicks = irq2cbTicks = irq2cbCount = 0;
  }

  void setRecoveryEnabled (bool on) { __atomic_store_n (&recoveryEnabled, on, __ATOMIC_RELEASE); }
  bool isRecoveryEnabled () const { return __atomic_load_n (&recoveryEnabled, __ATOMIC_ACQUIRE); }
  bool isDown () const { return __atomic_load_n (&down, __ATOMIC_ACQUIRE); }
  bool isRecovering () const { return __atomic_load_n (&recovering, __ATOMIC_ACQUIRE); }
  bool isPoisoned () const
  {
    return __atomic_load_n (&poisoned, __ATOMIC_ACQUIRE) || __atomic_load_n (&down, __ATOMIC_ACQUIRE);
  }
  bool isAutoHibern8 () const { return __atomic_load_n (&autoHibern8, __ATOMIC_ACQUIRE); }
  bool isManualHibern8 () const { return __atomic_load_n (&manualHibern8, __ATOMIC_ACQUIRE); }
  uint32_t outstandingMask () const { return __atomic_load_n (&outstanding, __ATOMIC_ACQUIRE); }

  void setAutoHibern8 (bool on, bool updateIe = true)
  {
    port.lockIrq ();
    __atomic_store_n (&autoHibern8, on, __ATOMIC_RELEASE);
    if (updateIe && !poisoned && !down && !recovering) queue.enableInterrupts (activeIrqMaskLocked ());
    port.unlockIrq ();
  }

  void setAutoHibern8Unlocked (bool on)
  {
    __atomic_store_n (&autoHibern8, on, __ATOMIC_RELEASE);
  }

  void setManualHibern8 (bool on, bool updateIe = true)
  {
    port.lockIrq ();
    __atomic_store_n (&manualHibern8, on, __ATOMIC_RELEASE);
    if (updateIe && !poisoned && !down && !recovering) queue.enableInterrupts (activeIrqMaskLocked ());
    port.unlockIrq ();
  }

  void setManualHibern8Unlocked (bool on)
  {
    __atomic_store_n (&manualHibern8, on, __ATOMIC_RELEASE);
  }

  // Cancel any armed timeout (suspend / stop only; never needed on hot completion path).
  void disarmTimeout ()
  {
    port.lockTimeout ();
    port.cancelTimeout ();
    uint64_t rearmDeadline = 0;
    port.lockIrq ();
    if (poisoned || down || recovering) {
      armedDeadline = 0;
    } else {
      rearmDeadline = nextEarliestLocked ();
      armedDeadline = rearmDeadline;
    }
    port.unlockIrq ();
    if (rearmDeadline) port.armTimeout (rearmDeadline);
    port.unlockTimeout ();
  }

  // Called when the timeout watchdog callback had to skip MMIO/checking (e.g. clocks gated or
  // clock-block armed during suspend/resume): clear armedDeadline so subsequent submits never
  // see a stale past armedDeadline and skip arming the watchdog.
  void onTimeoutSkipped ()
  {
    port.lockTimeout ();
    port.lockIrq ();
    armedDeadline = 0;
    port.unlockIrq ();
    port.unlockTimeout ();
  }

  // Non-blocking callback submit: rings doorbell and delivers via deferred thread_call(s).
  bool submit (unsigned slot, uint32_t entry, uint64_t deadline, UfsAsyncCallback cb, void *ctx)
  {
    return submitInternal (slot, entry, deadline, false, cb, ctx);
  }

  // Non-blocking direct-wait submit: rings doorbell and wakes the waiter directly from IRQ.
  bool submitDirect (unsigned slot, uint32_t entry, uint64_t deadline)
  {
    return submitInternal (slot, entry, deadline, true, nullptr, nullptr);
  }

  // Atomic all-or-nothing batch submit: validates and registers every command under one
  // lockIrq critical section, rings all doorbells via a single submitMask() write, and
  // rearms the watchdog timer at most once.
  bool submitBatch (const UfsAsyncBatchItem *items, unsigned count)
  {
    if (!items || !count || count > maxSlots) return false;
    uint32_t seenSlots = 0;
    uint32_t seenEntries = 0;
    uint64_t minDeadline = 0;
    const uint64_t nowTick = port.now ();
    for (unsigned i = 0; i < count; ++i) {
      const UfsAsyncBatchItem &it = items[i];
      if (it.slot >= maxSlots || it.entry >= 32 || !it.deadline || (!it.directWait && !it.callback)) return false;
      const uint32_t sbit = 1U << it.slot;
      const uint32_t ebit = 1U << it.entry;
      if ((seenSlots & sbit) || (seenEntries & ebit)) return false;
      seenSlots |= sbit;
      seenEntries |= ebit;
      if (!minDeadline || it.deadline < minDeadline) minDeadline = it.deadline;
    }
    port.lockIrq ();
    const unsigned queued = (readyTail + kReadyCap - readyHead) % kReadyCap;
    if (queued + unsigned (__builtin_popcount (outstanding)) + count >= kReadyCap ||
        poisoned || down || (outstanding & seenEntries)) {
      port.unlockIrq ();
      return false;
    }
    for (unsigned i = 0; i < count; ++i) {
      if (slots[items[i].slot].active) {
        port.unlockIrq ();
        return false;
      }
    }
    const bool hold = recovering;
    for (unsigned i = 0; i < count; ++i) {
      const UfsAsyncBatchItem &it = items[i];
      const uint64_t timeoutTicks = it.deadline > nowTick ? it.deadline - nowTick : 1ULL;
      const uint32_t bit = 1U << it.entry;
      slots[it.slot] = { true, it.directWait, hold, false, 0, kUfsAsyncFatal, it.entry, bit, nowTick, it.deadline, timeoutTicks, it.callback, it.ctx };
      if (!hold) entryToSlot[it.entry] = static_cast<int8_t> (it.slot);
    }
    if (hold) {
      port.unlockIrq ();
      return true;
    }
    __atomic_store_n (&outstanding, outstanding | seenEntries, __ATOMIC_RELEASE);
    callSubmitMaskImpl (queue, seenEntries, 0);
    const bool needArm = !armedDeadline || minDeadline < armedDeadline;
    port.unlockIrq ();
    if (needArm) rearmTimeout ();
    return true;
  }

  // Primary interrupt handler (matching Linux ufshcd_intr / ufshcd_transfer_req_compl).
  // Reaps completed doorbell bits, wakes direct waiters inline, and schedules deferred
  // delivery for callback slots outside lockIrq.
  unsigned handleInterrupt ()
  {
    unsigned reaped = 0;
    unsigned cbCount = 0;
    bool startedRecovery = false;
    DirectWakeItem wakes[kUfsMaxSlots];
    unsigned wakeCount = 0;

    port.lockIrq ();
    const uint64_t reapTick = port.now ();
    ++irqCount;
    if (poisoned || down || recovering) {
      queue.maskInterrupts ();
      port.unlockIrq ();
      return 0;
    }
    for (unsigned loops = 0; loops < maxSlots; ++loops) {
      const uint32_t activeMask = activeIrqMaskLocked ();
      const uint32_t is = queue.readInterruptStatus () & activeMask;
      if (!is) {
        if (loops == 0) {
          // Strip unexpected stray IE bits outside activeMask on a spurious entry (zero cost on
          // real completions), without ever re-arming a controller already masked to IE == 0
          // (e.g. an ISR racing hostPowerMaskIrqController() during hostSuspend()).
          ++spuriousIrqs;
          const uint32_t curIe = callReadInterruptEnableImpl (queue, 0);
          if ((curIe & ~activeMask) != 0U) {
            queue.enableInterrupts (curIe & activeMask);
          }
        }
        break;
      }
      if ((is & kUfsIrqFatal) || ufsAsyncAutoHibern8Error (is, autoHibern8, manualHibern8)) {
        // Preserve fatal IS bits as diagnostic evidence; mask IE to deassert level line.
        const unsigned beforeWakes = wakeCount;
        beginRecoveryLocked (kUfsAsyncFatal, reapTick, wakes, &wakeCount, &cbCount);
        if (recoveryEnabled) startedRecovery = true;
        else reaped += (wakeCount - beforeWakes) + cbCount;
        break;
      }
      if (is & kUfsIrqUtrcs) {
        queue.ackTransferCompletion ();
        const uint32_t done = queue.completedMask (outstanding);
        reaped += reapLocked (done, reapTick, wakes, &wakeCount, &cbCount);
      }
    }
    port.unlockIrq ();

    for (unsigned i = 0; i < wakeCount; ++i) {
      port.wakeDirect (wakes[i].slot, wakes[i].status, wakes[i].ocs, wakes[i].live);
    }
    if (cbCount) port.scheduleDelivery (cbCount);
    if (startedRecovery) callScheduleRecoveryImpl (port, 0);
    return reaped;
  }

  // Deferred delivery context: invokes completion callbacks outside primary IRQ context.
  // Safe for multiple concurrent delivery threads to drain in parallel.
  unsigned drainCompletions ()
  {
    unsigned delivered = 0;
    for (;;) {
      port.lockIrq ();
      if (readyHead == readyTail) {
        port.unlockIrq ();
        break;
      }
      UfsAsyncCompletion item = ready[readyHead];
      readyHead = (readyHead + 1U) % kReadyCap;
      port.unlockIrq ();
      const uint64_t nowTick = port.now ();
      if (item.reapTick && nowTick > item.reapTick) {
        __atomic_fetch_add (&irq2cbTicks, nowTick - item.reapTick, __ATOMIC_RELAXED);
        __atomic_fetch_add (&irq2cbCount, 1ULL, __ATOMIC_RELAXED);
      }
      if (item.callback) item.callback (item.ctx, item.status, item.ocs, item.live);
      ++delivered;
    }
    return delivered;
  }

  // Timeout watchdog callback (lazy one-shot; never periodic polling).
  // Without UTMRL task-management abort (QUERY TASK / ABORT TASK) and full controller
  // reset+replay, UTRLCLR alone cannot stop a device-side task and reusing the tag would
  // race stale DATA IN/RESPONSE onto a new command. Quarantine the transport on any timeout
  // and fail all in-flight commands immediately with live=true so no tag or DMA buffer is reused.
  unsigned checkTimeouts (uint64_t now)
  {
    Deliveries d;
    unsigned cbCount = 0;
    unsigned failCbCount = 0;
    unsigned failDirectCount = 0;
    uint64_t rearmDeadline = 0;
    bool needCancel = false;

    port.lockTimeout ();
    port.lockIrq ();
    if (poisoned || down || recovering) {
      armedDeadline = 0;
      port.unlockIrq ();
      port.unlockTimeout ();
      return 0;
    }
    bool anyExpired = false;
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (slots[s].active && !slots[s].held && now >= slots[s].deadline) {
        anyExpired = true;
        break;
      }
    }
    if (anyExpired) {
      // Reap commands the controller already completed before declaring timeout/recovery.
      const uint32_t done = queue.completedMask (outstanding);
      if (done) reapLocked (done, now, d.wakes, &d.wakeCount, &cbCount);
      const uint64_t next = nextEarliestLocked ();
      anyExpired = next != 0 && now >= next;
    }
    if (!anyExpired) {
      armedDeadline = nextEarliestLocked ();
      rearmDeadline = armedDeadline;
      port.unlockIrq ();
      if (rearmDeadline) port.armTimeout (rearmDeadline);
      port.unlockTimeout ();
      for (unsigned i = 0; i < d.wakeCount; ++i) {
        port.wakeDirect (d.wakes[i].slot, d.wakes[i].status, d.wakes[i].ocs, d.wakes[i].live);
      }
      if (cbCount) port.scheduleDelivery (cbCount);
      return d.wakeCount + cbCount;
    }

    if (recoveryEnabled) {
      beginRecoveryLocked (kUfsAsyncTimeout, now, d.wakes, &d.wakeCount, &cbCount);
      if (armedDeadline) {
        armedDeadline = 0;
        needCancel = true;
      }
      port.unlockIrq ();
      if (needCancel) port.cancelTimeout ();
      port.unlockTimeout ();
      for (unsigned i = 0; i < d.wakeCount; ++i) {
        port.wakeDirect (d.wakes[i].slot, d.wakes[i].status, d.wakes[i].ocs, d.wakes[i].live);
      }
      if (cbCount) port.scheduleDelivery (cbCount);
      callScheduleRecoveryImpl (port, 0);
      return d.wakeCount + cbCount;
    }

    queue.maskInterrupts ();
    __atomic_store_n (&poisoned, true, __ATOMIC_RELEASE);
    ++timeouts;
    __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
    if (armedDeadline) {
      armedDeadline = 0;
      needCancel = true;
    }
    timeoutFailedCbs.count = 0;
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (!slots[s].active) continue;
      SlotState st = slots[s];
      slots[s].active = false;
      if (st.entry < 32) entryToSlot[st.entry] = -1;
      const int status = now >= st.deadline ? kUfsAsyncTimeout : kUfsAsyncFatal;
      if (st.directWait) {
        timeoutFailedDirect[failDirectCount++] = { s, status, kUfsOcsInvalid, true };
      } else {
        timeoutFailedCbs.items[failCbCount++] = { s, kUfsOcsInvalid, status, true, 0, st.callback, st.ctx };
      }
    }
    timeoutFailedCbs.count = failCbCount;
    port.unlockIrq ();

    if (needCancel) port.cancelTimeout ();
    port.unlockTimeout ();
    for (unsigned i = 0; i < d.wakeCount; ++i) {
      port.wakeDirect (d.wakes[i].slot, d.wakes[i].status, d.wakes[i].ocs, d.wakes[i].live);
    }
    if (cbCount) port.scheduleDelivery (cbCount);
    for (unsigned i = 0; i < failDirectCount; ++i) {
      port.wakeDirect (timeoutFailedDirect[i].slot, timeoutFailedDirect[i].status,
                       timeoutFailedDirect[i].ocs, timeoutFailedDirect[i].live);
    }
    for (unsigned i = 0; i < failCbCount; ++i) {
      if (timeoutFailedCbs.items[i].callback) {
        timeoutFailedCbs.items[i].callback (timeoutFailedCbs.items[i].ctx, timeoutFailedCbs.items[i].status,
                                            timeoutFailedCbs.items[i].ocs, timeoutFailedCbs.items[i].live);
      }
    }
    return d.wakeCount + cbCount + failDirectCount + failCbCount;
  }

  // Start recovery for a fault detected outside primary IRQ (effective when recoveryEnabled or force=true,
  // e.g. s2idle CX-collapse cold rebuild even when native-ufs-recover=0).
  bool startRecovery (bool force = false)
  {
    port.lockIrq ();
    if ((!recoveryEnabled && !force) || poisoned || down || recovering) {
      port.unlockIrq ();
      return false;
    }
    unsigned dummyCb = 0;
    unsigned dummyWake = 0;
    DirectWakeItem dummyWakes[1];
    beginRecoveryLocked (kUfsAsyncFatal, port.now (), dummyWakes, &dummyWake, &dummyCb, force);
    port.unlockIrq ();
    port.lockTimeout ();
    port.cancelTimeout ();
    port.unlockTimeout ();
    return true;
  }

  // Clear quarantine/down state after a bounded resume IRQ-verify probe while the queue is held
  // (no user I/O admitted), preserving lifetime counters and configuration.
  void clearProbeQuarantine ()
  {
    port.lockIrq ();
    queue.maskInterrupts ();
    __atomic_store_n (&outstanding, 0U, __ATOMIC_RELEASE);
    armedDeadline = 0;
    __atomic_store_n (&poisoned, false, __ATOMIC_RELEASE);
    __atomic_store_n (&down, false, __ATOMIC_RELEASE);
    __atomic_store_n (&recovering, false, __ATOMIC_RELEASE);
    readyHead = 0;
    readyTail = 0;
    timeoutFailedCbs.count = 0;
    for (unsigned i = 0; i < 32; ++i) entryToSlot[i] = -1;
    for (unsigned s = 0; s < kUfsMaxSlots; ++s) slots[s] = {};
    port.unlockIrq ();
    port.lockTimeout ();
    port.cancelTimeout ();
    port.unlockTimeout ();
  }

  // Finish an active recovery started by handleInterrupt()/checkTimeouts()/startRecovery().
  // ok=true: requeue held commands (calling prepareRequeue for taken-back slots, failing any past kUfsRequeueMax).
  // ok=false: permanently mark transport down and fail every held command (live=true if takenBack && !stopped).
  // enableIrq=false keeps IE masked (0) when called during suspend/resume while GIC SPI / clock block is active.
  // Not inlined: the error handler's own commands run below its caller, whose stack must not hold what it collects here.
  __attribute__((noinline)) unsigned finishRecovery (bool ok, bool stopped, bool enableIrq = true)
  {
    DirectWakeItem wakes[kUfsMaxSlots];
    UfsAsyncCompletion cbs[kUfsMaxSlots];
    unsigned wakeCount = 0;
    unsigned cbCount = 0;
    unsigned rung = 0;
    auto failSlot = [&] (unsigned s, int cause, bool live) {
      SlotState st = slots[s];
      slots[s].active = false;
      slots[s].held = false;
      slots[s].takenBack = false;
      if (st.directWait) wakes[wakeCount++] = { s, cause, kUfsOcsInvalid, live };
      else cbs[cbCount++] = { s, kUfsOcsInvalid, cause, live, 0, st.callback, st.ctx };
    };
    port.lockIrq ();
    if (!recovering) {
      port.unlockIrq ();
      return 0;
    }
    if (!ok) {
      for (unsigned s = 0; s < maxSlots; ++s)
        if (slots[s].active && slots[s].held) failSlot (s, slots[s].takenBack ? slots[s].cause : kUfsAsyncFatal, slots[s].takenBack && !stopped);
      __atomic_store_n (&down, true, __ATOMIC_RELEASE);
      __atomic_store_n (&recovering, false, __ATOMIC_RELEASE);
      port.unlockIrq ();
      for (unsigned i = 0; i < wakeCount; ++i) port.wakeDirect (wakes[i].slot, wakes[i].status, wakes[i].ocs, wakes[i].live);
      for (unsigned i = 0; i < cbCount; ++i) if (cbs[i].callback) cbs[i].callback (cbs[i].ctx, cbs[i].status, cbs[i].ocs, cbs[i].live);
      return 0;
    }
    uint32_t prep = 0;   // the taken-back slots to ring again
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (!slots[s].active || !slots[s].held || !slots[s].takenBack) continue;
      if (slots[s].requeues >= kUfsRequeueMax) { failSlot (s, slots[s].cause, false); continue; }
      ++slots[s].requeues;
      slots[s].takenBack = false;
      prep |= 1u << s;
    }
    port.unlockIrq ();
    for (unsigned s = 0; s < maxSlots; ++s)
      if ((prep >> s) & 1u) callPrepareRequeueImpl (port, s, 0);
    port.lockIrq ();
    const uint64_t nowTick = port.now ();
    for (unsigned s = 0; s < maxSlots; ++s) {
      if (!slots[s].active || !slots[s].held) continue;
      slots[s].held = false;
      slots[s].submitTick = nowTick;
      slots[s].deadline = nowTick + slots[s].timeoutTicks;
      entryToSlot[slots[s].entry] = static_cast<int8_t> (s);
      __atomic_store_n (&outstanding, outstanding | slots[s].bit, __ATOMIC_RELEASE);
      queue.submit (slots[s].entry);
      ++rung;
    }
    requeued += static_cast<unsigned> (__builtin_popcount (prep));
    ++recovered;
    __atomic_store_n (&recovering, false, __ATOMIC_RELEASE);
    if (enableIrq) queue.enableInterrupts (activeIrqMaskLocked ());
    else queue.maskInterrupts ();
    port.unlockIrq ();
    for (unsigned i = 0; i < wakeCount; ++i) port.wakeDirect (wakes[i].slot, wakes[i].status, wakes[i].ocs, wakes[i].live);
    for (unsigned i = 0; i < cbCount; ++i) if (cbs[i].callback) cbs[i].callback (cbs[i].ctx, cbs[i].status, cbs[i].ocs, cbs[i].live);
    if (rung) rearmTimeout ();
    return rung;
  }
};
