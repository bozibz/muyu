/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PWRUP_REGS_H
#define NATIVE_ADRENO_PWRUP_REGS_H
#include <stdint.h>
/* Static A7xx preemption/gx-off power-up register list (17 registers).
 * Excludes 0x00008602 (GRAS_NC_MODE_CNTL: pipe-specific BR/BV, emitted via
 * dynamic triplets under CP_APERTURE_CNTL_HOST) and 0x0000b602 (TPL1_DBG_ECO_CNTL1:
 * never initialized in gpuHwInit(), so snapshotting cold silicon reset value would
 * overwrite Turnip's 0x00040724 on every preemption switch; exact SM8635 A735 reset
 * value & KGSL ownership 待对照 muyu 实时 FDT/厂商模块核实). */
static const uint32_t NativeAdrenoA740PwrupRegs[]={
    0x00000e09,
    0x00000e0a,
    0x00000e07,
    0x00000e08,
    0x00000e0b,
    0x00000e0c,
    0x00000e0d,
    0x00000e0e,
    0x00000e17,
    0x00000e01,
    0x00008e08,
    0x00008e28,
    0x00008e50,
    0x00000e3a,
    0x00000e3c,   /* A740_UCHE_CMDQ_CONFIG (gx-off restore) */
    0x00000e19,
    0x00000534,   /* A740_RBBM_NC_MODE_CNTL (gx-off restore) */
};
#define NATIVE_ADRENO_A740_PWRUP_COUNT \
    (sizeof(NativeAdrenoA740PwrupRegs)/sizeof(NativeAdrenoA740PwrupRegs[0]))

/* A735 (gen7_11_0 / SM8635) static IFPC-only restore list: 54 registers from
 * stock msm_kgsl.ko gen7_ifpc_pwrup_reglist plus 0x0500 RBBM_PERFCTR_CNTL
 * (upstream a750_ifpc_reglist_regs / gpuHwInit). */
static const uint32_t NativeAdrenoA735IfpcPwrupRegs[]={
    0x00000500,
    0x0000b604,
    0x0000ae02,
    0x00000843,
    0x0000084f,
    0x00000b09,
    0x00000850,
    0x00000851,
    0x00000852,
    0x00000853,
    0x00000854,
    0x00000855,
    0x00000856,
    0x00000857,
    0x00000858,
    0x00000859,
    0x0000085a,
    0x0000085b,
    0x0000085c,
    0x0000085d,
    0x0000085e,
    0x0000085f,
    0x00000860,
    0x00000861,
    0x00000862,
    0x00000863,
    0x00000864,
    0x00000865,
    0x00000866,
    0x00000867,
    0x00000868,
    0x00000869,
    0x0000086a,
    0x0000086b,
    0x0000086c,
    0x0000086d,
    0x0000086e,
    0x0000086f,
    0x00000870,
    0x00000871,
    0x00000872,
    0x00000873,
    0x00000874,
    0x00000875,
    0x00000876,
    0x00000877,
    0x00000878,
    0x00000879,
    0x0000087a,
    0x0000087b,
    0x0000087c,
    0x0000087d,
    0x0000087e,
    0x0000087f,
    0x0000098d,
};
#define NATIVE_ADRENO_A735_IFPC_PWRUP_COUNT \
    (sizeof(NativeAdrenoA735IfpcPwrupRegs)/sizeof(NativeAdrenoA735IfpcPwrupRegs[0]))

enum : uint32_t {
    NativeAdrenoA7xxApertureCntlHost = 0x00000a00u,
    NativeAdrenoA7xxGrasNcModeCntl = 0x00008602u,
    NativeAdrenoA7xxPipeBr = 1u << 12,
    NativeAdrenoA7xxPipeBv = 2u << 12,
};
#endif
