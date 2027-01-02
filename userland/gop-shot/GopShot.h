// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb, adapted for XN242.
// Version 2 of machdep.native_gop_display_shot: header followed by tightly packed little-endian pixels.
// format is the IOSurface FourCC for a flip, or BGRA for the boot framebuffer.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>

#define GOP_SHOT_SYSCTL "machdep.native_gop_display_shot"
#define GOP_SHOT_VERSION 2u
#define GOP_SHOT_WIDTH 3392u
#define GOP_SHOT_HEIGHT 2400u
#define GOP_SHOT_ROW_BYTES (GOP_SHOT_WIDTH * 4u)
#define GOP_SHOT_CHUNK_BYTES 65536u
#define GOP_SHOT_MAX_DIM 16383u           // 4-byte stride fits UINT16_MAX
#define GOP_SHOT_BGRA8 0x42475241u        // 'BGRA', 8 bits per channel
#define GOP_SHOT_BGA 0x26424741u          // '&BGA', linear plane 0 with BGRA8 pixels
#define GOP_SHOT_UBWC 0x55425743u         // 'UBWC', compressed '&BGA' surface as it lies in memory
#define GOP_SHOT_ARGB2101010 0x6c313072u  // 'l10r', full-range little-endian ARGB2101010
#define GOP_SHOT_FLAG_FLIPPED 1u          // scanout changed during copy (frame may mix adjacent frames)

enum { GOP_SHOT_BOOT, GOP_SHOT_FLIP };

typedef struct {
    uint32_t version, width, height, format, source, flags;
} GopShotHeader;

#define GOP_SHOT_BYTES (sizeof(GopShotHeader) + GOP_SHOT_ROW_BYTES * GOP_SHOT_HEIGHT)
#define GOP_SHOT_MAX_BYTES (sizeof(GopShotHeader) + (size_t)GOP_SHOT_MAX_DIM * 4u * (size_t)GOP_SHOT_MAX_DIM)

static inline int gop_shot_frame_bytes(uint32_t width, uint32_t height, size_t *bytes)
{
    if (!width || !height || width > GOP_SHOT_MAX_DIM || height > GOP_SHOT_MAX_DIM)
        return EPROTO;
    *bytes = sizeof(GopShotHeader) + (size_t)width * 4u * (size_t)height;
    return 0;
}

static inline int gop_shot_access(int enabled, int root, int writing)
{
    if (!enabled)
        return ENOENT;
    return root && !writing ? 0 : EPERM;
}

static inline int gop_shot_bounds_sized(int mapped, uint64_t length, uint64_t offset, uint64_t stride,
                                        uint32_t width, uint32_t height)
{
    if (!mapped)
        return ENXIO;
    if (!width || !height || width > GOP_SHOT_MAX_DIM || height > GOP_SHOT_MAX_DIM)
        return EINVAL;
    const uint64_t row_bytes = (uint64_t)width * 4u;
    if (stride < row_bytes || stride > UINT16_MAX || offset > length)
        return EINVAL;
    const uint64_t bytes = ((uint64_t)height - 1u) * stride + row_bytes;
    return bytes <= length - offset ? 0 : EINVAL;
}

static inline int gop_shot_bounds(int mapped, uint64_t length, uint64_t offset, uint64_t stride)
{
    return gop_shot_bounds_sized(mapped, length, offset, stride, GOP_SHOT_WIDTH, GOP_SHOT_HEIGHT);
}

// Walk the visible rows. A padded source never exposes padding, even on the last row.
static inline size_t gop_shot_chunk_sized(size_t position, uint64_t stride, uint32_t width, uint32_t height,
                                          uint64_t *source_offset)
{
    const size_t row_bytes = (size_t)width * 4u;
    const size_t bytes = row_bytes * (size_t)height;
    if (!row_bytes || position >= bytes)
        return 0;
    const size_t column = position % row_bytes;
    *source_offset = (position / row_bytes) * stride + column;
    const size_t contiguous = stride == row_bytes ? bytes - position : row_bytes - column;
    return contiguous < GOP_SHOT_CHUNK_BYTES ? contiguous : GOP_SHOT_CHUNK_BYTES;
}

static inline size_t gop_shot_chunk(size_t position, uint64_t stride, uint64_t *source_offset)
{
    return gop_shot_chunk_sized(position, stride, GOP_SHOT_WIDTH, GOP_SHOT_HEIGHT, source_offset);
}
