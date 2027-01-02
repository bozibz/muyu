// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host unit tests for muyu-camera (CameraFrame.h: ABI validation,
// RAW10->BGRA rendering, P6 PPM output, and CLI argument parsing).
#define MUYU_ISP_SINGLE_THREAD 1
#include "../CameraFrame.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void pack_raw10_row(uint8_t *dst, const uint16_t *pixels, uint32_t width)
{
    for (uint32_t x = 0; x < width; x += 4u) {
        uint8_t *g = dst + (x / 4u) * 5u;
        uint32_t p0 = pixels[x + 0u] & 0x3ffu;
        uint32_t p1 = pixels[x + 1u] & 0x3ffu;
        uint32_t p2 = pixels[x + 2u] & 0x3ffu;
        uint32_t p3 = pixels[x + 3u] & 0x3ffu;
        g[0] = (uint8_t)(p0 >> 2);
        g[1] = (uint8_t)(p1 >> 2);
        g[2] = (uint8_t)(p2 >> 2);
        g[3] = (uint8_t)(p3 >> 2);
        g[4] = (uint8_t)((p0 & 3u) | ((p1 & 3u) << 2) | ((p2 & 3u) << 4) | ((p3 & 3u) << 6));
    }
}

static void test_frame_validation_and_sizing(void)
{
    MuyuCameraLiveFrame f = {
        .version = kMuyuCameraLiveVersion,
        .sensor = kMuyuCameraRear,
        .slot = 0,
        .width = 64,
        .height = 48,
        .stride = (64u / 4u) * 5u,
        .bayer = kMuyuCameraRggb,
        .black = 64,
        .exposure = 1000,
        .gain = 1024,
        .gainUnit = 1024,
        .bytes = ((64u / 4u) * 5u) * 48u,
        .sequence = 1,
    };
    assert(muyuCameraFrameValid(&f, f.bytes) == 1);
    assert(muyuCameraFrameValid(&f, f.bytes - 1u) == 0);
    assert(muyuCameraFrameValid(NULL, f.bytes) == 0);

    MuyuCameraLiveFrame bad = f;
    bad.version = 1;
    assert(muyuCameraFrameValid(&bad, f.bytes) == 0);
    bad = f;
    bad.slot = kMuyuCameraSlots;
    assert(muyuCameraFrameValid(&bad, f.bytes) == 0);
    bad = f;
    bad.sensor = 99;
    assert(muyuCameraFrameValid(&bad, f.bytes) == 0);
    bad = f;
    bad.width = 62; // not multiple of 4
    assert(muyuCameraFrameValid(&bad, f.bytes) == 0);
    bad = f;
    bad.height = 47; // not even
    assert(muyuCameraFrameValid(&bad, f.bytes) == 0);
    bad = f;
    bad.bayer = 4;
    assert(muyuCameraFrameValid(&bad, f.bytes) == 0);
    bad = f;
    bad.black = 1023;
    assert(muyuCameraFrameValid(&bad, f.bytes) == 0);
    bad = f;
    bad.stride = 79;
    assert(muyuCameraFrameValid(&bad, f.bytes) == 0);

    uint32_t w = 0, h = 0;
    assert(muyuCameraDefaultSize(&f, &w, &h) == 0);
    assert(w == 32u && h == 24u);

    MuyuCameraLiveFrame oddHalf = f;
    oddHalf.width = 12; // half is 6 (even)
    oddHalf.height = 10; // half is 5 -> rounded down to 4
    assert(muyuCameraDefaultSize(&oddHalf, &w, &h) == 0);
    assert(w == 6u && h == 4u);
    assert(muyuCameraDefaultSize(NULL, &w, &h) == -1);
}

static void test_render_and_ppm(void)
{
    const uint32_t srcW = 64, srcH = 48;
    const uint32_t stride = (srcW / 4u) * 5u;
    const size_t rawBytes = (size_t)stride * srcH;
    uint8_t *raw = (uint8_t *)calloc(1, rawBytes);
    uint16_t *rowPx = (uint16_t *)calloc(srcW, sizeof(uint16_t));
    uint16_t *lin = (uint16_t *)calloc((size_t)srcW * srcH, sizeof(uint16_t));
    assert(raw && rowPx && lin);

    for (uint32_t y = 0; y < srcH; ++y) {
        for (uint32_t x = 0; x < srcW; ++x) {
            rowPx[x] = (uint16_t)(256u + ((x * 5u + y * 3u) & 0xffu));
        }
        pack_raw10_row(raw + (size_t)y * stride, rowPx, srcW);
    }

    for (unsigned s = kMuyuCameraRear; s <= kMuyuCameraFront; ++s) {
        MuyuCameraLiveFrame f = {
            .version = kMuyuCameraLiveVersion,
            .sensor = s,
            .slot = 1,
            .width = srcW,
            .height = srcH,
            .stride = stride,
            .bayer = s == kMuyuCameraRear ? kMuyuCameraRggb : kMuyuCameraBggr,
            .black = 64,
            .exposure = 500,
            .gain = 1024,
            .gainUnit = 1024,
            .bytes = (uint32_t)rawBytes,
            .sequence = 42,
        };
        uint32_t dstW = 0, dstH = 0;
        assert(muyuCameraDefaultSize(&f, &dstW, &dstH) == 0);
        size_t bgraStride = (size_t)dstW * 4u;
        uint8_t *bgra = (uint8_t *)calloc(dstH, bgraStride);
        assert(bgra);
        MuyuIspAwbState awb = {0};
        assert(muyuCameraRenderBgra(&f, raw, rawBytes, lin, (size_t)srcW * srcH,
                                    &awb, bgra, bgraStride, dstW, dstH) == 0);
        // Verify alpha channel and non-trivial luma.
        uint64_t sum = 0;
        for (size_t i = 0; i < (size_t)dstW * dstH; ++i) {
            assert(bgra[i * 4u + 3u] == 255u);
            sum += bgra[i * 4u + 0u] + bgra[i * 4u + 1u] + bgra[i * 4u + 2u];
        }
        assert(sum > 0);
        free(bgra);
    }

    // Verify exact P6 PPM encoding & BGRA -> RGB channel order.
    const uint8_t testBgra[2 * 8] = {
        /* (0,0): B=10, G=20, R=30 */  10, 20, 30, 255,
        /* (1,0): B=40, G=50, R=60 */  40, 50, 60, 255,
        /* (0,1): B=70, G=80, R=90 */  70, 80, 90, 255,
        /* (1,1): B=11, G=22, R=33 */  11, 22, 33, 255,
    };
    char tmpl[] = "/tmp/muyu-cam-ppm-XXXXXX";
    int fd = mkstemp(tmpl);
    assert(fd >= 0);
    close(fd);
    assert(muyuCameraSavePpm(tmpl, testBgra, 8, 2, 2) == 0);
    FILE *fp = fopen(tmpl, "rb");
    assert(fp);
    uint8_t fileBuf[64] = {0};
    size_t got = fread(fileBuf, 1, sizeof fileBuf, fp);
    fclose(fp);
    unlink(tmpl);

    const char expectedHdr[] = "P6\n2 2\n255\n";
    const size_t hdrLen = sizeof(expectedHdr) - 1u;
    const uint8_t expectedRgb[12] = {
        30, 20, 10,  60, 50, 40,
        90, 80, 70,  33, 22, 11,
    };
    assert(got == hdrLen + sizeof(expectedRgb));
    assert(memcmp(fileBuf, expectedHdr, hdrLen) == 0);
    assert(memcmp(fileBuf + hdrLen, expectedRgb, sizeof(expectedRgb)) == 0);

    free(lin);
    free(rowPx);
    free(raw);
}

static void test_cli_args(void)
{
    MuyuCameraCliOpts opts;

    const char *probeArgs[] = { "muyu-camera", "--probe" };
    assert(muyuCameraParseArgs(2, probeArgs, &opts) == 0);
    assert(opts.probe == 1 && opts.sensor == 0 && opts.dumpPpm == 0);

    const char *probePpm[] = { "muyu-camera", "--probe", "--dump-ppm", "/tmp/p" };
    assert(muyuCameraParseArgs(4, probePpm, &opts) == 0);
    assert(opts.probe == 1 && opts.dumpPpm == 1 && strcmp(opts.ppmPath, "/tmp/p") == 0);

    const char *rearArgs[] = {
        "muyu-camera", "--rear", "out.png", "--frames", "5", "--lens", "512", "--dump-ppm", "out.ppm"
    };
    assert(muyuCameraParseArgs(9, rearArgs, &opts) == 0);
    assert(opts.sensor == kMuyuCameraRear && opts.frames == 5u && opts.lens == 512u &&
           opts.dumpPpm == 1 && strcmp(opts.outPath, "out.png") == 0 &&
           strcmp(opts.ppmPath, "out.ppm") == 0);

    const char *frontPpmOnly[] = { "muyu-camera", "--front", "frame.ppm", "--dump-ppm" };
    assert(muyuCameraParseArgs(4, frontPpmOnly, &opts) == 0);
    assert(opts.sensor == kMuyuCameraFront && opts.dumpPpm == 1 &&
           opts.ppmPath == NULL && strcmp(opts.outPath, "frame.ppm") == 0);

    // Invalid invocations must be rejected.
    const char *emptyArgs[] = { "muyu-camera" };
    assert(muyuCameraParseArgs(1, emptyArgs, &opts) != 0);
    const char *badLens[] = { "muyu-camera", "--rear", "a.png", "--lens", "1024" };
    assert(muyuCameraParseArgs(5, badLens, &opts) != 0);
    const char *badFrames[] = { "muyu-camera", "--rear", "a.png", "--frames", "0" };
    assert(muyuCameraParseArgs(5, badFrames, &opts) != 0);
    const char *conflict[] = { "muyu-camera", "--probe", "--rear", "a.png" };
    assert(muyuCameraParseArgs(4, conflict, &opts) != 0);
    const char *probePpmNoPrefix[] = { "muyu-camera", "--probe", "--dump-ppm" };
    assert(muyuCameraParseArgs(3, probePpmNoPrefix, &opts) != 0);
}

int main(void)
{
    test_frame_validation_and_sizing();
    test_render_and_ppm();
    test_cli_args();
    puts("muyu-camera host tests: validation, RAW10->BGRA, PPM, CLI parsing PASSED");
    return 0;
}
