// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic P010 evidence. Hold no pixels after the callback.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint64_t count;
    uint64_t error;
    uint64_t previous_error;
    uint64_t next_error;
    int low_bits;
} MuyuMain10Samples;

static inline unsigned muyu_main10_luma(size_t width, size_t x, size_t y, uint32_t frame) {
    const unsigned phase = (frame * 29u) & 511u;
    const unsigned luma = 64u + (unsigned)((y * 3u + phase) % 876u);
    const size_t start = ((uint64_t)frame * 97u + y) % (width > 64 ? width - 64 : 1u);
    return x >= start && x - start < 64 ? luma ^ 0x155u : luma;
}

static inline unsigned muyu_luma_distance(unsigned a, unsigned b) {
    return a >= b ? a - b : b - a;
}

// Sample 32 columns across the active raster. The intended frame must
// match more closely than either adjacent phase of the moving pattern.
static inline MuyuMain10Samples muyu_main10_samples(const uint8_t *base, size_t width, size_t height,
                                                    size_t stride, uint32_t frame) {
    MuyuMain10Samples out = {0, 0, 0, 0, 0};
    if (!base || !width || !height || width > stride / 2u || height > SIZE_MAX / stride ||
        width > 4096u || height > 4096u) return out;
    const size_t columns = width < 32u ? width : 32u;
    for (size_t y = 0; y < height; y += 17u) {
        for (size_t c = 0; c < columns; ++c) {
            const size_t x = (2u * c + 1u) * width / (2u * columns);
            uint16_t word;
            memcpy(&word, base + y * stride + 2u * x, sizeof(word));
            const unsigned sample = word >> 6;
            out.error += muyu_luma_distance(sample, muyu_main10_luma(width, x, y, frame));
            if (frame) out.previous_error += muyu_luma_distance(sample, muyu_main10_luma(width, x, y, frame - 1u));
            out.next_error += muyu_luma_distance(sample, muyu_main10_luma(width, x, y, frame + 1u));
            out.low_bits |= (sample & 3u) != 0u;
            ++out.count;
        }
    }
    return out;
}

static inline int muyu_main10_in_phase(MuyuMain10Samples s, uint32_t frame) {
    return s.count && (!frame || s.error < s.previous_error) && s.error < s.next_error;
}

typedef struct {
    MuyuMain10Samples cb, cr;
    uint64_t swapped_error;
} MuyuMain10Chroma;

static inline unsigned muyu_chroma_ref(size_t row, uint32_t frame, int cr) {
    if (cr) return 768u - (unsigned)((row + frame * 11u) & 511u);
    return 256u + (unsigned)((row + frame * 13u) & 511u);
}

// Dimensions are CbCr pairs and chroma rows, not the luma raster. Check
// each channel's phase as well as interleave order and low bits.
static inline MuyuMain10Chroma muyu_main10_chroma(const uint8_t *base, size_t pairs, size_t rows,
                                                  size_t stride, uint32_t frame) {
    MuyuMain10Chroma out = {{0,0,0,0,0}, {0,0,0,0,0}, 0};
    if (!base || !pairs || !rows || pairs > stride / 4u || rows > SIZE_MAX / stride ||
        pairs > 2048u || rows > 2048u) return out;
    const size_t columns = pairs < 16u ? pairs : 16u;
    for (size_t y = 0; y < rows; y += 13u) {
        for (size_t c = 0; c < columns; ++c) {
            const size_t x = (2u * c + 1u) * pairs / (2u * columns);
            uint16_t pair[2];
            memcpy(pair, base + y * stride + 4u * x, sizeof(pair));
            for (int cr = 0; cr < 2; ++cr) {
                const unsigned sample = pair[cr] >> 6;
                MuyuMain10Samples *s = cr ? &out.cr : &out.cb;
                s->error += muyu_luma_distance(sample, muyu_chroma_ref(y, frame, cr));
                if (frame) s->previous_error += muyu_luma_distance(sample, muyu_chroma_ref(y, frame - 1u, cr));
                s->next_error += muyu_luma_distance(sample, muyu_chroma_ref(y, frame + 1u, cr));
                out.swapped_error += muyu_luma_distance(sample, muyu_chroma_ref(y, frame, !cr));
                s->low_bits |= (sample & 3u) != 0u;
                ++s->count;
            }
        }
    }
    return out;
}

static inline int muyu_chroma_in_phase(MuyuMain10Chroma s, uint32_t frame) {
    return muyu_main10_in_phase(s.cb, frame) && muyu_main10_in_phase(s.cr, frame) &&
           s.cb.error + s.cr.error < s.swapped_error;
}
