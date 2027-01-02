/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 xiaomipad7pro-macos contributors. */
/* Board constants for Xiaomi Pad 7 Pro (muyu, SM8635 / cliffs) ADSP sensors PD
 * FastRPC reverse file service.
 *
 * Verified from live Android FDT (fdt.dts + dmesg.txt + iomem.txt),
 * boards/muyu/muyu.dts, boot/darwin/muyu/MuyuMemoryFdt.c, and PianoExtraRam.h:
 *   qcom,msm_fastrpc_compute_cb12:
 *     pd-type = <0x02>;
 *     iommus = <0x129 0x1005 0x80 0x129 0x1045 0x20>;
 *     qcom,iommu-dma-addr-pool = <0x10000000 0xf0000000>;
 *     label = "adsprpc-smd";
 *   reserved-memory/cdsp_region@99900000:
 *     reg = <0x00 0x99900000 0x00 0x1400000>; (20 MiB, no-map, CDSP PAS).
 *   reserved-memory/q6_cdsp_dtb_region@9ad00000:
 *     reg = <0x00 0x9ad00000 0x00 0x0080000>; (512 KiB, no-map, CDSP DTB PAS).
 *   reserved-memory/wpss_region@9bb00000:
 *     reg = <0x00 0x9bb00000 0x00 0x1900000>; status = "disabled" on Wi-Fi-only
 *     muyu, so UEFI/HLOS grants 0x9bb00000..0x9d3fffff as System RAM and XNU
 *     maps it in pmap (pmap_valid_address != 0); MuyuAdspGlink.cpp step 2
 *     therefore rejects 0x9bc00000 (step2: rej pa=0x9bc00000 p0=1 p1=1).
 *   reserved-memory/trust_ui_vm_region@f3800000:
 *     reg = <0x00 0xf3800000 0x00 0x4400000>; (68 MiB, shared-dma-pool,
 *     reusable). Granted by XBL/ABL as normal HLOS System RAM in iomem.txt
 *     (e34b0000-ff7fffff, NOT TZ/HYP XPU-locked at boot; macOS never launches
 *     gh_secure_vm_loader/trustedvm), AND explicitly held out of XNU's pmap by
 *     MuyuMemoryFdt.c (flat_static -> reserved, absent from darwinboot-memory-
 *     outside and UEFI MemoryMapLib.c ABL_Boot8/9) and PianoExtraRam::kNever[].
 *     Therefore 0xF3800000..0xF4000000 (8 MiB, 8 MiB-aligned, < 4 GiB) has
 *     pmap_valid_address == 0 on both 8 GB and 12 GB muyu boots while remaining
 *     100% HLOS/ADSP-accessible and completely disjoint from CDSP PAS!
 *
 * Context bank ID placed in bits 39:32 of DMA addresses (Android DT omits explicit reg
 * on compute_cb12 — default 5 matches stream 0x1005/0x1045 and may be overridden via
 * boot-arg muyu-sensors-bank=N).
 */
#ifndef MUYU_SENSORS_BOARD_H
#define MUYU_SENSORS_BOARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SL_PARTITION        "macos_esp"
#define SL_PATH             "EFI/DARWIN/muyu-sensors.pack"

#define PS_CONTEXT_BANK     5u
#define PS_STREAM_A         0x1005u
#define PS_STREAM_A_MASK    0x80u
#define PS_STREAM_B         0x1045u
#define PS_STREAM_B_MASK    0x20u

#define PS_SMMU_BASE        0x15000000ULL
#define PS_SMMU_BYTES       0x100000ULL

/* CDSP PAS carveouts (owned by MuyuCdsp when muyu-cdsp=1; MUST NOT collide). */
#define PS_CDSP_BASE        0x99900000ULL
#define PS_CDSP_BYTES       0x01400000ULL
#define PS_CDSP_DTB_BASE    0x9AD00000ULL
#define PS_CDSP_DTB_BYTES   0x00080000ULL

/* Unmapped HLOS CMA pool (trust_ui_vm_region@f3800000, 68 MiB, reusable in
 * Android FDT, held out of XNU pmap by MuyuMemoryFdt.c and in
 * PianoExtraRam::kNever[]). Never TZ/HYP XPU-locked on macOS. */
#define PS_ARENA_POOL_BASE  0xF3800000ULL
#define PS_ARENA_POOL_BYTES 0x04400000ULL

/* Default 8 MiB Sensors FastRPC arena: [0xF3800000..0xF4000000) — 8 MiB-aligned,
 * < 4 GiB, pmap_valid_address == 0, HLOS-owned (not XPU-locked), and strictly
 * disjoint from CDSP/ADSP/Video/CVP/Camera/TZ/MuyuBoardReserved/ExtraRam.
 * Overridable via boot-arg muyu-sensors-arena=<phys> (or legacy muyu-sensors-rpc-pa). */
#define PS_ARENA_DEFAULT    0xF3800000ULL

#define MUYU_ADSP_LIBRARY_PATH "/odm/lib/rfsa/adsp;/vendor/lib/rfsa/adsp/;/system/lib/rfsa/adsp;/system/vendor/lib/rfsa/adsp;/dsp"

enum {
    MUYU_ARENA_OK        = 0,
    MUYU_ARENA_ERR_RANGE = 1,
    MUYU_ARENA_ERR_PMAP  = 2,
    MUYU_ARENA_ERR_CDSP  = 3,
};

static inline int muyu_sensors_ranges_overlap(uint64_t a_base, uint64_t a_size,
                                              uint64_t b_base, uint64_t b_size)
{
    if (!a_size || !b_size) return 0;
    if (a_size > UINT64_MAX - a_base || b_size > UINT64_MAX - b_base) return 1;
    return (a_base < b_base + b_size) && (b_base < a_base + a_size);
}

/* Returns 1 iff [pa, pa + size) overlaps CDSP PAS (cdsp_region@99900000..9ad00000
 * or q6_cdsp_dtb_region@9ad00000..9ad80000) or overflows. */
static inline int muyu_sensors_arena_conflicts_cdsp(uint64_t pa, uint64_t size)
{
    if (!size || size > UINT64_MAX - pa) return 1;
    return muyu_sensors_ranges_overlap(pa, size, PS_CDSP_BASE, PS_CDSP_BYTES) ||
           muyu_sensors_ranges_overlap(pa, size, PS_CDSP_DTB_BASE, PS_CDSP_DTB_BYTES);
}

/* Validates a candidate Sensors FastRPC arena before IODeviceMemory mapping.
 * When cdsp_enabled != 0 (muyu-cdsp=1), any overlap with 0x99900000..0x9AD80000
 * is unconditionally refused so Sensors can never corrupt live CDSP firmware. */
static inline int muyu_sensors_arena_check(uint64_t pa, uint64_t size,
                                           int cdsp_enabled,
                                           int p0_valid, int p1_valid)
{
    if (!pa || !size || (pa & 0xfffULL) != 0ULL ||
        pa >= 0x100000000ULL || size > 0x100000000ULL - pa) {
        return MUYU_ARENA_ERR_RANGE;
    }
    if (cdsp_enabled && muyu_sensors_arena_conflicts_cdsp(pa, size)) {
        return MUYU_ARENA_ERR_CDSP;
    }
    if (p0_valid || p1_valid) {
        return MUYU_ARENA_ERR_PMAP;
    }
    return MUYU_ARENA_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* MUYU_SENSORS_BOARD_H */
