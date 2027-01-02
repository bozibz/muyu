// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualify the closed synthetic HEVC GOP before timing the decoder.
// Destination IOSurface format alone does not imply compressed bit depth.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int profile, luma, chroma, sampling;
} MuyuHvcc;

static inline MuyuHvcc muyu_hvcc_header(const uint8_t *data, size_t length) {
    MuyuHvcc result = {-1, -1, -1, -1};
    if (data && length >= 23 && data[0] == 1) {
        result.profile = data[1] & 31u;
        result.sampling = data[16] & 3u;
        result.luma = (data[17] & 7u) + 8u;
        result.chroma = (data[18] & 7u) + 8u;
    }
    return result;
}

static inline int muyu_hvcc_matches(MuyuHvcc header, int bits) {
    return (bits == 8 || bits == 10) && header.profile == (bits == 10 ? 2 : 1) &&
           header.sampling == 1 && header.luma == bits && header.chroma == bits;
}
