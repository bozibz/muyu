/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Board-verified SM8635 (cliffs / muyu) Adreno 735 11-level OPP + DDR bandwidth + BCM policy.
 * Every frequency, ARC level, ACD level, and DDR bandwidth is verified directly from live-fdt.dts. */
#include <stdint.h>
#define SHENG_GMU_VOTES_CHIP_ID 0x43030b00u
typedef struct { uint64_t hz; uint32_t level, kbps, acd_present, acd; } ShengGmuOpp;
#define SHENG_GPU_OPPS 12u
static const ShengGmuOpp sheng_gpu_opps[] = {
    {0,          0,     0,        0, 0},
    {255000000,  0x38,  2136718,  1, 0x882f5ffdu},
    {353000000,  0x40,  6074218,  1, 0x882c5ffdu},
    {500000000,  0x80,  6671875,  1, 0xa8295ffdu},
    {633000000,  0xc0,  12449218, 1, 0x88295ffdu},
    {684000000,  0xe0,  12449218, 1, 0x88295ffdu},
    {736000000,  0x100, 12449218, 1, 0x88295ffdu},
    {835000000,  0x140, 14398437, 1, 0xa8285ffdu},
    {900000000,  0x180, 16500000, 1, 0xa8285ffdu},
    {950000000,  0x190, 16500000, 1, 0xa8285ffdu},
    {1000000000, 0x1a0, 16500000, 1, 0xa02f5ffdu},
    {1100000000, 0x1b0, 16500000, 1, 0xa02f5ffdu},
};
#define SHENG_GMU_OPPS 3u
static const ShengGmuOpp sheng_gmu_opps[] = {
    {0,         0,    0, 0, 0},
    {220000000, 0x40, 0, 0, 0},
    {550000000, 0x80, 0, 0, 0},
};
#define SHENG_GPU_BANDWIDTHS 7u
static const uint32_t sheng_gpu_bandwidths[] = {
    0, 2136718, 6074218, 6671875, 12449218, 14398437, 16500000
};
static const AdrenoHfiBcm sheng_bcm_policy[3] = {
    {.buswidth = 16, .fixed = 0, .perfmode = 0, .perfmode_kbps = 0},
    {.buswidth = 4,  .fixed = 0, .perfmode = 0, .perfmode_kbps = 0},
    {.buswidth = 0,  .fixed = 1, .perfmode = 8, .perfmode_kbps = 16500000},
};
