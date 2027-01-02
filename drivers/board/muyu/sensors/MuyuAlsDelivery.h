// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "MuyuAlsHidCore.h"

namespace muyusensors {

// Called under the HID service's lock. Allocation happens outside the lock,
// so an arriving sample or a service change can supersede an in-flight event.
struct AlsDelivery {
  uint32_t lux = 0, adc = 0;
  double exact = 0;
  uint64_t generation = 0;
  bool valid = false, force = false;
  unsigned retries = 0;

  void submit(uint32_t value, double precise, uint32_t raw, bool replay) {
    lux = muyu_als_clamp_value(value);
    exact = precise;
    adc = muyu_als_clamp_value(raw);
    valid = true;
    force |= replay;
    retries = 0;
    ++generation;
  }

  void clear() {
    valid = force = false;
    retries = 0;
    ++generation;
  }

  // A colour update must not overwrite an ALS report still waiting for its
  // rate limit. It must invalidate a candidate with the previous colour.
  void refresh(bool replay = false) {
    if (!valid) return;
    force |= replay;
    ++generation;
  }

  struct Attempt {
    uint64_t generation;
    MuyuAlsHidFilter candidate;
    bool emit;
    uint32_t delayMs;
  };

  Attempt prepare(const MuyuAlsHidFilter &filter, bool color, uint32_t cct, uint64_t now) {
    Attempt a{generation, filter, false, 0};
    if (!valid || filter.suspended) return a;
    a.emit = muyu_als_hid_filter_accept_color(&a.candidate, lux, color, cct, now, force) != 0;
    if (!a.emit) {
      a.delayMs = muyu_als_hid_filter_defer_ms(&filter, lux, color, cct, now);
      if (!a.delayMs) clear();
    }
    return a;
  }

  // Only a successfully constructed event can advance the deadband. A
  // one-shot sensor may have no more input, so retry twice without polling.
  bool finish(Attempt &a, MuyuAlsHidFilter &filter, bool allocated) {
    a.delayMs = 0;
    if (!a.emit || !valid || a.generation != generation || filter.suspended) return false;
    if (!allocated) {
      if (retries < 2) {
        a.delayMs = retries++ ? 40u : 10u;
        ++generation;
      } else clear();
      return false;
    }
    a.candidate.report_interval_us = filter.report_interval_us;
    filter = a.candidate;
    clear();
    return true;
  }
};

inline bool currentService(bool up, uint32_t currentNode, uint32_t currentPort,
                           uint32_t node, uint32_t port) {
  return up && currentNode == node && currentPort == port;
}

} // namespace muyusensors
