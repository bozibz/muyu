// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fixed-width arguments shared by the v73 module and its host driver.
// Each argument begins at a separate 16 KiB page offset in the same map.
#pragma once
#include <stdint.h>

#define MUYU_DENSE3_MODULE "libmuyu_dense3.so"
#define MUYU_DENSE3_URI "file:///" MUYU_DENSE3_MODULE "?muyu_dense3_handle_invoke&_modver=1.0"
#define MUYU_DENSE3_STEP_MODULE "libmuyu_dense3_step.so"
#define MUYU_DENSE3_STEP_URI "file:///" MUYU_DENSE3_STEP_MODULE "?muyu_dense3_handle_invoke&_modver=1.0"
#define MUYU_DENSE3_COMPACT_MODULE "libmuyu_dense3_compact.so"
#define MUYU_DENSE3_COMPACT_URI "file:///" MUYU_DENSE3_COMPACT_MODULE "?muyu_dense3_handle_invoke&_modver=1.0"
enum {
    MuyuDense3Version = 1,
    MuyuDense3Method = 12,
    MuyuDense3StepVersion = 2,
    MuyuDense3StepMethod = 13,
    MuyuDense3CompactVersion = 3,
    MuyuDense3CompactMethod = 14,
    MuyuDense3CompactTiles = 16,
    MuyuDense3Magic = 0x4d594433u,
    MuyuDense3Rows = 64,
    MuyuDense3Width = 256,
    MuyuDense3Last = 128,
    MuyuDense3Inputs = 64 * 256,
    MuyuDense3Outputs = 64 * 128,
    MuyuDense3Coefficients = 256 * (256 + 256 + 128),
    MuyuDense3Vtcm = 128 * 1024,
    MuyuDense3Page = 16384
};

typedef struct {
    uint16_t x[MuyuDense3Inputs];
    uint32_t magic, version, sequence, reserved[29];
} MuyuDense3Request;

typedef struct {
    uint16_t y[MuyuDense3Outputs];
    uint32_t magic, version, sequence, products[3], reserved[26];
} MuyuDense3Reply;

typedef struct {
    MuyuDense3Request input;
    uint8_t padding[3 * MuyuDense3Page - sizeof(MuyuDense3Request)];
    int8_t matrix[MuyuDense3Coefficients];
    MuyuDense3Reply reply;
} MuyuDense3Map;

// Stable over both encodings. Only the occupied part of the coefficient
// region is sent to the DSP. The reply starts on its own 16 KiB page.
typedef struct {
    MuyuDense3Request input;
    uint8_t padding[3 * MuyuDense3Page - sizeof(MuyuDense3Request)];
    uint8_t matrix[MuyuDense3Coefficients / 2];
    MuyuDense3Reply reply;
} MuyuDense3CompactMap;
