// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for warm-reboot SMMU bank relocation in drivers/soc/ufs/SmmuTakeover.h
// (ported from UniXNU/ShengUfs PR #18 2fe240c, huanmeng).
#include <array>
#include <cassert>
#include <cstdint>

#include "SmmuTakeover.h"

int main ()
{
  constexpr unsigned kBanks = 70;
  constexpr unsigned kPages = 128;
  std::array<uint32_t, ((kPages + kBanks) * 4096) / 4> r {};

  auto reset = [&] () {
    r.fill (0);
    r[0x20 / 4] = (1U << 30) | 128U;  // IDR0: S1TS, 128 SMRGs
    r[0x24 / 4] = (6U << 28) | kBanks;  // IDR1: 128 global pages, 70 banks
    r[0x28 / 4] = (1U << 12) | 0x111U;  // IDR2: PTFSv8_4k, 36-bit IAS/OAS/UBS
  };
  auto leave = [&] (unsigned group, unsigned stream, unsigned bank, uint32_t sctlr, uint32_t cbar = 0x10000U) {
    r[(0x800 + 4 * group) / 4] = 0x80000000U | stream;
    r[(0xc00 + 4 * group) / 4] = bank;
    r[(0x1000 + 4 * bank) / 4] = cbar;
    r[(0x1800 + 4 * bank) / 4] = 1U;
    r[(kPages + bank) * 4096 / 4] = sctlr;
  };
  auto rd = [&] (unsigned at) { return r.at (at / 4); };
  auto settles = [&] (unsigned group, unsigned bank, unsigned startFromTop = 1) {
    const UfsSmmuPlan m = planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, startFromTop);
    if (m.error || m.slot != group || m.bank != bank) return false;
    bool ordered = true;
    auto wr = [&] (unsigned at, uint32_t v) {
      // The stream reaches the bank only once the bank is a 64-bit bypass.
      if (at == 0xc00 + 4 * group) {
        ordered = rd (0x1800 + 4 * bank) == 1 && rd (0x1000 + 4 * bank) == 0x10000 && rd ((kPages + bank) * 4096) == 0;
      }
      r.at (at / 4) = v;
    };
    const char *e = prepareUfsContext (m, rd, wr);
    if (!e) e = attachUfsStream (m, kUfsStream, rd, wr);
    return !e && ordered && rd (0x800 + 4 * group) == (0x80000000U | kUfsStream) &&
           rd (0xc00 + 4 * group) == bank && rd ((kPages + bank) * 4096) == 0;
  };

  // Top bank left by an earlier run that searched from the top: moves stream 0x60 to dedicated bank 68, leaves 69 alone.
  reset ();
  leave (5, kUfsStream, 69, 0);
  assert (settles (5, 68, 1));
  assert (rd ((kPages + 69) * 4096) == 0 && rd (0x1000 + 4 * 69) == 0x10000);

  // Shared with another stream on top bank: stream 0x60 moves, other stream stays untouched.
  reset ();
  leave (5, kUfsStream, 69, 0);
  leave (6, 0x1c00, 69, 0);
  assert (settles (5, 68, 1));
  assert (rd (0xc00 + 4 * 6) == 69);

  // Our own bank with stage-1 coherent DMA (CBAR=0x1f300, SCTLR=0x67) still on after warm reboot: reset cleanly.
  reset ();
  leave (5, kUfsStream, 68, 0x67, kSmmuCbarS1Coherent);
  assert (settles (5, 68, 1));

  // Same with startFromTop=0 (muyu default): top bank 69 left active with coherent CBAR while lower 7 banks busy -> resets 69.
  reset ();
  leave (5, kUfsStream, 69, 0x67, kSmmuCbarS1Coherent);
  for (unsigned k = 0; k < 7; ++k) leave (10 + k, 0x100 + k, 68 - k, 1);
  assert (settles (5, 69, 0));

  // Lower managed bank of ours with stage-1 still on: reset to dedicated bank.
  reset ();
  leave (5, kUfsStream, 66, 0x61);
  assert (settles (5, 68, 1));

  // Dedicated bank taken by another stream: falls through to next bank down.
  reset ();
  leave (5, kUfsStream, 69, 0);
  leave (6, 0x61, 68, 0);
  assert (settles (5, 67, 1));

  // Clean bypass on dedicated bank: reused in place without moving.
  reset ();
  leave (5, kUfsStream, 68, 0);
  {
    const UfsSmmuPlan p = planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 1);
    assert (!p.error && p.reuse && !p.move && p.bank == 68);
  }
  // Clean bypass on a lower bank inside the scan window (startFromTop=0): pass 1 still reuses in place.
  reset ();
  leave (5, kUfsStream, 67, 0);
  {
    const UfsSmmuPlan p = planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 0);
    assert (!p.error && p.reuse && !p.move && p.bank == 67);
  }

  // ABL cold-boot active stage-1 low banks (< 62: e.g. 0, 5, 40) MUST relocate on pass 2 (movable > 0)
  // to the top clean bank while leaving ABL's old low bank completely untouched.
  for (unsigned ablBank : {0U, 1U, 5U, 40U}) {
    reset ();
    leave (5, kUfsStream, ablBank, 0x67U, 0x10000U);
    // Pass 1 alone (movable=0) refuses without modifying anything.
    assert (planUfsSmmuBank (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 0, 0).error != nullptr);
    // Pass 2 (movable > 0) via planUfsSmmu relocates stream 0x60 to top bank 69 (startFromTop=0) or 68 (startFromTop=1).
    assert (settles (5, 69, 0));
    assert (rd ((kPages + ablBank) * 4096) == 0x67U);
    assert (rd (0x1000 + 4 * ablBank) == 0x10000U);

    reset ();
    leave (5, kUfsStream, ablBank, 0x67U, 0x10000U);
    leave (6, 0x1c00U, ablBank, 0x67U, 0x10000U);  // Another stream shares ABL's low bank.
    assert (settles (5, 68, 1));
    assert (rd (0xc00 + 4 * 6) == ablBank);
    assert (rd ((kPages + ablBank) * 4096) == 0x67U);
  }

  // ABL active low bank holding ASID 69 (colliding with top bank 69): falls back cleanly to bank 68.
  reset ();
  leave (5, kUfsStream, 5, 0x67U, 0x10000U);
  r[((kPages + 5) * 4096 + 0x24U) / 4] = 69U << 16;
  assert (settles (5, 68, 0));
  assert (rd ((kPages + 5) * 4096) == 0x67U);

  // Exclusive bank with non-zero S2CR attribute bits (still TYPE=0 translating): resets S2CR cleanly on pass 2.
  reset ();
  leave (5, kUfsStream, 69, 0);
  r[(0xc00 + 4 * 5) / 4] = 0x300U | 69U;
  assert (settles (5, 69, 0));

  // Fail-closed: non-translating S2CR (TYPE=1 bypass, TYPE=2 fault, TYPE=3 reserved) on low or top banks.
  for (uint32_t badType : {1U, 2U, 3U}) {
    for (unsigned bank : {0U, 5U, 69U}) {
      reset ();
      leave (5, kUfsStream, bank, 0);
      r[(0xc00 + 4 * 5) / 4] = (badType << 16) | bank;
      assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 0).error != nullptr);
      assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 1).error != nullptr);
    }
  }

  // Fail-closed: out-of-range context bank index (CBNDX >= banks).
  for (unsigned badBank : {kBanks, 255U}) {
    reset ();
    r[(0x800 + 4 * 5) / 4] = 0x80000000U | kUfsStream;
    r[(0xc00 + 4 * 5) / 4] = badBank;
    assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 0).error != nullptr);
    assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 1).error != nullptr);
  }

  // Fail-closed: masked SMR or duplicate SMR (on low or top banks).
  reset ();
  leave (5, kUfsStream, 69, 0);
  r[(0x800 + 4 * 5) / 4] |= 1U << 16;
  assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 0).error != nullptr);
  assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 1).error != nullptr);
  reset ();
  leave (5, kUfsStream, 5, 0x67U);
  r[(0x800 + 4 * 5) / 4] |= 1U << 16;
  assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 0).error != nullptr);
  reset ();
  leave (5, kUfsStream, 69, 0);
  leave (6, kUfsStream, 69, 0);
  assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 1).error != nullptr);
  reset ();
  leave (5, kUfsStream, 5, 0x67U);
  leave (6, kUfsStream, 40, 0x67U);
  assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 0).error != nullptr);

  // Active stage-1 banks owned by other streams are never reset.
  reset ();
  leave (5, kUfsStream, 69, 0);
  for (unsigned k = 0; k < 8; ++k) leave (10 + k, 0x100 + k, 68 - k, 1);
  assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 1).error != nullptr);
  for (unsigned k = 0; k < 8; ++k) assert (rd ((kPages + 68 - k) * 4096) == 1);

  // Same when ABL left UFS on a low bank and all 8 top candidate banks are held by other active streams.
  reset ();
  leave (5, kUfsStream, 5, 0x67U);
  for (unsigned k = 0; k < 8; ++k) leave (10 + k, 0x100 + k, 69 - k, 1);
  assert (planUfsSmmu (kUfsStream, 0x8cb5e9000ULL, 0x22000, rd, 0).error != nullptr);
  for (unsigned k = 0; k < 8; ++k) assert (rd ((kPages + 69 - k) * 4096) == 1);
  assert (rd ((kPages + 5) * 4096) == 0x67U);

  return 0;
}
