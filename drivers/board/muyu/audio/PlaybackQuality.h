// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by the GLINK worker and the offline render regression. No floating
// point, allocation, OS calls or PCM retention. All peaks are S16 magnitudes.
#pragma once
#include "MuyuSpeakerEq.h"
#include "SpeakerDrc.h"
#include "SpeakerMix.h"
#include "SpeakerPrecision.h"
#include "output/AudioTiming.h"

namespace muyuaudio {

struct SpeakerPeriod {
    SpeakerDrc::Meter gain;
    uint32_t frames = 0, inputPeak = 0, eqPeak = 0, outputPeak = 0, railSamples = 0;
    uint32_t eqSoftClipSamples = 0; // L/R scalar samples above the actual knee, before TDM duplication
    bool eq = false, drc = false, highPrecision = false;
};

inline uint32_t peakS16(const int16_t *samples, unsigned count) {
    uint32_t peak = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t v = uint32_t(SpeakerDrc::absSample(samples[i]));
        if (v > peak) peak = v;
    }
    return peak;
}

// The input lives in the second half of the output period, as in fillCore.
// Process it before expanding to four slots. A short pull must not leak tail
// data from the previous period. Nothing here changes the gain curve.
inline SpeakerPeriod renderPeriod(int16_t *tdm, unsigned count, SpeakerEq &eq, SpeakerDrc &drc,
                                  bool eqOn, bool drcOn, int32_t &left, int32_t &right,
                                  int32_t targetL, int32_t targetR, bool swap, uint32_t rotation,
                                  bool highPrecision = false) {
    constexpr unsigned frames = PIANO_AUDIO_PERIOD_FRAMES;
    const unsigned n = count < frames ? count : frames;
    int16_t *stereo = tdm + frames * 2u;
    SpeakerPeriod p{};
    p.frames = n;
    p.eq = eqOn;
    p.drc = drcOn;
    p.inputPeak = peakS16(stereo, n * 2u);
    p.highPrecision = highPrecision && n && (eqOn || drcOn);
    if (p.highPrecision) {
        precision::render(tdm, stereo, n, eq, drc, eqOn, drcOn, left, right, targetL, targetR,
                          swap, rotation, p.gain, p.eqPeak, p.eqSoftClipSamples);
    } else {
        eq.processStereoInPlace(stereo, n, eqOn, &p.eqSoftClipSamples);
        p.eqPeak = eqOn ? peakS16(stereo, n * 2u) : p.inputPeak;
        const int32_t makeup = eqOn && eq.o81 ? SpeakerDrc::kUnityQ15 : SpeakerDrc::kDefaultMakeupQ15;
        drc.processStereoInPlace(stereo, n, drcOn, makeup, &p.gain);
        muyu_mix_stereo_to_tdm4_smooth(tdm, stereo, n, left, targetL, right, targetR, swap, kSoftRampFrames, rotation);
    }
    left = muyu_ramp_end_gain_q15(left, targetL, n);
    right = muyu_ramp_end_gain_q15(right, targetR, n);
    for (unsigned i = 0; i < n * 4u; ++i) {
        const auto v = uint32_t(SpeakerDrc::absSample(tdm[i]));
        if (v > p.outputPeak) p.outputPeak = v;
        p.railSamples += tdm[i] == -32768 || tdm[i] == 32767;
    }
    for (unsigned i = n * 4u; i < frames * 4u; ++i) tdm[i] = 0;
    return p;
}

struct PlaybackQuality {
    // Each record contains timing and frame counts only. Use a sequence
    // number rather than a timestamp so no clock or process ID is published.
    struct Event {
        uint32_t sequence;
        uint32_t wallUs;
        uint32_t cpuUs;
        uint16_t frames;
        uint16_t flags;
    };
    static_assert(sizeof(Event) == 16);
    static constexpr uint32_t capacity = 128;
    static constexpr uint64_t budgetNs = 1000000000ull * PIANO_AUDIO_PERIOD_FRAMES / PIANO_AUDIO_RATE;
    enum : uint16_t { Eq = 1, Drc = 2, Short = 4, OverWall = 8, OverCpu = 16, HighPrecision = 32 };
    struct Summary {
        uint64_t periods = 0, frames = 0, eqFrames = 0, drcFrames = 0;
        uint64_t compressed = 0, limited = 0, rails = 0;
        uint64_t eqSoftClipSamples = 0, highPrecisionFrames = 0;
        uint64_t wallNs = 0, cpuNs = 0, maxWallNs = 0, maxCpuNs = 0, wallOver = 0, cpuOver = 0;
        uint32_t inputPeak = 0, eqPeak = 0, outputPeak = 0;
        int32_t minGainQ15 = SpeakerDrc::kUnityQ15;
    } sum;
    Event events[capacity]{};

    // Only valid records are exported, so resetting is independent of ring size.
    void reset() { sum = {}; }
    unsigned validEvents() const { return sum.periods >= capacity ? capacity : unsigned(sum.periods); }

    static uint32_t clampUs(uint64_t ns) {
        return ns / 1000u > UINT32_MAX ? UINT32_MAX : uint32_t(ns / 1000u);
    }

    void record(const SpeakerPeriod &p, uint64_t wallNs, uint64_t cpuNs) {
        uint16_t flags = 0;
        if (p.eq) { flags |= Eq; sum.eqFrames += p.frames; }
        if (p.drc) { flags |= Drc; sum.drcFrames += p.frames; }
        if (p.highPrecision) { flags |= HighPrecision; sum.highPrecisionFrames += p.frames; }
        sum.eqSoftClipSamples += p.eqSoftClipSamples;
        if (p.frames < PIANO_AUDIO_PERIOD_FRAMES) flags |= Short;
        if (wallNs > budgetNs) { flags |= OverWall; ++sum.wallOver; }
        if (cpuNs > budgetNs) { flags |= OverCpu; ++sum.cpuOver; }
        events[sum.periods % capacity] = {uint32_t(sum.periods), clampUs(wallNs), clampUs(cpuNs),
                                         uint16_t(p.frames), flags};
        ++sum.periods;
        sum.frames += p.frames;
        sum.compressed += p.gain.compressedFrames;
        sum.limited += p.gain.limitedFrames;
        sum.rails += p.railSamples;
        if (p.gain.minGainQ15 < sum.minGainQ15) sum.minGainQ15 = p.gain.minGainQ15;
        if (p.inputPeak > sum.inputPeak) sum.inputPeak = p.inputPeak;
        if (p.eqPeak > sum.eqPeak) sum.eqPeak = p.eqPeak;
        if (p.outputPeak > sum.outputPeak) sum.outputPeak = p.outputPeak;
        sum.wallNs += wallNs;
        sum.cpuNs += cpuNs;
        if (wallNs > sum.maxWallNs) sum.maxWallNs = wallNs;
        if (cpuNs > sum.maxCpuNs) sum.maxCpuNs = cpuNs;
    }
};

} // namespace muyuaudio
