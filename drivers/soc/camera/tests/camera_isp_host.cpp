// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host unit tests for MuyuCameraIsp.h: RAW10 pack/unpack, black-level subtraction,
// gray-world AWB / AE gain bounds, 4 Bayer patterns, gamma LUT, BT.601 limited-range
// YUY2/NV12 conversion, overflow/error guards, and neutral black helper.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "MuyuCameraIsp.h"

using namespace muyu_cam_isp;

static void fillBayerRaw10(std::vector<uint8_t> &raw, uint32_t w, uint32_t h, uint32_t stride,
                           BayerFmt fmt, uint16_t r10, uint16_t g10, uint16_t b10)
{
    raw.assign(static_cast<size_t>(stride) * h, 0U);
    for (uint32_t y = 0U; y < h; y += 2U) {
        uint8_t *row0 = raw.data() + static_cast<size_t>(y) * stride;
        uint8_t *row1 = raw.data() + static_cast<size_t>(y + 1U) * stride;
        for (uint32_t x = 0U; x < w; x += 4U) {
            uint16_t t0[4]{}, t1[4]{};
            for (uint32_t k = 0U; k < 4U; k += 2U) {
                switch (fmt) {
                case BayerFmt::kGrbg:
                    t0[k] = g10; t0[k + 1U] = r10;
                    t1[k] = b10; t1[k + 1U] = g10;
                    break;
                case BayerFmt::kBggr:
                    t0[k] = b10; t0[k + 1U] = g10;
                    t1[k] = g10; t1[k + 1U] = r10;
                    break;
                case BayerFmt::kRggb:
                    t0[k] = r10; t0[k + 1U] = g10;
                    t1[k] = g10; t1[k + 1U] = b10;
                    break;
                case BayerFmt::kGbrg:
                    t0[k] = g10; t0[k + 1U] = b10;
                    t1[k] = r10; t1[k + 1U] = g10;
                    break;
                }
            }
            raw10Pack4(row0 + (x / 4U) * 5U, t0[0], t0[1], t0[2], t0[3]);
            raw10Pack4(row1 + (x / 4U) * 5U, t1[0], t1[1], t1[2], t1[3]);
        }
    }
}

static void testRaw10PackUnpack()
{
    const uint16_t cases[][4] = {
        { 0U,    0U,    0U,    0U    },
        { 1U,    2U,    3U,    4U    },
        { 64U,   255U,  511U,  1023U },
        { 1020U, 1021U, 1022U, 1023U },
    };
    uint8_t buf[10]{};
    for (size_t c = 0U; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        raw10Pack4(buf, cases[c][0], cases[c][1], cases[c][2], cases[c][3]);
        raw10Pack4(buf + 5U, cases[c][3], cases[c][2], cases[c][1], cases[c][0]);
        for (uint32_t i = 0U; i < 4U; ++i) {
            assert(raw10Px10(buf, i) == cases[c][i]);
            assert(raw10Px8(buf, i) == static_cast<uint8_t>(cases[c][i] >> 2));
            assert(raw10Px10(buf, 4U + i) == cases[c][3U - i]);
        }
    }
}

static void testSizeOverflowAndGamma()
{
    assert(yuy2Bytes(1280U, 720U) == 1843200U);
    assert(yuy2Bytes(0U, 720U) == 0U);
    assert(yuy2Bytes(1281U, 720U) == 0U);
    assert(yuy2Bytes(0xFFFFFFFFU, 2U) == 0U);
    assert(yuy2Bytes(65536U, 0x10000000U) == 0U || sizeof(size_t) == 8);

    assert(nv12Bytes(1280U, 720U) == 1382400U);
    assert(nv12Bytes(1280U, 721U) == 0U);
    assert(nv12Bytes(1279U, 720U) == 0U);
    assert(nv12Bytes(0U, 0U) == 0U);

    assert(minRaw10Stride(4U) == 5U);
    assert(minRaw10Stride(1280U) == 1600U);
    assert(minRaw10Stride(0U) == 0U);
    assert(minRaw10Stride(UINT32_MAX) == 0U);

    // Gamma LUT endpoints and monotonicity
    assert(kGammaLut[0] == 0U);
    assert(kGammaLut[255] == 255U);
    for (size_t i = 1U; i < 256U; ++i) {
        assert(kGammaLut[i] >= kGammaLut[i - 1U]);
    }
}

static void testAeAwbBounds()
{
    constexpr uint32_t W = 64U, H = 32U;
    const uint32_t stride = static_cast<uint32_t>(minRaw10Stride(W));
    std::vector<uint8_t> raw;

    // 1. All-black (below black level) -> max clamped green gain, bounded R/B gains
    fillBayerRaw10(raw, W, H, stride, BayerFmt::kGrbg, 0U, 0U, 0U);
    AeAwbGains g = computeAeAwbGains(raw.data(), W, H, stride, BayerFmt::kGrbg);
    assert(g.gainG == kGainMaxG);
    assert(g.gainR >= g.gainG / 2U && g.gainR <= g.gainG * 3U);
    assert(g.gainB >= g.gainG / 2U && g.gainB <= g.gainG * 3U);

    // 2. All-saturated white -> min clamped green gain (1.0x)
    fillBayerRaw10(raw, W, H, stride, BayerFmt::kBggr, 1023U, 1023U, 1023U);
    g = computeAeAwbGains(raw.data(), W, H, stride, BayerFmt::kBggr);
    assert(g.gainG == kGainMinG);
    assert(g.gainR >= g.gainG / 2U && g.gainR <= g.gainG * 3U);
    assert(g.gainB >= g.gainG / 2U && g.gainB <= g.gainG * 3U);

    // 3. Extreme red cast -> R gain clamped to lower bound, B gain clamped to upper bound
    fillBayerRaw10(raw, W, H, stride, BayerFmt::kRggb, 960U, 128U, 64U);
    g = computeAeAwbGains(raw.data(), W, H, stride, BayerFmt::kRggb);
    assert(g.gainG >= kGainMinG && g.gainG <= kGainMaxG);
    assert(g.gainR >= g.gainG / 2U && g.gainR <= g.gainG * 3U);
    assert(g.gainB >= g.gainG / 2U && g.gainB <= g.gainG * 3U);
    assert(g.gainR < g.gainB);

    // 4. Mid-gray balanced -> gainR ~= gainG ~= gainB
    fillBayerRaw10(raw, W, H, stride, BayerFmt::kGbrg, 320U, 320U, 320U);
    g = computeAeAwbGains(raw.data(), W, H, stride, BayerFmt::kGbrg);
    assert(g.gainG >= kGainMinG && g.gainG <= kGainMaxG);
    assert(abs(static_cast<int>(g.gainR) - static_cast<int>(g.gainG)) <= 4);
    assert(abs(static_cast<int>(g.gainB) - static_cast<int>(g.gainG)) <= 4);

    // 5. Extreme blk8 values (INT32_MIN, INT32_MAX, -50, 999) clamp safely without UB
    AeAwbGains gMin = computeAeAwbGains(raw.data(), W, H, stride, BayerFmt::kGrbg, INT32_MIN);
    AeAwbGains gMax = computeAeAwbGains(raw.data(), W, H, stride, BayerFmt::kGrbg, INT32_MAX);
    assert(gMin.gainG >= kGainMinG && gMin.gainG <= kGainMaxG);
    assert(gMax.gainG == kGainMaxG);
    assert(clampBlk8(-1) == 0 && clampBlk8(300) == 255 && clampBlk8(16) == 16);

    // 6. minRaw10Stride overflow (rawW = UINT32_MAX) returns default gains safely
    AeAwbGains gOvf = computeAeAwbGains(raw.data(), UINT32_MAX, 4U, 0U, BayerFmt::kGrbg);
    assert(gOvf.gainR == kGainMinG && gOvf.gainG == kGainMinG && gOvf.gainB == kGainMinG);
}

static void testDebayerAllPatternsAnd720p()
{
    const BayerFmt fmts[] = { BayerFmt::kGrbg, BayerFmt::kBggr, BayerFmt::kRggb, BayerFmt::kGbrg };
    constexpr uint32_t W = 64U, H = 32U;
    const uint32_t stride = static_cast<uint32_t>(minRaw10Stride(W));
    std::vector<uint8_t> raw;
    std::vector<uint8_t> yuy2(yuy2Bytes(32U, 16U));
    std::vector<uint8_t> nv12(nv12Bytes(32U, 16U));

    for (BayerFmt fmt : fmts) {
        // Black-level frame -> exact neutral BT.601 black
        fillBayerRaw10(raw, W, H, stride, fmt, 64U, 64U, 64U);
        assert(debayerRaw10ToYuy2(raw.data(), W, H, stride, fmt, yuy2.data(), 32U, 16U) == 0);
        for (size_t i = 0U; i < yuy2.size(); i += 4U) {
            assert(yuy2[i + 0U] == 16U);
            assert(yuy2[i + 1U] == 128U);
            assert(yuy2[i + 2U] == 16U);
            assert(yuy2[i + 3U] == 128U);
        }

        // Saturated white with default black level (255 - 16 = 239 -> gamma 247 -> Y=228, U=V=128)
        fillBayerRaw10(raw, W, H, stride, fmt, 1023U, 1023U, 1023U);
        assert(debayerRaw10ToYuy2(raw.data(), W, H, stride, fmt, yuy2.data(), 32U, 16U) == 0);
        const uint8_t whiteGamma = kGammaLut[255U - static_cast<uint32_t>(kDefaultBlk8)];
        const uint8_t expectedY = static_cast<uint8_t>(((220 * whiteGamma + 128) >> 8) + 16);
        for (size_t i = 0U; i < yuy2.size(); i += 4U) {
            assert(yuy2[i + 0U] == expectedY);
            assert(yuy2[i + 1U] == 128U);
            assert(yuy2[i + 2U] == expectedY);
            assert(yuy2[i + 3U] == 128U);
        }

        // Saturated white with blk8=0 -> exact legal BT.601 white (Y=235, U=128, V=128)
        assert(debayerRaw10ToYuy2(raw.data(), W, H, stride, fmt, yuy2.data(), 32U, 16U, 0) == 0);
        for (size_t i = 0U; i < yuy2.size(); i += 4U) {
            assert(yuy2[i + 0U] == kBt601YMax);
            assert(yuy2[i + 1U] == 128U);
            assert(yuy2[i + 2U] == kBt601YMax);
            assert(yuy2[i + 3U] == 128U);
        }

        // Pure red dominance -> V > 128 and U < 128
        fillBayerRaw10(raw, W, H, stride, fmt, 800U, 100U, 100U);
        assert(debayerRaw10ToYuy2(raw.data(), W, H, stride, fmt, yuy2.data(), 32U, 16U) == 0);
        assert(yuy2[3] > 128U && yuy2[1] < 128U);

        // NV12 conversion sanity
        assert(debayerRaw10ToNv12(raw.data(), W, H, stride, fmt, nv12.data(), 32U, 16U) == 0);
        const size_t ySz = 32U * 16U;
        assert(nv12[ySz + 1U] > 128U && nv12[ySz] < 128U);
    }

    // Full 1280x720 YUY2 output range check
    constexpr uint32_t outW = 1280U, outH = 720U;
    std::vector<uint8_t> rawBig;
    fillBayerRaw10(rawBig, 160U, 96U, static_cast<uint32_t>(minRaw10Stride(160U)),
                   BayerFmt::kGrbg, 400U, 300U, 200U);
    std::vector<uint8_t> yuy2Big(yuy2Bytes(outW, outH));
    assert(debayerRaw10ToYuy2(rawBig.data(), 160U, 96U,
                              static_cast<uint32_t>(minRaw10Stride(160U)),
                              BayerFmt::kGrbg, yuy2Big.data(), outW, outH) == 0);
    for (size_t i = 0U; i < yuy2Big.size(); i += 4U) {
        assert(yuy2Big[i + 0U] >= kBt601YMin  && yuy2Big[i + 0U] <= kBt601YMax);
        assert(yuy2Big[i + 1U] >= kBt601UvMin && yuy2Big[i + 1U] <= kBt601UvMax);
        assert(yuy2Big[i + 2U] >= kBt601YMin  && yuy2Big[i + 2U] <= kBt601YMax);
        assert(yuy2Big[i + 3U] >= kBt601UvMin && yuy2Big[i + 3U] <= kBt601UvMax);
    }

    // Error handling
    assert(debayerRaw10ToYuy2(nullptr, W, H, stride, BayerFmt::kGrbg, yuy2.data(), 32U, 16U) == -1);
    assert(debayerRaw10ToYuy2(raw.data(), W, H, stride - 1U, BayerFmt::kGrbg, yuy2.data(), 32U, 16U) == -2);
    assert(debayerRaw10ToYuy2(raw.data(), W, H, stride, BayerFmt::kGrbg, yuy2.data(), 31U, 16U) == -1);
    assert(debayerRaw10ToNv12(raw.data(), W, H, stride, BayerFmt::kGrbg, nv12.data(), 32U, 15U) == -1);
    assert(debayerRaw10ToNv12(raw.data(), W, H, stride - 1U, BayerFmt::kGrbg, nv12.data(), 32U, 16U) == -2);

    // Neutral black helper
    fillNeutralBlackYuy2(yuy2.data(), yuy2.size());
    for (size_t i = 0U; i < yuy2.size(); i += 4U) {
        assert(yuy2[i] == 0x10U && yuy2[i + 1U] == 0x80U &&
               yuy2[i + 2U] == 0x10U && yuy2[i + 3U] == 0x80U);
    }
    fillNeutralBlackYuy2(nullptr, 16U);
}

static void testNv12ChromaFootprint()
{
    // With a 6x6 source and 2x2 output each output pixel samples one
    // different Bayer cell. Exercise all phases of the same diagonal edge.
    for (unsigned pattern = 0; pattern < 4; ++pattern) {
        constexpr unsigned stride = 16;
        const auto fmt = static_cast<BayerFmt>(pattern);
        std::vector<uint8_t> red, blue;
        fillBayerRaw10(red, 8, 6, stride, fmt, 780, 280, 160);
        fillBayerRaw10(blue, 8, 6, stride, fmt, 160, 280, 780);
        for (unsigned phase = 0; phase < 4; ++phase) {
            uint8_t raw[6*stride] = {};
            for (unsigned y=0; y<6; ++y) {
                for (unsigned x=0; x<4; x+=2) {
                    const unsigned cell = (y/2)*2 + x/2;
                    auto &src = cell == phase ? red : blue;
                    uint8_t *row = raw + y*stride;
                    for (unsigned k=0; k<2; ++k) row[x+k] = src[y*stride+x+k];
                }
            }
            uint8_t got[8];
            memset(got,0xcc,sizeof got);
            assert(!debayerRaw10ToNv12(raw,6,6,stride,fmt,got,2,2));
            assert(got[6]==0xcc && got[7]==0xcc);
            const auto gains = computeAeAwbGains(raw,6,6,stride,fmt,kDefaultBlk8);
            int su=0,sv=0;
            for (unsigned i=0; i<4; ++i) {
                const auto *row=raw+(i/2)*2*stride;
                uint8_t r,g,b;
                debayerPixelRgb(row,row+stride,(i%2)*2,fmt,kDefaultBlk8,gains,r,g,b);
                assert(got[i]==clampU8Range(((66*r+129*g+25*b+128)>>8)+16,16,235));
                su+=-38*r-74*g+112*b;
                sv+=112*r-94*g-18*b;
            }
            // Add the chroma offset before dividing so the oracle uses
            // only nonnegative arithmetic.
            assert(got[4]==clampU8Range((su + 128*1024 + 512)/1024,16,240));
            assert(got[5]==clampU8Range((sv + 128*1024 + 512)/1024,16,240));
        }
    }
}

int main()
{
    testNv12ChromaFootprint();
    testRaw10PackUnpack();
    testSizeOverflowAndGamma();
    testAeAwbBounds();
    testDebayerAllPatternsAnd720p();
    printf("camera_isp_host: PASS\n");
    return 0;
}
