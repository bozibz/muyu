// SPDX-License-Identifier: BSD-2-Clause-Patent
// Work-loop owned. No station identity, frame bytes, or network configuration.
#pragma once
#include <stdint.h>

namespace pianowifi {

struct TransferWindow {
  uint64_t epoch = 0;
  bool running = false;
  bool pendingCapacityReset = false;

  // start() and setCapacity() both return success. stop() instead returns
  // the *previous* running state. Never leave an old epoch visible while
  // starting/stopping the queue or publish one for failed admission.
  template <class Capacity, class Start, class StopFlush, class Clear, class Publish>
  void reconcile(bool want, Capacity capacity, Start start, StopFlush stopFlush, Clear clear, Publish publish)
  {
    if (running == want && !pendingCapacityReset) return;
    clear();
    if (pendingCapacityReset) {
      pendingCapacityReset = !capacity(false);
      stopFlush();
      if (pendingCapacityReset || !want) return;
    }
    if (want && capacity(true) && start()) {
      running = true;
      // Saturation disables observation for this controller. Never reuse
      // a token, even if an allocation prevents publication.
      if (epoch != UINT64_MAX) publish(++epoch);
      return;
    }
    running = false;
    pendingCapacityReset = !capacity(false);
    stopFlush();
  }
};

} // namespace pianowifi
