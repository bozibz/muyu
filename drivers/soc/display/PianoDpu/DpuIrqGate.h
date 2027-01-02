// SPDX-License-Identifier: BSD-2-Clause-Patent
// MDSS GIC SPI 83 suppression gate across MDSS_GDSC collapse (DPU suspend/resume).
// Mirrors NativeUfs/MuyuGpu IRQ gating using Dekker __ATOMIC_SEQ_CST ordering between
// `suppressed` and `active` so KernelHw::handler() can never race into unclocked
// MDSS/DPU MMIO (e.g. 0x0ae00010 MDSS_HW_INTR_STATUS / 0x0ae01014 TOP_INTR_STATUS)
// after DISPCC/GCC clocks gate and MDSS_GDSC collapses.
#pragma once
#include <stdint.h>

namespace pianodpu {
namespace flip {

struct IrqGate {
  static constexpr uint32_t kDefaultDrainSteps = 5000u;   // 5000 * 10 us = 50 ms bounded drain
  static constexpr uint32_t kDefaultDrainStepUs = 10u;

  volatile uint32_t suppressed = 0u;
  volatile uint32_t active = 0u;
  volatile uint64_t suppressedHits = 0u;
  uint32_t savedTopIntrEn = 0u;
  bool topIntrMasked = false;

  bool isSuppressed() const { return __atomic_load_n(&suppressed, __ATOMIC_SEQ_CST) != 0u; }
  uint32_t activeCount() const { return __atomic_load_n(&active, __ATOMIC_SEQ_CST); }
  uint64_t blockedHits() const { return __atomic_load_n(&suppressedHits, __ATOMIC_RELAXED); }

  // Suppress MDSS SPI before clocks gate / MDSS_GDSC collapses:
  //   1. Mask TOP_INTR_EN = 0 (with barrier/readback) if not already suppressed,
  //   2. Dekker store: suppressed = 1 (__ATOMIC_SEQ_CST),
  //   3. Disable GIC SPI at distributor (armcpu_spi_set_enabled(..., false)),
  //   4. Dekker load + bounded wait until active == 0.
  // Returns true if active drained to 0 within maxSteps, false on timeout (remains suppressed).
  template <class MaskTopIntrFn, class SetSpiEnabledFn, class DelayUsFn>
  bool beginSuppress(MaskTopIntrFn maskTopIntr, SetSpiEnabledFn setSpiEnabled, DelayUsFn delayUs,
                     bool spiAttached, uint32_t maxSteps = kDefaultDrainSteps,
                     uint32_t stepUs = kDefaultDrainStepUs)
  {
    const bool alreadySuppressed = isSuppressed();
    if (!alreadySuppressed) {
      savedTopIntrEn = maskTopIntr();
      topIntrMasked = true;
    }
    __atomic_store_n(&suppressed, 1u, __ATOMIC_SEQ_CST);
    if (spiAttached) (void)setSpiEnabled(false);
    for (uint32_t i = 0; i < maxSteps; ++i) {
      if (__atomic_load_n(&active, __ATOMIC_SEQ_CST) == 0u) return true;
      delayUs(stepUs);
    }
    return __atomic_load_n(&active, __ATOMIC_SEQ_CST) == 0u;
  }

  // Primary IRQ entry guard (Dekker pair with beginSuppress):
  //   1. active++ (__ATOMIC_SEQ_CST),
  //   2. Check suppressed (__ATOMIC_SEQ_CST); if suppressed:
  //      re-disable SPI at distributor, count blocked hit, active-- (__ATOMIC_SEQ_CST),
  //      and return false (caller MUST return immediately without any MDSS/DPU MMIO!).
  // When true is returned, caller MUST call leaveHandler() on every exit path.
  template <class SetSpiEnabledFn>
  bool enterHandler(SetSpiEnabledFn setSpiEnabled)
  {
    __atomic_fetch_add(&active, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&suppressed, __ATOMIC_SEQ_CST) != 0u) {
      (void)setSpiEnabled(false);
      __atomic_fetch_add(&suppressedHits, 1u, __ATOMIC_RELAXED);
      __atomic_fetch_sub(&active, 1u, __ATOMIC_SEQ_CST);
      return false;
    }
    return true;
  }

  void leaveHandler() { __atomic_fetch_sub(&active, 1u, __ATOMIC_SEQ_CST); }

  // End suppression on panel resume or sleep abort:
  //   - paused == true (failed mdssOn/dpuOn/wake or fatal sleep error):
  //     keep suppressed = 1, defensively ensure SPI remains disabled, and NEVER touch MDSS MMIO.
  //   - paused == false (strictly after mdssOn() + dpuOn() + interruptsOn() succeeded, or display stayed awake):
  //     1. Restore TOP_INTR_EN (while still suppressed so ISR cannot race),
  //     2. Clear suppressed = 0 (__ATOMIC_SEQ_CST) strictly BEFORE re-enabling SPI,
  //     3. Re-enable GIC SPI if spiAttached && !stormTripped && wasSuppressed.
  template <class RestoreTopIntrFn, class SetSpiEnabledFn>
  bool endSuppress(bool paused, bool spiAttached, bool stormTripped,
                   RestoreTopIntrFn restoreTopIntr, SetSpiEnabledFn setSpiEnabled)
  {
    if (paused) {
      __atomic_store_n(&suppressed, 1u, __ATOMIC_SEQ_CST);
      if (spiAttached) (void)setSpiEnabled(false);
      return false;
    }
    const bool wasSuppressed = isSuppressed();
    if (topIntrMasked) {
      restoreTopIntr(savedTopIntrEn);
      topIntrMasked = false;
    }
    __atomic_store_n(&suppressed, 0u, __ATOMIC_SEQ_CST);
    if (spiAttached && !stormTripped && wasSuppressed) {
      return setSpiEnabled(true);
    }
    return true;
  }
};

}  // namespace flip
}  // namespace pianodpu
