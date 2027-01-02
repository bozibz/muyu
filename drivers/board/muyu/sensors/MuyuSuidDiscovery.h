// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace muyusensors {

// One timer per QRTR service. Receiving ALS samples or a QMI response must
// not spend a retry or advance a second of the discovery timeout.
struct SuidDiscovery {
  struct Action {
    uint64_t deadline = 0;
    bool lookup = false, expired = false;
  };
  uint64_t expires = 0, next = 0;
  uint32_t epoch = 0, attempts = 0;
  bool serving = false;

  bool needsStatus(uint64_t now) const
  {
    return expires && now < expires && !serving && now >= next;
  }

  Action step(uint64_t now, uint32_t service, bool pending, bool rpcReady)
  {
    if (!pending) {
      *this = {};
      return {};
    }
    if (!expires || service != epoch) {
      epoch = service;
      expires = now + 60000u;
      next = now + 1000u;
      attempts = 0;
      serving = false;
    }
    if (now >= expires) return {0, false, true};
    if (!serving && rpcReady) {
      serving = true;
      next = now + 1500u; // allow the sensor registry to finish loading
    }
    bool lookup = false;
    if (now >= next) {
      if (!serving) {
        next = now + 1000u;
      } else if (attempts < 5u) {
        lookup = true;
        next = now + (1000u << attempts);
        if (++attempts == 5u) next = expires;
      }
    }
    return {next < expires ? next : expires, lookup, false};
  }
};
} // namespace muyusensors
