// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../include/muyu_dense3_abi.h"
#include <string.h>

// Method 14 transports exactly the same signed coefficients as method 13.
// Each word of plan->packed holds four consecutive K bytes for a single
// destination channel. With q in [-3,3], q+3 lies in [0,6]. If every
// coefficient is odd, omit its known low bit and use (q+3)/2 instead.
// The payload length distinguishes the two formats. Never round weights.
static inline uint32_t compact_code4(const int8_t *src, int odd) {
    uint32_t x;
    memcpy(&x, src, 4);
    // Discard sign extension first, so the addition cannot carry between
    // bytes. The low three bits are the offset coefficient.
    x = ((x & 0x7f7f7f7fu) + 0x03030303u) & 0x07070707u;
    if (odd) {
        x = (x >> 1) & 0x03030303u;
        x = (x | (x >> 6)) & 0x000f000fu;
        return (x | (x >> 12)) & 255u;
    }
    x = (x | (x >> 4)) & 0x00ff00ffu;
    return (x | (x >> 8)) & 65535u;
}
static inline unsigned dense3_compact_pack(void *payload, const int8_t *packed) {
    uint32_t all = ~0u;
    for (unsigned i = 0; i < MuyuDense3Coefficients; i += 4) {
        uint32_t x;
        memcpy(&x, packed + i, sizeof(x));
        all &= x;
    }
    const int odd = (all & 0x01010101u) == 0x01010101u;
    uint8_t *dst = (uint8_t *)payload;
    const unsigned stride = odd ? 512 : 256;
    for (unsigned base = 0; base < MuyuDense3Coefficients; base += stride, dst += 128) {
        for (unsigned j = 0; j < 32; ++j) {
            const int8_t *w = packed + base + 4 * j;
            uint32_t lo = compact_code4(w, odd);
            uint32_t hi = compact_code4(w + 128, odd);
            uint32_t word =
                odd ? lo | (hi << 8) | (compact_code4(w + 256, 1) << 16) | (compact_code4(w + 384, 1) << 24)
                    : lo | (hi << 16);
            memcpy(dst + 4 * j, &word, sizeof(word));
        }
    }
    return odd ? MuyuDense3Coefficients / 4 : MuyuDense3Coefficients / 2;
}
