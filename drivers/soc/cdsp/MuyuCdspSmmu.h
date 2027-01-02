/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MuyuCdspSmmu.h: Clean-room compute context-bank 32-bit IOVA range allocator
 * and DMA coherency policy for SM8635 ("muyu") CDSP FastRPC.
 *
 * Coherency defaults to NON-COHERENT (explicit CPU cache clean/invalidate)
 * until the live device FDT confirms `dma-coherent` on each compute CB.
 */
#ifndef MUYU_CDSP_SMMU_H
#define MUYU_CDSP_SMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "MuyuCdspBoard.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUYU_CDSP_IOVA_MAX_SLOTS    64u
#define MUYU_CDSP_IOVA_PAGE_SIZE    4096u
#define MUYU_CDSP_IOVA_BLOCK_SIZE   0x200000u /* 2 MiB L2 block alignment */

/* SMMUv2 CBn_FSR: FORMAT[10:9] describes the translation regime.
 * Match ArmSmmu4KProgram.c FSR_FAULT for status and write-one-to-clear. */
#define MUYU_CDSP_SMMU_FSR_FAULT 0xc00001feu

static inline bool muyu_cdsp_smmu_fsr_has_fault(uint32_t fsr)
{
    return (fsr & MUYU_CDSP_SMMU_FSR_FAULT) != 0u;
}

static inline uint32_t muyu_cdsp_smmu_fsr_clear_mask(void)
{
    return MUYU_CDSP_SMMU_FSR_FAULT;
}

/* ARMv8 Stage-1 PTE attribute templates for coherent vs non-coherent CBs */
#define MUYU_CDSP_PTE_VALID_PAGE    0x3ULL
#define MUYU_CDSP_PTE_VALID_BLOCK   0x1ULL
#define MUYU_CDSP_PTE_AF_AP_RW      ((1ULL << 10) | (1ULL << 6)) /* AF=1, AP=RW_EL1/0 */
#define MUYU_CDSP_PTE_SH_INNER      (3ULL << 8)                  /* Inner Shareable */
#define MUYU_CDSP_PTE_SH_NONE       (0ULL << 8)                  /* Non-Shareable */
#define MUYU_CDSP_PTE_MAIR_WB_IDX   (0ULL << 2)                  /* MAIR[0] = WB-RWA */
#define MUYU_CDSP_PTE_MAIR_NC_IDX   (1ULL << 2)                  /* MAIR[1] = Normal-NC */

#define MUYU_CDSP_PTE_PAGE_COHERENT \
    (MUYU_CDSP_PTE_AF_AP_RW | MUYU_CDSP_PTE_SH_INNER | MUYU_CDSP_PTE_MAIR_WB_IDX | MUYU_CDSP_PTE_VALID_PAGE)
#define MUYU_CDSP_PTE_PAGE_NONCOHERENT \
    (MUYU_CDSP_PTE_AF_AP_RW | MUYU_CDSP_PTE_SH_NONE | MUYU_CDSP_PTE_MAIR_NC_IDX | MUYU_CDSP_PTE_VALID_PAGE)

typedef enum {
    MuyuCdspDmaNonCoherent = 0u, /* Default fail-safe until FDT verified */
    MuyuCdspDmaCoherent    = 1u, /* Only when FDT confirms dma-coherent */
} MuyuCdspDmaCoherency;

typedef enum {
    MuyuCdspDmaToDevice      = 1u,
    MuyuCdspDmaFromDevice    = 2u,
    MuyuCdspDmaBidirectional = 3u,
} MuyuCdspDmaDirection;

typedef struct {
    uint8_t clean_before_dsp;
    uint8_t invalidate_after_dsp;
} MuyuCdspCacheOps;

static inline MuyuCdspCacheOps muyu_cdsp_dma_cache_ops(MuyuCdspDmaCoherency coherency,
                                                       MuyuCdspDmaDirection dir)
{
    MuyuCdspCacheOps ops = { 0u, 0u };
    if (coherency == MuyuCdspDmaCoherent) {
        return ops;
    }
    if (dir == MuyuCdspDmaToDevice || dir == MuyuCdspDmaBidirectional) {
        ops.clean_before_dsp = 1u;
    }
    if (dir == MuyuCdspDmaFromDevice || dir == MuyuCdspDmaBidirectional) {
        ops.invalidate_after_dsp = 1u;
    }
    return ops;
}

static inline uint64_t muyu_cdsp_smmu_page_attr(MuyuCdspDmaCoherency coherency)
{
    return (coherency == MuyuCdspDmaCoherent)
         ? MUYU_CDSP_PTE_PAGE_COHERENT
         : MUYU_CDSP_PTE_PAGE_NONCOHERENT;
}

static inline uint64_t muyu_cdsp_smmu_compose_dsp_iova(uint32_t cb_reg, uint32_t iova32)
{
    return ((uint64_t)cb_reg << 32) | (uint64_t)iova32;
}

static inline uint32_t muyu_cdsp_iova_align_up(uint32_t v, uint32_t align)
{
    if (align == 0u || (align & (align - 1u)) != 0u) return 0u;
    if (v > (UINT32_MAX - (align - 1u))) return 0u;
    return (v + (align - 1u)) & ~(align - 1u);
}

typedef struct {
    uint32_t start;
    uint32_t size;
    uint8_t  used;
    uint8_t  reserved[3];
} MuyuCdspIovaSlot;

typedef struct {
    uint32_t         base;
    uint32_t         limit;       /* exclusive upper bound; 0 means uninitialized */
    uint32_t         active_count;
    uint64_t         active_bytes;
    MuyuCdspIovaSlot slots[MUYU_CDSP_IOVA_MAX_SLOTS];
} MuyuCdspIovaAlloc;

/*
 * Initialize a 32-bit IOVA window [base, base + size).
 * Fails closed (leaves limit == 0) on unaligned or overflowing windows.
 */
static inline bool muyu_cdsp_iova_init(MuyuCdspIovaAlloc *a, uint32_t base, uint32_t size)
{
    if (!a) return false;
    uint8_t *p = (uint8_t *)a;
    for (size_t i = 0u; i < sizeof(*a); ++i) p[i] = 0u;

    if (base == 0u || size == 0u) return false;
    if ((base & (MUYU_CDSP_IOVA_PAGE_SIZE - 1u)) != 0u) return false;
    if ((size & (MUYU_CDSP_IOVA_PAGE_SIZE - 1u)) != 0u) return false;
    if ((uint64_t)base + (uint64_t)size > 0xFFFFFFFFULL) return false;

    a->base  = base;
    a->limit = base + size;
    return true;
}

static inline bool muyu_cdsp_iova_overlaps(const MuyuCdspIovaAlloc *a,
                                           uint32_t start, uint32_t size)
{
    if (!a || size == 0u || start > (UINT32_MAX - size)) return true;
    const uint32_t end = start + size;
    for (uint32_t i = 0u; i < MUYU_CDSP_IOVA_MAX_SLOTS; ++i) {
        if (!a->slots[i].used) continue;
        const uint32_t s0 = a->slots[i].start;
        const uint32_t s1 = s0 + a->slots[i].size;
        if (start < s1 && end > s0) return true;
    }
    return false;
}

/*
 * Reserve an explicit IOVA range [start, start + aligned_size).
 * Rejects unaligned, out-of-window, or overlapping ranges.
 */
static inline bool muyu_cdsp_iova_reserve(MuyuCdspIovaAlloc *a,
                                          uint32_t start, uint32_t size)
{
    if (!a || a->limit <= a->base || size == 0u) return false;
    if ((start & (MUYU_CDSP_IOVA_PAGE_SIZE - 1u)) != 0u) return false;
    const uint32_t sz = muyu_cdsp_iova_align_up(size, MUYU_CDSP_IOVA_PAGE_SIZE);
    if (sz == 0u) return false;
    if (start < a->base || start > a->limit || sz > (a->limit - start)) return false;
    if (muyu_cdsp_iova_overlaps(a, start, sz)) return false;

    int free_idx = -1;
    for (uint32_t i = 0u; i < MUYU_CDSP_IOVA_MAX_SLOTS; ++i) {
        if (!a->slots[i].used) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0) return false;

    a->slots[free_idx].start = start;
    a->slots[free_idx].size  = sz;
    a->slots[free_idx].used  = 1u;
    a->active_count++;
    a->active_bytes += (uint64_t)sz;
    return true;
}

/*
 * Allocate a non-overlapping, power-of-two aligned 32-bit IOVA range.
 * Returns 0 on failure.
 */
static inline uint32_t muyu_cdsp_iova_alloc(MuyuCdspIovaAlloc *a,
                                            uint32_t size, uint32_t align)
{
    if (!a || a->limit <= a->base || size == 0u) return 0u;
    if (align == 0u) align = MUYU_CDSP_IOVA_PAGE_SIZE;
    if (align < MUYU_CDSP_IOVA_PAGE_SIZE) align = MUYU_CDSP_IOVA_PAGE_SIZE;
    if ((align & (align - 1u)) != 0u) return 0u;

    const uint32_t sz = muyu_cdsp_iova_align_up(size, MUYU_CDSP_IOVA_PAGE_SIZE);
    if (sz == 0u) return 0u;

    int free_idx = -1;
    for (uint32_t i = 0u; i < MUYU_CDSP_IOVA_MAX_SLOTS; ++i) {
        if (!a->slots[i].used) {
            free_idx = (int)i;
            break;
        }
    }
    if (free_idx < 0) return 0u;

    uint32_t cand = muyu_cdsp_iova_align_up(a->base, align);
    if (cand == 0u) return 0u;

    for (;;) {
        if (cand < a->base || cand > a->limit || sz > (a->limit - cand)) return 0u;
        const uint32_t cand_end = cand + sz;
        bool overlap = false;
        uint32_t max_conflict_end = cand_end;

        for (uint32_t i = 0u; i < MUYU_CDSP_IOVA_MAX_SLOTS; ++i) {
            if (!a->slots[i].used) continue;
            const uint32_t s0 = a->slots[i].start;
            const uint32_t s1 = s0 + a->slots[i].size;
            if (cand < s1 && cand_end > s0) {
                if (!overlap || s1 > max_conflict_end) {
                    max_conflict_end = s1;
                }
                overlap = true;
            }
        }
        if (!overlap) break;
        const uint32_t next = muyu_cdsp_iova_align_up(max_conflict_end, align);
        if (next == 0u || next <= cand) return 0u;
        cand = next;
    }

    a->slots[free_idx].start = cand;
    a->slots[free_idx].size  = sz;
    a->slots[free_idx].used  = 1u;
    a->active_count++;
    a->active_bytes += (uint64_t)sz;
    return cand;
}

static inline bool muyu_cdsp_iova_free(MuyuCdspIovaAlloc *a, uint32_t addr)
{
    if (!a || addr == 0u) return false;
    for (uint32_t i = 0u; i < MUYU_CDSP_IOVA_MAX_SLOTS; ++i) {
        if (a->slots[i].used && a->slots[i].start == addr) {
            const uint32_t sz = a->slots[i].size;
            a->slots[i].used  = 0u;
            a->slots[i].start = 0u;
            a->slots[i].size  = 0u;
            if (a->active_count > 0u) a->active_count--;
            if (a->active_bytes >= (uint64_t)sz) {
                a->active_bytes -= (uint64_t)sz;
            } else {
                a->active_bytes = 0ULL;
            }
            return true;
        }
    }
    return false;
}

/* Per-compute-CB SMMU state (defaults non-coherent until FDT verified). */
typedef struct {
    uint8_t           bound;
    uint8_t           coherency; /* MuyuCdspDmaCoherency */
    uint16_t          sid;
    uint16_t          sid_mask;
    uint16_t          reserved;
    uint32_t          cb_reg;
    MuyuCdspIovaAlloc iova;
} MuyuCdspSmmuCbState;

static inline bool muyu_cdsp_smmu_cb_bind(MuyuCdspSmmuCbState *cb,
                                          const MuyuCdspComputeCbSpec *spec,
                                          uint32_t iova_base,
                                          uint32_t iova_size)
{
    if (!cb || !spec || spec->cb_reg == 0u || spec->sid == 0u) return false;
    if (!muyu_cdsp_iova_init(&cb->iova, iova_base, iova_size)) return false;
    cb->bound     = 1u;
    cb->cb_reg    = spec->cb_reg;
    cb->sid       = spec->sid;
    cb->sid_mask  = spec->sid_mask;
    cb->coherency = spec->dma_coherent ? (uint8_t)MuyuCdspDmaCoherent
                                       : (uint8_t)MuyuCdspDmaNonCoherent;
    cb->reserved  = 0u;
    return true;
}

static inline void muyu_cdsp_smmu_cb_reset(MuyuCdspSmmuCbState *cb)
{
    if (!cb) return;
    uint8_t *p = (uint8_t *)cb;
    for (size_t i = 0u; i < sizeof(*cb); ++i) p[i] = 0u;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_CDSP_SMMU_H */
