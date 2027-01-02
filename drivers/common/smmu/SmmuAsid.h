// SPDX-License-Identifier: BSD-2-Clause-Patent
// Active stage-1 context bank ASID conflict check for ARM SMMUv2.
// Freestanding so kernel kexts, host tests, and EDK2 firmware share one check without pulling in XNU VM headers.
#pragma once
#if !defined(MDE_CPU_AARCH64) && !defined(EFIAPI)
#include <stdint.h>
#endif

namespace sm8750smmu {

// Scan all active stage-1 context banks (SCTLR.M=1 and CBAR.TYPE!=0) other than skipBank for a matching ASID
// in TTBR0_HI (cb + 0x24) or TTBR1_HI (cb + 0x2c), feeding each read register into mix for ownership fingerprinting.
template <class Read, class Mix>
bool smmuAsidInUse(unsigned pages, unsigned banks, unsigned skipBank, unsigned asid, Read rd, Mix mix)
{
  for (unsigned b = 0; b < banks; ++b) {
    if (b == skipBank) continue;
    const uint32_t cb = (pages + b) * 4096U, sctlr = rd(cb), cbar = rd(0x1000U + 4U * b);
    mix(sctlr);
    mix(cbar);
    if (!(sctlr & 1U) || !((cbar >> 16) & 3U)) continue;
    const uint32_t a = rd(cb + 0x24U), z = rd(cb + 0x2cU);
    mix(a);
    mix(z);
    if ((a >> 16) == asid || (z >> 16) == asid) return true;
  }
  return false;
}

template <class Read>
bool smmuAsidInUse(unsigned pages, unsigned banks, unsigned skipBank, unsigned asid, Read rd)
{
  return smmuAsidInUse(pages, banks, skipBank, asid, rd, [](uint32_t) {});
}

}  // namespace sm8750smmu
