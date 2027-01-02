// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for userland/gop-shot (GopShot.h + Pixels.h).
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../Pixels.h"

_Static_assert(sizeof(GopShotHeader) == 24, "version 2 header size");
_Static_assert(GOP_SHOT_UBWC == 0x55425743u, "UBWC FourCC");

static void check_pixel(uint32_t word, int packed10, const uint8_t expected[4])
{
    uint8_t pixel[4] = {
        (uint8_t)(word),
        (uint8_t)(word >> 8),
        (uint8_t)(word >> 16),
        (uint8_t)(word >> 24),
    };
    gop_shot_rgbx(pixel, packed10);
    assert(memcmp(pixel, expected, sizeof pixel) == 0);
}

static void check_reply(GopShotHeader *reply, uint32_t source, uint32_t format, uint32_t flags,
                        GopShotLayout override_layout, GopShotLayout expected_layout)
{
    *reply = (GopShotHeader){
        GOP_SHOT_VERSION, GOP_SHOT_WIDTH, GOP_SHOT_HEIGHT, format, source, flags
    };
    const uint8_t sample[] = {0x00, 0x01, 0xf8, 0x1f};
    const uint8_t rgb8[] = {0xf8, 0x01, 0x00, 255};
    const uint8_t rgb10[] = {127, 128, 64, 255};
    const uint8_t *expected = expected_layout == GOP_SHOT_LAYOUT_BGRA8 ? rgb8 : rgb10;
    uint8_t *first = (uint8_t *)(reply + 1);
    uint8_t *last = (uint8_t *)reply + GOP_SHOT_BYTES - sizeof sample;
    memcpy(first, sample, sizeof sample);
    memcpy(last, sample, sizeof sample);
    GopShotLayout layout = GOP_SHOT_LAYOUT_AUTO;
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, override_layout, &layout) == 0);
    assert(layout == expected_layout);
    assert(reply->flags == flags);
    assert(memcmp(first, expected, sizeof sample) == 0);
    assert(memcmp(last, expected, sizeof sample) == 0);
}

static void check_scaled_reply(uint32_t width, uint32_t height, uint32_t flags)
{
    size_t total = 0;
    assert(gop_shot_frame_bytes(width, height, &total) == 0);
    GopShotHeader *reply = calloc(1, total);
    assert(reply);
    *reply = (GopShotHeader){GOP_SHOT_VERSION, width, height, GOP_SHOT_BGA, GOP_SHOT_FLIP, flags};
    const uint8_t sample[] = {0x11, 0x22, 0x33, 0x44};
    const uint8_t expected[] = {0x33, 0x22, 0x11, 255};
    uint8_t *first = (uint8_t *)(reply + 1);
    uint8_t *last = (uint8_t *)reply + total - sizeof sample;
    memcpy(first, sample, sizeof sample);
    memcpy(last, sample, sizeof sample);
    GopShotLayout layout = GOP_SHOT_LAYOUT_AUTO;
    assert(gop_shot_decode_reply(reply, total, GOP_SHOT_LAYOUT_AUTO, &layout) == 0);
    assert(layout == GOP_SHOT_LAYOUT_BGRA8);
    assert(reply->width == width && reply->height == height && reply->flags == flags);
    assert(memcmp(first, expected, sizeof sample) == 0);
    assert(memcmp(last, expected, sizeof sample) == 0);

    assert(gop_shot_decode_reply(reply, total - 4, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    if (width != GOP_SHOT_WIDTH || height != GOP_SHOT_HEIGHT) {
        reply->source = GOP_SHOT_BOOT;
        reply->format = GOP_SHOT_BGRA8;
        assert(gop_shot_decode_reply(reply, total, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    }
    free(reply);
}

static void check_replies(void)
{
    GopShotHeader *reply = calloc(1, GOP_SHOT_BYTES);
    assert(reply);
    check_reply(reply, GOP_SHOT_BOOT, GOP_SHOT_BGRA8, 0, GOP_SHOT_LAYOUT_AUTO, GOP_SHOT_LAYOUT_BGRA8);
    check_reply(reply, GOP_SHOT_FLIP, GOP_SHOT_BGRA8, 0, GOP_SHOT_LAYOUT_AUTO, GOP_SHOT_LAYOUT_BGRA8);
    check_reply(reply, GOP_SHOT_FLIP, GOP_SHOT_BGA, 0, GOP_SHOT_LAYOUT_AUTO, GOP_SHOT_LAYOUT_BGRA8);
    check_reply(reply, GOP_SHOT_FLIP, GOP_SHOT_ARGB2101010, 0, GOP_SHOT_LAYOUT_AUTO, GOP_SHOT_LAYOUT_PACKED10);
    check_reply(reply, GOP_SHOT_FLIP, GOP_SHOT_BGA, GOP_SHOT_FLAG_FLIPPED, GOP_SHOT_LAYOUT_AUTO, GOP_SHOT_LAYOUT_BGRA8);
    check_reply(reply, GOP_SHOT_BOOT, GOP_SHOT_BGRA8, GOP_SHOT_FLAG_FLIPPED, GOP_SHOT_LAYOUT_AUTO, GOP_SHOT_LAYOUT_BGRA8);
    check_reply(reply, GOP_SHOT_FLIP, GOP_SHOT_BGA, GOP_SHOT_FLAG_FLIPPED, GOP_SHOT_LAYOUT_PACKED10, GOP_SHOT_LAYOUT_PACKED10);
    check_reply(reply, GOP_SHOT_FLIP, GOP_SHOT_ARGB2101010, 0, GOP_SHOT_LAYOUT_BGRA8, GOP_SHOT_LAYOUT_BGRA8);

    GopShotLayout layout = GOP_SHOT_LAYOUT_AUTO;
    assert(gop_shot_decode_reply(NULL, 0, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    assert(gop_shot_decode_reply(NULL, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_AUTO, &layout) == EINVAL);
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_AUTO, NULL) == EINVAL);
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, (GopShotLayout)99, &layout) == EINVAL);
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES - 1, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    assert(gop_shot_decode_reply(reply, SIZE_MAX, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);

    *reply = (GopShotHeader){1, GOP_SHOT_WIDTH, GOP_SHOT_HEIGHT, GOP_SHOT_BGRA8, GOP_SHOT_FLIP, 0};
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);

    reply->version = GOP_SHOT_VERSION;
    reply->flags = 2u;
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    reply->flags = UINT32_MAX;
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    reply->flags = 0;

    reply->width = UINT32_MAX;
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    reply->width = GOP_SHOT_WIDTH;
    reply->height = UINT32_MAX;
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    reply->height = GOP_SHOT_HEIGHT;
    reply->source = GOP_SHOT_BOOT;
    reply->format = GOP_SHOT_BGA;
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_BGRA8, &layout) == EPROTO);
    reply->source = GOP_SHOT_FLIP;
    reply->format = GOP_SHOT_UBWC; // must be decompressed before decode_reply
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_AUTO, &layout) == EPROTO);
    reply->format = 0;
    assert(gop_shot_decode_reply(reply, GOP_SHOT_BYTES, GOP_SHOT_LAYOUT_PACKED10, &layout) == EPROTO);
    free(reply);

    check_scaled_reply(4522, 3200, 0);
    check_scaled_reply(3876, 2742, GOP_SHOT_FLAG_FLIPPED);
    check_scaled_reply(3200, 2136, 0);
    check_scaled_reply(2714, 1920, GOP_SHOT_FLAG_FLIPPED);
}

static void check_chunks(uint64_t stride)
{
    const size_t frame = GOP_SHOT_ROW_BYTES * GOP_SHOT_HEIGHT;
    const uint64_t end = (GOP_SHOT_HEIGHT - 1) * stride + GOP_SHOT_ROW_BYTES;
    const uint64_t base = 4096;
    assert(gop_shot_bounds(1, base + end, base, stride) == 0);
    assert(gop_shot_bounds(1, base + end - 1, base, stride) == EINVAL);
    size_t position = 0;
    while (position < frame) {
        uint64_t offset = 0;
        const size_t count = gop_shot_chunk(position, stride, &offset);
        assert(count > 0 && count <= GOP_SHOT_CHUNK_BYTES);
        assert(count <= frame - position);
        assert(offset + count <= end);
        if (stride == GOP_SHOT_ROW_BYTES) {
            assert(offset == position);
        } else {
            assert(offset == (position / GOP_SHOT_ROW_BYTES) * stride);
            assert(count == GOP_SHOT_ROW_BYTES);
        }
        position += count;
    }
    uint64_t offset = 0;
    assert(gop_shot_chunk(position, stride, &offset) == 0);
    assert(gop_shot_chunk(SIZE_MAX, stride, &offset) == 0);
}

static void check_scaled_chunks(uint32_t width, uint32_t height, uint64_t stride)
{
    const size_t row_bytes = (size_t)width * 4u;
    const size_t frame = row_bytes * (size_t)height;
    const uint64_t end = ((uint64_t)height - 1u) * stride + row_bytes;
    assert(gop_shot_bounds_sized(1, 4096 + end, 4096, stride, width, height) == 0);
    assert(gop_shot_bounds_sized(1, 4096 + end - 1, 4096, stride, width, height) == EINVAL);
    size_t position = 0;
    while (position < frame) {
        uint64_t offset = 0;
        const size_t count = gop_shot_chunk_sized(position, stride, width, height, &offset);
        assert(count > 0 && count <= GOP_SHOT_CHUNK_BYTES);
        assert(count <= frame - position);
        assert(offset + count <= end);
        position += count;
    }
    uint64_t offset = 0;
    assert(gop_shot_chunk_sized(position, stride, width, height, &offset) == 0);
}

int main(void)
{
    check_pixel(0xc0000000, 1, (uint8_t[]){0, 0, 0, 255});
    check_pixel(0x3fffffff, 1, (uint8_t[]){255, 255, 255, 255});
    check_pixel(1023u << 20, 1, (uint8_t[]){255, 0, 0, 255});
    check_pixel(1023u << 10, 1, (uint8_t[]){0, 255, 0, 255});
    check_pixel(1023u, 1, (uint8_t[]){0, 0, 255, 255});
    check_pixel((511u << 20) | (512u << 10) | 256u, 1, (uint8_t[]){127, 128, 64, 255});
    check_pixel(0x00123456, 0, (uint8_t[]){0x12, 0x34, 0x56, 0xff});
    assert(gop_shot_srgb8(2) == 0 && gop_shot_srgb8(3) == 1);
    assert(gop_shot_srgb8(1020) == 254 && gop_shot_srgb8(1021) == 255);
    check_replies();

    check_chunks(GOP_SHOT_ROW_BYTES);
    check_chunks(GOP_SHOT_ROW_BYTES + 64);
    check_chunks(UINT16_MAX);
    check_scaled_chunks(4522, 3200, 18112);
    check_scaled_chunks(2714, 1920, 10880);
    assert(gop_shot_bounds(1, UINT64_MAX, 0, GOP_SHOT_ROW_BYTES - 1) == EINVAL);
    assert(gop_shot_bounds(1, UINT64_MAX, 0, UINT64_MAX) == EINVAL);
    assert(gop_shot_bounds(1, 1, UINT64_MAX, GOP_SHOT_ROW_BYTES) == EINVAL);
    assert(gop_shot_bounds(1, UINT64_MAX, UINT64_MAX - 1, GOP_SHOT_ROW_BYTES) == EINVAL);

    assert(gop_shot_access(0, 1, 0) == ENOENT);
    assert(gop_shot_access(1, 0, 0) == EPERM);
    assert(gop_shot_access(1, 1, 1) == EPERM);
    assert(gop_shot_access(1, 1, 0) == 0);
    assert(gop_shot_bounds(0, 0, 0, GOP_SHOT_ROW_BYTES) == ENXIO);
    puts("gop-shot host tests passed");
    return 0;
}
