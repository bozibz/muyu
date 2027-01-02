// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "SpeakerRoute.h"
#include "output/OutputVolume.h"
#include "Aw88261Volume.h"

namespace muyuaudio {

// All controls and worker jobs carry absolute attenuation in nominal
// 1/8 dB steps. Encode once, at the register boundary. The Android
// snapshot had Music's 0x11 value while muted; it is not an SPL reference.
constexpr uint16_t kMinCoreAudioAtten = 0x18u;     // -3 dB
constexpr uint16_t kDefaultCoreAudioAtten = 0x18u; // -3 dB
constexpr uint16_t kMaxCoreAudioAtten = 0x180u;    // -48 dB
constexpr uint16_t kDiagnosticAtten = Aw88261Volume::decode(0x100u);
static_assert(Aw88261Volume::encode(kDefaultCoreAudioAtten) == 0x18u &&
              Aw88261Volume::encode(kMaxCoreAudioAtten) == 0x200u &&
              Aw88261Volume::encode(kDiagnosticAtten) == 0x100u);
constexpr unsigned kSoftRampFrames = 96u;          // 2 ms at 48 kHz

constexpr uint16_t muyu_clamp_atten(uint64_t raw) {
    if (raw < kMinCoreAudioAtten) return kMinCoreAudioAtten;
    if (raw > kMaxCoreAudioAtten) return kMaxCoreAudioAtten;
    return uint16_t(raw);
}

// Real-device verified landscape TDM4 slot routing (front camera centered at top,
// verified via `slottest2` / `muyu-audio=62`):
//   slot 0 -> ch 1 (0x35 bottom-left,  I2SCTRL1=0x38e8 I2SCTRL2=0x3001 RXR=0) -> Left
//   slot 1 -> ch 2 (0x36 top-right,    I2SCTRL1=0x34e8 I2SCTRL2=0x3121 RXL=1) -> Right
//   slot 2 -> ch 0 (0x34 top-left,     I2SCTRL1=0x34e8 I2SCTRL2=0x3222 RXL=2) -> Left
//   slot 3 -> ch 3 (0x37 bottom-right, I2SCTRL1=0x38e8 I2SCTRL2=0x3331 RXR=3) -> Right
// Optional linear fade-in over [0, rampTotalFrames) avoids start/unmute step pops.
inline void muyu_mix_stereo_to_tdm4(int16_t *dst, const int16_t *stereo, unsigned frames, int32_t gain_q15,
                                    bool swapLR = false, unsigned rampStartFrame = kSoftRampFrames,
                                    unsigned rampTotalFrames = kSoftRampFrames, unsigned rotationDegrees = 0u) {
    const uint8_t *route = muyu_speaker_route_for(rotationDegrees);
    for (unsigned j = 0; j < frames; ++j) {
        int32_t left = erhai_output_scale_sample(stereo[2u * j], gain_q15);
        int32_t right = erhai_output_scale_sample(stereo[2u * j + 1u], gain_q15);
        if (rampTotalFrames && rampStartFrame + j < rampTotalFrames) {
            const int32_t num = int32_t(rampStartFrame + j);
            const int32_t den = int32_t(rampTotalFrames);
            left = (left * num) / den;
            right = (right * num) / den;
        }
        muyu_speaker_frame(dst + 4u * j, int16_t(left), int16_t(right), route, swapLR ? 1 : 0);
    }
}

inline int32_t muyu_channel_gain_q15(int masterPct, int channelPct, bool muted) {
    if (muted) return 0;
    const int32_t masterQ15 = erhai_output_volume_q15(masterPct);
    const int32_t chanQ15 = erhai_output_volume_q15(channelPct);
    return (masterQ15 * chanQ15) / ERHAI_OUTPUT_VOLUME_Q15_ONE;
}

inline int32_t muyu_ramp_end_gain_q15(int32_t startQ15, int32_t endQ15, unsigned frames,
                                       unsigned rampFrames = kSoftRampFrames) {
    if (!frames) return startQ15;
    if (!rampFrames || frames >= rampFrames) return endQ15;
    return startQ15 + ((endQ15 - startQ15) * int32_t(frames)) / int32_t(rampFrames);
}

// Per-sample linear interpolation between previous and target left/right Q15
// gains avoids zipper noise on slider drags and clicks on mute/unmute transitions.
inline void muyu_mix_stereo_to_tdm4_smooth(int16_t *dst, const int16_t *stereo, unsigned frames,
                                           int32_t startLeftQ15, int32_t endLeftQ15,
                                           int32_t startRightQ15, int32_t endRightQ15,
                                           bool swapLR = false, unsigned rampFrames = kSoftRampFrames,
                                           unsigned rotationDegrees = 0u) {
    const uint8_t *route = muyu_speaker_route_for(rotationDegrees);
    for (unsigned j = 0; j < frames; ++j) {
        int32_t gL = endLeftQ15;
        int32_t gR = endRightQ15;
        if (rampFrames && j < rampFrames) {
            gL = startLeftQ15 + ((endLeftQ15 - startLeftQ15) * int32_t(j + 1u)) / int32_t(rampFrames);
            gR = startRightQ15 + ((endRightQ15 - startRightQ15) * int32_t(j + 1u)) / int32_t(rampFrames);
        }
        const int16_t left = erhai_output_scale_sample(stereo[2u * j], gL);
        const int16_t right = erhai_output_scale_sample(stereo[2u * j + 1u], gR);
        muyu_speaker_frame(dst + 4u * j, left, right, route, swapLR ? 1 : 0);
    }
}

struct CoreAudioSessionPolicy {
    static void adjustDeadline(uint64_t &dl, uint64_t sleptMs) {
        if (dl) dl += sleptMs;
    }
    // Guarantee a nonzero wakeup deadline whenever a graph is running or a start
    // is pending, avoiding an indefinite wait if `due == 0`.
    static uint64_t nextWorkerDeadline(bool running, uint64_t due, bool coreReady, bool pendingStart, uint64_t now) {
        const uint64_t safeNow = now ? now : 1u;
        if (running) return due ? due : safeNow;
        if (coreReady && pendingStart) return safeNow;
        return 0u;
    }
};

constexpr unsigned kSlotTestWarmupPeriods = 20u;    // 200 ms silence
constexpr unsigned kSlotTestTonePeriods = 80u;      // 800 ms tone per slot
constexpr unsigned kSlotTestSlotPeriods = 120u;     // 800 ms tone + 400 ms silence
constexpr unsigned kSlotTestRoundPeriods = 480u;    // 4 slots x 1.2 s = 4.8 s
constexpr unsigned kSlotTestRoundGapPeriods = 120u; // 1.2 s gap between round 1 and round 2
constexpr unsigned kSlotTestTotalPeriods = 1110u;   // 20 + 480 + 120 + 480 + 10 = 11.1 s

// Sequential 4-slot corner test generator (muyu-audio=62). Plays two rounds of
// ascending tones across TDM slots 0 -> 1 -> 2 -> 3 with silence on all other slots.
inline int muyu_fill_slot_test_period(int16_t *dst, unsigned periodIndex, bool audible) {
    for (unsigned k = 0; k < 480u * 4u; ++k) dst[k] = 0;
    if (!audible || periodIndex < kSlotTestWarmupPeriods) return -1;
    const unsigned rel = periodIndex - kSlotTestWarmupPeriods;
    const unsigned stride = kSlotTestRoundPeriods + kSlotTestRoundGapPeriods;
    if (rel >= 2u * stride - kSlotTestRoundGapPeriods) return -1;
    const unsigned inRound = rel % stride;
    if (inRound >= kSlotTestRoundPeriods) return -1;
    const unsigned activeSlot = inRound / kSlotTestSlotPeriods;
    const unsigned slotPeriod = inRound % kSlotTestSlotPeriods;
    if (slotPeriod >= kSlotTestTonePeriods) return -1;

    static constexpr unsigned kWavePeriod[4] = {92u, 80u, 72u, 60u};
    const unsigned wave = kWavePeriod[activeSlot];
    const unsigned half = wave / 2u;
    const unsigned qtr = wave / 4u;
    const unsigned baseFrame = slotPeriod * 480u;
    const unsigned totalFrames = kSlotTestTonePeriods * 480u;
    constexpr unsigned kFadeFrames = 960u;
    constexpr int kPeak = 6144;

    for (unsigned i = 0; i < 480u; ++i) {
        const unsigned frame = baseFrame + i;
        const unsigned x = frame % wave;
        const int tri = x < qtr ? int(x) : (x < qtr + half ? int(half) - int(x) : int(x) - int(wave));
        const int gain = frame < kFadeFrames ? int(frame)
                         : (frame + kFadeFrames > totalFrames ? int(totalFrames - frame) : int(kFadeFrames));
        dst[4u * i + activeSlot] = int16_t((tri * kPeak / int(qtr)) * gain / int(kFadeFrames));
    }
    return int(activeSlot);
}

}  // namespace muyuaudio
