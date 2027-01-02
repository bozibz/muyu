// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace muyupower {

// IOService matching is asynchronous. With an active host, whichever side
// arrives second starts the DSP once, at or after the original host delay.
// A disabled host never signals. The power worker owns that startup instead.
class PowerStartup {
  static constexpr uint32_t Service = 1, Host = 2;
  uint32_t ready = 0;

  bool signal(uint32_t bit)
  {
    const uint32_t before = __atomic_fetch_or(&ready, bit, __ATOMIC_ACQ_REL);
    return !(before & bit) && (before | bit) == (Service | Host);
  }

 public:
  bool hostReady() { return signal(Host); }
  bool serviceReady() { return signal(Service); }
  bool registered() const { return (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) & Service) != 0; }
  static constexpr bool hostCoordinated(uint32_t hostLevel, uint32_t usbLevel) { return hostLevel >= 5 && hostLevel <= 6 && usbLevel < 2; }
  static constexpr bool startOnServiceReady(bool standalone, bool coordinated, bool readyPair)
  {
    return readyPair || (!standalone && !coordinated);
  }
  static constexpr bool needsWorker(bool standalone, uint32_t power, bool audio)
  {
    return power != 0 || (standalone && audio);
  }
};
}  // namespace muyupower
