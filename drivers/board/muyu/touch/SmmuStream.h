// SPDX-License-Identifier: BSD-2-Clause-Patent
// Programs QUPv3_0 SE4 (SID 0xa3) through a bypass context bank of the apps SMMU (ARM SMMUv2 / MMU-500
// programming model): translation off (SCTLR.M = 0), VA64 (CBA2R bit 0) so DMA above 4 GiB passes, and
// the stream's S2CR pointing at that bank.
//
// Derived from PianoDwc3/SmmuStream.h and UniXNU-sm8750-common kits/Sm8750Platform/SmmuTakeover.h,
// adding SMMU address-width validation against IDR2 and CBAR == 0x10000 verification when reusing an
// existing entry. Read(offset) / Write(offset, value) operate on offsets from the SMMU base; Write must
// not store from the zero register (wzr) because Qualcomm Gunyah EL2 traps apps-SMMU MMIO.
#ifndef MUYU_TOUCH_SMMU_STREAM_H
#define MUYU_TOUCH_SMMU_STREAM_H

#include <stdint.h>

namespace muyutouch {

struct SmmuPlan {
    unsigned groups = 0;
    unsigned banks = 0;
    unsigned pages = 0;
    unsigned slot = ~0u;
    unsigned bank = ~0u;
    bool reuse = false;      // the stream already has its own exact stream-match entry (slot)
    bool keep = false;       // that entry already bypasses (S2CR bypass, or bank with M = 0 and VA64)
    uint32_t smr = 0;
    uint32_t s2cr = 0;
    uint32_t sctlr = 0;
    uint32_t cbar = 0;
    uint32_t cba2r = 0;      // what the existing entry / its bank held
    const char *error = nullptr;
};

inline unsigned smmuAddressBits(unsigned code)
{
    switch (code) {
        case 0:
            return 32;
        case 1:
            return 36;
        case 2:
            return 40;
        case 3:
            return 42;
        case 4:
            return 44;
        case 5:
            return 48;
        default:
            return 0;
    }
}

template <class Read>
SmmuPlan planSmmuStream(uint16_t stream, uint64_t windowBytes, Read rd, uint64_t dmaPhys = 0, uint64_t dmaBytes = 0)
{
    SmmuPlan p;
    const uint32_t idr0 = rd(0x20);
    const uint32_t idr1 = rd(0x24);
    const uint32_t idr2 = rd(0x28);
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12))) {
        p.error = "no AArch64 stage 1 support";
        return p;
    }
    if (dmaBytes) {
        for (unsigned shift = 0; shift <= 8; shift += 4) {
            const unsigned bits = smmuAddressBits((idr2 >> shift) & 15u);
            if (!bits || dmaPhys >= (1ULL << bits) || dmaBytes > (1ULL << bits) - dmaPhys) {
                p.error = "DMA exceeds SMMU address width";
                return p;
            }
        }
    }
    p.groups = idr0 & 0xffu;
    if (p.groups > 128) {
        p.groups = 128;   // Qualcomm: groups above 128 do not behave architecturally
    }
    p.banks = idr1 & 0xffu;
    p.pages = 1u << (((idr1 >> 28) & 7u) + 1);
    if ((idr1 >> 31) || !p.groups || p.banks < 2 || p.banks > 128 || p.pages > 128 ||
        static_cast<uint64_t>(p.pages + p.banks) * 4096 > windowBytes) {
        p.error = "unsupported SMMU geometry";
        return p;
    }
    uint64_t used[2] = {0, 0};
    unsigned freeSlot = ~0u;
    unsigned matches = 0;
    for (unsigned i = 0; i < p.groups; ++i) {
        const uint32_t smr = rd(0x800 + 4 * i);
        if (!(smr & 0x80000000u)) {
            if (freeSlot == ~0u) {
                freeSlot = i;
            }
            continue;
        }
        const uint32_t s2cr = rd(0xc00 + 4 * i);
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        if (((s2cr >> 16) & 3u) == 0) {
            used[(s2cr & 127u) / 64] |= 1ull << ((s2cr & 127u) % 64);
        }
        if (((smr ^ stream) & 0x7fffu & ~mask) == 0) {
            ++matches;
            p.slot = i;
            p.smr = smr;
            p.s2cr = s2cr;
        }
    }
    if (matches > 1) {
        p.error = "the stream matches several stream-match groups";
        return p;
    }
    if (matches == 1) {
        if ((p.smr >> 16) & 0x7fffu) {
            p.error = "the stream sits in a masked stream-match group";
            return p;
        }
        p.reuse = true;
        const uint32_t type = (p.s2cr >> 16) & 3u;
        if (type == 1) {
            p.keep = true;
            return p;
        }
        if (type == 0) {
            const unsigned b = p.s2cr & 255u;
            if (b < p.banks) {
                p.sctlr = rd((p.pages + b) * 4096);
                p.cbar = rd(0x1000 + 4 * b);
                p.cba2r = rd(0x1800 + 4 * b);
                if (!(p.sctlr & 1u) && (p.cba2r & 1u) && p.cbar == 0x10000u) {
                    p.keep = true;
                    p.bank = b;
                    return p;
                }
            }
        }
    } else {
        if (freeSlot == ~0u) {
            p.error = "no free stream-match group";
            return p;
        }
        p.slot = freeSlot;
    }
    for (unsigned b = p.banks - 1; b-- > 0;) {   // banks - 2 down to 0
        if ((used[b / 64] >> (b % 64)) & 1u) {
            continue;
        }
        if (rd((p.pages + b) * 4096) & 1u) {   // translation enabled by someone
            continue;
        }
        p.bank = b;
        return p;
    }
    p.error = "no free context bank";
    return p;
}

// Returns nullptr on success, else what failed. Expired() bounds the TLB sync wait.
template <class Read, class Write, class Expired>
const char *applySmmuStream(const SmmuPlan &p, uint16_t stream, Read rd, Write wr, Expired expired)
{
    if (p.error) {
        return p.error;
    }
    if (p.keep) {
        return nullptr;
    }
    const uint32_t cb = (p.pages + p.bank) * 4096;
    wr(cb, 0);                                // SCTLR: translation off
    wr(0x1800 + 4 * p.bank, 1);               // CBA2R: VA64
    wr(0x1000 + 4 * p.bank, 0x10000);         // CBAR: stage 1 context, stage 2 bypass
    if (rd(cb) & 1u || rd(0x1800 + 4 * p.bank) != 1 || rd(0x1000 + 4 * p.bank) != 0x10000) {
        return "bypass bank readback";
    }
    wr(0xc00 + 4 * p.slot, p.bank);           // S2CR: translate through the bypass bank
    if ((rd(0xc00 + 4 * p.slot) & 0x300ffu) != p.bank) {
        return "stream context readback";
    }
    if (!p.reuse) {
        wr(0x800 + 4 * p.slot, 0x80000000u | stream);
    }
    if (rd(0x800 + 4 * p.slot) != (0x80000000u | stream)) {
        return "stream match readback";
    }
    wr(0x68, 0xffffffffu);                    // TLBIALLNSNH (mappings and tables kept)
    wr(0x70, 0xffffffffu);                    // sTLBGSYNC
    while (rd(0x74) & 1u) {                   // sTLBGSTATUS.GSACTIVE
        if (expired()) {
            return "TLB sync timeout";
        }
    }
    return nullptr;
}

}  // namespace muyutouch

#endif
