// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline model only. No MMIO, PSCI calls, SDAM I/O or Sm8750Policy hooks.
#ifndef MUYU_SLEEP_H
#define MUYU_SLEEP_H

#include <stdint.h>

namespace muyusleep {

// SM8635 GPIO/PDC/RPMh/IPCC/LLCC/PSCI values are provisional and remain
// 待对照 muyu 实时 FDT/厂商模块核实. Addresses describe resources, not access rights.
struct Board {
  static constexpr unsigned lidGpio = 99, tableGpio = 100;
  static constexpr uint32_t pdc = 0x0b220000, pdcSpiConfig = 0x174000f0;
  static constexpr uint32_t rpmhDrv2 = 0x17a20000, tcsOffset = 0xd00;
  static constexpr uint32_t ipcc = 0x406000, ipccSpi = 229;
  static constexpr uint32_t llcc = 0x25000000, llccBroadcast = 0x25800000;
  static constexpr uint32_t psciSmcPc = 0x40000003, psciSmcRailPc = 0x40000004;
  static constexpr bool sleepEnabled = false;
  // Hall wake routing and pmk8550 sdam@7100 ownership remain unverified.
  // 待对照 muyu 实时 FDT/厂商模块核实
  static constexpr bool hallRouteVerified = false, hallWakeEnabled = false;
  static constexpr bool sdamWritesAllowed = false;
  static constexpr uint32_t sdamProtectedStart = 0x50, sdamProtectedEnd = 0x58;
};

enum Wake : uint32_t { power = 1, lid = 2, usb = 4, volumeDown = 8, keyboard = 16 };
constexpr uint32_t known = power | lid | usb | volumeDown | keyboard;
constexpr uint32_t selfWakeMs = 2000;
constexpr uint32_t requiredAcks = 0x7; // quiesce + RPMh + LLCC

// Reject writes while SDAM ownership is unknown and for the protected range.
constexpr bool mayWriteSdam(uint32_t offset, uint32_t length) {
  if (!length || !Board::sdamWritesAllowed) return false;
  const uint64_t end = static_cast<uint64_t>(offset) + length;
  return end <= Board::sdamProtectedStart || offset >= Board::sdamProtectedEnd;
}

// The mask is policy input, never an IRQ number. Only simulate power until
// independent routing, masking and restore evidence exists for other sources.
constexpr bool allowed(uint32_t mask) { return mask == power; }

enum class Phase { awake, preparing, simulatedIdle, resumed, fallback };
enum class Event {
  quiesceReady, rpmhAck, llccAck, ready, tick, wake, lidOpened,
  driverVeto, parkTimeout, tcsFailure, rpmhTimeout, llccTimeout,
  quiesceFailure, sdamWriteRequest, irqFailure
};

class Model {
  Phase phase_ = Phase::awake;
  uint64_t last_ = 0, deadline_ = 0, entered_ = 0;
  bool powerHeld_ = false;
  uint32_t armed_ = 0;
  uint32_t acknowledgements_ = 0;

  Phase finish(Phase next) {
    armed_ = 0;
    powerHeld_ = false;
    acknowledgements_ = 0;
    return phase_ = next;
  }

public:
  uint32_t armed() const { return armed_; }
  uint32_t acknowledgements() const { return acknowledgements_; }
  Phase phase() const { return phase_; }

  // One attempt per model. Deadline must already reserve time for recovery.
  Phase begin(uint32_t mask, uint64_t nowMs, uint64_t deadlineMs, bool initiatedByPower) {
    if (phase_ != Phase::awake || !allowed(mask) || deadlineMs <= nowMs)
      return finish(Phase::fallback);
    deadline_ = deadlineMs;
    last_ = nowMs;
    powerHeld_ = initiatedByPower;
    acknowledgements_ = 0;
    return phase_ = Phase::preparing;
  }

  Phase step(Event event, uint64_t nowMs, uint32_t source = 0) {
    if (phase_ == Phase::fallback || phase_ == Phase::resumed) return phase_;
    if (nowMs < last_ || nowMs >= deadline_ || (event != Event::wake && source))
      return finish(Phase::fallback);
    last_ = nowMs;
    if (phase_ == Phase::preparing && event == Event::ready) {
      if (acknowledgements_ != requiredAcks) return finish(Phase::fallback);
      entered_ = nowMs;
      armed_ = power;
      return phase_ = Phase::simulatedIdle;
    }
    if (phase_ == Phase::preparing) {
      if (event == Event::quiesceReady) acknowledgements_ |= 0x1;
      else if (event == Event::rpmhAck) acknowledgements_ |= 0x2;
      else if (event == Event::llccAck) acknowledgements_ |= 0x4;
      else return finish(Phase::fallback);
      return phase_;
    }
    if (phase_ != Phase::simulatedIdle) return finish(Phase::fallback);
    if (event == Event::tick) return phase_;
    if (event == Event::wake && source == armed_) {
      if (powerHeld_ && nowMs - entered_ < selfWakeMs) return phase_;
      return finish(Phase::resumed);
    }
    // Lid reopening, unsolicited IRQs, bad ordering and all failures cancel.
    return finish(Phase::fallback);
  }

  void powerReleased() { powerHeld_ = false; }
};
} // namespace muyusleep
#endif
