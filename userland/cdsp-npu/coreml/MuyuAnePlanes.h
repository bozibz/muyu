// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "MuyuAneProgram.h"
#include <stdbool.h>

// Copy only live elements between padded CHW surfaces and
// the graph's contiguous HWC storage. The two buffers must be distinct.
static inline bool muyu_ane_copy_typed_planes(void *dst, size_t dstBytes, const void *src, size_t srcBytes,
                                        unsigned channels, MuyuAneSpatial plane, unsigned type, bool readSurface) {
    unsigned bytes = muyu_ane_typed_plane_bytes(channels, plane, type);
    if (!bytes || !dst || !src) return false;
    size_t row = muyu_ane_typed_row_bytes(plane.width, type);
    size_t element = muyu_ane_element_bytes(type);
    size_t packed = 2ull * channels * plane.height * plane.width;
    if ((readSurface ? srcBytes : dstBytes) < bytes || (readSurface ? dstBytes : srcBytes) != packed)
        return false;
    for (unsigned c = 0; c < channels; ++c)
        for (unsigned y = 0; y < plane.height; ++y) {
            size_t offset = row * (c * plane.height + y);
            size_t index = 2ull * (y * plane.width * channels + c);
            for (unsigned x = 0; x < plane.width; ++x, offset += element, index += 2 * channels) {
                uint8_t *target = (uint8_t *)dst + (readSurface ? index : offset);
                const uint8_t *source = (const uint8_t *)src + (readSurface ? offset : index);
                if (type == MuyuAneFP16) {
                    memcpy(target, source, 2);
                    continue;
                }
                // The validated MIL graph explicitly casts at both boundaries.
                _Float16 half;
                float value;
                if (readSurface) {
                    memcpy(&value, source, sizeof(value));
                    half = (_Float16)value;
                    if (!__builtin_isfinite(half)) return false;
                    memcpy(target, &half, sizeof(half));
                } else {
                    memcpy(&half, source, sizeof(half));
                    if (!__builtin_isfinite(half)) return false;
                    value = (float)half;
                    memcpy(target, &value, sizeof(value));
                }
            }
        }
    return true;
}

static inline bool muyu_ane_copy_planes(void *dst, size_t dstBytes, const void *src, size_t srcBytes,
                                        unsigned channels, MuyuAneSpatial plane, bool readSurface) {
    return muyu_ane_copy_typed_planes(dst, dstBytes, src, srcBytes, channels, plane, MuyuAneFP16, readSurface);
}
