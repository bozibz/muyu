// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// MuyuCameraIsp.h - Freestanding MIPI CSI-2 packed RAW10 -> BT.601 YUY2/NV12 software ISP.
//
// Implements black-level subtraction, 30x16 grid gray-world AWB & auto-exposure gain
// calculation with strict clamping bounds, 2.2 sRGB gamma LUT, and limited-range BT.601
// YUY2 (YUYV 4:2:2 packed, 1280x720@30fps target) and NV12 output.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyu_cam_isp {

enum class BayerFmt : uint8_t {
    kGrbg = 0, // (0,0)=G (0,1)=R (1,0)=B (1,1)=G
    kBggr = 1, // (0,0)=B (0,1)=G (1,0)=G (1,1)=R
    kRggb = 2, // (0,0)=R (0,1)=G (1,0)=G (1,1)=B
    kGbrg = 3, // (0,0)=G (0,1)=B (1,0)=R (1,1)=G
};

struct AeAwbGains {
    uint32_t gainR; // Q8 fixed-point (256 == 1.0x)
    uint32_t gainG; // Q8 fixed-point (256 == 1.0x)
    uint32_t gainB; // Q8 fixed-point (256 == 1.0x)
};

// Fixed-point gain bounds (Q8: 256 == 1.0x)
inline constexpr uint32_t kGainMinG = 256U;        // 1.0x
inline constexpr uint32_t kGainMaxG = 12U * 256U;  // 12.0x
inline constexpr int32_t  kDefaultBlk8 = 16;       // 64 in 10-bit == 16 in top-8-bit

// BT.601 limited-range bounds
inline constexpr uint8_t  kBt601YMin  = 16U;
inline constexpr uint8_t  kBt601YMax  = 235U;
inline constexpr uint8_t  kBt601UvMin = 16U;
inline constexpr uint8_t  kBt601UvMax = 240U;

// 256-entry 2.2 sRGB gamma lookup table
inline constexpr uint8_t kGammaLut[256] = {
      0, 13, 22, 28, 34, 38, 42, 46, 50, 53, 56, 59, 61, 64, 66, 69,
     71, 73, 75, 77, 79, 81, 83, 85, 86, 88, 90, 92, 93, 95, 96, 98,
     99,101,102,104,105,106,108,109,110,112,113,114,115,117,118,119,
    120,121,122,124,125,126,127,128,129,130,131,132,133,134,135,136,
    137,138,139,140,141,142,143,144,145,146,147,148,148,149,150,151,
    152,153,154,155,155,156,157,158,159,159,160,161,162,163,163,164,
    165,166,167,167,168,169,170,170,171,172,173,173,174,175,175,176,
    177,178,178,179,180,180,181,182,182,183,184,184,185,186,186,187,
    188,188,189,190,190,191,192,192,193,193,194,195,195,196,197,197,
    198,198,199,200,200,201,201,202,203,203,204,204,205,206,206,207,
    207,208,208,209,210,210,211,211,212,212,213,213,214,215,215,216,
    216,217,217,218,218,219,219,220,220,221,222,222,223,223,224,224,
    225,225,226,226,227,227,228,228,229,229,230,230,231,231,232,232,
    233,233,234,234,235,235,236,236,237,237,238,238,238,239,239,240,
    240,241,241,242,242,243,243,244,244,245,245,246,246,246,247,247,
    248,248,249,249,250,250,251,251,251,252,252,253,253,254,254,255
};

inline uint8_t clampU8Range(int32_t v, uint8_t lo, uint8_t hi)
{
    if (v < static_cast<int32_t>(lo)) return lo;
    if (v > static_cast<int32_t>(hi)) return hi;
    return static_cast<uint8_t>(v);
}

inline size_t minRaw10Stride(uint32_t width)
{
    if (width == 0U || width > (UINT32_MAX - 3U)) return 0U;
    const size_t groups = (static_cast<size_t>(width) + 3U) / 4U;
    if (groups > SIZE_MAX / 5U) return 0U;
    return groups * 5U;
}

inline size_t yuy2Bytes(uint32_t width, uint32_t height)
{
    if (width == 0U || height == 0U || (width & 1U) != 0U) return 0U;
    if (static_cast<size_t>(width) > SIZE_MAX / 2U) return 0U;
    const size_t row = static_cast<size_t>(width) * 2U;
    if (row > SIZE_MAX / static_cast<size_t>(height)) return 0U;
    return row * static_cast<size_t>(height);
}

inline size_t nv12Bytes(uint32_t width, uint32_t height)
{
    if (width == 0U || height == 0U || (width & 1U) != 0U || (height & 1U) != 0U) return 0U;
    if (static_cast<size_t>(width) > SIZE_MAX / static_cast<size_t>(height)) return 0U;
    const size_t y = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t uv = y / 2U;
    if (y > SIZE_MAX - uv) return 0U;
    return y + uv;
}

inline uint8_t raw10Px8(const uint8_t *row, uint32_t x)
{
    return row[static_cast<size_t>(x >> 2) * 5U + (x & 3U)];
}

inline uint16_t raw10Px10(const uint8_t *row, uint32_t x)
{
    const size_t base = static_cast<size_t>(x >> 2) * 5U;
    const uint32_t lane = x & 3U;
    return static_cast<uint16_t>(
        (static_cast<uint32_t>(row[base + lane]) << 2) |
        ((static_cast<uint32_t>(row[base + 4U]) >> (lane * 2U)) & 0x03U));
}

inline void raw10Pack4(uint8_t out[5], uint16_t p0, uint16_t p1, uint16_t p2, uint16_t p3)
{
    out[0] = static_cast<uint8_t>((p0 >> 2) & 0xFFU);
    out[1] = static_cast<uint8_t>((p1 >> 2) & 0xFFU);
    out[2] = static_cast<uint8_t>((p2 >> 2) & 0xFFU);
    out[3] = static_cast<uint8_t>((p3 >> 2) & 0xFFU);
    out[4] = static_cast<uint8_t>(
        (p0 & 3U) | ((p1 & 3U) << 2) | ((p2 & 3U) << 4) | ((p3 & 3U) << 6));
}

inline void splitBayer(BayerFmt fmt, int32_t p00, int32_t p01, int32_t p10, int32_t p11,
                       int32_t &outR, int32_t &outG, int32_t &outB)
{
    switch (fmt) {
    case BayerFmt::kGrbg:
        outG = (p00 + p11) >> 1;
        outR = p01;
        outB = p10;
        break;
    case BayerFmt::kBggr:
        outB = p00;
        outG = (p01 + p10) >> 1;
        outR = p11;
        break;
    case BayerFmt::kRggb:
        outR = p00;
        outG = (p01 + p10) >> 1;
        outB = p11;
        break;
    case BayerFmt::kGbrg:
    default:
        outG = (p00 + p11) >> 1;
        outB = p01;
        outR = p10;
        break;
    }
}

inline int32_t clampBlk8(int32_t blk8)
{
    if (blk8 < 0) return 0;
    if (blk8 > 255) return 255;
    return blk8;
}

inline int32_t subBlk8(uint8_t px8, int32_t blk8)
{
    const int32_t v = static_cast<int32_t>(px8) - blk8;
    return v < 0 ? 0 : v;
}

inline AeAwbGains computeAeAwbGains(const uint8_t *raw, uint32_t rawW, uint32_t rawH,
                                     uint32_t rawStride, BayerFmt fmt, int32_t blk8 = kDefaultBlk8)
{
    AeAwbGains out{kGainMinG, kGainMinG, kGainMinG};
    if (!raw || rawW < 4U || rawH < 4U) return out;
    const size_t minStride = minRaw10Stride(rawW);
    if (minStride == 0U || static_cast<size_t>(rawStride) < minStride) return out;

    const int32_t blk = clampBlk8(blk8);
    uint64_t sumR = 1ULL, sumG = 1ULL, sumB = 1ULL;
    uint32_t samples = 0U;

    for (uint32_t gy = 1U; gy < 17U; ++gy) {
        uint32_t sy = static_cast<uint32_t>(((static_cast<uint64_t>(gy) * rawH) / 18ULL) & ~1ULL);
        if (sy + 1U >= rawH) sy = (rawH - 2U) & ~1U;
        const uint8_t *r0 = raw + static_cast<size_t>(sy) * rawStride;
        const uint8_t *r1 = r0 + rawStride;
        for (uint32_t gx = 1U; gx < 31U; ++gx) {
            uint32_t sx = static_cast<uint32_t>(((static_cast<uint64_t>(gx) * rawW) / 32ULL) & ~1ULL);
            if (sx + 1U >= rawW) sx = (rawW - 2U) & ~1U;
            const int32_t p00 = subBlk8(raw10Px8(r0, sx), blk);
            const int32_t p01 = subBlk8(raw10Px8(r0, sx + 1U), blk);
            const int32_t p10 = subBlk8(raw10Px8(r1, sx), blk);
            const int32_t p11 = subBlk8(raw10Px8(r1, sx + 1U), blk);
            int32_t rr = 0, gg = 0, bb = 0;
            splitBayer(fmt, p00, p01, p10, p11, rr, gg, bb);
            sumR += static_cast<uint64_t>(rr * 2);
            sumG += static_cast<uint64_t>(gg * 2);
            sumB += static_cast<uint64_t>(bb * 2);
            ++samples;
        }
    }

    const uint32_t avgG = static_cast<uint32_t>(sumG / (static_cast<uint64_t>(samples) * 2ULL + 1ULL));
    uint32_t gainG = (avgG >= 4U) ? ((64U * 256U) / avgG) : (16U * 256U);
    if (gainG < kGainMinG) gainG = kGainMinG;
    if (gainG > kGainMaxG) gainG = kGainMaxG;

    const uint64_t lo = gainG / 2U;
    const uint64_t hi = static_cast<uint64_t>(gainG) * 3U;
    uint64_t gainR = (static_cast<uint64_t>(gainG) * sumG) / (sumR + 1ULL);
    uint64_t gainB = (static_cast<uint64_t>(gainG) * sumG) / (sumB + 1ULL);
    if (gainR < lo) gainR = lo;
    if (gainR > hi) gainR = hi;
    if (gainB < lo) gainB = lo;
    if (gainB > hi) gainB = hi;

    out.gainR = static_cast<uint32_t>(gainR);
    out.gainG = gainG;
    out.gainB = static_cast<uint32_t>(gainB);
    return out;
}

inline uint8_t applyGainGamma(int32_t lin, uint32_t gain)
{
    if (lin <= 0) return kGammaLut[0];
    const uint64_t scaled = (static_cast<uint64_t>(lin) * static_cast<uint64_t>(gain)) >> 8;
    const uint8_t idx = (scaled >= 255ULL) ? 255U : static_cast<uint8_t>(scaled);
    return kGammaLut[idx];
}

inline void debayerPixelRgb(const uint8_t *r0, const uint8_t *r1, uint32_t sx,
                            BayerFmt fmt, int32_t blk8, const AeAwbGains &g,
                            uint8_t &outR, uint8_t &outG, uint8_t &outB)
{
    const int32_t blk = clampBlk8(blk8);
    const int32_t p00 = subBlk8(raw10Px8(r0, sx), blk);
    const int32_t p01 = subBlk8(raw10Px8(r0, sx + 1U), blk);
    const int32_t p10 = subBlk8(raw10Px8(r1, sx), blk);
    const int32_t p11 = subBlk8(raw10Px8(r1, sx + 1U), blk);

    int32_t rLin = 0, gLin = 0, bLin = 0;
    splitBayer(fmt, p00, p01, p10, p11, rLin, gLin, bLin);

    outR = applyGainGamma(rLin, g.gainR);
    outG = applyGainGamma(gLin, g.gainG);
    outB = applyGainGamma(bLin, g.gainB);
}

inline int debayerRaw10ToYuy2(const uint8_t *raw, uint32_t rawW, uint32_t rawH,
                              uint32_t rawStride, BayerFmt fmt,
                              uint8_t *yuy2Dst, uint32_t dstW, uint32_t dstH,
                              int32_t blk8 = kDefaultBlk8)
{
    if (!raw || !yuy2Dst || rawW < 4U || rawH < 4U ||
        dstW < 2U || dstH < 1U || (dstW & 1U) != 0U) {
        return -1;
    }
    const size_t minStride = minRaw10Stride(rawW);
    if (minStride == 0U || static_cast<size_t>(rawStride) < minStride) return -2;
    if (yuy2Bytes(dstW, dstH) == 0U) return -1;

    const int32_t blk = clampBlk8(blk8);
    const AeAwbGains gains = computeAeAwbGains(raw, rawW, rawH, rawStride, fmt, blk);
    const uint64_t stepX = (static_cast<uint64_t>(rawW - 2U) << 16) / dstW;
    const uint64_t stepY = (static_cast<uint64_t>(rawH - 2U) << 16) / dstH;

    for (uint32_t dy = 0U; dy < dstH; ++dy) {
        uint32_t sy = static_cast<uint32_t>(((static_cast<uint64_t>(dy) * stepY) >> 16) & ~1ULL);
        if (sy + 1U >= rawH) sy = (rawH - 2U) & ~1U;
        const uint8_t *r0 = raw + static_cast<size_t>(sy) * rawStride;
        const uint8_t *r1 = r0 + rawStride;
        uint8_t *dstRow = yuy2Dst + static_cast<size_t>(dy) * dstW * 2U;

        uint64_t fx = 0ULL;
        for (uint32_t dx = 0U; dx < dstW; dx += 2U) {
            uint32_t sx0 = static_cast<uint32_t>((fx >> 16) & ~1ULL);
            fx += stepX;
            uint32_t sx1 = static_cast<uint32_t>((fx >> 16) & ~1ULL);
            fx += stepX;
            if (sx0 + 1U >= rawW) sx0 = (rawW - 2U) & ~1U;
            if (sx1 + 1U >= rawW) sx1 = (rawW - 2U) & ~1U;

            uint8_t r0p = 0, g0p = 0, b0p = 0;
            uint8_t r1p = 0, g1p = 0, b1p = 0;
            debayerPixelRgb(r0, r1, sx0, fmt, blk, gains, r0p, g0p, b0p);
            debayerPixelRgb(r0, r1, sx1, fmt, blk, gains, r1p, g1p, b1p);

            const int32_t rm = (static_cast<int32_t>(r0p) + static_cast<int32_t>(r1p)) >> 1;
            const int32_t gm = (static_cast<int32_t>(g0p) + static_cast<int32_t>(g1p)) >> 1;
            const int32_t bm = (static_cast<int32_t>(b0p) + static_cast<int32_t>(b1p)) >> 1;

            dstRow[dx * 2U + 0U] = clampU8Range(((66 * r0p + 129 * g0p + 25 * b0p + 128) >> 8) + 16, kBt601YMin, kBt601YMax);
            dstRow[dx * 2U + 1U] = clampU8Range(((-38 * rm - 74 * gm + 112 * bm + 128) >> 8) + 128, kBt601UvMin, kBt601UvMax);
            dstRow[dx * 2U + 2U] = clampU8Range(((66 * r1p + 129 * g1p + 25 * b1p + 128) >> 8) + 16, kBt601YMin, kBt601YMax);
            dstRow[dx * 2U + 3U] = clampU8Range(((112 * rm - 94 * gm - 18 * bm + 128) >> 8) + 128, kBt601UvMin, kBt601UvMax);
        }
    }
    return 0;
}

inline int debayerRaw10ToNv12(const uint8_t *raw, uint32_t rawW, uint32_t rawH,
                              uint32_t rawStride, BayerFmt fmt,
                              uint8_t *nv12Dst, uint32_t dstW, uint32_t dstH,
                              int32_t blk8 = kDefaultBlk8)
{
    if (!raw || !nv12Dst || rawW < 4U || rawH < 4U ||
        dstW < 2U || dstH < 2U || (dstW & 1U) != 0U || (dstH & 1U) != 0U) {
        return -1;
    }
    const size_t minStride = minRaw10Stride(rawW);
    if (minStride == 0U || static_cast<size_t>(rawStride) < minStride) return -2;
    if (nv12Bytes(dstW, dstH) == 0U) return -1;

    const int32_t blk = clampBlk8(blk8);
    const AeAwbGains gains = computeAeAwbGains(raw, rawW, rawH, rawStride, fmt, blk);
    uint8_t *yPlane  = nv12Dst;
    uint8_t *uvPlane = nv12Dst + static_cast<size_t>(dstW) * dstH;
    const uint64_t stepX = (static_cast<uint64_t>(rawW - 2U) << 16) / dstW;
    const uint64_t stepY = (static_cast<uint64_t>(rawH - 2U) << 16) / dstH;

    // The UV pair belongs to four output pixels. Point sampling just the
    // top-left pixel aliases alternating coloured edges into a solid tint.
    // Preserve the old luma coordinates and round once after the box filter.
    struct Pixel { uint8_t r, g, b; };
    auto coordinate = [](uint32_t index, uint64_t step, uint32_t size) {
        const uint32_t v = static_cast<uint32_t>((static_cast<uint64_t>(index) * step) >> 16) & ~1U;
        return v < size - 1U ? v : (size - 2U) & ~1U;
    };
    auto pixel = [&](const uint8_t *source, uint32_t x) {
        Pixel v;
        debayerPixelRgb(source, source + rawStride, x, fmt, blk, gains, v.r, v.g, v.b);
        return v;
    };
    auto luma = [](Pixel v) {
        return clampU8Range(((66 * v.r + 129 * v.g + 25 * v.b + 128) >> 8) + 16, kBt601YMin, kBt601YMax);
    };
    for (uint32_t dy = 0; dy < dstH; dy += 2U) {
        const uint8_t *top = raw + static_cast<size_t>(coordinate(dy, stepY, rawH)) * rawStride;
        const uint8_t *bottom = raw + static_cast<size_t>(coordinate(dy + 1, stepY, rawH)) * rawStride;
        uint8_t *aRow = yPlane + static_cast<size_t>(dy) * dstW;
        uint8_t *bRow = aRow + dstW;
        uint8_t *uv = uvPlane + static_cast<size_t>(dy / 2) * dstW;
        for (uint32_t dx = 0; dx < dstW; dx += 2U) {
            const auto x0 = coordinate(dx, stepX, rawW);
            const auto x1 = coordinate(dx + 1, stepX, rawW);
            const Pixel a = pixel(top, x0);
            const Pixel b = x0 == x1 ? a : pixel(top, x1);
            const Pixel c = top == bottom ? a : pixel(bottom, x0);
            const Pixel d = top == bottom ? b : x0 == x1 ? c : pixel(bottom, x1);
            aRow[dx] = luma(a);
            aRow[dx+1] = luma(b);
            bRow[dx] = luma(c);
            bRow[dx+1] = luma(d);
            const int32_t r = a.r + b.r + c.r + d.r;
            const int32_t g = a.g + b.g + c.g + d.g;
            const int32_t blue = a.b + b.b + c.b + d.b;
            uv[dx] = clampU8Range(((-38 * r - 74 * g + 112 * blue + 512) >> 10) + 128, kBt601UvMin, kBt601UvMax);
            uv[dx+1] = clampU8Range(((112 * r - 94 * g - 18 * blue + 512) >> 10) + 128, kBt601UvMin, kBt601UvMax);
        }
    }
    return 0;
}

inline void fillNeutralBlackYuy2(uint8_t *dst, size_t bytes)
{
    if (!dst) return;
    for (size_t i = 0U; i + 3U < bytes; i += 4U) {
        dst[i + 0U] = 0x10U; // Y0 = BT.601 black
        dst[i + 1U] = 0x80U; // U
        dst[i + 2U] = 0x10U; // Y1 = BT.601 black
        dst[i + 3U] = 0x80U; // V
    }
}

} // namespace muyu_cam_isp
