// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit & concurrency tests for PianoDpu GIC SPI 83 (mdss) IRQ suppression across
// MDSS_GDSC collapse (DpuIrqGate.h / DpuFlip.h serviceIrq).
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <string>
#include <thread>
#include <vector>
#include "DpuFlip.h"
#include "DpuIrqGate.h"
#include "../../common/PianoIrq.h"

static int gFailures = 0;
#define CHECK(expr)                                                                 \
  do {                                                                              \
    if (!(expr)) {                                                                  \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);               \
      ++gFailures;                                                                  \
    }                                                                               \
  } while (0)

using namespace pianodpu;

namespace {

constexpr uint32_t kMdssSpiIntid = pianoirq::intid(flip::kSpiMdss);
static_assert(flip::kSpiMdss == 83u, "SM8635 MDSS SPI must be 83");
static_assert(kMdssSpiIntid == 115u, "GIC INTID for SPI 83 must be 115");
constinit flip::IrqGate gConstinitGateCheck{};

struct FakeDpuIrqHarness {
  flip::IrqGate gate{};
  bool spiAttached = true;
  bool spiEnabled = true;
  bool stormTripped = false;
  bool mmioPowered = true;
  bool failSpiEnable = false;

  uint32_t mdssIntrStatus = flip::kMdssIntrMdp;
  uint32_t topIntrEn = flip::kUnderrunBits | flip::kVsyncIntf1;
  uint32_t topIntrStatus = flip::kVsyncIntf1;
  uint32_t clearedBits = 0u;
  uint32_t mmioReads = 0u;
  uint32_t mmioWrites = 0u;
  uint32_t unclockedMmioFaults = 0u;
  uint32_t spiDisableCalls = 0u;
  uint32_t spiEnableCalls = 0u;
  uint32_t delayCalls = 0u;
  uint32_t servicedIrqs = 0u;
  uint32_t strayIrqs = 0u;
  std::vector<std::string> log;

  uint32_t rd(uint64_t pa)
  {
    ++mmioReads;
    if (!mmioPowered) {
      ++unclockedMmioFaults;
      log.push_back("FAULT_RD");
      return 0xffffffffu;
    }
    if (pa == kMdss + kMdssIntrStatus) return mdssIntrStatus;
    if (pa == kMdp + kTopIntrEn) return topIntrEn;
    if (pa == kMdp + kTopIntrStatus) return topIntrStatus;
    return 0u;
  }

  void wr(uint64_t pa, uint32_t v)
  {
    ++mmioWrites;
    if (!mmioPowered) {
      ++unclockedMmioFaults;
      log.push_back("FAULT_WR");
      return;
    }
    if (pa == kMdp + kTopIntrEn) {
      topIntrEn = v;
      return;
    }
    if (pa == kMdp + flip::kTopIntrClear) {
      clearedBits |= v;
      topIntrStatus &= ~v;
      return;
    }
  }

  bool setSpi(bool enable)
  {
    if (enable) {
      ++spiEnableCalls;
      log.push_back(gate.isSuppressed() ? "SPI_EN_WHILE_SUPPRESSED" : "SPI_EN");
      if (failSpiEnable) return false;
      spiEnabled = true;
      return true;
    }
    ++spiDisableCalls;
    log.push_back(gate.isSuppressed() ? "SPI_DIS_SUPPRESSED" : "SPI_DIS_UNSUPPRESSED");
    spiEnabled = false;
    return true;
  }

  bool suspendBegin(uint32_t maxSteps = 16u)
  {
    return gate.beginSuppress(
        [&]() -> uint32_t {
          log.push_back("MASK_TOP_INTR");
          const uint32_t prev = rd(kMdp + kTopIntrEn) & ~flip::kVsyncIntf1;
          wr(kMdp + kTopIntrEn, 0u);
          (void)rd(kMdp + kTopIntrEn);
          return prev;
        },
        [&](bool on) { return setSpi(on); },
        [&](uint32_t) {
          ++delayCalls;
          log.push_back("DRAIN_DELAY");
        },
        spiAttached, maxSteps, 10u);
  }

  bool resumeEnd(bool paused)
  {
    return gate.endSuppress(
        paused, spiAttached, stormTripped,
        [&](uint32_t savedEn) {
          log.push_back("RESTORE_TOP_INTR");
          wr(kMdp + kTopIntrEn, savedEn);
          (void)rd(kMdp + kTopIntrEn);
        },
        [&](bool on) { return setSpi(on); });
  }

  uint32_t fireIsr()
  {
    if (!gate.enterHandler([&](bool on) { return setSpi(on); })) {
      log.push_back("ISR_BLOCKED");
      return 0u;
    }
    struct LeaveGuard {
      flip::IrqGate &g;
      ~LeaveGuard() { g.leaveHandler(); }
    } guard{gate};
    CHECK(gate.activeCount() >= 1u);
    const uint32_t bits = flip::serviceIrq(
        [&](uint64_t pa) { return rd(pa); },
        [&](uint64_t pa, uint32_t v) { wr(pa, v); });
    if (bits) {
      ++servicedIrqs;
      log.push_back("ISR_SERVICED");
    } else {
      ++strayIrqs;
      log.push_back("ISR_STRAY");
    }
    return bits;
  }
};

static void testNormalAndSuspendSpuriousResume()
{
  FakeDpuIrqHarness h;

  // 1. Normal IRQ delivery while powered and unsuppressed.
  const uint32_t bits = h.fireIsr();
  CHECK(bits == flip::kVsyncIntf1);
  CHECK(h.servicedIrqs == 1u);
  CHECK(h.gate.activeCount() == 0u);
  CHECK(h.unclockedMmioFaults == 0u);
  CHECK(h.clearedBits == flip::kVsyncIntf1);

  // 2. Suspend suppresses TOP_INTR_EN, sets suppressed=1, disables SPI 83, drains active==0.
  h.log.clear();
  h.topIntrEn = flip::kUnderrunBits | flip::kVsyncIntf1;
  CHECK(h.suspendBegin());
  CHECK(h.gate.isSuppressed());
  CHECK(h.topIntrEn == 0u);
  CHECK(!h.spiEnabled);
  CHECK(h.spiDisableCalls == 1u);
  CHECK(h.delayCalls == 0u);
  CHECK(h.log.size() == 2u);
  CHECK(h.log[0] == "MASK_TOP_INTR");
  CHECK(h.log[1] == "SPI_DIS_SUPPRESSED");

  // 3. MDSS_GDSC collapses (MMIO unclocked). Spurious SPI 83 glitch (e.g. s2idle exit unpark)
  //    MUST NOT touch 0x0ae00010 / 0x0ae01014, MUST re-disable SPI 83, and MUST leave active==0.
  h.mmioPowered = false;
  h.spiEnabled = true;  // simulate GIC glitch or unpark re-enabling SPI
  const uint32_t readsBefore = h.mmioReads;
  const uint32_t writesBefore = h.mmioWrites;
  const uint32_t blockedBits = h.fireIsr();
  CHECK(blockedBits == 0u);
  CHECK(h.mmioReads == readsBefore);
  CHECK(h.mmioWrites == writesBefore);
  CHECK(h.unclockedMmioFaults == 0u);
  CHECK(!h.spiEnabled);
  CHECK(h.spiDisableCalls == 2u);
  CHECK(h.gate.activeCount() == 0u);
  CHECK(h.gate.blockedHits() == 1u);
  CHECK(h.strayIrqs == 0u);  // suppressed glitch must not poison storm guard

  // 4. Resume strictly AFTER mdssOn() + dpuOn() + interruptsOn() succeed.
  h.log.clear();
  h.mmioPowered = true;
  h.log.push_back("MDSS_ON");
  h.log.push_back("DPU_ON");
  h.log.push_back("INTERRUPTS_ON");
  CHECK(h.resumeEnd(/*paused=*/false));
  CHECK(!h.gate.isSuppressed());
  CHECK(h.spiEnabled);
  CHECK(h.topIntrEn == flip::kUnderrunBits);  // saved pre-sleep baseEn restored (without VSync)
  CHECK(h.unclockedMmioFaults == 0u);
  CHECK(h.log.size() == 5u);
  CHECK(h.log[0] == "MDSS_ON");
  CHECK(h.log[1] == "DPU_ON");
  CHECK(h.log[2] == "INTERRUPTS_ON");
  CHECK(h.log[3] == "RESTORE_TOP_INTR");
  CHECK(h.log[4] == "SPI_EN");  // cleared suppressed strictly BEFORE SPI_EN

  // 5. Post-resume IRQ fires normally again.
  h.topIntrEn |= flip::kVsyncIntf1;
  h.topIntrStatus = flip::kVsyncIntf1;
  CHECK(h.fireIsr() == flip::kVsyncIntf1);
  CHECK(h.servicedIrqs == 2u);
  CHECK(h.gate.activeCount() == 0u);
}

static void testFailedResumeKeepsSuppressedAndAllowsRetry()
{
  FakeDpuIrqHarness h;
  h.topIntrEn = flip::kUnderrunBits;
  CHECK(h.suspendBegin());
  h.mmioPowered = false;  // MDSS_GDSC collapsed

  // Failed cold wake (e.g. mdssOn() failed / MMCX lockBusyOnly): flipPanelEnd(true)
  // MUST keep suppressed=1, keep SPI 83 disabled, and perform ZERO MMIO!
  const uint32_t readsBefore = h.mmioReads;
  const uint32_t writesBefore = h.mmioWrites;
  h.spiEnabled = true;  // verify defensive re-disable
  CHECK(!h.resumeEnd(/*paused=*/true));
  CHECK(h.gate.isSuppressed());
  CHECK(!h.spiEnabled);
  CHECK(h.mmioReads == readsBefore);
  CHECK(h.mmioWrites == writesBefore);
  CHECK(h.unclockedMmioFaults == 0u);

  // Spurious ISR after failed resume still blocked with zero MMIO.
  CHECK(h.fireIsr() == 0u);
  CHECK(h.mmioReads == readsBefore);
  CHECK(h.mmioWrites == writesBefore);
  CHECK(h.gate.blockedHits() == 1u);

  // Re-entering beginSuppress while already suppressed (e.g. repeated sleep call)
  // MUST NOT touch unclocked MMIO and MUST preserve savedTopIntrEn.
  CHECK(h.suspendBegin());
  CHECK(h.mmioReads == readsBefore);
  CHECK(h.mmioWrites == writesBefore);
  CHECK(h.unclockedMmioFaults == 0u);

  // Subsequent wake retry succeeds -> restores original savedTopIntrEn and re-enables SPI 83.
  h.mmioPowered = true;
  CHECK(h.resumeEnd(/*paused=*/false));
  CHECK(!h.gate.isSuppressed());
  CHECK(h.spiEnabled);
  CHECK(h.topIntrEn == flip::kUnderrunBits);
  CHECK(h.unclockedMmioFaults == 0u);
}

static void testDrainWaitAndTimeout()
{
  FakeDpuIrqHarness h;

  // Simulate an in-flight ISR that finishes on the 3rd drain step.
  __atomic_store_n(&h.gate.active, 1u, __ATOMIC_SEQ_CST);
  uint32_t steps = 0u;
  const bool drained = h.gate.beginSuppress(
      [&]() -> uint32_t {
        h.topIntrEn = 0u;
        return flip::kUnderrunBits;
      },
      [&](bool on) { return h.setSpi(on); },
      [&](uint32_t) {
        ++steps;
        if (steps == 3u) h.gate.leaveHandler();
      },
      /*spiAttached=*/true, /*maxSteps=*/10u, /*stepUs=*/10u);
  CHECK(drained);
  CHECK(steps == 3u);
  CHECK(h.gate.isSuppressed());
  CHECK(!h.spiEnabled);
  CHECK(h.gate.activeCount() == 0u);

  // Reset and simulate a wedged ISR: bounded timeout returns false, stays suppressed & disabled.
  FakeDpuIrqHarness h2;
  __atomic_store_n(&h2.gate.active, 1u, __ATOMIC_SEQ_CST);
  uint32_t timeoutSteps = 0u;
  const bool drained2 = h2.gate.beginSuppress(
      [&]() -> uint32_t { return 0u; },
      [&](bool on) { return h2.setSpi(on); },
      [&](uint32_t) { ++timeoutSteps; },
      /*spiAttached=*/true, /*maxSteps=*/8u, /*stepUs=*/10u);
  CHECK(!drained2);
  CHECK(timeoutSteps == 8u);
  CHECK(h2.gate.isSuppressed());
  CHECK(!h2.spiEnabled);
  h2.gate.leaveHandler();
}

static void testStormTrippedAndUnattached()
{
  // Storm-tripped line must NOT be re-enabled on resume.
  FakeDpuIrqHarness h;
  h.stormTripped = true;
  h.spiEnabled = false;
  CHECK(h.suspendBegin());
  CHECK(h.resumeEnd(/*paused=*/false));
  CHECK(!h.gate.isSuppressed());
  CHECK(!h.spiEnabled);
  CHECK(h.spiEnableCalls == 0u);

  // Unattached SPI (piano-dpu-irq=0) must never invoke setSpiEnabled.
  FakeDpuIrqHarness h2;
  h2.spiAttached = false;
  h2.spiEnabled = false;
  CHECK(h2.suspendBegin());
  CHECK(h2.gate.isSuppressed());
  CHECK(h2.spiDisableCalls == 0u);
  CHECK(h2.resumeEnd(/*paused=*/false));
  CHECK(!h2.gate.isSuppressed());
  CHECK(h2.spiEnableCalls == 0u);

  // Failed armcpu_spi_set_enabled(true) returns false on resumeEnd.
  FakeDpuIrqHarness h3;
  h3.failSpiEnable = true;
  CHECK(h3.suspendBegin());
  CHECK(!h3.resumeEnd(/*paused=*/false));
  CHECK(!h3.gate.isSuppressed());
  CHECK(h3.spiEnableCalls == 1u);
}

static void testDekkerConcurrencyStress()
{
  flip::IrqGate gate{};
  std::atomic<bool> mmioPowered{true};
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> unclockedViolations{0};
  std::atomic<uint64_t> serviced{0};
  std::atomic<uint64_t> blocked{0};

  std::thread isrThread([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      if (!gate.enterHandler([](bool) { return true; })) {
        blocked.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      if (!mmioPowered.load(std::memory_order_seq_cst)) {
        unclockedViolations.fetch_add(1, std::memory_order_relaxed);
      }
      serviced.fetch_add(1, std::memory_order_relaxed);
      gate.leaveHandler();
    }
  });

  for (unsigned cycle = 0; cycle < 2000u; ++cycle) {
    const bool drained = gate.beginSuppress(
        []() -> uint32_t { return 0u; },
        [](bool) { return true; },
        [](uint32_t) { std::this_thread::yield(); },
        /*spiAttached=*/true, /*maxSteps=*/100000u, /*stepUs=*/1u);
    CHECK(drained);
    mmioPowered.store(false, std::memory_order_seq_cst);
    // Hold collapsed window briefly while ISR thread hammers enterHandler().
    for (int i = 0; i < 16; ++i) std::this_thread::yield();
    // Simulate occasional failed wake (stays suppressed while unclocked) before real resume.
    if ((cycle & 7u) == 0u) {
      CHECK(!gate.endSuppress(/*paused=*/true, /*spiAttached=*/true, /*stormTripped=*/false,
                              [](uint32_t) {}, [](bool) { return true; }));
      for (int i = 0; i < 8; ++i) std::this_thread::yield();
    }
    mmioPowered.store(true, std::memory_order_seq_cst);
    CHECK(gate.endSuppress(/*paused=*/false, /*spiAttached=*/true, /*stormTripped=*/false,
                           [](uint32_t) {}, [](bool) { return true; }));
    for (int i = 0; i < 8; ++i) std::this_thread::yield();
  }

  stop.store(true, std::memory_order_relaxed);
  isrThread.join();

  CHECK(unclockedViolations.load() == 0u);
  CHECK(gate.activeCount() == 0u);
  CHECK(!gate.isSuppressed());
  CHECK(serviced.load() > 0u);
  CHECK(blocked.load() > 0u);
}

}  // namespace

int main()
{
  CHECK(!gConstinitGateCheck.isSuppressed() && gConstinitGateCheck.activeCount() == 0u);
  testNormalAndSuspendSpuriousResume();
  testFailedResumeKeepsSuppressedAndAllowsRetry();
  testDrainWaitAndTimeout();
  testStormTrippedAndUnattached();
  testDekkerConcurrencyStress();
  if (gFailures) {
    fprintf(stderr, "DpuIrqSuppress host tests FAILED: %d failure(s)\n", gFailures);
    return 1;
  }
  printf("DpuIrqSuppress host tests: ALL PASSED\n");
  return 0;
}
