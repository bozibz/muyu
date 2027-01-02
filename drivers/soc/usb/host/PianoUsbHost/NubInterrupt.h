// SPDX-License-Identifier: BSD-2-Clause-Patent
// NubInterrupt.h: interrupt source 0 of PianoUsbHostNub as IOService's interrupt contract defines it, portable so that the host
// tests run the same code as the kext.
//
// The contract (xnu iokit/Kernel/IOInterruptController.cpp and IOInterruptEventSource.cpp): registerInterrupt() installs one
// handler and leaves the source disabled; enableInterrupt()/disableInterrupt() switch delivery; unregisterInterrupt() removes the
// handler once no delivery is in flight. An IOInterruptEventSource registers when it is created and again every time it is added
// to a work loop, and unregisters every time it is removed from one (setWorkLoop), so Apple's xHCI driver registers, unregisters
// and registers source 0 again during one host session. The source is usable again after each unregister: only the end of the
// session (close(), PianoUsbHost's teardown once Apple's driver has stopped) refuses deliveries and enables until open().
// Every loan has a nub of its own while this state is one: a call from an earlier session's nub (an event source freed late) is
// ignored, and open() drops whatever an earlier session left registered.
//
// No locks: one registrant at a time (IOKit serialises the event source's calls), deliveries from the SPI handler or the poll
// thread. A delivery counts itself in flight before it checks the state, and unregister/close clear `enabled` before they wait for
// the count to drain (both sides sequentially consistent), so no delivery that starts after a removal calls the removed handler.
#pragma once
#include <stdint.h>

namespace pianousbhost {

template <class Action, class Target, class Nub> struct NubSource {
  Action action = nullptr;
  Target *target = nullptr;
  void *refCon = nullptr;
  Nub *nub = nullptr;
  static constexpr uint32_t kEnabled = 1, kTeardown = 2, kRemoving = 4, kGeneration = 8;
  volatile uint32_t mode = kTeardown, inFlight = 0;
  volatile uint64_t registers = 0, unregisters = 0, enables = 0, refused = 0, disables = 0, delivered = 0, stale = 0;

  bool registered() const { return __atomic_load_n(&action, __ATOMIC_ACQUIRE) != nullptr; }
  // A call from a nub other than the registrant's: an earlier session's event source.
  bool foreign(const Nub *n)
  {
    if (!registered() || nub == n) return false;
    __atomic_add_fetch(&stale, 1, __ATOMIC_RELAXED);
    return true;
  }
  bool live() const { return (__atomic_load_n(&mode, __ATOMIC_SEQ_CST) & 7) == kEnabled && registered(); }

  // False: a handler is registered already.
  bool install(Target *t, Action a, void *r, Nub *n)
  {
    if (!a || registered() || (__atomic_load_n(&mode, __ATOMIC_SEQ_CST) & kTeardown)) return false;
    __atomic_fetch_and(&mode, ~kEnabled, __ATOMIC_SEQ_CST);
    target = t;
    refCon = r;
    nub = n;
    __atomic_store_n(&action, a, __ATOMIC_RELEASE);
    __atomic_fetch_add(&mode, kGeneration, __ATOMIC_SEQ_CST);
    __atomic_fetch_and(&mode, ~kRemoving, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&registers, 1, __ATOMIC_RELAXED);
    return true;
  }
  // Delivery off; true once nothing is in flight (waitMs(1) between looks, at most budgetMs of them).
  template <class Sleep> bool quiesce(Sleep waitMs, unsigned budgetMs)
  {
    __atomic_fetch_and(&mode, ~kEnabled, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < budgetMs && __atomic_load_n(&inFlight, __ATOMIC_SEQ_CST); ++i) waitMs(1);
    return __atomic_load_n(&inFlight, __ATOMIC_SEQ_CST) == 0;
  }
  // On timeout keep the disabled registration pinned until a successful retry.
  template <class Sleep> bool remove(const Nub *n, Sleep waitMs, unsigned budgetMs)
  {
    if (foreign(n)) return true;
    __atomic_fetch_or(&mode, kRemoving, __ATOMIC_SEQ_CST);
    if (!quiesce(waitMs, budgetMs)) return false;
    __atomic_store_n(&action, Action(nullptr), __ATOMIC_RELEASE);
    target = nullptr;
    refCon = nullptr;
    __atomic_add_fetch(&unregisters, 1, __ATOMIC_RELAXED);
    return true;
  }
  // enableInterrupt: false when the session is closed, no handler is registered or the caller is not its nub.
  bool enable(const Nub *n)
  {
    __atomic_add_fetch(&enables, 1, __ATOMIC_RELAXED);
    auto old = __atomic_load_n(&mode, __ATOMIC_SEQ_CST);
    if ((old & (kRemoving | kTeardown)) || !registered() || foreign(n) ||
        !__atomic_compare_exchange_n(&mode, &old, old | kEnabled, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
      __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
      return false;
    }

    return true;
  }
  void disable(const Nub *n)
  {
    if (foreign(n)) return;
    __atomic_add_fetch(&disables, 1, __ATOMIC_RELAXED);
    __atomic_fetch_and(&mode, ~kEnabled, __ATOMIC_SEQ_CST);
  }
  // One delivery (primary interrupt context or the poll thread with interrupts off). True: the handler ran.
  bool deliver(int source = 0)
  {
    __atomic_add_fetch(&inFlight, 1u, __ATOMIC_SEQ_CST);
    const Action a = live() ? __atomic_load_n(&action, __ATOMIC_ACQUIRE) : nullptr;
    if (a) {
      a(target, refCon, nub, source);
      __atomic_add_fetch(&delivered, 1, __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&inFlight, 1u, __ATOMIC_SEQ_CST);
    return a != nullptr;
  }
  // A host session's start and end. close() leaves the handler registered: Apple's driver unregisters it when it stops. open() comes
  // after the previous close(), so nothing is delivered while it drops a registration that was never undone.
  void open()
  {
    __atomic_fetch_and(&mode, ~kEnabled, __ATOMIC_SEQ_CST);
    __atomic_store_n(&action, Action(nullptr), __ATOMIC_RELEASE);
    target = nullptr;
    refCon = nullptr;
    nub = nullptr;
    __atomic_fetch_add(&mode, kGeneration, __ATOMIC_SEQ_CST);
    __atomic_fetch_and(&mode, ~(kTeardown | kRemoving), __ATOMIC_SEQ_CST);
  }
  template <class Sleep> bool close(Sleep waitMs, unsigned budgetMs)
  {
    __atomic_fetch_or(&mode, kTeardown, __ATOMIC_SEQ_CST);
    return quiesce(waitMs, budgetMs);
  }
};

}  // namespace pianousbhost
