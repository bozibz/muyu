// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C frame validation, BGRA rendering, PPM encoding, and CLI argument
// parsing shared by CameraClient.m, main.m, and host unit tests.
#pragma once

#include "../../drivers/soc/camera/MuyuCameraABI.h"
#include "../camera-extension/MuyuCameraIsp.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline int muyuCameraFrameValid(const MuyuCameraLiveFrame *f, size_t rawAvail)
{
    if (!f) return 0;
    if (f->version != kMuyuCameraLiveVersion || f->slot >= kMuyuCameraSlots) return 0;
    if (!muyuIspSensorParams(f->sensor)) return 0;
    if (f->width < 8u || f->height < 8u || (f->width & 3u) != 0u || (f->height & 1u) != 0u) return 0;
    if (f->bayer >= 4u || f->black >= 1023u) return 0;
    if (f->stride < (uint64_t)(f->width / 4u) * 5u) return 0;
    if ((uint64_t)f->stride * f->height > f->bytes) return 0;
    if (f->bytes > kMuyuCameraSlotBytes || f->bytes > rawAvail) return 0;
    return 1;
}

// Even-aligned half-resolution output matching the sensor's aspect ratio.
static inline int muyuCameraDefaultSize(const MuyuCameraLiveFrame *f, uint32_t *dstW, uint32_t *dstH)
{
    if (!f || !dstW || !dstH) return -1;
    if (f->width < 8u || f->height < 8u || (f->width & 3u) != 0u || (f->height & 1u) != 0u) return -1;
    *dstW = (f->width / 2u) & ~1u;
    *dstH = (f->height / 2u) & ~1u;
    return 0;
}

// Validate a live frame and render its MIPI RAW10 payload into 32BGRA using the
// shared MuyuCameraIsp.h pipeline.
static inline int muyuCameraRenderBgra(const MuyuCameraLiveFrame *f,
                                       const uint8_t *raw, size_t rawAvail,
                                       uint16_t *lin, size_t linCap,
                                       MuyuIspAwbState *awb,
                                       uint8_t *bgra, size_t bgraStride,
                                       uint32_t dstW, uint32_t dstH)
{
    if (!raw || !lin || !awb || !bgra || !muyuCameraFrameValid(f, rawAvail)) return -1;
    if (dstW < 4u || dstH < 4u || (dstW & 1u) != 0u || (dstH & 1u) != 0u) return -1;
    if (bgraStride < (uint64_t)dstW * 4u) return -1;
    const float sensorGain = muyuIspSensorGain(f->gain, f->gainUnit);
    return muyuIspRenderSensor(f->sensor, raw, f->bytes, f->width, f->height, f->stride,
                               f->bayer, f->black, lin, linCap, awb, sensorGain, NULL,
                               0 /* 32BGRA */, bgra, bgraStride, NULL, 0, dstW, dstH);
}

// Write a 32BGRA buffer (little-endian [B, G, R, X]) as a binary P6 PPM image.
static inline int muyuCameraWritePpm(const uint8_t *bgra, size_t bgraStride,
                                     uint32_t width, uint32_t height, FILE *fp)
{
    if (!bgra || !fp || width == 0u || height == 0u || bgraStride < (size_t)width * 4u)
        return -1;
    if (fprintf(fp, "P6\n%u %u\n255\n", width, height) < 0)
        return -1;
    const size_t rowBytes = (size_t)width * 3u;
    uint8_t *rgbRow = (uint8_t *)malloc(rowBytes);
    if (!rgbRow)
        return -1;
    int rc = 0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *src = bgra + (size_t)y * bgraStride;
        for (uint32_t x = 0; x < width; ++x) {
            rgbRow[x * 3u + 0u] = src[x * 4u + 2u]; /* R */
            rgbRow[x * 3u + 1u] = src[x * 4u + 1u]; /* G */
            rgbRow[x * 3u + 2u] = src[x * 4u + 0u]; /* B */
        }
        if (fwrite(rgbRow, 1, rowBytes, fp) != rowBytes) {
            rc = -1;
            break;
        }
    }
    free(rgbRow);
    return rc;
}

static inline int muyuCameraSavePpm(const char *path, const uint8_t *bgra, size_t bgraStride,
                                    uint32_t width, uint32_t height)
{
    if (!path || !path[0])
        return -1;
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return -1;
    int rc = muyuCameraWritePpm(bgra, bgraStride, width, height, fp);
    if (fclose(fp) != 0)
        rc = -1;
    if (rc != 0)
        (void)remove(path);
    return rc;
}

typedef struct {
    unsigned    sensor;    /* 0, kMuyuCameraRear, or kMuyuCameraFront */
    unsigned    frames;    /* >= 1 */
    uint32_t    lens;      /* 0..kMuyuCameraLensMax or kMuyuCameraLensKeep */
    int         probe;     /* 0 or 1 */
    int         dumpPpm;   /* 0 or 1 */
    const char *outPath;   /* PNG output path (or PPM path when dumpPpm && !ppmPath) */
    const char *ppmPath;   /* explicit PPM output path (optional) */
} MuyuCameraCliOpts;

static inline int muyuCameraParseArgs(int argc, const char *const *argv, MuyuCameraCliOpts *opts)
{
    if (!opts)
        return -1;
    memset(opts, 0, sizeof *opts);
    opts->frames = 1u;
    opts->lens = kMuyuCameraLensKeep;

    for (int i = 1; i < argc; ++i) {
        if (!argv[i])
            return -1;
        if (strcmp(argv[i], "--probe") == 0) {
            opts->probe = 1;
        } else if ((strcmp(argv[i], "--rear") == 0 || strcmp(argv[i], "--front") == 0) &&
                   i + 1 < argc && argv[i + 1] && argv[i + 1][0] && argv[i + 1][0] != '-') {
            opts->sensor = (strcmp(argv[i], "--rear") == 0) ? kMuyuCameraRear : kMuyuCameraFront;
            opts->outPath = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc && argv[i + 1]) {
            char *end = NULL;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || !end || *end || !n || n > UINT32_MAX)
                return -1;
            opts->frames = (unsigned)n;
        } else if (strcmp(argv[i], "--lens") == 0 && i + 1 < argc && argv[i + 1]) {
            char *end = NULL;
            errno = 0;
            unsigned long n = strtoul(argv[++i], &end, 10);
            if (errno || !end || *end || n > kMuyuCameraLensMax)
                return -1;
            opts->lens = (uint32_t)n;
        } else if (strcmp(argv[i], "--dump-ppm") == 0) {
            opts->dumpPpm = 1;
            if (i + 1 < argc && argv[i + 1] && argv[i + 1][0] && argv[i + 1][0] != '-') {
                opts->ppmPath = argv[++i];
            }
        } else {
            return -1;
        }
    }

    if (!opts->probe && !opts->sensor)
        return -1;
    if (opts->probe && opts->sensor)
        return -1;
    if (opts->dumpPpm && !opts->ppmPath && !opts->outPath)
        return -1;
    return 0;
}
