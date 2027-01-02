// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared, deterministic example for CPU, Metal and verified HMX comparisons.
// Row-major 64x256 input, 256/256/128 outputs. Two ReLUs and zero biases.
#pragma once
#include "muyu_dense3_abi.h"

static inline uint32_t muyu_dense3_random(uint32_t *state) {
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

// Input +/-1 (or 0), weights +/-1/32 (or 0). Even the worst absolute
// final dot has at most 256^3 units of 2^-15, exactly representable in FP32.
static inline void muyu_dense3_fixture(uint32_t seed, uint16_t *x, uint16_t *weights) {
    for (unsigned i = 0; i < MuyuDense3Inputs; ++i) {
        unsigned s = muyu_dense3_random(&seed) >> 30;
        x[i] = s == 3 ? 0xbc00u : s == 2 ? 0x3c00u : 0;
    }
    for (unsigned i = 0; i < MuyuDense3Coefficients; ++i) {
        unsigned s = muyu_dense3_random(&seed) >> 30;
        weights[i] = s == 3 ? 0xa800u : s == 2 ? 0x2800u : 0;
    }
}
