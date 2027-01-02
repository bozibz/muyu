// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-integer stereo-linked piecewise linear DRC / limiter for Xiaomi Pad 7 Pro (muyu)
// built-in quad AW88261 speakers. Zero floating-point (-mgeneral-regs-only safe)
// and zero heap allocation; operates purely in software before hardware PCM mix
// without touching AW88261 IV feedback protection (reg 0x08 bit 6 stays off).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyuaudio {

struct SpeakerDrc {
    // Q15 fixed-point unity = 32768.
    static constexpr int32_t kUnityQ15     = 32768;
    // Default +6.0 dB makeup gain (10^(6/20) * 32768 ~= 65381) lifts quiet/mid material.
    static constexpr int32_t kDefaultMakeupQ15 = 65381;
    // Compression threshold (~ -12 dBFS post-makeup: 8230 / 32768).
    static constexpr int32_t kThreshold    = 8230;
    // Hard safety limiter ceiling (-0.5 dBFS: 30929 / 32768) prevents clipping.
    static constexpr int32_t kCeiling      = 30929;
    // 3:1 compression above threshold.
    static constexpr int32_t kRatio        = 3;
    // Envelope time constants at 48 kHz: attack = 1/32 (~0.7 ms), release = 1/2048 (~43 ms).
    static constexpr int32_t kAttackShift  = 5;
    static constexpr int32_t kReleaseShift = 11;

    int32_t env = 0;         // Tracked post-makeup stereo peak envelope (>= 0)
    int32_t gainQ15 = kUnityQ15;

    struct Meter {
        uint32_t compressedFrames = 0;
        uint32_t limitedFrames = 0;
        int32_t minGainQ15 = kUnityQ15;
    };

    void reset() {
        env = 0;
        gainQ15 = kUnityQ15;
    }

    static int32_t absSample(int32_t s) {
        return s < 0 ? -s : s;
    }

    static int16_t clamp16(int32_t v) {
        if (v > 32767) return 32767;
        if (v < -32768) return -32768;
        return int16_t(v);
    }

    // Computes stereo-linked compression gain (Q15, <= kUnityQ15) for a tracked envelope.
    static int32_t computeCompGainQ15(int32_t peakEnv) {
        if (peakEnv <= kThreshold) return kUnityQ15;
        const int32_t excess = peakEnv - kThreshold;
        int32_t target = kThreshold + (excess / kRatio);
        if (target > kCeiling) target = kCeiling;
        return int32_t((int64_t(target) * kUnityQ15) / peakEnv);
    }

    // Symmetric signed shift-right by 15 (rounds away from negative bias, zero DC offset).
    static int64_t divPow2Sym15(int64_t x) {
        return x < 0 ? -((-x) >> 15) : (x >> 15);
    }

    // Both paths use the original integer detector and time constants.
    int32_t updateGain(int64_t lPre, int64_t rPre, Meter *meter, int64_t peakQ31 = 0) {
        const uint64_t lMag = lPre < 0 ? 0u - uint64_t(lPre) : uint64_t(lPre);
        const uint64_t rMag = rPre < 0 ? 0u - uint64_t(rPre) : uint64_t(rPre);
        const int32_t lAbs = lMag > 0x7fffffffLL ? 0x7fffffff : int32_t(lMag);
        const int32_t rAbs = rMag > 0x7fffffffLL ? 0x7fffffff : int32_t(rMag);
        const int32_t peak = (lAbs >= rAbs) ? lAbs : rAbs;

        if (peak > env) {
            const int32_t diff = peak - env;
            const int32_t step = diff >> kAttackShift;
            env += (step > 0) ? step : 1;
        } else if (peak < env) {
            const int32_t diff = env - peak;
            const int32_t step = diff >> kReleaseShift;
            env -= (step > 0) ? step : 1;
        }

        int32_t g = computeCompGainQ15(env);
        // Instant peak look-free safety ceiling clamp against fast transients.
        bool limited = false;
        if (peak > 0) {
            const int64_t projected = (int64_t(peak) * g) >> 15;
            if (projected > kCeiling) {
                g = int32_t((int64_t(kCeiling) * kUnityQ15) / peak);
                limited = true;
            }
        }
        // The optional wide path retains fractions discarded by the detector.
        // Tighten both channels together if those fractions would cross the
        // same ceiling. The caller bounds the Q31 peak strictly below 2^47.
        constexpr int64_t ceilingQ46 = int64_t(kCeiling) << 46;
        if (peakQ31 > 0 && (peakQ31 >= (int64_t{1} << 47) || peakQ31 * g > ceilingQ46)) {
            g = int32_t(ceilingQ46 / peakQ31);
            limited = true;
        }
        if (limited && meter) ++meter->limitedFrames;
        gainQ15 = g;
        if (meter && g < kUnityQ15) {
            ++meter->compressedFrames; // includes instant ceiling intervention
            if (g < meter->minGainQ15) meter->minGainQ15 = g;
        }
        return g;
    }

    // Processes interleaved 16-bit stereo PCM in place (n frames = 2*n int16_t samples).
    void processStereoInPlace(int16_t *stereo, size_t frames, bool enabled,
                              int32_t makeupQ15 = kDefaultMakeupQ15, Meter *meter = nullptr) {
        if (!enabled || !stereo || frames == 0u) return;
        const int32_t effMakeup = (makeupQ15 > 0) ? makeupQ15 : kUnityQ15;

        for (size_t i = 0u; i < frames; ++i) {
            const int64_t lPre = divPow2Sym15(int64_t(stereo[2u * i]) * effMakeup);
            const int64_t rPre = divPow2Sym15(int64_t(stereo[2u * i + 1u]) * effMakeup);
            const int32_t g = updateGain(lPre, rPre, meter);
            const int32_t lOut = int32_t(divPow2Sym15(lPre * g));
            const int32_t rOut = int32_t(divPow2Sym15(rPre * g));
            stereo[2u * i]      = clamp16(lOut);
            stereo[2u * i + 1u] = clamp16(rOut);
        }
    }
};

}  // namespace muyuaudio
