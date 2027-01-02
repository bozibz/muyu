// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dedicated host unit test for drivers/common/smmu/SmmuAsid.h (per U2 review note).
// Verifies active stage-1 ASID collision detection, inactive/bypass skipping,
// TTBR0_HI/TTBR1_HI bit-field masking, skipBank exclusion, and mix fingerprinting.
#include <cassert>
#include <cstdint>
#include <map>
#include <vector>

#include "SmmuAsid.h"

namespace {

struct FakeSmmu {
  std::map<uint32_t, uint32_t> regs;
  std::vector<uint32_t> readOffsets;

  void set (uint32_t off, uint32_t val) { regs[off] = val; }
  uint32_t read (uint32_t off)
  {
    readOffsets.push_back (off);
    auto it = regs.find (off);
    return it == regs.end () ? 0U : it->second;
  }
};

constexpr unsigned kPages = 64;
constexpr unsigned kBanks = 8;

uint32_t cbBase (unsigned pages, unsigned bank)
{
  return (pages + bank) * 4096U;
}

uint32_t cbarOff (unsigned bank)
{
  return 0x1000U + 4U * bank;
}

void setBank (FakeSmmu &smmu, unsigned pages, unsigned bank, uint32_t sctlr, uint32_t cbar,
              uint32_t ttbr0Hi, uint32_t ttbr1Hi)
{
  const uint32_t cb = cbBase (pages, bank);
  smmu.set (cb, sctlr);
  smmu.set (cbarOff (bank), cbar);
  smmu.set (cb + 0x24U, ttbr0Hi);
  smmu.set (cb + 0x2cU, ttbr1Hi);
}

void testNoCollisionWhenEmpty ()
{
  FakeSmmu smmu;
  std::vector<uint32_t> mixed;
  const bool inUse = sm8750smmu::smmuAsidInUse (
    kPages, kBanks, 7, 7,
    [&] (uint32_t off) { return smmu.read (off); },
    [&] (uint32_t v) { mixed.push_back (v); });
  assert (!inUse);
  // Only banks 0..6 are visited; each is inactive so only SCTLR and CBAR are read (no TTBR reads).
  assert (smmu.readOffsets.size () == (kBanks - 1) * 2);
  assert (mixed.size () == (kBanks - 1) * 2);
}

void testSkipBankIgnored ()
{
  FakeSmmu smmu;
  // Bank 5 itself is active stage-1 with ASID 5; skipping bank 5 must not report a conflict.
  setBank (smmu, kPages, 5, 0x67U, 1U << 16, (5U << 16) | 0x0008U, (5U << 16));
  const bool inUse = sm8750smmu::smmuAsidInUse (
    kPages, kBanks, 5, 5, [&] (uint32_t off) { return smmu.read (off); });
  assert (!inUse);
  for (uint32_t off : smmu.readOffsets) {
    assert (off != cbBase (kPages, 5));
    assert (off != cbarOff (5));
  }
}

void testTtbr0AndTtbr1Collisions ()
{
  for (unsigned cbarType = 1; cbarType <= 3; ++cbarType) {
    // Collision on TTBR0_HI with non-zero upper PA bits in low 16 bits.
    {
      FakeSmmu smmu;
      setBank (smmu, kPages, 2, 0x1U, cbarType << 16, (0x42U << 16) | 0x0abcU, (0x01U << 16));
      assert (sm8750smmu::smmuAsidInUse (
        kPages, kBanks, 7, 0x42U, [&] (uint32_t off) { return smmu.read (off); }));
      // Low 16 bits (PA) must not match ASID comparison.
      assert (!sm8750smmu::smmuAsidInUse (
        kPages, kBanks, 7, 0x0abcU, [&] (uint32_t off) { return smmu.read (off); }));
    }
    // Collision on TTBR1_HI only.
    {
      FakeSmmu smmu;
      setBank (smmu, kPages, 3, 0x67U, cbarType << 16, (0x11U << 16) | 0x0002U, (0xfeU << 16) | 0x00ffU);
      assert (sm8750smmu::smmuAsidInUse (
        kPages, kBanks, 7, 0xfeU, [&] (uint32_t off) { return smmu.read (off); }));
      assert (!sm8750smmu::smmuAsidInUse (
        kPages, kBanks, 7, 0x00ffU, [&] (uint32_t off) { return smmu.read (off); }));
    }
  }
}

void testInactiveAndBypassBanksIgnored ()
{
  FakeSmmu smmu;
  // Bank 1: stage-1 CBAR type, but SCTLR.M = 0 (translation disabled).
  setBank (smmu, kPages, 1, 0x66U, 1U << 16, 7U << 16, 7U << 16);
  // Bank 2: SCTLR.M = 1, but CBAR.TYPE = 0 (stage-2 translation, not stage-1).
  setBank (smmu, kPages, 2, 0x67U, 0x0000U, 7U << 16, 7U << 16);
  // Bank 3: SCTLR.M = 1, CBAR.TYPE = 0 with non-zero MemAttr/BPSHCFG (0x0f300).
  setBank (smmu, kPages, 3, 0x67U, 0x0f300U, 7U << 16, 7U << 16);
  assert (!sm8750smmu::smmuAsidInUse (
    kPages, kBanks, 7, 7U, [&] (uint32_t off) { return smmu.read (off); }));
  // Verify TTBR0_HI/TTBR1_HI were never read for banks 1, 2, or 3.
  for (unsigned b : { 1U, 2U, 3U }) {
    const uint32_t t0 = cbBase (kPages, b) + 0x24U;
    const uint32_t t1 = cbBase (kPages, b) + 0x2cU;
    for (uint32_t off : smmu.readOffsets) {
      assert (off != t0 && off != t1);
    }
  }
}

void testMixFingerprintOrderAndBoundaryAsids ()
{
  // ASID 0 collision on an active S1 bank.
  {
    FakeSmmu smmu;
    std::vector<uint32_t> mixed;
    setBank (smmu, 32, 0, 0x1U, 0x1f300U, 0x0009U, 0x0000U);  // ASID 0, PA hi 9
    setBank (smmu, 32, 1, 0x67U, 0x10000U, 0x00020001U, 0x00020000U);
    const bool inUse = sm8750smmu::smmuAsidInUse (
      32, 4, 3, 0U,
      [&] (uint32_t off) { return smmu.read (off); },
      [&] (uint32_t v) { mixed.push_back (v); });
    assert (inUse);
    // Short-circuits on bank 0 after mixing sctlr, cbar, ttbr0_hi, ttbr1_hi.
    assert (mixed.size () == 4);
    assert (mixed[0] == 0x1U);
    assert (mixed[1] == 0x1f300U);
    assert (mixed[2] == 0x0009U);
    assert (mixed[3] == 0x0000U);
  }
  // ASID 255 collision on bank 2 with non-zero banks skipped first.
  {
    FakeSmmu smmu;
    std::vector<uint32_t> mixed;
    setBank (smmu, 16, 0, 0x0U, 0x0U, 0xff0000U, 0xff0000U);          // inactive: 2 mixes
    setBank (smmu, 16, 1, 0x67U, 0x10000U, 0x010005U, 0x020000U);     // active, no match: 4 mixes
    setBank (smmu, 16, 2, 0x67U, 0x30000U, 0x030000U, 0x00ff0007U);   // active, TTBR1 match: 4 mixes
    const bool inUse = sm8750smmu::smmuAsidInUse (
      16, 5, 4, 255U,
      [&] (uint32_t off) { return smmu.read (off); },
      [&] (uint32_t v) { mixed.push_back (v); });
    assert (inUse);
    assert (mixed.size () == 10);
    assert (mixed[9] == 0x00ff0007U);
  }
}

void testZeroBanksAndFullRange ()
{
  FakeSmmu smmu;
  assert (!sm8750smmu::smmuAsidInUse (64, 0, 0, 0, [&] (uint32_t off) { return smmu.read (off); }));
  assert (smmu.readOffsets.empty ());
}

}  // namespace

int main ()
{
  testNoCollisionWhenEmpty ();
  testSkipBankIgnored ();
  testTtbr0AndTtbr1Collisions ();
  testInactiveAndBypassBanksIgnored ();
  testMixFingerprintOrderAndBoundaryAsids ();
  testZeroBanksAndFullRange ();
  return 0;
}
