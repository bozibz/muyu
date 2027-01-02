// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stream selection and bank register setup follow xuqian-git/UniXNU-erhai
// c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1, drivers/NativeUfs/NativeUfs.cpp.
// Reference: qcom/arm-smmu in linux-sm8750 at 658c139dd9f3f51acd019545febb65f7a7956be2.
using uint16_t = __UINT16_TYPE__;
using uint32_t = __UINT32_TYPE__;
using uint64_t = __UINT64_TYPE__;
extern "C" {
#include <Library/BaseLib.h>
}
// The shared planner uses the C library builtin for its diagnostic strings.
#define __builtin_strcmp AsciiStrCmp
#include "SmmuTakeover.h"
#undef __builtin_strcmp

static uint32_t readReg(unsigned offset)
{
    return *reinterpret_cast<volatile uint32_t *>(UFS_SMMU_BASE + offset);
}
static void writeReg(unsigned offset, uint32_t value)
{
    // Qualcomm Gunyah EL2 traps apps-SMMU MMIO and rejects stores from wzr (Rt=31).
    register uint32_t v asm("w9") = value;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(UFS_SMMU_BASE + offset) : "memory");
}

// NativeUfs installs its own tables in this exclusive context after handoff.
static unsigned activeContext;

extern "C" const char *UfsReleaseContext()
{
    if (!activeContext) return nullptr;
    // The transfer list is stopped and both doorbells are empty. Leave the
    // exact stream match in place for planUfsSmmuBank()'s reuse path.
    writeReg(activeContext, 0);
    if (readReg(activeContext) != 0) return "SMMU context disable readback";
    activeContext = 0;
    return nullptr;
}

extern "C" const char *UfsAttachStream(uint64_t *tables, uint64_t dma, unsigned pages)
{
    UfsSmmuPlan plan = planUfsSmmu(kUfsStream, dma, pages * 4096, readReg);
    if (plan.error) return plan.error;
    const auto id = readReg(0x28);
    const unsigned inputBits = ufsSmmuAddressBits(id & 15);
    if (inputBits < 32 || inputBits > 39 || pages > 512) return "SMMU geometry";
    // A 36-bit walk on this board can start at L0. Both root forms map only
    // the allocated DMA pages at IOVA 1 GiB, with no inherited translations.
    const auto table = reinterpret_cast<uint64_t>(tables);
    tables[0] = (table + 4096) | 3;
    tables[1] = tables[512 + 1] = (table + 8192) | 3;
    tables[1024] = (table + 12288) | 3;
    for (unsigned i = 0; i < pages; ++i)
        tables[1536 + i] = (dma + i * 4096) | 0x743ULL | (3ULL << 53);
    for (unsigned i = 0; i < 16384; i += 64)
        __asm__ volatile("dc cvac, %0" :: "r"(table+i) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    const unsigned cb = (plan.pages + plan.bank) * 4096;
    const char *err = prepareUfsContext(plan, readReg, writeReg);
    if (err) return err;
    auto put = [cb](unsigned reg, uint32_t v) { writeReg(cb + reg, v); };
    put(0x10, ((id >> 4) & 7) | (7U << 15));
    put(0x20, uint32_t(table)); put(0x24, ufsSmmuTtbr0Hi(table, plan.bank));
    put(0x28, 0); put(0x2c, ufsSmmuTtbr1Hi(plan.bank));
    put(0x30, (64-inputBits) | (1U<<8) | (1U<<10) | (3U<<12) | (1U<<23));
    put(0x34, 0); put(0x38, 0x0444ff); put(0x3c, 0);
    put(0x58, readReg(cb + 0x58));
    put(0x618, ~0U); put(0x7f0, ~0U);
    unsigned attempts = 100000;
    while ((readReg(cb + 0x7f4) & 1) && --attempts) {}
    if (!attempts) return "SMMU TLB sync";
    put(0, 0x67);
    activeContext = cb;
    if (readReg(cb) != 0x67) return "SMMU table enable";
    return attachUfsStream(plan, kUfsStream, readReg, writeReg);
}
