/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoProfile.h"

/* a6xx_catalog.c (mainline, 42f3b40c): 0x43050a01 is ADRENO_7XX_GEN2 with
 * a740_hwcg/a730_protect, 3 MiB GMEM, a7xx_pwrup_reglist, gmu_chipid
 * 0x7020100, gmu_cgc_mode 0x00020202 and a 4192 KiB preemption record.
 *
 * 0x43030b00 (SM8635 cliffs / Xiaomi Pad 7 Pro muyu, Adreno 735, gen7_11_0; shared
 * catalog lineage with SM7675): gen71100 firmware (gen71100_sqe.fw / gen71100_gmu.bin /
 * gen71100_zap.mbn), 1.5 MiB GMEM, gmu_chipid 0x70b0000, gmu_cgc_mode 0x00020202 and
 * a 2196 KiB preemption record. Enables preemption, ADRENO_IFPC (hysteresis 0x1680),
 * and ACD levels from the live pwrlevel table. */
static const NativeAdrenoProfile kA740 = {
    /*chip_id*/0x43050a01u,/*name*/"Adreno740",/*gmem_bytes*/0x300000u,
    /*gmu_chip_id*/0x7020100u,/*gmu_cgc_mode*/0x00020202u,
    /*preempt_record_bytes*/0x418000u,/*ubwc_version*/4u,
    /*highest_bank_bit*/16u,/*ubwc_swizzle*/6u,/*gmu_gpu_delta*/0x6a000u,
    /*sqe_firmware*/"a740_sqe.fw",/*gmu_firmware*/"gmu_gen70200.bin",
    /*zap_firmware*/"a740_zap.mbn",/*acd*/true,/*preemption*/true,/*ifpc*/true,
};
static const NativeAdrenoProfile kA735 = {
    /*chip_id*/0x43030b00u,/*name*/"Adreno735",/*gmem_bytes*/0x180000u,
    /*gmu_chip_id*/0x70b0000u,/*gmu_cgc_mode*/0x00020202u,
    /*preempt_record_bytes*/0x225000u,/*ubwc_version*/4u,
    /*highest_bank_bit*/16u,/*ubwc_swizzle*/6u,/*gmu_gpu_delta*/0x68000u,
    /*sqe_firmware*/"gen71100_sqe.fw",/*gmu_firmware*/"gen71100_gmu.bin",
    /*zap_firmware*/"gen71100_zap.mbn",/*acd*/true,/*preemption*/true,/*ifpc*/true,
};

const NativeAdrenoProfile *NativeAdrenoProfileTable::a740() {return &kA740;}
const NativeAdrenoProfile *NativeAdrenoProfileTable::a735() {return &kA735;}

const NativeAdrenoProfile *NativeAdrenoProfileTable::find(uint32_t chip_id)
{
    if(chip_id==kA740.chip_id)return &kA740;
    if(chip_id==kA735.chip_id)return &kA735;
    return nullptr;
}

uint32_t NativeAdrenoProfileTable::timerGmuLowOffset(uint32_t delta)
{
    /* a6xx_gmu.xml GMU_ALWAYS_ON_COUNTER_L is dword 0x1f888 (A6XX..A7XX).
     * The counter is read through the GPU window, so subtract the distance
     * from the GPU base to the GMU base. */
    const uint32_t counter=0x1f888u*4u;
    return delta<counter?counter-delta:0u;
}
