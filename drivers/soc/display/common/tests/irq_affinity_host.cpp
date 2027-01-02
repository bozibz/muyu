// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for pianoirq::affinity (SM8635 E-cluster GICD_IROUTER routing, override validation,
// workloop co-location hints, and diagnostic summary formatting).
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "PianoIrq.h"

namespace {

size_t hostFmt(char *dst, size_t cap, const char *fmt, ...)
{
  if (!dst || cap == 0u) return 0u;
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(dst, cap, fmt, ap);
  va_end(ap);
  return n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1u) : 0u;
}

void testIrouterOffsetsAndEncoding()
{
  using namespace pianoirq::affinity;
  // GICv3 GICD_IROUTER<n> = 0x6000 + 8 * n for INTID 32..1019.
  assert(pianoirq::gicdIrouter(32u) == 0x6100u);
  assert(pianoirq::gicdIrouter(115u) == 0x6000u + 8u * 115u);
  assert(pianoirq::gicdIrouter(240u) == 0x6000u + 8u * 240u);
  assert(pianoirq::gicdIrouter(1019u) == 0x7fd8u);
  assert(pianoirq::gicdIrouter(1019u) + 8u <= pianoirq::kGicdBytes);

  // SM8635 MPIDR topology: CPUs are numbered in Aff1 (cpu << 8), Aff0=Aff2=Aff3=0, IRM=0.
  for (uint32_t cpu = 0u; cpu < kCpuCount; ++cpu) {
    const uint64_t r = sm8635IrouterForCpu(cpu);
    assert(r == (uint64_t(cpu) << 8));
    assert((r & kGicdIrouterIrm) == 0ull);
    uint32_t decoded = 99u;
    assert(decodeIrouterCpu(r, &decoded));
    assert(decoded == cpu);
  }
  assert(sm8635IrouterForCpu(0u) == 0x000ull);
  assert(sm8635IrouterForCpu(1u) == 0x100ull);
  assert(sm8635IrouterForCpu(2u) == 0x200ull);
  assert(sm8635IrouterForCpu(3u) == 0x300ull);
  assert(sm8635IrouterForCpu(7u) == 0x700ull);

  // Out-of-range CPUs must be rejected.
  assert(sm8635IrouterForCpu(8u) == kInvalidRouter);
  assert(sm8635IrouterForCpu(16u) == kInvalidRouter);
  assert(sm8635IrouterForCpu(UINT32_MAX) == kInvalidRouter);

  // E-cluster helper accepts strictly {0, 1, 2}.
  for (uint32_t cpu = 0u; cpu <= 2u; ++cpu) {
    assert(isEClusterCpu(cpu));
    assert(sm8635IrouterForECluster(cpu) == (uint64_t(cpu) << 8));
  }
  for (uint32_t cpu = 3u; cpu <= 12u; ++cpu) {
    assert(!isEClusterCpu(cpu));
    assert(sm8635IrouterForECluster(cpu) == kInvalidRouter);
  }
  assert(sm8635IrouterForECluster(UINT32_MAX) == kInvalidRouter);

  // General 4-level affinity encoding check.
  const uint64_t full = mpidrAffinity(0xab, 0xcd, 0xef, 0x12);
  assert(full == 0x000000ab00cdef12ull);
  assert((full & kGicdIrouterIrm) == 0ull);

  // Decoder rejection cases: IRM=1, reserved bits, non-zero Aff0/Aff2/Aff3, Aff1 >= 8.
  uint32_t decoded = 0u;
  assert(!decodeIrouterCpu(kGicdIrouterIrm | 0x100ull, &decoded));
  assert(!decodeIrouterCpu(0x01ull, &decoded));             // Aff0 != 0
  assert(!decodeIrouterCpu(0x010000ull, &decoded));         // Aff2 != 0
  assert(!decodeIrouterCpu(1ull << 32, &decoded));          // Aff3 != 0
  assert(!decodeIrouterCpu(1ull << 24, &decoded));          // reserved bit
  assert(!decodeIrouterCpu(1ull << 40, &decoded));          // reserved bit
  assert(!decodeIrouterCpu(0x800ull, &decoded));            // Aff1 == 8 (invalid)
  assert(!decodeIrouterCpu(kInvalidRouter, &decoded));
}

void testRoutingTableBalanceAndMembership()
{
  using namespace pianoirq::affinity;
  assert(kRouteCount == 13u);
  unsigned perCpu[kEClusterCount] = {};

  for (size_t i = 0u; i < kRouteCount; ++i) {
    const RouteEntry &e = kRoutes[i];
    const uint32_t id = pianoirq::intid(e.spi);
    assert(isValidIntid(id));
    assert(isEClusterCpu(e.targetCpu));
    assert(e.affinityTag == e.targetCpu + 1u);
    assert(e.name != nullptr && e.name[0] != '\0');
    perCpu[e.targetCpu]++;
    for (size_t j = i + 1u; j < kRouteCount; ++j) {
      assert(kRoutes[j].spi != e.spi);
    }
    const RouteEntry *bySpi = lookupRouteBySpi(e.spi);
    const RouteEntry *byId = lookupRouteByIntid(id);
    assert(bySpi == &e && byId == &e);
  }
  // Balanced 4/4/5 across E-cluster CPU0, CPU1, CPU2 (CPU2 co-locates tlmm + qup0-se4).
  assert(perCpu[0] == 4u && perCpu[1] == 4u && perCpu[2] == 5u);

  // Spot-check verified SM8635 SPIs.
  assert(lookupRouteBySpi(83u)->targetCpu == 1u);   // mdss
  assert(lookupRouteBySpi(133u)->targetCpu == 1u);  // dwc3
  assert(lookupRouteBySpi(174u)->targetCpu == 2u);  // iris
  assert(lookupRouteBySpi(208u)->targetCpu == 2u);  // tlmm
  assert(lookupRouteBySpi(229u)->targetCpu == 0u);  // adsp-ipcc
  assert(lookupRouteBySpi(265u)->targetCpu == 0u);  // ufs
  assert(lookupRouteBySpi(300u)->targetCpu == 2u);  // gpu
  assert(lookupRouteBySpi(357u)->targetCpu == 2u);  // qup0-se4
  assert(lookupRouteBySpi(584u)->targetCpu == 1u);  // bt-uart14

  assert(lookupRouteBySpi(9999u) == nullptr);
  assert(lookupRouteByIntid(0u) == nullptr);
  assert(lookupRouteByIntid(31u) == nullptr);
  assert(lookupRouteByIntid(1020u) == nullptr);
}

void testSelectionSpreadAndFallback()
{
  using namespace pianoirq::affinity;
  // spread=0: every valid SPI falls back strictly to legacy CPU0 (0x000), tag 0.
  for (size_t i = 0u; i < kRouteCount; ++i) {
    const Decision d = selectTargetForSpi(kRoutes[i].spi, false);
    assert(d.valid && !d.spread && d.fromTable);
    assert(d.targetCpu == 0u && d.irouter == 0x000ull && d.affinityTag == 0u);
    assert(d.intid == kRoutes[i].spi + 32u);
  }
  const Decision unkOff = selectTargetForSpi(400u, false);
  assert(unkOff.valid && !unkOff.spread && !unkOff.fromTable);
  assert(unkOff.targetCpu == 0u && unkOff.irouter == 0x000ull && unkOff.affinityTag == 0u);

  // spread=1: known SPIs follow table strictly inside {0, 1, 2}.
  for (size_t i = 0u; i < kRouteCount; ++i) {
    const Decision d = selectTargetForSpi(kRoutes[i].spi, true);
    assert(d.valid && d.spread && d.fromTable);
    assert(isEClusterCpu(d.targetCpu));
    assert(d.targetCpu == kRoutes[i].targetCpu);
    assert(d.irouter == (uint64_t(d.targetCpu) << 8));
    assert(d.affinityTag == d.targetCpu + 1u);
  }

  // spread=1: unknown SPIs use deterministic round-robin strictly inside {0, 1, 2}.
  unsigned seen[kEClusterCount] = {};
  for (uint32_t spi = 400u; spi < 415u; ++spi) {
    const Decision d = selectTargetForSpi(spi, true);
    assert(d.valid && d.spread && !d.fromTable);
    assert(isEClusterCpu(d.targetCpu));
    assert(d.irouter == (uint64_t(d.targetCpu) << 8));
    assert(d.affinityTag == d.targetCpu + 1u);
    seen[d.targetCpu]++;
  }
  assert(seen[0] == 5u && seen[1] == 5u && seen[2] == 5u);

  for (uint32_t seq = 0u; seq < 100u; ++seq) {
    assert(isEClusterCpu(roundRobinEClusterCpu(seq)));
  }
  assert(isEClusterCpu(roundRobinEClusterCpu(UINT32_MAX)));

  // Invalid INTIDs / SPIs rejected cleanly.
  assert(!selectTargetForIntid(0u, true).valid);
  assert(!selectTargetForIntid(31u, true).valid);
  assert(!selectTargetForIntid(1020u, true).valid);
  assert(!selectTargetForIntid(UINT32_MAX, false).valid);
  assert(selectTargetForSpi(988u, true).irouter == kInvalidRouter);  // 988+32=1020 > 1019
  assert(selectTargetForSpi(987u, true).valid);                      // 987+32=1019 valid
}

void testOverrideValidationAndWorkloopHint()
{
  using namespace pianoirq::affinity;
  bool accepted = false;

  // Valid E-cluster overrides succeed when spread=1.
  for (uint32_t cpu = 0u; cpu <= 2u; ++cpu) {
    const Decision d = selectTargetWithOverride(pianoirq::intid(83u), true, cpu, &accepted);
    assert(accepted && d.valid && d.spread);
    assert(d.targetCpu == cpu && d.irouter == (uint64_t(cpu) << 8) && d.affinityTag == cpu + 1u);
  }

  // P/X cluster CPUs and out-of-range CPUs must be rejected and fall back to table decision.
  for (uint32_t badCpu : {3u, 4u, 5u, 6u, 7u, 8u, 99u, UINT32_MAX}) {
    assert(!validateOverrideCpu(badCpu, false));
    const Decision d = selectTargetWithOverride(pianoirq::intid(83u), true, badCpu, &accepted);
    assert(!accepted && d.valid && d.targetCpu == 1u && d.irouter == 0x100ull);
  }
  assert(validateOverrideCpu(3u, true));
  assert(validateOverrideCpu(7u, true));
  assert(!validateOverrideCpu(8u, true));

  // spread=0 ignores overrides cleanly.
  const Decision offOv = selectTargetWithOverride(pianoirq::intid(83u), false, 2u, &accepted);
  assert(!accepted && offOv.valid && !offOv.spread && offOv.targetCpu == 0u && offOv.irouter == 0x000ull);

  // Workloop affinity hint follows spread toggle & target E-core.
  const WorkloopHint hOff = makeWorkloopHint(pianoirq::intid(174u), false);
  assert(!hOff.enabled && hOff.tag == 0u && hOff.targetCpu == 0u);
  const WorkloopHint hOn = makeWorkloopHint(pianoirq::intid(174u), true);
  assert(hOn.enabled && hOn.targetCpu == 2u && hOn.tag == 3u && hOn.intid == 206u);
  assert(!makeWorkloopHint(10u, true).enabled);
}

void testTrackerAndFormatting()
{
  using namespace pianoirq::affinity;
  Tracker t{};
  t.reset();
  assert(!t.record(31u, 0u, 0u, 0u, false, 0u));  // invalid INTID
  assert(t.record(115u, 1u, 0x100ull, 0x100ull, true, 42u));
  assert(t.record(240u, 2u, 0x200ull, kGicdIrouterIrm, true, 9u));
  assert(t.updateCount(115u, 77u));
  assert(!t.updateCount(999u, 1u));
  assert(t.used == 2u);

  // Fill remaining capacity and verify overflow is rejected safely.
  for (uint32_t i = 0u; i < 14u; ++i) {
    assert(t.record(300u + i, i % 3u, sm8635IrouterForECluster(i % 3u), sm8635IrouterForECluster(i % 3u), true, i));
  }
  assert(t.used == Tracker::kMaxRecords);
  assert(!t.record(500u, 0u, 0u, 0u, true, 0u));

  // Verify summary string format.
  char buf[2048] = {};
  const size_t n = formatSummaryWith(t, buf, sizeof buf, true, hostFmt);
  assert(n > 0u && n < sizeof buf);
  const std::string summary(buf, n);
  assert(summary.find("piano_irq_spread=1 attached=16\n") == 0u);
  assert(summary.find("spi=83 intid=115 name=mdss target_cpu=1 act_cpu=1 req=0x100 act=0x100 spread=1 count=77\n") !=
         std::string::npos);
  assert(summary.find("spi=208 intid=240 name=tlmm target_cpu=2 act_cpu=-1 req=0x200 act=0x80000000 spread=1 count=9\n") !=
         std::string::npos);

  char tbuf[2048] = {};
  const size_t tn = formatTableWith(tbuf, sizeof tbuf, hostFmt);
  assert(tn > 0u && tn < sizeof tbuf);
  const std::string table(tbuf, tn);
  assert(table.find("route spi=83 intid=115 name=mdss e_cpu=1 tag=2 irouter=0x100\n") != std::string::npos);
  assert(table.find("route spi=265 intid=297 name=ufs e_cpu=0 tag=1 irouter=0x0\n") != std::string::npos);
}

}  // namespace

int main()
{
  testIrouterOffsetsAndEncoding();
  testRoutingTableBalanceAndMembership();
  testSelectionSpreadAndFallback();
  testOverrideValidationAndWorkloopHint();
  testTrackerAndFormatting();
  std::puts("irq_affinity_host: all tests passed");
  return 0;
}
