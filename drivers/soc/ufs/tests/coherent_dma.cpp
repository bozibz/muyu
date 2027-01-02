// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SMMU coherent CBAR upgrade (erhai 21140f7) and per-bank ASID
// planning/fallback in drivers/soc/ufs/SmmuTakeover.h (erhai a1ee076).
#include <cassert>
#include <cstdint>
#include <map>

#include "SmmuTakeover.h"

namespace {

struct FakeSmmu {
  std::map<uint32_t, uint32_t> regs;
  uint32_t overrideCbarReadback = 0;
  bool corruptCbarReadback = false;

  void initStandard (unsigned banks = 16, unsigned pages = 32)
  {
    regs.clear ();
    // IDR0: S1TS=1, NUMSMRG=32
    regs[0x20] = (1U << 30) | 32U;
    // IDR1: NUMPAGENDXB log2(pages)-1 -> pages = 1 << (n+1), NUMCB=banks
    unsigned p = 0;
    while ((1U << (p + 1)) < pages) ++p;
    regs[0x24] = (p << 28) | banks;
    // IDR2: PTFSv8_4k (bit 12), IAS/OAS/UBS = 1 (36-bit)
    regs[0x28] = (1U << 12) | 0x111U;
  }

  uint32_t read (uint32_t off) const
  {
    if (corruptCbarReadback && off >= 0x1000 && off < 0x1400) return overrideCbarReadback;
    auto it = regs.find (off);
    return it == regs.end () ? 0U : it->second;
  }
  void write (uint32_t off, uint32_t val) { regs[off] = val; }
};

void testCoherentCbarConstantAndUpgrade ()
{
  // Stage-1 (bit 16) | MemAttr=0xf Normal WB (bits 15:12) | BPSHCFG=3 NSH (bits 9:8).
  assert (kSmmuCbarS1Coherent == 0x1f300U);

  FakeSmmu smmu;
  smmu.initStandard (16, 32);
  const UfsSmmuPlan plan = planUfsSmmu (kUfsStream, 0x80000000ULL, 0x100000ULL,
                                        [&] (uint32_t off) { return smmu.read (off); });
  assert (!plan.error);
  assert (plan.bank == 15);
  assert (prepareUfsContext (plan,
                             [&] (uint32_t off) { return smmu.read (off); },
                             [&] (uint32_t off, uint32_t v) { smmu.write (off, v); }) == nullptr);
  assert (smmu.read (0x1000 + 4 * plan.bank) == 0x10000U);

  assert (prepareUfsCoherentCbar (plan,
                                  [&] (uint32_t off) { return smmu.read (off); },
                                  [&] (uint32_t off, uint32_t v) { smmu.write (off, v); }) == nullptr);
  assert (smmu.read (0x1000 + 4 * plan.bank) == 0x1f300U);
}

void testCoherentCbarRejectsActiveBankAndBadReadback ()
{
  FakeSmmu smmu;
  smmu.initStandard (16, 32);
  const UfsSmmuPlan plan = planUfsSmmu (kUfsStream, 0x80000000ULL, 0x100000ULL,
                                        [&] (uint32_t off) { return smmu.read (off); });
  assert (!plan.error);
  const unsigned cb = (plan.pages + plan.bank) * kUfsIommuGranule;
  smmu.write (cb, 0x67U);  // bank active
  assert (prepareUfsCoherentCbar (plan,
                                  [&] (uint32_t off) { return smmu.read (off); },
                                  [&] (uint32_t off, uint32_t v) { smmu.write (off, v); }) != nullptr);

  smmu.write (cb, 0x0U);
  smmu.corruptCbarReadback = true;
  smmu.overrideCbarReadback = 0x10000U;
  assert (prepareUfsCoherentCbar (plan,
                                  [&] (uint32_t off) { return smmu.read (off); },
                                  [&] (uint32_t off, uint32_t v) { smmu.write (off, v); }) != nullptr);
}

void testAsidPackingAndFallback ()
{
  assert (ufsSmmuAsid (15) == 15U);
  assert (ufsSmmuAsid (0x107) == 0x07U);
  assert (ufsSmmuTtbr0Hi (0x0009abcd00001000ULL, 15) == ((15U << 16) | 0xabcdU));
  assert (ufsSmmuTtbr1Hi (15) == (15U << 16));

  FakeSmmu smmu;
  smmu.initStandard (16, 32);
  // Active S1 bank 0 holds ASID 15 (colliding with top bank 15).
  const unsigned cb0 = 32 * kUfsIommuGranule;
  smmu.write (cb0, 0x67U);
  smmu.write (0x1000, 0x10000U);
  smmu.write (cb0 + 0x24U, 15U << 16);
  const UfsSmmuPlan plan = planUfsSmmu (kUfsStream, 0x80000000ULL, 0x100000ULL,
                                        [&] (uint32_t off) { return smmu.read (off); });
  assert (!plan.error);
  assert (plan.bank == 14);  // fell back past colliding ASID 15

  // Saturate all 8 retry attempts (banks 15..8) with ASID collisions.
  for (unsigned b = 8; b <= 14; ++b) {
    const unsigned holder = b - 8;
    const unsigned cb = (32 + holder) * kUfsIommuGranule;
    smmu.write (cb, 0x67U);
    smmu.write (0x1000 + 4 * holder, 0x1f300U);
    smmu.write (cb + 0x2cU, b << 16);
  }
  const UfsSmmuPlan exhausted = planUfsSmmu (kUfsStream, 0x80000000ULL, 0x100000ULL,
                                             [&] (uint32_t off) { return smmu.read (off); });
  assert (exhausted.error != nullptr);
}

}  // namespace

int main ()
{
  testCoherentCbarConstantAndUpgrade ();
  testCoherentCbarRejectsActiveBankAndBadReadback ();
  testAsidPackingAndFallback ();
  return 0;
}
