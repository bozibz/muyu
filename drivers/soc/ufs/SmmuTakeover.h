// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/xuqian-git/UniXNU-erhai @ c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1, drivers/NativeUfs/SmmuTakeover.h
// Warm-reboot bank relocation ported from UniXNU/ShengUfs PR #18 (2fe240c, huanmeng).
// qian, 2026-10-23: NativeUfs: erhai UFS reads work (identity stage-1 SMMU context, Hibern8 exit)
// Plan before any SMMU write. Interface register facts: ARM SMMUv2.
#include "Muyu.h"
#if __has_include("SmmuAsid.h")
#include "SmmuAsid.h"
#else
#include "../../common/smmu/SmmuAsid.h"
#endif
// Fixed ARM SMMUv2 context-bank / device page granule (4 KiB), independent of CPU VM page size
// (kept pinned at 4 KiB until TGran16 probing is completed on hardware).
constexpr unsigned kUfsIommuGranule = 4096u;
static_assert(kUfsIommuGranule == 4096u, "UFS SMMU granule must remain 4 KiB");
struct UfsSmmuPlan {
  unsigned slot = 0xffffffffU, bank = 0, pages = 0;
  uint32_t smr = 0, s2cr = 0;
  bool reuse = false; // The existing stream already selects this clean bypass bank: keep it.
  bool move = false;  // The stream's own entry is valid: set the bank up afresh, then point the entry at it.
  const char *error = nullptr;
};
// ARM SMMUv2 (IHI 0062D.c): with TCR2.AS=0 (8-bit ASID) and shared ASID space
// (ASIDPNE=0 on this apps SMMU), assign each stage-1 bank its own bank index.
static constexpr uint32_t ufsSmmuAsid(unsigned bank) { return bank & 0xffU; }
static constexpr uint32_t ufsSmmuTtbr0Hi(uint64_t tablePhys, unsigned bank)
{
  return (static_cast<uint32_t>(tablePhys >> 32) & 0xffffU) | (ufsSmmuAsid(bank) << 16);
}
static constexpr uint32_t ufsSmmuTtbr1Hi(unsigned bank) { return ufsSmmuAsid(bank) << 16; }
// ARM IHI 0062D.c sections 1.6 and 3.7: VA64=0 still rejects inputs above
// 32 bits with SCTLR.M=0. With VA64=1 the bypass range is bounded by all
// three hardware widths, not TCR2.PASize (which only limits translation).
static unsigned ufsSmmuAddressBits(unsigned code)
{
  switch (code) {
    case 0: return 32; case 1: return 36; case 2: return 40;
    case 3: return 42; case 4: return 44; case 5: return 48;
    default: return 0;
  }
}
// One attempt with a given context bank (counted from the top). The caller falls back to lower banks when this one is held by another stream.
// `movable`: when nonzero, our stream's own unmasked translating entry may be relocated off any valid bank (< banks, including ABL's active low stage-1 bank), or its exclusive leftover stage-1 bank be reset.
template <class Read>
static UfsSmmuPlan planUfsSmmuBank(uint16_t stream, uint64_t dma, uint64_t bytes, Read read, unsigned bankFromTop, unsigned movable = 0)
{
  UfsSmmuPlan p;
  uint32_t idr0 = read(0x20), idr2 = read(0x28);
  unsigned count = idr0 & 255;
  if (!(idr0 & (1U << 30)) || !(idr2 & (1U << 12))) {
    p.error = "SMMU AArch64 stage 1 unsupported"; return p;
  }
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    unsigned bits = ufsSmmuAddressBits((idr2 >> shift) & 15);
    if (!bits || !bytes || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) {
      p.error = "DMA exceeds SMMU address width"; return p;
    }
  }
  uint32_t idr1 = read(0x24);
  unsigned banks = idr1 & 255;
  p.pages = 1U << (((idr1 >> 28) & 7) + 1);
  if ((idr1 >> 31) || !count || p.pages > 128 || banks < 2 || banks > 128 ||
      (p.pages + banks) * kUfsIommuGranule > UFS_SMMU_SIZE) {
    p.error = "unsupported SMMU geometry"; return p;
  }
  if (count > 128) count = 128; // Firmware's reliably accessible groups only.
  if (bankFromTop >= banks - 1) {p.error = "no free context bank"; return p;}
  p.bank = banks - 1 - bankFromTop;
  unsigned matches = 0;
  for (unsigned i = 0; i < count; ++i) {
    uint32_t smr = read(0x800 + 4 * i);
    if (!(smr & 0x80000000U)) {
      if (!matches) p.slot = i;
      continue;
    }
    uint32_t s2cr = read(0xc00 + 4 * i);
    uint32_t mask = (smr >> 16) & 0x7fff;
    bool match = ((smr ^ stream) & 0xffff & ~mask) == 0;
    bool translates = ((s2cr >> 16) & 3) == 0;
    bool ourBank = translates && (s2cr & 255) == p.bank;
    bool canMove = movable != 0 && translates && (s2cr & 255) < banks;
    if (match) {
      ++matches;
      // Only a unique exact translating route on a valid context bank (< banks) may be relocated
      // to a clean successor bank (leaving the old bank untouched), or have its exclusive leftover
      // stage-1 bank reset in the movable pass.
      if (matches > 1 || mask || (!ourBank && !canMove)) {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
      p.reuse = ourBank; p.move = !ourBank; p.slot = i; p.smr = smr; p.s2cr = s2cr;
    } else if (ourBank) {
      p.slot = i; p.smr = smr; p.s2cr = s2cr;
      p.error = "reserved context bank already used"; return p;
    }
  }
  uint32_t sctlr = read((p.pages + p.bank) * kUfsIommuGranule);
  const bool leftover = p.reuse && (sctlr || p.s2cr != p.bank ||
                                    read(0x1000 + 4 * p.bank) != 0x10000 ||
                                    (read(0x1800 + 4 * p.bank) & ~1U));
  if (leftover && movable) {
    // Stage 1 of an earlier run on a bank that only our stopped stream uses (checked above): reset it.
    p.reuse = false; p.move = true;
  } else if ((sctlr & 1) || leftover) {
    p.error = "reserved context bank not bypass"; return p;
  }
  if (p.slot == 0xffffffffU) { p.error = "no free stream-match group"; return p; }
  if (sm8750smmu::smmuAsidInUse(p.pages, banks, p.bank, ufsSmmuAsid(p.bank), read)) {
    p.error = "ASID held by active S1 bank"; return p;
  }
  return p;
}

// The UFS stream's context bank: the top bank first (or startFromTop below it). A stream mapping left behind by an earlier run (or by another OS that used the SMMU before a
// warm reset) can still point another stream at that bank; rather than refuse to boot, the next banks down are tried, each held to the same checks
// (no other valid stream maps it, translation off). When pass 1 cannot reuse a clean bypass bank, pass 2 scans again with relocation enabled so our
// own stream's exact unmasked translating entry may be moved off any valid bank < banks (including ABL's active low stage-1 bank, leaving that old
// bank untouched) or have its exclusive leftover stage-1 bank reset. Other streams' banks and non-translating/masked/duplicate/out-of-range mappings
// stay refused and untouched.
template <class Read>
static UfsSmmuPlan planUfsSmmu(uint16_t stream, uint64_t dma, uint64_t bytes, Read read, unsigned startFromTop = 0)
{
  enum {kBankAttempts = 8};
  UfsSmmuPlan first = planUfsSmmuBank(stream, dma, bytes, read, startFromTop);
  if (!first.error) return first;
  // "conflicting" is retried too: our own stream may already sit on another bank from ABL or an earlier run.
  auto retryable = [](const char *e) {
    return !__builtin_strcmp(e, "reserved context bank already used") || !__builtin_strcmp(e, "reserved context bank not bypass") ||
           !__builtin_strcmp(e, "conflicting UFS stream mapping") || !__builtin_strcmp(e, "ASID held by active S1 bank");
  };
  if (!retryable(first.error)) return first;
  for (unsigned attempt = 1; attempt < kBankAttempts; ++attempt) {
    UfsSmmuPlan next = planUfsSmmuBank(stream, dma, bytes, read, startFromTop + attempt);
    if (!next.error) return next;
    if (!retryable(next.error)) break;
  }
  for (unsigned attempt = 0; attempt < kBankAttempts; ++attempt) {
    UfsSmmuPlan next = planUfsSmmuBank(stream, dma, bytes, read, startFromTop + attempt, 1U);
    if (!next.error) return next;
    if (!retryable(next.error)) break;
  }
  return first;
}

// The caller must first quiesce the UFS queue. The planner refuses other
// streams sharing this bank and enabled translation; the only context disabled
// here is one that our stopped stream alone used (a moved plan). Write callbacks
// must complete an MMIO barrier before return.
template <class Read, class Write>
static const char *prepareUfsContext(const UfsSmmuPlan &p, Read read, Write write)
{
  if (p.error) return p.error;
  unsigned cb = (p.pages + p.bank) * kUfsIommuGranule;
  if (!p.reuse) write(cb, 0);
  if (read(cb) != 0) return "SMMU bypass disable readback";
  // Set VA64 before exposing a newly allocated stream. Repair an exclusive
  // existing 32-bit bypass too; do not silently reuse the faulty state.
  if (read(0x1800 + 4 * p.bank) != 1) write(0x1800 + 4 * p.bank, 1);
  if (!p.reuse) write(0x1000 + 4 * p.bank, 0x10000);
  if (read(0x1800 + 4 * p.bank) != 1 || read(0x1000 + 4 * p.bank) != 0x10000 || read(cb) != 0)
    return "SMMU VA64 bypass readback";
  return nullptr;
}

// ARM SMMUv2 / Linux drivers/iommu/arm/arm-smmu/arm-smmu.c (arm_smmu_write_context_bank):
// Stage 1 with stage-2 bypass MemAttr=0xf (Normal WB) and BPSHCFG=3 (NSH) so stage-1
// Normal WB-RWA ISH PTEs are not overridden to Device-nGnRnE (bypass default MemAttr=0).
static constexpr uint32_t kSmmuCbarS1Coherent = (1U << 16) | (0xfU << 12) | (3U << 8);

template <class Read, class Write>
static const char *prepareUfsCoherentCbar(const UfsSmmuPlan &p, Read read, Write write)
{
  if (p.error) return p.error;
  const unsigned cb = (p.pages + p.bank) * kUfsIommuGranule;
  if (read(cb) & 1U) return "SMMU bank active before CBAR update";
  write(0x1000 + 4 * p.bank, kSmmuCbarS1Coherent);
  if (read(0x1000 + 4 * p.bank) != kSmmuCbarS1Coherent)
    return "SMMU coherent CBAR readback";
  return nullptr;
}

// Attach only after the new stage-1 table and context have been enabled.
template <class Read, class Write>
static const char *attachUfsStream(const UfsSmmuPlan &p, uint16_t stream, Read read, Write write)
{
  if (!p.reuse) {
    write(0xc00 + 4 * p.slot, p.bank);
    if (read(0xc00 + 4 * p.slot) != p.bank) return "SMMU stream context readback";
    if (!p.move && !p.smr) write(0x800 + 4 * p.slot, 0x80000000U | stream);
  }
  if (read(0x800 + 4 * p.slot) != (0x80000000U | stream) ||
      read(0xc00 + 4 * p.slot) != p.bank)
    return "SMMU stream mapping readback";
  return nullptr;
}
