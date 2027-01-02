// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional 48 kHz speaker data path. Same S16 interface, biquads, stereo
// envelope, makeup, master/trim curve and routing as the default path.
#pragma once

#include "MuyuSpeakerEq.h"
#include "SpeakerDrc.h"
#include "SpeakerMix.h"

namespace muyuaudio::precision {

constexpr int64_t one = int64_t{1} << 16;
constexpr int64_t knee = kSpeakerEqSoftClipKnee * one;
constexpr int64_t headroom = kSpeakerEqSoftClipHeadroom * one;
constexpr int64_t makeup = SpeakerDrc::kDefaultMakeupQ15;
static_assert(kSpeakerEqStateLimit <= (int64_t{1} << 33) && headroom < (int64_t{1} << 28));
static_assert(knee + headroom <= 32767 * one);
static_assert(makeup > 0 && makeup < 65536 && SpeakerDrc::kUnityQ15 == 32768);

// Keep fractional bits through the same asymptotic knee. d*headroom < 2^61.
inline int64_t softClipQ16(int64_t raw, uint32_t &softClipSamples) {
    const int64_t x = speakerEqClamp(raw, -kSpeakerEqStateLimit, kSpeakerEqStateLimit);
    const int64_t d = (x < 0 ? -x : x) - knee;
    if (d <= 0) return x;
    ++softClipSamples;
    const int64_t denominator = d + headroom;
    const int64_t value = knee + (d * headroom + denominator / 2) / denominator;
    return x < 0 ? -value : value;
}

// Only the detector uses the old S16 rounding. This keeps attack/release
// history identical even when switching the signal path between periods.
struct Channel {
    int64_t q16;
    int32_t detector;
};

inline Channel filter(SpeakerEq &eq, unsigned ch, int16_t sample, bool eqOn, uint32_t &softClipSamples) {
    if (!eqOn) return {int64_t(sample) * one, sample};
    const int64_t x = eq.filterQ16(ch, sample);
    return {softClipQ16(x, softClipSamples), speakerEqSoftClip(speakerEqRshiftRound(x, 16u))};
}

inline uint32_t magnitude(int64_t q16) {
    return uint32_t(q16 < 0 ? -q16 : q16);
}

inline int16_t finish(int64_t q16, int32_t volume) {
    constexpr int64_t scale = one * ERHAI_OUTPUT_VOLUME_Q15_ONE;
    const int64_t product = q16 * volume;
    const int64_t rounded = (product + (product < 0 ? -scale / 2 : scale / 2)) / scale;
    return int16_t(speakerEqClamp(rounded, -32768, 32767));
}

inline void render(int16_t *dst, const int16_t *stereo, unsigned frames, SpeakerEq &eq, SpeakerDrc &drc,
                   bool eqOn, bool drcOn, int32_t left, int32_t right, int32_t targetL, int32_t targetR,
                   bool swap, uint32_t rotation, SpeakerDrc::Meter &meter, uint32_t &eqPeak,
                   uint32_t &softClipSamples) {
    const uint8_t *route = muyu_speaker_route_for(rotation);
    const int64_t makeupGain = eqOn && eq.o81 ? SpeakerDrc::kUnityQ15 : makeup;
    uint32_t peakQ16 = 0;
    for (unsigned i = 0; i < frames; ++i) {
        // Both channels must be read before expanding this frame in place.
        auto l = filter(eq, 0, stereo[2*i], eqOn, softClipSamples);
        auto r = filter(eq, 1, stereo[2*i+1], eqOn, softClipSamples);
        const uint32_t lm = magnitude(l.q16), rm = magnitude(r.q16);
        const uint32_t peak = lm > rm ? lm : rm;
        if (peak > peakQ16) peakQ16 = peak;
        if (drcOn) {
            // |sample| <= 2^31, makeup < 2^16, gain <= 2^15. Products
            // stay below 2^62. Return to Q16 before applying the Q15 fader.
            const int32_t gain = drc.updateGain(SpeakerDrc::divPow2Sym15(l.detector * makeupGain),
                                                SpeakerDrc::divPow2Sym15(r.detector * makeupGain),
                                                &meter, peak * makeupGain);
            l.q16 = speakerEqRshiftRound(l.q16 * makeupGain * gain, 30);
            r.q16 = speakerEqRshiftRound(r.q16 * makeupGain * gain, 30);
        }
        const int32_t gl = muyu_ramp_end_gain_q15(left, targetL, i + 1, kSoftRampFrames);
        const int32_t gr = muyu_ramp_end_gain_q15(right, targetR, i + 1, kSoftRampFrames);
        muyu_speaker_frame(dst + 4*i, finish(l.q16, gl), finish(r.q16, gr), route, swap ? 1 : 0);
    }
    eqPeak = uint32_t(speakerEqRshiftRound(peakQ16, 16));
}

} // namespace muyuaudio::precision
