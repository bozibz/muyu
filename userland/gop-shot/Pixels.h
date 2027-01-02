// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GopShot.h"

typedef enum {
    GOP_SHOT_LAYOUT_AUTO,
    GOP_SHOT_LAYOUT_BGRA8,
    GOP_SHOT_LAYOUT_PACKED10,
} GopShotLayout;

static inline uint8_t gop_shot_srgb8(uint32_t sample)
{
    return (uint8_t)((sample * 255u + 511u) / 1023u);
}

/* Convert one little-endian B:G:R:A scanout word to opaque RGBX. */
static inline void gop_shot_rgbx(uint8_t pixel[4], int packed10)
{
    const uint32_t word = (uint32_t)pixel[0] | ((uint32_t)pixel[1] << 8) |
                          ((uint32_t)pixel[2] << 16) | ((uint32_t)pixel[3] << 24);
    if (packed10) {
        pixel[0] = gop_shot_srgb8((word >> 20) & 1023u);
        pixel[1] = gop_shot_srgb8((word >> 10) & 1023u);
        pixel[2] = gop_shot_srgb8(word & 1023u);
    } else {
        pixel[0] = (uint8_t)(word >> 16);
        pixel[1] = (uint8_t)(word >> 8);
        pixel[2] = (uint8_t)word;
    }
    pixel[3] = 255;
}

static inline int gop_shot_decode_reply(GopShotHeader *frame, size_t size,
                                        GopShotLayout override_layout, GopShotLayout *layout)
{
    if (size < sizeof *frame || size > GOP_SHOT_MAX_BYTES)
        return EPROTO;
    if (!frame || !layout)
        return EINVAL;
    if (override_layout != GOP_SHOT_LAYOUT_AUTO && override_layout != GOP_SHOT_LAYOUT_BGRA8 &&
        override_layout != GOP_SHOT_LAYOUT_PACKED10)
        return EINVAL;
    size_t expected;
    if (frame->version != GOP_SHOT_VERSION || (frame->flags & ~GOP_SHOT_FLAG_FLIPPED) ||
        gop_shot_frame_bytes(frame->width, frame->height, &expected) || expected != size ||
        (frame->source != GOP_SHOT_FLIP &&
         (frame->source != GOP_SHOT_BOOT || frame->format != GOP_SHOT_BGRA8 ||
          frame->width != GOP_SHOT_WIDTH || frame->height != GOP_SHOT_HEIGHT)))
        return EPROTO;

    GopShotLayout declared;
    switch (frame->format) {
    case GOP_SHOT_BGRA8:
    case GOP_SHOT_BGA:
        declared = GOP_SHOT_LAYOUT_BGRA8;
        break;
    case GOP_SHOT_ARGB2101010:
        declared = GOP_SHOT_LAYOUT_PACKED10;
        break;
    default:
        return EPROTO;
    }
    *layout = override_layout == GOP_SHOT_LAYOUT_AUTO ? declared : override_layout;
    uint8_t *pixels = (uint8_t *)(frame + 1);
    for (size_t offset = 0; offset < size - sizeof *frame; offset += 4)
        gop_shot_rgbx(pixels + offset, *layout == GOP_SHOT_LAYOUT_PACKED10);
    return 0;
}
