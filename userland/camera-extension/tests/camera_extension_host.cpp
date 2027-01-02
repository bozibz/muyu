// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host unit tests for userland/camera-extension:
//   - Built-in camera discovery metadata ('bltn' and board identity for both cameras)
//   - 50/60 Hz anti-banding preference & country-code helper
//   - Synthetic RAW10 -> BT.709 420v & 32BGRA ISP (all 4 Bayer orders, 180-deg rotation,
//     neutral gray invariance, color separation, legal ranges, 2D+3D denoise, NaN guards)
//   - Radial lens shading (strength == 0 bit-exact skip, NaN/negative skip, corner lift)
//   - Contrast-AF sharpness metric & neighbor-only peak step controller (convergence + zero/NaN guards)
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "MuyuCameraABI.h"
#include "MuyuCameraRing.h"
#include "MuyuCameraConfig.h"
#include "MuyuCameraIsp.h"
#include "MuyuCameraFocus.h"

namespace {

void packRaw10Row(uint8_t *dst, const uint16_t *src, uint32_t w)
{
    for (uint32_t x = 0U; x < w; x += 4U) {
        const uint16_t p0 = src[x + 0U] & 0x3FFU;
        const uint16_t p1 = src[x + 1U] & 0x3FFU;
        const uint16_t p2 = src[x + 2U] & 0x3FFU;
        const uint16_t p3 = src[x + 3U] & 0x3FFU;
        uint8_t *out = dst + (x / 4U) * 5U;
        out[0] = static_cast<uint8_t>(p0 >> 2);
        out[1] = static_cast<uint8_t>(p1 >> 2);
        out[2] = static_cast<uint8_t>(p2 >> 2);
        out[3] = static_cast<uint8_t>(p3 >> 2);
        out[4] = static_cast<uint8_t>((p0 & 3U) | ((p1 & 3U) << 2) |
                                      ((p2 & 3U) << 4) | ((p3 & 3U) << 6));
    }
}

void fillUniformRaw10(std::vector<uint8_t> &raw, uint32_t w, uint32_t h, uint32_t stride,
                      uint32_t bayer, uint16_t r10, uint16_t g10, uint16_t b10)
{
    raw.assign(static_cast<size_t>(stride) * h, 0U);
    std::vector<uint16_t> line(w, 0U);
    for (uint32_t y = 0U; y < h; ++y) {
        for (uint32_t x = 0U; x < w; ++x) {
            const uint32_t ph = muyuIspBayerPhase(bayer, y, x);
            line[x] = (ph == 0U) ? r10 : (ph == 3U ? b10 : g10);
        }
        packRaw10Row(raw.data() + static_cast<size_t>(y) * stride, line.data(), w);
    }
}

void fillFocusPatternRaw10(std::vector<uint8_t> &raw, uint32_t w, uint32_t h, uint32_t stride,
                           uint32_t bayer, uint16_t baseVal, int32_t contrast, uint32_t period)
{
    raw.assign(static_cast<size_t>(stride) * h, 0U);
    std::vector<uint16_t> line(w, 0U);
    for (uint32_t y = 0U; y < h; ++y) {
        for (uint32_t x = 0U; x < w; ++x) {
            const uint32_t ph = muyuIspBayerPhase(bayer, y, x);
            const bool isGreen = (ph == 1U || ph == 2U);
            const int sign = (((x / period) ^ (y / period)) & 1U) ? 1 : -1;
            int32_t v = static_cast<int32_t>(baseVal) + (isGreen ? sign * contrast : 0);
            if (v < 0) v = 0;
            if (v > 1023) v = 1023;
            line[x] = static_cast<uint16_t>(v);
        }
        packRaw10Row(raw.data() + static_cast<size_t>(y) * stride, line.data(), w);
    }
}

// Pass real ABI records across the producer/consumer boundary for both cameras.
void testRingToIsp()
{
    using namespace muyu_cam;
    static_assert(sizeof(MuyuCameraLiveFrame) == 72 && sizeof(MuyuCameraLiveReleaseArgs) == 16);
    constexpr uint32_t w = 320, h = 240, stride = w * 5 / 4;
    std::vector<uint8_t> backing(kMuyuCameraRingBytes), raw, pixels(w * h * 4);
    std::vector<uint16_t> lin(w * h);
    for (uint32_t sensor : {kMuyuCameraRear, kMuyuCameraFront}) {
        LiveRingManager ring(kMuyuCameraSlotBytes);
        assert(ring.beginStart({kMuyuCameraLiveVersion, sensor}) == RingStatus::kOk);
        assert(ring.markStreaming() == RingStatus::kOk);
        assert(muyuIspSensorParams(sensor)->shading.strength == 0.0f);
        for (uint32_t i = 0; i < kMuyuCameraSlots; ++i) {
            uint32_t slot;
            assert(ring.acquireWriteSlot(&slot) == RingStatus::kOk);
            fillFocusPatternRaw10(raw, w, h, stride, i, 400, 180, 8);
            memcpy(backing.data() + slot * kMuyuCameraSlotBytes, raw.data(), raw.size());
            MuyuCameraLiveFrame f{};
            f.width = w; f.height = h; f.stride = stride; f.bytes = stride * h;
            f.bayer = i; f.black = 64; f.gain = f.gainUnit = 1024; f.exposure = 1000;
            assert(ring.publishSlot(slot, f) == RingStatus::kOk);
        }
        MuyuIspAwbState awb{};
        for (uint32_t i = 0; i < kMuyuCameraSlots; ++i) {
            MuyuCameraLiveFrame f{};
            assert(ring.tryLeaseFrame(&f) == RingStatus::kOk);
            assert(f.sensor == sensor && f.version == kMuyuCameraLiveVersion && f.sequence == i + 1);
            uint64_t off;
            assert(ringSlotOffset(f.slot, ring.slotBytes(), backing.size(), &off));
            const auto *src = backing.data() + off;
            assert(muyuFocusMeasure(src, f.bytes, &f).sharpness > 0);
            assert(muyuIspRenderSensor(sensor, src, f.bytes, f.width, f.height, f.stride,
                                       f.bayer, f.black, lin.data(), lin.size(), &awb, 1.0f,
                                       nullptr, 0, pixels.data(), w * 4, nullptr, 0, w, h) == 0);
            assert(pixels[3] == 255);
            assert(ring.releaseSlot({f.version, f.slot, f.sequence}) == RingStatus::kOk);
        }
        ring.stop(true, nullptr);
    }
}

void testBuiltInDiscoveryMetadata()
{
    assert(strcmp(kMuyuCameraManufacturer, "Xiaomi Pad 7 Pro") == 0);
    assert(kMuyuTransportBuiltIn == 0x626c746eu); // 'bltn' / kIOAudioDeviceTransportTypeBuiltIn
    assert(kMuyuCameraDeviceCount == 2);

    bool sawFront = false, sawRear = false;
    for (int i = 0; i < kMuyuCameraDeviceCount; ++i) {
        const MuyuCameraDeviceMeta &m = kMuyuCameraDevices[i];
        assert(m.name != nullptr && m.name[0] != '\0');
        assert(m.deviceUUID != nullptr && strlen(m.deviceUUID) == 36U);
        assert(m.streamUUID != nullptr && strlen(m.streamUUID) == 36U);
        assert(m.transportType == kMuyuTransportBuiltIn);
        if (m.sensor == kMuyuCameraFront) {
            sawFront = true;
            assert(m.canBeDefaultInput == 1);
        } else if (m.sensor == kMuyuCameraRear) {
            sawRear = true;
            assert(m.canBeDefaultInput == 0);
        }
    }
    assert(sawFront && sawRear);
    assert(strcmp(kMuyuCameraDevices[0].deviceUUID, kMuyuCameraDevices[1].deviceUUID) != 0);
    assert(strcmp(kMuyuCameraDevices[0].streamUUID, kMuyuCameraDevices[1].streamUUID) != 0);
}

void testAntiBandingHelper()
{
    // Explicit pref overrides country code
    assert(muyuAntiBandingFromPref(0, 1, "US") == 0U);
    assert(muyuAntiBandingFromPref(50, 1, "US") == 50U);
    assert(muyuAntiBandingFromPref(60, 1, "CN") == 60U);

    // Invalid pref falls back to country code
    assert(muyuAntiBandingFromPref(75, 1, "US") == 60U);
    assert(muyuAntiBandingFromPref(-1, 1, "CN") == 50U);

    // Country code mapping (case-insensitive)
    assert(muyuAntiBandingFromPref(0, 0, "US") == 60U);
    assert(muyuAntiBandingFromPref(0, 0, "us") == 60U);
    assert(muyuAntiBandingFromPref(0, 0, "TW") == 60U);
    assert(muyuAntiBandingFromPref(0, 0, "kr") == 60U);
    assert(muyuAntiBandingFromPref(0, 0, "CA") == 60U);

    assert(muyuAntiBandingFromPref(0, 0, "CN") == 50U);
    assert(muyuAntiBandingFromPref(0, 0, "DE") == 50U);
    assert(muyuAntiBandingFromPref(0, 0, "GB") == 50U);
    assert(muyuAntiBandingFromPref(0, 0, "AU") == 50U);
    assert(muyuAntiBandingFromPref(0, 0, nullptr) == 50U);
    assert(muyuAntiBandingFromPref(0, 0, "") == 50U);
    assert(muyuAntiBandingFromPref(0, 0, "USA") == 50U);
}

void testIspBt709AndBgra()
{
    // Verify tone LUT monotonicity and endpoints
    const uint8_t *lut = muyuIspToneLut4096();
    assert(lut[0] == 0U);
    assert(lut[4095] == 255U);
    for (uint32_t i = 1U; i < 4096U; ++i) {
        assert(lut[i] >= lut[i - 1U]);
    }

    // Verify CCM row normalization (exact sum == 256 at all noise levels)
    const MuyuIspCcm baseCcm = MUYU_ISP_DEFAULT_CCM;
    for (uint32_t nl = 0U; nl <= 300U; nl += 32U) {
        const MuyuIspCcm c = muyuIspAdaptCcm(baseCcm, nl);
        assert(c.rr + c.rg + c.rb == 256);
        assert(c.gr + c.gg + c.gb == 256);
        assert(c.br + c.bg + c.bb == 256);
    }

    constexpr uint32_t srcW = 128U, srcH = 96U;
    constexpr uint32_t dstW = 64U, dstH = 48U;
    const uint32_t stride = (srcW / 4U) * 5U;
    std::vector<uint8_t> raw;
    std::vector<uint16_t> lin(srcW * srcH, 0U);
    std::vector<uint8_t> yPlane(dstW * dstH, 0U);
    std::vector<uint8_t> uvPlane(dstW * (dstH / 2U), 0U);
    std::vector<uint8_t> bgra(dstW * dstH * 4U, 0U);

    const uint32_t bayers[4] = {
        kMuyuCameraGrbg, kMuyuCameraBggr, kMuyuCameraRggb, kMuyuCameraGbrg,
    };

    for (uint32_t bayer : bayers) {
        for (int rot = 0; rot <= 1; ++rot) {
            // 1. Neutral mid-gray -> BT.709 420v neutral chroma (Cb == 128, Cr == 128) & legal Y
            fillUniformRaw10(raw, srcW, srcH, stride, bayer, 360U, 360U, 360U);
            MuyuIspAwbState awb{};
            assert(muyuIspRenderCore(raw.data(), raw.size(), srcW, srcH, stride, bayer, 64U, rot,
                                     baseCcm, nullptr, lin.data(), lin.size(), &awb, 1.0f, nullptr,
                                     1, yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH) == 0);
            for (size_t i = 0U; i < yPlane.size(); ++i) {
                assert(yPlane[i] >= 16U && yPlane[i] <= 235U);
            }
            for (size_t i = 0U; i < uvPlane.size(); i += 2U) {
                assert(uvPlane[i + 0U] == 128U);
                assert(uvPlane[i + 1U] == 128U);
            }

            // 2. Neutral mid-gray -> 32BGRA neutral (B == G == R, A == 255)
            awb = MuyuIspAwbState{};
            assert(muyuIspRenderCore(raw.data(), raw.size(), srcW, srcH, stride, bayer, 64U, rot,
                                     baseCcm, nullptr, lin.data(), lin.size(), &awb, 1.0f, nullptr,
                                     0, bgra.data(), dstW * 4U, nullptr, 0U, dstW, dstH) == 0);
            for (size_t i = 0U; i < bgra.size(); i += 4U) {
                assert(bgra[i + 0U] == bgra[i + 1U] && bgra[i + 1U] == bgra[i + 2U]);
                assert(bgra[i + 3U] == 255U);
            }

            // 3. Saturated red patch (with neutral AWB pre-locked) -> Cr > 128, Cb < 128, R > G & B
            fillUniformRaw10(raw, srcW, srcH, stride, bayer, 700U, 140U, 140U);
            awb = {1.0f, 1.0f, 1.0f, 1.0f, 1};
            assert(muyuIspRenderCore(raw.data(), raw.size(), srcW, srcH, stride, bayer, 64U, rot,
                                     baseCcm, nullptr, lin.data(), lin.size(), &awb, 1.0f, nullptr,
                                     1, yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH) == 0);
            const size_t midUv = (dstH / 4U) * dstW + (dstW / 2U);
            assert(uvPlane[midUv + 1U] > 128U && uvPlane[midUv + 0U] < 128U);

            awb = {1.0f, 1.0f, 1.0f, 1.0f, 1};
            assert(muyuIspRenderCore(raw.data(), raw.size(), srcW, srcH, stride, bayer, 64U, rot,
                                     baseCcm, nullptr, lin.data(), lin.size(), &awb, 1.0f, nullptr,
                                     0, bgra.data(), dstW * 4U, nullptr, 0U, dstW, dstH) == 0);
            const size_t midPx = ((dstH / 2U) * dstW + (dstW / 2U)) * 4U;
            assert(bgra[midPx + 2U] > bgra[midPx + 1U] && bgra[midPx + 2U] > bgra[midPx + 0U]);
            assert(bgra[midPx + 3U] == 255U);
        }
    }

    // High-ISO 2D+3D denoise across 3 consecutive frames + NaN/Inf AWB/gain recovery
    MuyuIspDenoiseBuf dn{};
    MuyuIspAwbState badAwb{NAN, INFINITY, -1.0f, NAN, 1};
    fillUniformRaw10(raw, srcW, srcH, stride, kMuyuCameraGrbg, 300U, 300U, 300U);
    for (int f = 0; f < 3; ++f) {
        assert(muyuIspRenderSensor(kMuyuCameraRear, raw.data(), raw.size(), srcW, srcH, stride,
                                   kMuyuCameraGrbg, 64U, lin.data(), lin.size(), &badAwb,
                                   (f == 0) ? NAN : 10.0f, &dn,
                                   1, yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH) == 0);
        assert(isfinite(badAwb.gainR) && isfinite(badAwb.gainB) && isfinite(badAwb.digital));
        for (size_t i = 0U; i < yPlane.size(); ++i) {
            assert(yPlane[i] >= 16U && yPlane[i] <= 235U);
        }
        for (size_t i = 0U; i < uvPlane.size(); ++i) {
            assert(uvPlane[i] >= 16U && uvPlane[i] <= 240U);
        }
    }
    muyuIspDenoiseFree(&dn);

    // Invalid sensor & geometry rejection
    MuyuIspAwbState okAwb{};
    assert(muyuIspRenderSensor(99U, raw.data(), raw.size(), srcW, srcH, stride, kMuyuCameraGrbg, 64U,
                               lin.data(), lin.size(), &okAwb, 1.0f, nullptr,
                               1, yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH) != 0);
    assert(muyuIspRenderCore(nullptr, raw.size(), srcW, srcH, stride, kMuyuCameraGrbg, 64U, 0,
                             baseCcm, nullptr, lin.data(), lin.size(), &okAwb, 1.0f, nullptr,
                             1, yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH) != 0);
    assert(muyuIspRenderCore(raw.data(), raw.size() - 1U, srcW, srcH, stride, kMuyuCameraGrbg, 64U, 0,
                             baseCcm, nullptr, lin.data(), lin.size(), &okAwb, 1.0f, nullptr,
                             1, yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH) != 0);
}

void testRadialLensShading()
{
    constexpr uint32_t srcW = 128U, srcH = 96U;
    constexpr uint32_t dstW = 64U, dstH = 48U;
    const uint32_t stride = (srcW / 4U) * 5U;
    std::vector<uint8_t> raw;
    fillUniformRaw10(raw, srcW, srcH, stride, kMuyuCameraRggb, 260U, 260U, 260U);

    std::vector<uint16_t> linRef(srcW * srcH, 0U), linZero(srcW * srcH, 0U),
                          linNan(srcW * srcH, 0U), linOn(srcW * srcH, 0U);
    std::vector<uint8_t> yRef(dstW * dstH, 0U), uvRef(dstW * (dstH / 2U), 0U);
    std::vector<uint8_t> yZero(dstW * dstH, 0U), uvZero(dstW * (dstH / 2U), 0U);
    std::vector<uint8_t> yNan(dstW * dstH, 0U), uvNan(dstW * (dstH / 2U), 0U);
    std::vector<uint8_t> yOn(dstW * dstH, 0U), uvOn(dstW * (dstH / 2U), 0U);

    const MuyuIspCcm ccm = MUYU_ISP_DEFAULT_CCM;

    // 1. Reference (shading == nullptr)
    MuyuIspAwbState awbRef{};
    assert(muyuIspRenderCore(raw.data(), raw.size(), srcW, srcH, stride, kMuyuCameraRggb, 64U, 0,
                             ccm, nullptr, linRef.data(), linRef.size(), &awbRef, 1.0f, nullptr,
                             1, yRef.data(), dstW, uvRef.data(), dstW, dstW, dstH) == 0);

    // 2. strength == 0.0f MUST skip shading completely (bit-exact match with nullptr)
    MuyuRadialShading shZero = {0.0f, 1.2f, 0.5f, 0.5f, 0.5f, 4.0f};
    assert(muyuIspRadialShadingActive(&shZero) == 0);
    MuyuIspAwbState awbZero{};
    assert(muyuIspRenderCore(raw.data(), raw.size(), srcW, srcH, stride, kMuyuCameraRggb, 64U, 0,
                             ccm, &shZero, linZero.data(), linZero.size(), &awbZero, 1.0f, nullptr,
                             1, yZero.data(), dstW, uvZero.data(), dstW, dstW, dstH) == 0);
    assert(linZero == linRef);
    assert(yZero == yRef);
    assert(uvZero == uvRef);

    // 3. NaN / negative strength safely skipped (bit-exact match with nullptr)
    MuyuRadialShading shNan = {NAN, 1.2f, 0.5f, 0.5f, 0.5f, 4.0f};
    assert(muyuIspRadialShadingActive(&shNan) == 0);
    MuyuIspAwbState awbNan{};
    assert(muyuIspRenderCore(raw.data(), raw.size(), srcW, srcH, stride, kMuyuCameraRggb, 64U, 0,
                             ccm, &shNan, linNan.data(), linNan.size(), &awbNan, 1.0f, nullptr,
                             1, yNan.data(), dstW, uvNan.data(), dstW, dstW, dstH) == 0);
    assert(linNan == linRef);
    assert(yNan == yRef);

    // 4. Active radial shading lifts corners strictly above center and clamps cleanly at (1023 - black)
    MuyuRadialShading shOn = {1.0f, 1.0f, 0.5f, 0.5f, 0.5f, 3.0f};
    assert(muyuIspRadialShadingActive(&shOn) == 1);
    MuyuIspAwbState awbOn{};
    assert(muyuIspRenderCore(raw.data(), raw.size(), srcW, srcH, stride, kMuyuCameraRggb, 64U, 0,
                             ccm, &shOn, linOn.data(), linOn.size(), &awbOn, 1.0f, nullptr,
                             1, yOn.data(), dstW, uvOn.data(), dstW, dstW, dstH) == 0);
    const uint16_t centerLin = linOn[(srcH / 2U) * srcW + (srcW / 2U)];
    const uint16_t cornerLin = linOn[0U];
    assert(cornerLin > centerLin);
    assert(cornerLin <= 1023U - 64U);
    assert(yOn[0U] > yOn[(dstH / 2U) * dstW + (dstW / 2U)]);
}

void testContrastAfMetricAndController()
{
    // 1. Sharpness metric distinguishes sharp vs blurred synthetic RAW10 targets across all 4 Bayer orders
    constexpr uint32_t W = 320U, H = 240U;
    const uint32_t stride = (W / 4U) * 5U;
    std::vector<uint8_t> sharpRaw, blurRaw, clipRaw;

    for (uint32_t bayer = 0U; bayer < 4U; ++bayer) {
        fillFocusPatternRaw10(sharpRaw, W, H, stride, bayer, 400U, 180, 8U);
        fillFocusPatternRaw10(blurRaw,  W, H, stride, bayer, 400U,  25, 8U);
        fillUniformRaw10(clipRaw, W, H, stride, bayer, 1020U, 1020U, 1020U);

        MuyuCameraLiveFrame f{};
        f.version = kMuyuCameraLiveVersion;
        f.sensor = kMuyuCameraRear;
        f.width = W;
        f.height = H;
        f.stride = stride;
        f.bayer = bayer;
        f.black = 64U;
        f.exposure = 1000U;
        f.gain = 1024U;
        f.gainUnit = 1024U;
        f.bytes = stride * H;

        const MuyuFocusSample sSharp = muyuFocusMeasure(sharpRaw.data(), sharpRaw.size(), &f);
        const MuyuFocusSample sBlur  = muyuFocusMeasure(blurRaw.data(),  blurRaw.size(),  &f);
        const MuyuFocusSample sClip  = muyuFocusMeasure(clipRaw.data(),  clipRaw.size(),  &f);

        assert(isfinite(sSharp.sharpness) && sSharp.sharpness > 0.0f);
        assert(isfinite(sBlur.sharpness)  && sBlur.sharpness >= 0.0f);
        assert(sSharp.sharpness > sBlur.sharpness * 4.0f);
        assert(sSharp.mean > 100.0f);
        assert(sClip.sharpness == 0.0f); // clipped stretches excluded cleanly
    }

    // Invalid/truncated frames return clean zero
    MuyuCameraLiveFrame small{};
    small.width = 16U;
    small.height = 16U;
    small.stride = 20U;
    small.bytes = 320U;
    const MuyuFocusSample sSmall = muyuFocusMeasure(sharpRaw.data(), 10U, &small);
    assert(sSmall.sharpness == 0.0f && sSmall.mean == 0.0f);

    // 2. Focus curve convergence: synthetic Gaussian peak at pos = 468
    MuyuFocus af{};
    MuyuCameraLiveLensState lens{};
    lens.version = kMuyuCameraLiveVersion;
    lens.state = kMuyuCameraLensOn;
    // near = 620 (0x026C), far = 300 (0x012C) -> coarse = 64
    lens.stored[0] = 0x6CU; lens.stored[1] = 0x02U;
    lens.stored[2] = 0x2CU; lens.stored[3] = 0x01U;

    MuyuCameraLiveFrame frame{};
    frame.version = kMuyuCameraLiveVersion;
    frame.sensor = kMuyuCameraRear;
    frame.height = 1200U;
    frame.exposure = 100U;

    const double truePeak = 468.0;
    uint64_t ticks = 100000000ULL;
    for (int step = 0; step < 30; ++step) {
        lens.position = af.want;
        lens.movedTicks = ticks;
        ticks += 30000000ULL; // 30 ms > settle time (14.3 ms)
        frame.sofTicks = ticks;
        if (muyuFocusDue(&af, &frame, &lens, 1.0)) {
            const double d = (static_cast<double>(lens.position) - truePeak) / 70.0;
            const float sharp = static_cast<float>(0.01 + 0.50 * exp(-0.5 * d * d));
            MuyuFocusSample m{sharp, 1.0f, 200.0f, 0.0f};
            muyuFocusNext(&af, &m);
        }
        assert(af.want <= kMuyuCameraLensMax);
        if (af.state == kMuyuFocusHeld) break;
    }
    assert(af.state == kMuyuFocusHeld);
    assert(af.scans >= 1U);
    assert(abs(static_cast<int>(af.want) - static_cast<int>(truePeak)) <= 12);

    // 3. Zero / NaN / Inf sharpness safety on controller & neighbor-only peak
    const uint32_t heldPos = af.want;
    const MuyuFocusSample badSamples[] = {
        { NAN,       1.0f,  200.0f, 0.0f },
        { INFINITY,  1.0f,  200.0f, 0.0f },
        { -INFINITY, 1.0f,  200.0f, 0.0f },
        { -1.0f,     1.0f,  200.0f, 0.0f },
        { 0.0f,      0.0f,  200.0f, 0.0f },
        { 0.5f,      NAN,   200.0f, 0.0f },
        { 0.5f,      1.0f,  NAN,    0.0f },
        { 0.5f,      1.0f,  200.0f, NAN  },
    };
    for (const auto &bs : badSamples) {
        muyuFocusNext(&af, &bs);
        assert(af.want == heldPos);
        assert(af.want <= kMuyuCameraLensMax);
        assert(isfinite(af.sharpness));
    }

    // Neighbor-only peak edge cases (n < 3, boundary best, zero/NaN neighbor, concave-up)
    MuyuFocus pf{};
    pf.first = 200U;
    pf.step = 50U;
    pf.want = 200U;

    pf.n = 0U;
    assert(muyuFocusPeak(&pf, 0U) == 200U);

    pf.n = 2U;
    pf.s[0] = 0.1f; pf.s[1] = 0.2f;
    assert(muyuFocusPeak(&pf, 1U) == 250U);

    pf.n = 3U;
    pf.s[0] = 0.0f; pf.s[1] = 0.5f; pf.s[2] = 0.2f; // zero left neighbor -> safe fallback
    assert(muyuFocusPeak(&pf, 1U) == 250U);

    pf.s[0] = NAN; pf.s[1] = 0.5f; pf.s[2] = 0.2f; // NaN left neighbor -> safe fallback
    assert(muyuFocusPeak(&pf, 1U) == 250U);

    pf.s[0] = 0.6f; pf.s[1] = 0.5f; pf.s[2] = 0.6f; // concave-up (bend > 0) -> safe fallback
    assert(muyuFocusPeak(&pf, 1U) == 250U);

    // Boundary clamp to kMuyuCameraLensMax
    pf.first = 980U;
    pf.step = 60U;
    pf.n = 3U;
    pf.s[0] = 0.2f; pf.s[1] = 0.5f; pf.s[2] = 0.4f;
    assert(muyuFocusPeak(&pf, 1U) <= kMuyuCameraLensMax);
}

} // namespace

int main(int argc, char **argv)
{
    const char *suite = argc == 2 ? argv[1] : "all";
    const bool all = !strcmp(suite, "all");
    if (argc > 2) return 2;
    bool ran = false;
    if (all || !strcmp(suite, "extension")) {
        testRingToIsp();
        testBuiltInDiscoveryMetadata();
        testAntiBandingHelper();
        ran = true;
    }
    if (all || !strcmp(suite, "isp")) { testIspBt709AndBgra(); ran = true; }
    if (all || !strcmp(suite, "shading")) { testRadialLensShading(); ran = true; }
    if (all || !strcmp(suite, "focus")) { testContrastAfMetricAndController(); ran = true; }
    if (!ran) return 2;
    printf("camera_extension_host %s PASS\n", suite);
    return 0;
}
