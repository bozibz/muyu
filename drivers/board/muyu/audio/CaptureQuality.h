// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the explicit microphone self-test meters unmuted hardware data.
// All counters are integer moments, never samples, and never enter the HAL ABI.
#pragma once
#include "output/AudioCapture.h"

namespace muyuaudio {

struct StereoMeter {
    AudioCapturePcm channel[2]{};
    uint64_t identical = 0;
    int64_t product = 0;
    bool overflow = false;

    uint64_t frames() const { return channel[0].frames; }

    // Even at full scale this bound keeps both sums of squares together
    // below 2^63 and the signed cross-product below 2^62.
    bool add(const int16_t *lr, uint32_t n) {
        if (!lr && n) return false;
        if (overflow || n > UINT32_MAX - frames()) {
            overflow = true;
            return false;
        }
        for (uint32_t i = 0; i < n; ++i, lr += 2) {
            const int16_t l = lr[0], r = lr[1];
            audio_capture_sample(&channel[0], l);
            audio_capture_sample(&channel[1], r);
            identical += l == r;
            product += int64_t(l) * r;
        }
        return true;
    }

    // The legacy "frames" field counted both channels' scalar samples.
    AudioCapturePcm combined() const {
        const auto &l = channel[0], &r = channel[1];
        AudioCapturePcm c{};
        c.frames = l.frames + r.frames;
        c.nonzero = l.nonzero + r.nonzero;
        c.squares = l.squares + r.squares;
        c.clipped = l.clipped + r.clipped;
        c.sum = l.sum + r.sum;
        c.peak = l.peak > r.peak ? l.peak : r.peak;
        return c;
    }

    static uint32_t rms(const AudioCapturePcm &c) {
        const uint64_t power = c.frames ? c.squares / c.frames : 0;
        uint32_t root = 0;
        for (uint32_t bit = 32768; bit; bit >>= 1) {
            const uint32_t candidate = root | bit;
            if (uint64_t(candidate) * candidate <= power) root = candidate;
        }
        return root;
    }

    // Constant or identical input deserves a label, not a hardware verdict.
    const char *signal() const {
        if (overflow || !frames()) return "unavailable";
        const auto &l = channel[0], &r = channel[1];
        if (!l.nonzero && !r.nonzero) return "silent";
        if (!l.nonzero) return "left-silent";
        if (!r.nonzero) return "right-silent";
        if (identical == frames()) return "identical";
        return "different";
    }
};

// A routing result requires a transport-complete stereo window followed by
// AMIC1-only and AMIC5-only windows. The two SoundWire slots, DMA format, gains
// and channel order stay unchanged. A quiet room is inconclusive, never a pass.
struct MicIsolation {
    enum Result : unsigned { Incomplete = 0, Mapped = 1, Reversed = 2, Inconclusive = 3, Copied = 4 };
    static constexpr uint32_t kStart = 12000u, kWindow = 72000u;
    uint32_t ac[3][2]{};
    uint32_t windows = 0;
    bool clipped = false, copied = false;

    // Keep 0.25..1.75 s of each 2 s pass. Startup settling and the last
    // three drained requests must not turn a DC level into an AC signal.
    static bool addWindow(StereoMeter &out, uint64_t first, const int16_t *lr, uint32_t n) {
        if (first >= kStart + kWindow || first + n <= kStart) return true;
        const uint32_t skip = first < kStart ? kStart - uint32_t(first) : 0u;
        const uint32_t left = kStart + kWindow - uint32_t(first) - skip;
        return out.add(lr + skip * 2u, n - skip < left ? n - skip : left);
    }

    static uint32_t acRms(const AudioCapturePcm &pcm) {
        if (!pcm.frames) return 0;
        // Subtract the integral DC baseline (truncated toward zero)
        // without squaring the unbounded sum. The residual DC is < 1 LSB.
        const uint64_t magnitude = uint64_t(pcm.sum < 0 ? -pcm.sum : pcm.sum);
        const uint64_t avg = magnitude / pcm.frames;
        AudioCapturePcm centered = pcm;
        centered.squares -= avg * (magnitude + magnitude % pcm.frames);
        return StereoMeter::rms(centered);
    }

    bool record(unsigned pass, const StereoMeter &m) {
        if (pass != windows || pass >= 3 || m.overflow || m.frames() != kWindow) return false;
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto &p = m.channel[ch];
            ac[pass][ch] = acRms(p);
            if (p.clipped > p.frames / 1000u) clipped = true;
        }
        if (m.identical == m.frames() && ac[pass][0] >= 32u) copied = true;
        ++windows;
        return true;
    }

    Result result() const {
        if (windows != 3) return Incomplete;
        if (clipped) return Inconclusive;
        if (copied) return Copied;
        if (ac[0][0] < 32u || ac[0][1] < 32u) return Inconclusive;
        // Require >= 4:1 within BOTH isolated windows, and the same contrast
        // between the two windows for EACH channel. Unequal gains alone fail.
        auto matches = [&](unsigned l, unsigned r) {
            return ac[1][l] >= 32u && ac[2][r] >= 32u &&
                   ac[1][l] >= 4u * ac[1][r] && ac[2][r] >= 4u * ac[2][l] &&
                   ac[1][l] >= 4u * ac[2][l] && ac[2][r] >= 4u * ac[1][r];
        };
        return matches(0u, 1u) ? Mapped : matches(1u, 0u) ? Reversed : Inconclusive;
    }
};

}  // namespace muyuaudio
