// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraIsp.h - Clean-room userland MIPI RAW10 -> BT.709 420v / 32BGRA ISP
// for Xiaomi Pad 7 Pro (muyu, SM8635) CoreMediaIO camera extension.
//
// Features:
//   - All 4 MuyuCameraABI.h Bayer orders (GRBG=0, BGGR=1, RGGB=2, GBRG=3) + 180-deg rotation
//   - Clean-room radial lens shading (strength == 0.0f fast skip, zero stock vendor tables)
//   - Neutral-midtone AWB + dual-anchor highlight-safe digital gain with temporal EMA
//   - Gain-adaptive 5x5 Malvar-He-Cutler / 3x3 bilinear demosaic
//   - Row-normalized Q8 3x3 linear CCM (exact row sum == 256)
//   - 4096-entry monotonic C1 filmic highlight roll-off + IEC 61966-2-1 sRGB OETF + S-curve LUT
//   - Edge-preserving 2D spatial + motion-adaptive 3D temporal denoise (420v)
//   - BT.709 limited-range 420v (Y[16..235], Cb/Cr[16..240]) and 32BGRA output
#pragma once

#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

#include "MuyuCameraABI.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Bayer order & RAW10 unpack primitives (MuyuCameraABI.h enum order)
// ---------------------------------------------------------------------------
// Phase values: 0 = R, 1 = Gr (G on R-row), 2 = Gb (G on B-row), 3 = B.
static inline uint32_t muyuIspBayerPhase(uint32_t bayer, uint32_t y, uint32_t x)
{
    static const uint8_t kPhase[4][4] = {
        /* kMuyuCameraGrbg (0): (0,0)=Gr (0,1)=R  (1,0)=B  (1,1)=Gb */ {1u, 0u, 3u, 2u},
        /* kMuyuCameraBggr (1): (0,0)=B  (0,1)=Gb (1,0)=Gr (1,1)=R  */ {3u, 2u, 1u, 0u},
        /* kMuyuCameraRggb (2): (0,0)=R  (0,1)=Gr (1,0)=Gb (1,1)=B  */ {0u, 1u, 2u, 3u},
        /* kMuyuCameraGbrg (3): (0,0)=Gb (0,1)=B  (1,0)=R  (1,1)=Gr */ {2u, 3u, 0u, 1u},
    };
    return kPhase[bayer & 3u][((y & 1u) << 1) | (x & 1u)];
}

static inline void muyuIspBayerRedOffset(uint32_t bayer, uint32_t *outRow, uint32_t *outCol)
{
    switch (bayer & 3u) {
    case kMuyuCameraGrbg: *outRow = 0u; *outCol = 1u; break;
    case kMuyuCameraBggr: *outRow = 1u; *outCol = 1u; break;
    case kMuyuCameraRggb: *outRow = 0u; *outCol = 0u; break;
    default:              *outRow = 1u; *outCol = 0u; break; /* kMuyuCameraGbrg */
    }
}

static inline void muyuIspRaw10Group(const uint8_t p[5], uint32_t out[4])
{
    const uint32_t lsb = p[4];
    out[0] = ((uint32_t)p[0] << 2) | ((lsb >> 0) & 3u);
    out[1] = ((uint32_t)p[1] << 2) | ((lsb >> 2) & 3u);
    out[2] = ((uint32_t)p[2] << 2) | ((lsb >> 4) & 3u);
    out[3] = ((uint32_t)p[3] << 2) | ((lsb >> 6) & 3u);
}

static inline float muyuIspSrgbOetf(float t)
{
    if (!(t > 0.0f)) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return (t <= 0.0031308f) ? (12.92f * t) : (1.055f * powf(t, 1.0f / 2.4f) - 0.055f);
}

// ---------------------------------------------------------------------------
// State structs & configuration
// ---------------------------------------------------------------------------
typedef struct {
    float gainR;
    float gainB;
    float digital;
    float missing;
    int   initialized;
} MuyuIspAwbState;

static inline float muyuIspSensorGain(uint32_t gain, uint32_t gainUnit)
{
    return (float)gain / (float)(gainUnit ? gainUnit : 1024u);
}

// Clean-room parametric radial lens shading:
//   g(r^2) = 1 + strength * (k2 * r^2 + k4 * r^4), clamped to [1.0, maxGain].
// When strength == 0.0f (or non-positive / non-finite), shading is skipped completely.
typedef struct {
    float strength; // 0.0f -> skip shading completely (zero work)
    float k2;       // quadratic radial falloff coefficient (>= 0)
    float k4;       // quartic radial falloff coefficient (>= 0)
    float cx;       // normalized optical center X in [0..1] (0.5 = center)
    float cy;       // normalized optical center Y in [0..1] (0.5 = center)
    float maxGain;  // upper clamp (default 4.0f if <= 1.0f)
} MuyuRadialShading;

typedef struct {
    uint8_t *tmpY;
    uint8_t *tmpUV;
    uint8_t *prevY;
    uint8_t *prevUV;
    size_t   capY;
    size_t   capUV;
    uint32_t prevW;
    uint32_t prevH;
    int      prevValid;
} MuyuIspDenoiseBuf;

static inline void muyuIspDenoiseReset(MuyuIspDenoiseBuf *dn)
{
    if (!dn) return;
    dn->prevValid = 0;
    dn->prevW = 0;
    dn->prevH = 0;
}

static inline void muyuIspDenoiseFree(MuyuIspDenoiseBuf *dn)
{
    if (!dn) return;
    free(dn->tmpY);
    free(dn->tmpUV);
    free(dn->prevY);
    free(dn->prevUV);
    memset(dn, 0, sizeof(*dn));
}

static inline int muyuIspDenoiseEnsure(MuyuIspDenoiseBuf *dn, uint32_t dstW, uint32_t dstH)
{
    if (!dn || dstW < 4 || dstH < 4 || (dstW & 1u) || (dstH & 1u)) return -1;
    const size_t needY = (size_t)dstW * dstH;
    const size_t needUV = (size_t)dstW * (dstH / 2u);
    if (needY > dn->capY) {
        uint8_t *ty = (uint8_t *)malloc(needY);
        uint8_t *py = (uint8_t *)malloc(needY);
        if (!ty || !py) {
            free(ty);
            free(py);
            return -1;
        }
        free(dn->tmpY);
        free(dn->prevY);
        dn->tmpY = ty;
        dn->prevY = py;
        dn->capY = needY;
        dn->prevValid = 0;
    }
    if (needUV > dn->capUV) {
        uint8_t *tuv = (uint8_t *)malloc(needUV);
        uint8_t *puv = (uint8_t *)malloc(needUV);
        if (!tuv || !puv) {
            free(tuv);
            free(puv);
            return -1;
        }
        free(dn->tmpUV);
        free(dn->prevUV);
        dn->tmpUV = tuv;
        dn->prevUV = puv;
        dn->capUV = needUV;
        dn->prevValid = 0;
    }
    if (dn->prevW != dstW || dn->prevH != dstH) {
        dn->prevValid = 0;
        dn->prevW = dstW;
        dn->prevH = dstH;
    }
    return 0;
}

#define MUYU_ISP_LUT_HEADROOM 1.36f

// Row-normalized Q8 linear Color Correction Matrix (each row strictly sums to 256).
typedef struct {
    int32_t rr, rg, rb;
    int32_t gr, gg, gb;
    int32_t br, bg, bb;
} MuyuIspCcm;

#define MUYU_ISP_DEFAULT_CCM                                                 \
    {                                                                        \
        424, -132, -36,                                                      \
        -68,  392, -68,                                                      \
        -24, -132, 412,                                                      \
    }

static inline MuyuIspCcm muyuIspAdaptCcm(MuyuIspCcm base, uint32_t noiseLevel)
{
    if (noiseLevel > 256u) noiseLevel = 256u;
    const int32_t s = 256 - (int32_t)(noiseLevel >> 2);
    MuyuIspCcm m;
    m.rg = (base.rg * s) / 256;
    m.rb = (base.rb * s) / 256;
    m.rr = 256 - m.rg - m.rb;
    m.gr = (base.gr * s) / 256;
    m.gb = (base.gb * s) / 256;
    m.gg = 256 - m.gr - m.gb;
    m.br = (base.br * s) / 256;
    m.bg = (base.bg * s) / 256;
    m.bb = 256 - m.br - m.bg;
    return m;
}

typedef struct {
    int               rotate180;
    MuyuIspCcm        ccm;
    MuyuRadialShading shading;
} MuyuIspSensorParams;

// Default per-sensor ISP parameters for muyu.
// Radial lens shading defaults to strength == 0.0f (clean pass-through skip)
// until real lens calibration is measured on hardware (待对照 muyu 实时 FDT/厂商模块核实).
static inline const MuyuIspSensorParams *muyuIspSensorParams(uint32_t sensor)
{
    static const MuyuIspSensorParams kParams[3] = {
        {0, {256, 0, 0, 0, 256, 0, 0, 0, 256}, {0.0f, 0.0f, 0.0f, 0.5f, 0.5f, 4.0f}},
        /* kMuyuCameraRear (1) */
        {0, MUYU_ISP_DEFAULT_CCM, {0.0f, 0.0f, 0.0f, 0.5f, 0.5f, 4.0f}},
        /* kMuyuCameraFront (2) */
        {0, MUYU_ISP_DEFAULT_CCM, {0.0f, 0.0f, 0.0f, 0.5f, 0.5f, 4.0f}},
    };
    if (sensor != kMuyuCameraRear && sensor != kMuyuCameraFront) return NULL;
    return &kParams[sensor];
}

// ---------------------------------------------------------------------------
// 4096-entry monotonic tone + sRGB OETF LUT
// ---------------------------------------------------------------------------
static inline void muyuIspInitToneLut4096(uint8_t lut[4096])
{
    const double headroom = (double)MUYU_ISP_LUT_HEADROOM;
    const double knee = 0.72;
    const double span = headroom - knee;
    const double outSpan = 1.0 - knee;
    for (unsigned i = 0; i < 4096u; ++i) {
        double x = headroom * ((double)i / 4095.0);
        x = (x <= 0.003) ? 0.0 : (x - 0.003) / (1.0 - 0.003);
        if (x > headroom) x = headroom;

        double t;
        if (x <= knee) {
            t = x;
        } else {
            const double u = (x - knee) / span;
            const double h = ((span - 2.0 * outSpan) * u + (3.0 * outSpan - 2.0 * span)) * u * u + span * u;
            t = knee + h;
        }
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;

        const double s = (double)muyuIspSrgbOetf((float)t);
        const double sc = s * s * (3.0 - 2.0 * s);
        const double y = 0.90 * s + 0.10 * sc;

        int v = (int)lrint(y * 255.0);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        lut[i] = (uint8_t)v;
    }
}

static uint8_t gMuyuToneLut4096[4096];
static inline void muyuIspInitGlobalToneLut(void) { muyuIspInitToneLut4096(gMuyuToneLut4096); }

static inline const uint8_t *muyuIspToneLut4096(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, muyuIspInitGlobalToneLut);
    return gMuyuToneLut4096;
}

static inline uint32_t muyuIspClampU32(int32_t v, uint32_t lo, uint32_t hi)
{
    if (v < (int32_t)lo) return lo;
    if (v > (int32_t)hi) return hi;
    return (uint32_t)v;
}

static inline int32_t muyuIspClampI32(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint8_t muyuIspClampU8(int32_t v, int32_t lo, int32_t hi)
{
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

static inline int muyuIspCropRect(uint32_t srcW, uint32_t srcH, uint32_t dstW, uint32_t dstH,
                                  uint32_t *cropX, uint32_t *cropY, uint32_t *cropW, uint32_t *cropH)
{
    if (srcW < 8 || srcH < 8 || (srcW & 3u) || (srcH & 1u) ||
        dstW < 4 || dstH < 4 || (dstW & 1u) || (dstH & 1u)) {
        return -1;
    }
    uint32_t cw = srcW;
    uint32_t ch = srcH;
    if ((uint64_t)srcW * dstH > (uint64_t)srcH * dstW) {
        cw = (uint32_t)(((uint64_t)srcH * dstW) / dstH) & ~1u;
        if (cw < 8) cw = 8;
        if (cw > srcW) cw = srcW;
    } else if ((uint64_t)srcW * dstH < (uint64_t)srcH * dstW) {
        ch = (uint32_t)(((uint64_t)srcW * dstH) / dstW) & ~1u;
        if (ch < 8) ch = 8;
        if (ch > srcH) ch = srcH;
    }
    *cropW = cw;
    *cropH = ch;
    *cropX = ((srcW - cw) / 2u) & ~1u;
    *cropY = ((srcH - ch) / 2u) & ~1u;
    return 0;
}

// ---------------------------------------------------------------------------
// Clean-room radial lens shading (strength == 0.0f -> exact fast skip)
// ---------------------------------------------------------------------------
static inline int muyuIspRadialShadingActive(const MuyuRadialShading *sh)
{
    if (!sh) return 0;
    if (!isfinite(sh->strength) || sh->strength <= 0.0f) return 0;
    if (!isfinite(sh->k2) || !isfinite(sh->k4)) return 0;
    if (sh->k2 <= 0.0f && sh->k4 <= 0.0f) return 0;
    return 1;
}

static inline void muyuIspApplyRadialShadingRow(const MuyuRadialShading *sh,
                                                uint32_t y, uint32_t w, uint32_t h,
                                                uint32_t full, uint16_t *row)
{
    if (!muyuIspRadialShadingActive(sh)) return;
    const float cx = (isfinite(sh->cx) && sh->cx >= 0.0f && sh->cx <= 1.0f) ? sh->cx : 0.5f;
    const float cy = (isfinite(sh->cy) && sh->cy >= 0.0f && sh->cy <= 1.0f) ? sh->cy : 0.5f;
    const float k2 = sh->k2 > 0.0f ? sh->k2 : 0.0f;
    const float k4 = sh->k4 > 0.0f ? sh->k4 : 0.0f;
    const float maxG = (isfinite(sh->maxGain) && sh->maxGain > 1.0f) ? sh->maxGain : 4.0f;
    const float strength = sh->strength;

    const float invHalfW = 2.0f / (float)w;
    const float invHalfH = 2.0f / (float)h;
    const float dy = (((float)y + 0.5f) * invHalfH) - (2.0f * cy);
    const float dy2 = dy * dy;
    const float fullF = (float)full;

    for (uint32_t x = 0; x < w; ++x) {
        const float dx = (((float)x + 0.5f) * invHalfW) - (2.0f * cx);
        // Normalized r^2 in [0..1] for centered optical axis (max corner r^2 = 1 + 1 = 2 -> /2).
        const float r2 = 0.5f * (dx * dx + dy2);
        float g = 1.0f + strength * (k2 * r2 + k4 * r2 * r2);
        if (!isfinite(g) || g < 1.0f) g = 1.0f;
        if (g > maxG) g = maxG;
        const float v = (float)row[x] * g + 0.5f;
        row[x] = (uint16_t)(int32_t)(v < fullF ? v : fullF);
    }
}

// ---------------------------------------------------------------------------
// RAW10 unpack + black subtraction + optional rotation + optional radial shading
// ---------------------------------------------------------------------------
typedef struct {
    const uint8_t           *raw;
    uint16_t                *lin;
    uint32_t                 srcW;
    uint32_t                 srcH;
    uint32_t                 stride;
    uint32_t                 black;
    int                      rotate180;
    const MuyuRadialShading *shading; // NULL when strength == 0.0f
    uint32_t                 strips;
} MuyuIspUnpackJob;

static inline void muyuIspUnpackRows(const MuyuIspUnpackJob *job, uint32_t y0, uint32_t y1)
{
    const uint32_t w = job->srcW;
    const uint32_t h = job->srcH;
    const uint32_t groups = w >> 2;
    const uint32_t blk = job->black;
    const uint32_t full = 1023u - blk;

    for (uint32_t dy = y0; dy < y1; ++dy) {
        const uint32_t sy = job->rotate180 ? (h - 1u - dy) : dy;
        const uint8_t *line = job->raw + (size_t)sy * job->stride;
        uint16_t *dst = job->lin + (size_t)dy * w;
        if (!job->rotate180) {
            for (uint32_t g = 0; g < groups; ++g) {
                uint32_t v[4];
                muyuIspRaw10Group(line + (size_t)g * 5u, v);
                dst[g * 4u + 0u] = (uint16_t)(v[0] > blk ? v[0] - blk : 0u);
                dst[g * 4u + 1u] = (uint16_t)(v[1] > blk ? v[1] - blk : 0u);
                dst[g * 4u + 2u] = (uint16_t)(v[2] > blk ? v[2] - blk : 0u);
                dst[g * 4u + 3u] = (uint16_t)(v[3] > blk ? v[3] - blk : 0u);
            }
        } else {
            for (uint32_t g = 0; g < groups; ++g) {
                uint32_t v[4];
                muyuIspRaw10Group(line + (size_t)g * 5u, v);
                const uint32_t rx = w - 1u - g * 4u;
                dst[rx - 0u] = (uint16_t)(v[0] > blk ? v[0] - blk : 0u);
                dst[rx - 1u] = (uint16_t)(v[1] > blk ? v[1] - blk : 0u);
                dst[rx - 2u] = (uint16_t)(v[2] > blk ? v[2] - blk : 0u);
                dst[rx - 3u] = (uint16_t)(v[3] > blk ? v[3] - blk : 0u);
            }
        }
        if (job->shading) {
            muyuIspApplyRadialShadingRow(job->shading, dy, w, h, full, dst);
        }
    }
}

#if defined(__APPLE__) && !defined(MUYU_ISP_SINGLE_THREAD)
static inline void muyuIspUnpackStrip(void *ctx, size_t idx)
{
    const MuyuIspUnpackJob *job = (const MuyuIspUnpackJob *)ctx;
    const uint32_t y0 = (uint32_t)((uint64_t)idx * job->srcH / job->strips);
    const uint32_t y1 = (uint32_t)((uint64_t)(idx + 1u) * job->srcH / job->strips);
    muyuIspUnpackRows(job, y0, y1);
}
#endif

// ---------------------------------------------------------------------------
// Neutral-midtone AWB + dual-anchor digital gain
// ---------------------------------------------------------------------------
static inline void muyuIspUpdateAwb(const uint16_t *lin, uint32_t srcW, uint32_t srcH,
                                    uint32_t effBayer, uint32_t black, float sensorGain,
                                    MuyuIspAwbState *awb)
{
    const uint32_t full = 1023u - black;
    uint32_t rRow = 0, rCol = 0;
    muyuIspBayerRedOffset(effBayer, &rRow, &rCol);
    const uint32_t bRow = rRow ^ 1u;
    const uint32_t bCol = rCol ^ 1u;

    const uint32_t roiX0 = srcW / 4u;
    const uint32_t roiX1 = (srcW * 3u) / 4u;
    const uint32_t roiY0 = (srcH * 3u) / 20u;
    const uint32_t roiY1 = (srcH * 3u) / 4u;

    uint64_t sumR = 0, sumG = 0, sumB = 0;
    uint64_t neutralR = 0, neutralG = 0, neutralB = 0, neutralN = 0;
    uint64_t roiSumY = 0, roiN = 0;
    uint32_t hist[256];
    memset(hist, 0, sizeof(hist));
    uint64_t samples = 0;

    const uint32_t step = (srcW >= 64u && srcH >= 64u) ? 8u : 2u;
    for (uint32_t y = 2u; y + 2u < srcH; y += step) {
        const uint16_t *row0 = lin + (size_t)y * srcW;
        const uint16_t *row1 = row0 + srcW;
        const int inRoiY = (y >= roiY0 && y < roiY1);
        for (uint32_t x = 2u; x + 2u < srcW; x += step) {
            const uint32_t r = (rRow ? row1 : row0)[x + rCol];
            const uint32_t b = (bRow ? row1 : row0)[x + bCol];
            const uint32_t g0 = (rRow ? row1 : row0)[x + (rCol ^ 1u)];
            const uint32_t g1 = (bRow ? row1 : row0)[x + (bCol ^ 1u)];
            const uint32_t g = (g0 + g1) >> 1;

            sumR += r;
            sumG += g;
            sumB += b;

            if (g > full / 16u && g < (full * 7u) / 8u &&
                r * 5u >= g * 2u && r * 2u <= g * 5u &&
                b * 5u >= g * 2u && b * 2u <= g * 5u) {
                const uint64_t w = (g >= full / 3u) ? 2u : 1u;
                neutralR += r * w;
                neutralG += g * w;
                neutralB += b * w;
                neutralN += w;
            }

            const uint32_t yEst = (r * 54u + g * 183u + b * 19u) >> 8;
            if (inRoiY && x >= roiX0 && x < roiX1) {
                roiSumY += yEst;
                ++roiN;
            }
            uint32_t bin = (yEst * 255u) / (full ? full : 1u);
            if (bin > 255u) bin = 255u;
            hist[bin]++;
            ++samples;
        }
    }

    float tR = 1.0f, tB = 1.0f, tDig = 1.0f, tMissing = 1.0f;
    const uint64_t useR = (neutralN * 8u >= samples && neutralR > 0) ? neutralR : sumR;
    const uint64_t useG = (neutralN * 8u >= samples && neutralG > 0) ? neutralG : sumG;
    const uint64_t useB = (neutralN * 8u >= samples && neutralB > 0) ? neutralB : sumB;
    if (useR > 0 && useG > 0) tR = (float)useG / (float)useR;
    if (useB > 0 && useG > 0) tB = (float)useG / (float)useB;

    if (tB > tR * 1.05f) {
        tB = tR + 0.88f * (tB - tR);
    }
    if (tR < 0.65f) tR = 0.65f;
    if (tR > 3.20f) tR = 3.20f;
    if (tB < 0.65f) tB = 0.65f;
    if (tB > 3.20f) tB = 3.20f;

    if (samples > 0) {
        const uint64_t targetRank = samples - samples / 50u;
        uint64_t acc = 0;
        uint32_t p98 = 255u;
        for (uint32_t i = 0; i < 256u; ++i) {
            acc += hist[i];
            if (acc >= targetRank) {
                p98 = i;
                break;
            }
        }
        const float hiCap = (1.18f * 255.0f) / (float)(p98 + 1u);
        float roiGain = 1.0f;
        if (roiN > 0 && roiSumY > 0) {
            const float roiMean = (float)roiSumY / (float)roiN;
            roiGain = (0.19f * (float)full) / roiMean;
        } else {
            roiGain = hiCap;
        }
        tMissing = roiGain;
        const float maxDig = sensorGain >= 8.0f ? 2.15f : 3.00f;
        tDig = roiGain < hiCap ? roiGain : hiCap;
        if (tDig < 0.85f) tDig = 0.85f;
        if (tDig > maxDig) tDig = maxDig;
    }

    if (!awb->initialized) {
        awb->gainR = tR;
        awb->gainB = tB;
        awb->digital = tDig;
        awb->missing = tMissing;
        awb->initialized = 1;
    } else {
        awb->gainR = 0.85f * awb->gainR + 0.15f * tR;
        awb->gainB = 0.85f * awb->gainB + 0.15f * tB;
        awb->digital = 0.85f * awb->digital + 0.15f * tDig;
        awb->missing = 0.85f * awb->missing + 0.15f * tMissing;
    }
}

// ---------------------------------------------------------------------------
// Gain-adaptive demosaic (3x3 bilinear + 5x5 Malvar-He-Cutler)
// ---------------------------------------------------------------------------
static inline void muyuIspSampleRgbBilinear(const uint16_t *lin, uint32_t srcW, uint32_t sx, uint32_t sy,
                                            uint32_t effBayer, uint32_t *outR, uint32_t *outG, uint32_t *outB)
{
    const uint16_t *rM1 = lin + (size_t)(sy - 1u) * srcW + sx;
    const uint16_t *r0  = rM1 + srcW;
    const uint16_t *rP1 = r0 + srcW;
    switch (muyuIspBayerPhase(effBayer, sy, sx)) {
    case 0u: // R site
        *outR = r0[0];
        *outG = ((uint32_t)r0[-1] + r0[1] + rM1[0] + rP1[0] + 2u) >> 2;
        *outB = ((uint32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1] + 2u) >> 2;
        break;
    case 1u: // Gr
        *outR = ((uint32_t)r0[-1] + r0[1] + 1u) >> 1;
        *outG = r0[0];
        *outB = ((uint32_t)rM1[0] + rP1[0] + 1u) >> 1;
        break;
    case 2u: // Gb
        *outR = ((uint32_t)rM1[0] + rP1[0] + 1u) >> 1;
        *outG = r0[0];
        *outB = ((uint32_t)r0[-1] + r0[1] + 1u) >> 1;
        break;
    default: // B site
        *outR = ((uint32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1] + 2u) >> 2;
        *outG = ((uint32_t)r0[-1] + r0[1] + rM1[0] + rP1[0] + 2u) >> 2;
        *outB = r0[0];
        break;
    }
}

static inline void muyuIspSampleRgb(const uint16_t *lin, uint32_t srcW, uint32_t sx, uint32_t sy,
                                    uint32_t effBayer, uint32_t *outR, uint32_t *outG, uint32_t *outB)
{
    const uint16_t *rM2 = lin + (size_t)(sy - 2u) * srcW + sx;
    const uint16_t *rM1 = rM2 + srcW;
    const uint16_t *r0  = rM1 + srcW;
    const uint16_t *rP1 = r0 + srcW;
    const uint16_t *rP2 = rP1 + srcW;
    const int32_t c0 = (int32_t)r0[0];

    int32_t rv, gv, bv;
    switch (muyuIspBayerPhase(effBayer, sy, sx)) {
    case 0u:
        rv = c0;
        gv = (4 * c0 + 2 * ((int32_t)r0[-1] + r0[1] + rM1[0] + rP1[0]) -
              ((int32_t)r0[-2] + r0[2] + rM2[0] + rP2[0]) + 4) >> 3;
        bv = (12 * c0 + 4 * ((int32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1]) -
              3 * ((int32_t)rM2[0] + rP2[0] + r0[-2] + r0[2]) + 8) >> 4;
        break;
    case 1u: {
        const int32_t diag = (int32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1];
        rv = (10 * c0 + 8 * ((int32_t)r0[-1] + r0[1]) - 2 * ((int32_t)r0[-2] + r0[2] + diag) +
              ((int32_t)rM2[0] + rP2[0]) + 8) >> 4;
        gv = c0;
        bv = (10 * c0 + 8 * ((int32_t)rM1[0] + rP1[0]) - 2 * ((int32_t)rM2[0] + rP2[0] + diag) +
              ((int32_t)r0[-2] + r0[2]) + 8) >> 4;
        break;
    }
    case 2u: {
        const int32_t diag = (int32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1];
        rv = (10 * c0 + 8 * ((int32_t)rM1[0] + rP1[0]) - 2 * ((int32_t)rM2[0] + rP2[0] + diag) +
              ((int32_t)r0[-2] + r0[2]) + 8) >> 4;
        gv = c0;
        bv = (10 * c0 + 8 * ((int32_t)r0[-1] + r0[1]) - 2 * ((int32_t)r0[-2] + r0[2] + diag) +
              ((int32_t)rM2[0] + rP2[0]) + 8) >> 4;
        break;
    }
    default:
        rv = (12 * c0 + 4 * ((int32_t)rM1[-1] + rM1[1] + rP1[-1] + rP1[1]) -
              3 * ((int32_t)rM2[0] + rP2[0] + r0[-2] + r0[2]) + 8) >> 4;
        gv = (4 * c0 + 2 * ((int32_t)r0[-1] + r0[1] + rM1[0] + rP1[0]) -
              ((int32_t)r0[-2] + r0[2] + rM2[0] + rP2[0]) + 4) >> 3;
        bv = c0;
        break;
    }
    *outR = muyuIspClampU32(rv, 0u, 1023u);
    *outG = muyuIspClampU32(gv, 0u, 1023u);
    *outB = muyuIspClampU32(bv, 0u, 1023u);
}

static inline void muyuIspShadePixelCcm(uint32_t lr, uint32_t lg, uint32_t lb,
                                        uint32_t mulR, uint32_t mulG, uint32_t mulB,
                                        const MuyuIspCcm *ccm, const uint8_t *lut,
                                        uint8_t *r8, uint8_t *g8, uint8_t *b8)
{
    int32_t ar = (int32_t)(((uint64_t)lr * mulR) >> 10);
    int32_t ag = (int32_t)(((uint64_t)lg * mulG) >> 10);
    int32_t ab = (int32_t)(((uint64_t)lb * mulB) >> 10);
    if (ar > 4095) ar = 4095;
    if (ag > 4095) ag = 4095;
    if (ab > 4095) ab = 4095;

    const int32_t cr = muyuIspClampI32((ccm->rr * ar + ccm->rg * ag + ccm->rb * ab + 128) >> 8, 0, 4095);
    const int32_t cg = muyuIspClampI32((ccm->gr * ar + ccm->gg * ag + ccm->gb * ab + 128) >> 8, 0, 4095);
    const int32_t cb = muyuIspClampI32((ccm->br * ar + ccm->bg * ag + ccm->bb * ab + 128) >> 8, 0, 4095);
    *r8 = lut[cr];
    *g8 = lut[cg];
    *b8 = lut[cb];
}

// ---------------------------------------------------------------------------
// Scaling + BT.709 420v / 32BGRA output
// ---------------------------------------------------------------------------
typedef struct {
    const uint16_t *lin;
    const uint8_t  *lut;
    uint8_t        *plane0;
    uint8_t        *plane1;
    size_t          stride0;
    size_t          stride1;
    uint32_t        srcW;
    uint32_t        srcH;
    uint32_t        cropX;
    uint32_t        cropY;
    uint32_t        cropW;
    uint32_t        cropH;
    uint32_t        dstW;
    uint32_t        dstH;
    uint32_t        effBayer;
    uint32_t        mulR;
    uint32_t        mulG;
    uint32_t        mulB;
    MuyuIspCcm      ccm;
    uint32_t        strips;
    int             is420v;
    int             useBilinear;
} MuyuIspRenderJob;

static inline void muyuIspRenderBlocks(const MuyuIspRenderJob *job, uint32_t by0, uint32_t by1)
{
    const uint32_t dstW = job->dstW;
    const uint32_t dstH = job->dstH;
    const uint32_t minS = job->useBilinear ? 1u : 2u;
    const uint32_t maxSx = job->srcW - 1u - minS;
    const uint32_t maxSy = job->srcH - 1u - minS;
    const uint8_t *lut = job->lut;
    const uint32_t mulR = job->mulR, mulG = job->mulG, mulB = job->mulB;
    const MuyuIspCcm ccm = job->ccm;
    const int useBilinear = job->useBilinear;
    const uint64_t stepX = ((uint64_t)job->cropW << 20) / dstW;
    const uint64_t stepY = ((uint64_t)job->cropH << 20) / dstH;
    const uint64_t baseX = (uint64_t)job->cropX << 20;
    uint64_t yPos = ((uint64_t)job->cropY << 20) + (uint64_t)(by0 * 2u) * stepY;

    for (uint32_t by = by0; by < by1; ++by) {
        const uint32_t oy0 = by * 2u;
        const uint32_t oy1 = oy0 + 1u;
        uint32_t sy0 = (uint32_t)(yPos >> 20);
        yPos += stepY;
        uint32_t sy1 = (uint32_t)(yPos >> 20);
        yPos += stepY;
        if (sy0 < minS) sy0 = minS; else if (sy0 > maxSy) sy0 = maxSy;
        if (sy1 < minS) sy1 = minS; else if (sy1 > maxSy) sy1 = maxSy;

        uint64_t xPos = baseX;
        if (job->is420v) {
            uint8_t *yRow0 = job->plane0 + (size_t)oy0 * job->stride0;
            uint8_t *yRow1 = job->plane0 + (size_t)oy1 * job->stride0;
            uint8_t *uvRow = job->plane1 + (size_t)by * job->stride1;

            for (uint32_t bx = 0; bx < dstW / 2u; ++bx) {
                const uint32_t ox0 = bx * 2u;
                const uint32_t ox1 = ox0 + 1u;
                uint32_t sx0 = (uint32_t)(xPos >> 20);
                xPos += stepX;
                uint32_t sx1 = (uint32_t)(xPos >> 20);
                xPos += stepX;
                if (sx0 < minS) sx0 = minS; else if (sx0 > maxSx) sx0 = maxSx;
                if (sx1 < minS) sx1 = minS; else if (sx1 > maxSx) sx1 = maxSx;

                uint32_t rSum = 0, gSum = 0, bSum = 0;
                const uint32_t sxs[4] = {sx0, sx1, sx0, sx1};
                const uint32_t sys[4] = {sy0, sy0, sy1, sy1};
                uint8_t yv[4];

                for (unsigned k = 0; k < 4u; ++k) {
                    uint32_t lr, lg, lb;
                    uint8_t r8, g8, b8;
                    if (useBilinear)
                        muyuIspSampleRgbBilinear(job->lin, job->srcW, sxs[k], sys[k], job->effBayer, &lr, &lg, &lb);
                    else
                        muyuIspSampleRgb(job->lin, job->srcW, sxs[k], sys[k], job->effBayer, &lr, &lg, &lb);
                    muyuIspShadePixelCcm(lr, lg, lb, mulR, mulG, mulB, &ccm, lut, &r8, &g8, &b8);
                    rSum += r8;
                    gSum += g8;
                    bSum += b8;
                    // BT.709 video-range Y [16..235]: 0.182586*R + 0.614231*G + 0.062007*B + 16
                    const int32_t yVal = ((47 * (int32_t)r8 + 157 * (int32_t)g8 + 16 * (int32_t)b8 + 128) >> 8) + 16;
                    yv[k] = muyuIspClampU8(yVal, 16, 235);
                }

                yRow0[ox0] = yv[0];
                yRow0[ox1] = yv[1];
                yRow1[ox0] = yv[2];
                yRow1[ox1] = yv[3];

                const int32_t ra = (int32_t)((rSum + 2u) >> 2);
                const int32_t ga = (int32_t)((gSum + 2u) >> 2);
                const int32_t ba = (int32_t)((bSum + 2u) >> 2);
                // BT.709 video-range Cb/Cr [16..240] (zero-sum rows so neutral gray -> 128)
                const int32_t cb = ((-26 * ra - 86 * ga + 112 * ba + 128) >> 8) + 128;
                const int32_t cr = ((112 * ra - 102 * ga - 10 * ba + 128) >> 8) + 128;
                uvRow[ox0] = muyuIspClampU8(cb, 16, 240);
                uvRow[ox1] = muyuIspClampU8(cr, 16, 240);
            }
        } else {
            uint8_t *row0 = job->plane0 + (size_t)oy0 * job->stride0;
            uint8_t *row1 = job->plane0 + (size_t)oy1 * job->stride0;
            for (uint32_t bx = 0; bx < dstW / 2u; ++bx) {
                const uint32_t ox0 = bx * 2u;
                const uint32_t ox1 = ox0 + 1u;
                uint32_t sx0 = (uint32_t)(xPos >> 20);
                xPos += stepX;
                uint32_t sx1 = (uint32_t)(xPos >> 20);
                xPos += stepX;
                if (sx0 < minS) sx0 = minS; else if (sx0 > maxSx) sx0 = maxSx;
                if (sx1 < minS) sx1 = minS; else if (sx1 > maxSx) sx1 = maxSx;

                const uint32_t sxs[4] = {sx0, sx1, sx0, sx1};
                const uint32_t sys[4] = {sy0, sy0, sy1, sy1};
                uint8_t *dsts[4] = {row0 + ox0 * 4u, row0 + ox1 * 4u, row1 + ox0 * 4u, row1 + ox1 * 4u};
                for (unsigned k = 0; k < 4u; ++k) {
                    uint32_t lr, lg, lb;
                    uint8_t r8, g8, b8;
                    if (useBilinear)
                        muyuIspSampleRgbBilinear(job->lin, job->srcW, sxs[k], sys[k], job->effBayer, &lr, &lg, &lb);
                    else
                        muyuIspSampleRgb(job->lin, job->srcW, sxs[k], sys[k], job->effBayer, &lr, &lg, &lb);
                    muyuIspShadePixelCcm(lr, lg, lb, mulR, mulG, mulB, &ccm, lut, &r8, &g8, &b8);
                    dsts[k][0] = b8;
                    dsts[k][1] = g8;
                    dsts[k][2] = r8;
                    dsts[k][3] = 255u;
                }
            }
        }
    }
}

#if defined(__APPLE__) && !defined(MUYU_ISP_SINGLE_THREAD)
static inline void muyuIspRenderStrip(void *ctx, size_t idx)
{
    const MuyuIspRenderJob *job = (const MuyuIspRenderJob *)ctx;
    const uint32_t totalBlocks = job->dstH / 2u;
    const uint32_t by0 = (uint32_t)((uint64_t)idx * totalBlocks / job->strips);
    const uint32_t by1 = (uint32_t)((uint64_t)(idx + 1u) * totalBlocks / job->strips);
    muyuIspRenderBlocks(job, by0, by1);
}
#endif

// ---------------------------------------------------------------------------
// Edge-preserving 2D + 3D Denoise (420v)
// ---------------------------------------------------------------------------
typedef struct {
    const uint8_t *tmpY;
    const uint8_t *tmpUV;
    uint8_t       *prevY;
    uint8_t       *prevUV;
    uint8_t       *dstY;
    uint8_t       *dstUV;
    size_t         strideY;
    size_t         strideUV;
    uint32_t       dstW;
    uint32_t       dstH;
    int32_t        ySpatialThresh;
    int32_t        uvSpatialThresh;
    int32_t        uvLumaGate;
    int32_t        blkThresh;
    int32_t        blkKnee;
    int32_t        sadThresh;
    int32_t        pixThresh;
    int32_t        uvTempThresh;
    int32_t        yMaxAlpha;
    int32_t        uvMaxAlpha;
    int32_t        yBlkSlope;
    int32_t        uvBlkSlope;
    int            prevValid;
    uint32_t       strips;
} MuyuIspDenoiseJob;

static inline int32_t muyuIspAbsI32(int32_t v)
{
    return v < 0 ? -v : v;
}

static inline int32_t muyuIspSigmaY5(const uint8_t *srcM2, const uint8_t *srcM1, const uint8_t *src,
                                     const uint8_t *srcP1, const uint8_t *srcP2,
                                     uint32_t x, int32_t thresh, const uint16_t recip[21])
{
    const int32_t c = src[x];
    int32_t sum = c * 4;
    int32_t wSum = 4;
    int32_t n, m;
    n = src[x - 1u];   m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? (n << 1) : 0; wSum += (m << 1);
    n = src[x + 1u];   m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? (n << 1) : 0; wSum += (m << 1);
    n = srcM1[x];      m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? (n << 1) : 0; wSum += (m << 1);
    n = srcP1[x];      m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? (n << 1) : 0; wSum += (m << 1);
    n = srcM1[x - 1u]; m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
    n = srcM1[x + 1u]; m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
    n = srcP1[x - 1u]; m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
    n = srcP1[x + 1u]; m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
    n = src[x - 2u];   m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
    n = src[x + 2u];   m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
    n = srcM2[x];      m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
    n = srcP2[x];      m = (muyuIspAbsI32(n - c) <= thresh); sum += m ? n : 0;        wSum += m;
    return (sum * (int32_t)recip[wSum] + 16384) >> 15;
}

static inline void muyuIspDenoiseBlocks(const MuyuIspDenoiseJob *job, uint32_t by0, uint32_t by1)
{
    static const uint16_t kRecipQ15[21] = {
        0,    32768, 16384, 10923, 8192, 6554, 5461, 4681, 4096, 3641, 3277,
        2979, 2731,  2521,  2341,  2185, 2048, 1928, 1820, 1725, 1638,
    };
    const uint32_t w = job->dstW;
    const uint32_t h = job->dstH;
    const uint32_t uvW = w / 2u;
    const uint32_t uvH = h / 2u;
    const int32_t ySpT = job->ySpatialThresh;
    const int32_t uvSpT = job->uvSpatialThresh;
    const int32_t uvYG = job->uvLumaGate;
    const int32_t blkT = job->blkThresh;
    const int32_t blkK = job->blkKnee;
    const int32_t sadT = job->sadThresh;
    const int32_t pixT = job->pixThresh;
    const int32_t uvTmT = job->uvTempThresh;
    const int32_t yMaxA = job->yMaxAlpha;
    const int32_t uvMaxA = job->uvMaxAlpha;
    const int32_t ySlope = job->yBlkSlope;
    const int32_t uvSlope = job->uvBlkSlope;
    const int prevValid = job->prevValid;

    for (uint32_t by = by0; by < by1; ++by) {
        const uint32_t oy0 = by * 2u;
        const uint32_t oy1 = oy0 + 1u;
        const uint8_t *s0 = job->tmpY + (size_t)oy0 * w;
        const uint8_t *s1 = s0 + w;
        const uint8_t *s0M1 = (oy0 > 0u) ? (s0 - w) : s0;
        const uint8_t *s0M2 = (oy0 > 1u) ? (s0 - (size_t)2u * w) : s0M1;
        const uint8_t *s1P1 = (oy1 + 1u < h) ? (s1 + w) : s1;
        const uint8_t *s1P2 = (oy1 + 2u < h) ? (s1 + (size_t)2u * w) : s1P1;
        uint8_t *pY0 = job->prevY + (size_t)oy0 * w;
        uint8_t *pY1 = pY0 + w;
        uint8_t *dY0 = job->dstY + (size_t)oy0 * job->strideY;
        uint8_t *dY1 = job->dstY + (size_t)oy1 * job->strideY;

        const uint8_t *uv0 = job->tmpUV + (size_t)by * w;
        const uint8_t *uvM1 = (by > 0u) ? (uv0 - w) : uv0;
        const uint8_t *uvP1 = (by + 1u < uvH) ? (uv0 + w) : uv0;
        const uint8_t *uvM2 = (by > 1u) ? (uv0 - (size_t)2u * w) : uvM1;
        const uint8_t *uvP2 = (by + 2u < uvH) ? (uv0 + (size_t)2u * w) : uvP1;
        const uint8_t *yM1 = (by > 0u) ? (s0 - (size_t)2u * w) : s0;
        const uint8_t *yP1 = (by + 1u < uvH) ? (s0 + (size_t)2u * w) : s0;
        const uint8_t *yM2 = (by > 1u) ? (s0 - (size_t)4u * w) : yM1;
        const uint8_t *yP2 = (by + 2u < uvH) ? (s0 + (size_t)4u * w) : yP1;
        uint8_t *prevUv = job->prevUV + (size_t)by * w;
        uint8_t *dstUv = job->dstUV + (size_t)by * job->strideUV;

        const int innerY0 = (oy0 >= 2u && oy0 + 2u < h);
        const int innerY1 = (oy1 >= 2u && oy1 + 2u < h);
        const int innerUvY = (by >= 2u && by + 2u < uvH);

        for (uint32_t bx = 0; bx < uvW; ++bx) {
            const uint32_t ox0 = bx * 2u;
            const uint32_t ox1 = ox0 + 1u;

            const int32_t y00 = (innerY0 && ox0 >= 2u && ox0 + 2u < w)
                                    ? muyuIspSigmaY5(s0M2, s0M1, s0, s1, s1P1, ox0, ySpT, kRecipQ15)
                                    : s0[ox0];
            const int32_t y01 = (innerY0 && ox1 >= 2u && ox1 + 2u < w)
                                    ? muyuIspSigmaY5(s0M2, s0M1, s0, s1, s1P1, ox1, ySpT, kRecipQ15)
                                    : s0[ox1];
            const int32_t y10 = (innerY1 && ox0 >= 2u && ox0 + 2u < w)
                                    ? muyuIspSigmaY5(s0M1, s0, s1, s1P1, s1P2, ox0, ySpT, kRecipQ15)
                                    : s1[ox0];
            const int32_t y11 = (innerY1 && ox1 >= 2u && ox1 + 2u < w)
                                    ? muyuIspSigmaY5(s0M1, s0, s1, s1P1, s1P2, ox1, ySpT, kRecipQ15)
                                    : s1[ox1];

            const int32_t cCb = uv0[ox0];
            const int32_t cCr = uv0[ox1];
            const int32_t yc = s0[ox0];
            int32_t cb2d = cCb;
            int32_t cr2d = cCr;
            if (innerUvY && bx >= 2u && bx + 2u < uvW) {
                int32_t sumCb = cCb * 4, sumCr = cCr * 4, wSum = 4;
                const uint8_t *uPtrs[12] = {
                    uv0 + ox0 - 2u,  uv0 + ox0 + 2u,  uvM1 + ox0,      uvP1 + ox0,
                    uvM1 + ox0 - 2u, uvM1 + ox0 + 2u, uvP1 + ox0 - 2u, uvP1 + ox0 + 2u,
                    uv0 + ox0 - 4u,  uv0 + ox0 + 4u,  uvM2 + ox0,      uvP2 + ox0,
                };
                const uint8_t yVals[12] = {
                    s0[ox0 - 2u],  s0[ox0 + 2u],  yM1[ox0],      yP1[ox0],
                    yM1[ox0 - 2u], yM1[ox0 + 2u], yP1[ox0 - 2u], yP1[ox0 + 2u],
                    s0[ox0 - 4u],  s0[ox0 + 4u],  yM2[ox0],      yP2[ox0],
                };
                static const int32_t kDW[12] = {2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1};
                for (int i = 0; i < 12; ++i) {
                    const int32_t nCb = uPtrs[i][0];
                    const int32_t nCr = uPtrs[i][1];
                    const int32_t ok = (int32_t)(muyuIspAbsI32(nCb - cCb) <= uvSpT) &
                                       (int32_t)(muyuIspAbsI32(nCr - cCr) <= uvSpT) &
                                       (int32_t)(muyuIspAbsI32((int32_t)yVals[i] - yc) <= uvYG);
                    const int32_t wt = ok ? kDW[i] : 0;
                    sumCb += nCb * wt;
                    sumCr += nCr * wt;
                    wSum += wt;
                }
                const int32_t inv = (int32_t)kRecipQ15[wSum];
                cb2d = (sumCb * inv + 16384) >> 15;
                cr2d = (sumCr * inv + 16384) >> 15;
            }

            int32_t out00 = y00, out01 = y01, out10 = y10, out11 = y11;
            int32_t cbOut = cb2d, crOut = cr2d;
            if (prevValid) {
                const int32_t q00 = pY0[ox0], q01 = pY0[ox1], q10 = pY1[ox0], q11 = pY1[ox1];
                const int32_t d00 = muyuIspAbsI32(y00 - q00);
                const int32_t d01 = muyuIspAbsI32(y01 - q01);
                const int32_t d10 = muyuIspAbsI32(y10 - q10);
                const int32_t d11 = muyuIspAbsI32(y11 - q11);
                const int32_t sad = d00 + d01 + d10 + d11;
                const int32_t sumDiff = muyuIspAbsI32((y00 + y01 + y10 + y11) - (q00 + q01 + q10 + q11));
                if (sumDiff < blkT && sad < sadT) {
                    const int32_t aY = (sumDiff <= blkK) ? yMaxA : (((blkT - sumDiff) * ySlope) >> 8);
                    if (d00 < pixT) out00 = ((256 - aY) * y00 + aY * q00 + 128) >> 8;
                    if (d01 < pixT) out01 = ((256 - aY) * y01 + aY * q01 + 128) >> 8;
                    if (d10 < pixT) out10 = ((256 - aY) * y10 + aY * q10 + 128) >> 8;
                    if (d11 < pixT) out11 = ((256 - aY) * y11 + aY * q11 + 128) >> 8;

                    const int32_t pCb = prevUv[ox0];
                    const int32_t pCr = prevUv[ox1];
                    const int32_t dCb = muyuIspAbsI32(cb2d - pCb);
                    const int32_t dCr = muyuIspAbsI32(cr2d - pCr);
                    const int32_t dC = dCb > dCr ? dCb : dCr;
                    if (dC < uvTmT) {
                        const int32_t aU = (sumDiff <= blkK) ? uvMaxA : (((blkT - sumDiff) * uvSlope) >> 8);
                        cbOut = ((256 - aU) * cb2d + aU * pCb + 128) >> 8;
                        crOut = ((256 - aU) * cr2d + aU * pCr + 128) >> 8;
                    }
                }
            }

            const uint8_t c00 = muyuIspClampU8(out00, 16, 235);
            const uint8_t c01 = muyuIspClampU8(out01, 16, 235);
            const uint8_t c10 = muyuIspClampU8(out10, 16, 235);
            const uint8_t c11 = muyuIspClampU8(out11, 16, 235);
            pY0[ox0] = c00; pY0[ox1] = c01; pY1[ox0] = c10; pY1[ox1] = c11;
            dY0[ox0] = c00; dY0[ox1] = c01; dY1[ox0] = c10; dY1[ox1] = c11;

            const uint8_t cbClamped = muyuIspClampU8(cbOut, 16, 240);
            const uint8_t crClamped = muyuIspClampU8(crOut, 16, 240);
            prevUv[ox0] = cbClamped;
            prevUv[ox1] = crClamped;
            dstUv[ox0] = cbClamped;
            dstUv[ox1] = crClamped;
        }
    }
}

#if defined(__APPLE__) && !defined(MUYU_ISP_SINGLE_THREAD)
static inline void muyuIspDenoiseStrip(void *ctx, size_t idx)
{
    const MuyuIspDenoiseJob *job = (const MuyuIspDenoiseJob *)ctx;
    const uint32_t totalBlocks = job->dstH / 2u;
    const uint32_t by0 = (uint32_t)((uint64_t)idx * totalBlocks / job->strips);
    const uint32_t by1 = (uint32_t)((uint64_t)(idx + 1u) * totalBlocks / job->strips);
    muyuIspDenoiseBlocks(job, by0, by1);
}
#endif

// ---------------------------------------------------------------------------
// Top-level ISP render entrypoints
// ---------------------------------------------------------------------------
static inline int muyuIspRenderCore(const uint8_t *raw, size_t rawBytes,
                                    uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                                    uint32_t bayer, uint32_t black, int rotate180,
                                    MuyuIspCcm baseCcm,
                                    const MuyuRadialShading *shading,
                                    uint16_t *lin, size_t linCount,
                                    MuyuIspAwbState *awb,
                                    float sensorGain,
                                    MuyuIspDenoiseBuf *dn,
                                    int is420v,
                                    uint8_t *plane0, size_t stride0,
                                    uint8_t *plane1, size_t stride1,
                                    uint32_t dstW, uint32_t dstH)
{
    if (!raw || !lin || !awb || !plane0 || bayer > 3u || black >= 1023u) return -1;
    if (srcW < 8 || srcH < 8 || (srcW & 3u) || (srcH & 1u)) return -1;
    if (srcStride < (uint64_t)(srcW / 4u) * 5u) return -1;
    if ((uint64_t)srcStride * srcH > rawBytes) return -1;
    if ((uint64_t)srcW * srcH > linCount) return -1;
    if (dstW < 4 || dstH < 4 || (dstW & 1u) || (dstH & 1u)) return -1;
    if (is420v) {
        if (!plane1 || stride0 < dstW || stride1 < dstW) return -1;
    } else {
        if (stride0 < (uint64_t)dstW * 4u) return -1;
    }
    if (!isfinite(sensorGain) || sensorGain < 1.0f) sensorGain = 1.0f;
    if (sensorGain > 64.0f) sensorGain = 64.0f;
    if (awb->initialized && (!isfinite(awb->gainR) || !isfinite(awb->gainB) || !isfinite(awb->digital) ||
                             awb->gainR <= 0.0f || awb->gainB <= 0.0f || awb->digital <= 0.0f ||
                             awb->gainR > 16.0f || awb->gainB > 16.0f || awb->digital > 16.0f)) {
        awb->initialized = 0;
    }

    uint32_t cropX = 0, cropY = 0, cropW = 0, cropH = 0;
    if (muyuIspCropRect(srcW, srcH, dstW, dstH, &cropX, &cropY, &cropW, &cropH) != 0) return -1;

    const MuyuRadialShading *activeShading = muyuIspRadialShadingActive(shading) ? shading : NULL;
    const uint32_t strips = 6u;
    const uint32_t effBayer = rotate180 ? (bayer ^ 3u) : bayer;
    MuyuIspUnpackJob ujob = {
        raw, lin, srcW, srcH, srcStride, black, rotate180, activeShading, strips,
    };
#if defined(__APPLE__) && !defined(MUYU_ISP_SINGLE_THREAD)
    const uint32_t uStrips = srcH < strips ? srcH : strips;
    ujob.strips = uStrips;
    dispatch_apply_f(uStrips, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &ujob, muyuIspUnpackStrip);
#else
    muyuIspUnpackRows(&ujob, 0, srcH);
#endif

    muyuIspUpdateAwb(lin, srcW, srcH, effBayer, black, sensorGain, awb);

    const float effGain = sensorGain * awb->digital;
    uint32_t noiseLevel = 0u;
    if (effGain > 2.0f) {
        float norm = (effGain - 2.0f) / 12.0f;
        if (norm > 1.0f) norm = 1.0f;
        noiseLevel = (uint32_t)lrintf(norm * 256.0f);
    }

    const int runDenoise = (is420v && dn != NULL && noiseLevel > 0u &&
                            muyuIspDenoiseEnsure(dn, dstW, dstH) == 0);
    if (dn && !runDenoise) {
        dn->prevValid = 0;
    }

    const float scale = (4095.0f * 1024.0f) / (MUYU_ISP_LUT_HEADROOM * (float)(1023u - black));
    const uint32_t mulR = muyuIspClampU32((int32_t)lrintf(awb->gainR * awb->digital * scale), 1u, 1u << 20);
    const uint32_t mulG = muyuIspClampU32((int32_t)lrintf(awb->digital * scale), 1u, 1u << 20);
    const uint32_t mulB = muyuIspClampU32((int32_t)lrintf(awb->gainB * awb->digital * scale), 1u, 1u << 20);

    uint8_t *rPlane0 = runDenoise ? dn->tmpY : plane0;
    uint8_t *rPlane1 = runDenoise ? dn->tmpUV : plane1;
    const size_t rStride0 = runDenoise ? (size_t)dstW : stride0;
    const size_t rStride1 = runDenoise ? (size_t)dstW : stride1;

    MuyuIspRenderJob rjob = {
        lin,    muyuIspToneLut4096(), rPlane0, rPlane1, rStride0, rStride1,
        srcW,   srcH,                 cropX,   cropY,   cropW,    cropH,
        dstW,   dstH,                 effBayer,
        mulR,   mulG,                 mulB,    muyuIspAdaptCcm(baseCcm, noiseLevel),
        strips, is420v,               noiseLevel >= 96u ? 1 : 0,
    };
#if defined(__APPLE__) && !defined(MUYU_ISP_SINGLE_THREAD)
    const uint32_t totalBlocks = dstH / 2u;
    const uint32_t rStrips = totalBlocks < strips ? totalBlocks : strips;
    rjob.strips = rStrips;
    dispatch_apply_f(rStrips, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &rjob, muyuIspRenderStrip);
#else
    muyuIspRenderBlocks(&rjob, 0, dstH / 2u);
#endif

    if (runDenoise) {
        const int32_t nl = (int32_t)noiseLevel;
        const int32_t ySpT = 6 + ((18 * nl) >> 8);
        const int32_t uvSpT = 10 + ((26 * nl) >> 8);
        const int32_t uvYG = 16 + ((24 * nl) >> 8);
        const int32_t blkT = 16 + ((20 * nl) >> 8);
        const int32_t blkK = blkT / 3;
        const int32_t sadT = 20 + ((28 * nl) >> 8);
        const int32_t pixT = 10 + ((8 * nl) >> 8);
        const int32_t uvTmT = 10 + ((10 * nl) >> 8);
        const int32_t yMaxA = (128 * nl) >> 8;
        const int32_t uvMaxA = (144 * nl) >> 8;
        const int32_t ySlope = (yMaxA << 8) / (blkT - blkK);
        const int32_t uvSlope = (uvMaxA << 8) / (blkT - blkK);

        MuyuIspDenoiseJob djob = {
            dn->tmpY, dn->tmpUV, dn->prevY, dn->prevUV, plane0, plane1,
            stride0,  stride1,   dstW,      dstH,
            ySpT,     uvSpT,     uvYG,      blkT,       blkK,   sadT,   pixT, uvTmT,
            yMaxA,    uvMaxA,    ySlope,    uvSlope,    dn->prevValid, strips,
        };
#if defined(__APPLE__) && !defined(MUYU_ISP_SINGLE_THREAD)
        djob.strips = rStrips;
        dispatch_apply_f(rStrips, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &djob, muyuIspDenoiseStrip);
#else
        muyuIspDenoiseBlocks(&djob, 0, dstH / 2u);
#endif
        dn->prevValid = 1;
    }
    return 0;
}

static inline int muyuIspRenderSensor(uint32_t sensor,
                                      const uint8_t *raw, size_t rawBytes,
                                      uint32_t srcW, uint32_t srcH, uint32_t srcStride,
                                      uint32_t bayer, uint32_t black,
                                      uint16_t *lin, size_t linCount,
                                      MuyuIspAwbState *awb,
                                      float sensorGain,
                                      MuyuIspDenoiseBuf *dn,
                                      int is420v,
                                      uint8_t *plane0, size_t stride0,
                                      uint8_t *plane1, size_t stride1,
                                      uint32_t dstW, uint32_t dstH)
{
    const MuyuIspSensorParams *sp = muyuIspSensorParams(sensor);
    if (!sp) return -1;
    return muyuIspRenderCore(raw, rawBytes, srcW, srcH, srcStride, bayer, black, sp->rotate180,
                             sp->ccm, &sp->shading, lin, linCount, awb, sensorGain, dn,
                             is420v, plane0, stride0, plane1, stride1, dstW, dstH);
}

#ifdef __cplusplus
}
#endif
