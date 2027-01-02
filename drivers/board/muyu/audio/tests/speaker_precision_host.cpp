// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic, digital comparisons only. No audio device, PCM file or speaker
// calibration. Time the actual 480-frame rendering code separately from setup.
#include "PlaybackQuality.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <random>

using namespace muyuaudio;

// Frozen against the renderer before adding the precision branch. Include
// detector and gain state, not only samples at the end of the period.
using Block = std::array<int16_t, 4 * PIANO_AUDIO_PERIOD_FRAMES>;

static uint64_t legacyDigest() {
    uint64_t digest = 14695981039346656037ull;
    auto add = [&](uint32_t word) { digest = (digest ^ word) * 1099511628211ull; };
    std::mt19937 gen(8635);
    for (bool eqOn : {false, true}) for (bool drcOn : {false, true}) {
        SpeakerEq eq{};
        SpeakerDrc drc{};
        int32_t l = 0, r = 0;
        for (unsigned t = 0; t < 192; ++t) {
            Block block{};
            for (auto &x : block) x = int16_t(int(gen() & 65535u) - 32768);
            const unsigned sizes[] = {0, 1, 95, 96, 97, 240, 479, 480, 481};
            const auto a = renderPeriod(block.data(), sizes[t % 9], eq, drc, eqOn, drcOn, l, r,
                                        t % 3 ? 32767 : 0, t % 7 ? 2387 : 32767, t & 1, (t / 2 % 4) * 90);
            for (auto x : block) add(uint16_t(x));
            add(l); add(r); add(drc.env); add(drc.gainQ15);
            add(a.gain.compressedFrames); add(a.gain.limitedFrames); add(a.gain.minGainQ15);
        }
    }
    return digest;
}

static void bounds() {
    uint32_t count = 0;
    assert(precision::softClipQ16(precision::knee, count) == precision::knee && !count);
    for (int64_t x : {precision::knee + 1, kSpeakerEqStateLimit, int64_t(INT64_MAX)}) {
        const auto high = precision::softClipQ16(x, count);
        assert(high >= precision::knee && high < 32767 * precision::one);
        assert(precision::softClipQ16(-x, count) == -high);
    }
    assert(count == 6);
    const auto low = precision::softClipQ16(INT64_MIN, count);
    assert(low == -precision::softClipQ16(INT64_MAX, count));
    assert(precision::finish(-32768 * precision::one, 32767) == -32768);
    assert(precision::finish(32767 * precision::one, 32767) == 32767);
    // Check the half-step where truncating the pre-gain would hide an
    // overshoot from the existing integer limiter.
    SpeakerDrc guard{};
    SpeakerDrc::Meter met{};
    const int64_t fractional = (int64_t(SpeakerDrc::kCeiling) << 31) + (1ll << 30);
    const int32_t g = guard.updateGain(SpeakerDrc::kCeiling, -20, &met, fractional);
    assert(g < SpeakerDrc::kUnityQ15 && met.limitedFrames == 1);
    assert(fractional * g <= (int64_t(SpeakerDrc::kCeiling) << 46));

    // Every S16 code, including the asymmetrical negative rail. Neither
    // channel may exceed the same ceiling, even on the very first frame.
    for (int sample = -32768; sample <= 32767; ++sample) {
        SpeakerDrc d{};
        SpeakerEq eq{};
        int16_t stereo[] = {int16_t(sample), int16_t(-1 - sample)};
        int16_t output[4]{};
        uint32_t peak = 0, clips = 0;
        SpeakerDrc::Meter m{};
        precision::render(output, stereo, 1, eq, d, false, true, 32767, 32767, 32767, 32767,
                          false, 0, m, peak, clips);
        assert(!clips && m.compressedFrames <= 1 && m.limitedFrames <= m.compressedFrames);
        for (int channel = 0; channel < 2; ++channel) {
            const double ref = double(stereo[channel]) * SpeakerDrc::kDefaultMakeupQ15 * d.gainQ15 / (1ull << 30);
            assert(std::abs(ref) <= SpeakerDrc::kCeiling);
            assert(std::abs(output[channel] - ref) <= 0.50001 && output[channel] == output[channel + 2]);
        }
    }
}

static void toggleAndReset() {
    SpeakerEq switched{}, normal{}, precise{};
    SpeakerDrc sd{}, nd{}, pd{};
    int32_t l = 0, r = 0, nl = 0, nr = 0, pl = 0, pr = 0;
    for (unsigned t = 0; t < 96; ++t) {
        if (t == 48) {
            switched.reset(); normal.reset(); precise.reset();
            sd.reset(); nd.reset(); pd.reset();
        }
        Block block{};
        if (t % 48 != 0) {
            for (unsigned j = 0; j < 480; ++j) {
                block[960 + 2*j] = ((j+t) / 10) % 2 ? INT16_MIN : INT16_MAX;
                block[961 + 2*j] = int16_t((j+t) % 517);
            }
        }
        auto a = block, b = block;
        renderPeriod(a.data(),480,normal,nd,true,true,nl,nr,32767,32767,false,0);
        renderPeriod(b.data(),480,precise,pd,true,true,pl,pr,32767,32767,false,0,true);
        const auto stats = renderPeriod(block.data(),480,switched,sd,true,true,l,r,32767,32767,false,0,t % 2);
        assert(block == (t % 2 ? b : a));
        assert(sd.env == nd.env && sd.env == pd.env && !stats.railSamples);
        if (t % 48 == 0) assert(!stats.outputPeak && !stats.eqSoftClipSamples);
    }
}

static void checkLayout() {
    constexpr unsigned sizes[] = {0,1,31,95,96,97,239,240,479,480,481};
    constexpr uint8_t routes[4][4] = {{0,1,0,1}, {0,1,1,0}, {1,0,1,0}, {1,0,0,1}};
    std::mt19937 rng(735);
    PlaybackQuality stats{};
    unsigned wideFrames = 0, kneeHits = 0;
    for (bool eqOn : {false,true}) for (bool drcOn : {false,true})
    for (bool swap : {false,true}) for (unsigned dir = 0; dir < 4; ++dir) {
        SpeakerEq eq{}, refEq{}, oldEq{};
        SpeakerDrc drc{}, refDrc{}, oldDrc{};
        int32_t l = 0, r = 0, oldL = 0, oldR = 0;
        for (unsigned t = 0; t < 55; ++t) {
            const unsigned count = sizes[t % std::size(sizes)], n = std::min(480u,count);
            const int32_t toL = muyu_channel_gain_q15(100, 100 - int(t), t % 4 == 3);
            const int32_t toR = muyu_channel_gain_q15(80, 50 + int(t % 20), t % 4 == 3);
            Block source{}, dest{};
            for (auto &x : source) x = int16_t(int(rng() & 65535u) - 32768);
            dest = source;
            auto old = source;
            renderPeriod(old.data(), count, oldEq, oldDrc, eqOn, drcOn, oldL, oldR, toL, toR, swap, dir * 90);
            const int32_t start[] = {l,r}, target[] = {toL,toR};
            const auto p = renderPeriod(dest.data(), count, eq, drc, eqOn, drcOn, l, r, toL, toR, swap, dir * 90, true);
            const bool wide = n && (eqOn || drcOn);
            assert(p.highPrecision == wide && l == oldL && r == oldR && drc.env == oldDrc.env);
            if (!wide) assert(old == dest);
            if (drcOn) assert(p.outputPeak <= SpeakerDrc::kCeiling && p.railSamples == 0);
            for (size_t j = n * 4; j < dest.size(); ++j) assert(!dest[j]);
            // Independent non-overlapping source with the period's ramp
            // evaluated at the requested phase. Check each physical slot.
            unsigned soft = 0;
            for (unsigned j = 0; wide && j < n; ++j) {
                int16_t copy[4]{};
                int32_t gain[2]{};
                for (unsigned c = 0; c < 2; ++c)
                    gain[c] = start[c] + (target[c] - start[c]) * int(std::min(96u, j + 1)) / 96;
                SpeakerDrc::Meter m{};
                uint32_t peak = 0;
                precision::render(copy, source.data()+960+2*j, 1, refEq, refDrc, eqOn, drcOn,
                                  gain[0], gain[1], gain[0], gain[1], false, 0, m, peak, soft);
                for (unsigned k = 0; k < 4; ++k)
                    assert(dest[4*j+k] == copy[routes[dir][k] ^ unsigned(swap)]);
            }
            assert(p.eqSoftClipSamples == soft);
            if (wide) wideFrames += n;
            kneeHits += soft;
            stats.record(p,0,0);
            const auto &event = stats.events[(stats.sum.periods - 1) % stats.capacity];
            assert(bool(event.flags & PlaybackQuality::HighPrecision) == wide);
        }
    }
    assert(stats.sum.highPrecisionFrames == wideFrames && stats.sum.eqSoftClipSamples == kneeHits);
    assert(wideFrames > 0 && kneeHits > 0);
}

static void accuracy(bool eqOn, int amplitude, int frequency, int master) {
    constexpr int rate = 48000;
    constexpr double tau = 6.2831853071795864769;
    int gl = muyu_channel_gain_q15(master,100,false), gr = gl, wl = gl, wr = gl;
    SpeakerEq baselineEq{}, wideEq{}, reference{};
    SpeakerDrc baselineDrc{}, wideDrc{}, detector{};
    double baseErr = 0, wideErr = 0;
    unsigned softBase = 0, softWide = 0, changed = 0;
    int peak = 0;
    for (int p = 0; p < 200; ++p) {
        Block old{};
        for (int i = 0; i < 480; ++i) {
            const int phase = (p*480+i) % rate;
            old[960+2*i] = int16_t(std::lround(amplitude * std::sin(tau*frequency*phase/rate)));
            old[961+2*i] = -old[960+2*i];
        }
        auto wide = old;
        const auto input = old;
        const auto a = renderPeriod(old.data(), 480, baselineEq, baselineDrc, eqOn, true, gl, gr, gl, gr, false, 0);
        const auto b = renderPeriod(wide.data(), 480, wideEq, wideDrc, eqOn, true, wl, wr, wl, wr, false, 0, true);
        assert(!a.highPrecision && b.highPrecision && !a.railSamples && !b.railSamples);
        unsigned expectedBase = 0, expectedWide = 0;
        for (int i = 0; i < 480; ++i) {
            // Keep the original detector and Q16 biquads fixed. Use a real-
            // valued knee, linked gain and fader to isolate intermediate loss.
            int16_t s[2] = {input[960+2*i],input[961+2*i]};
            double x = s[0];
            if (eqOn) for (unsigned c = 0; c < 2; ++c) {
                const double v = reference.filterQ16(c,s[c]) / 65536.;
                const auto rounded = std::llround(v);
                s[c] = speakerEqSoftClip(rounded);
                expectedBase += std::abs(rounded) > kSpeakerEqSoftClipKnee;
                const double d = std::abs(v) - 28672.;
                expectedWide += d > 0;
                if (!c) x = d <= 0 ? v : std::copysign(28672. + d * 4095. / (d + 4095.), v);
            }
            detector.processStereoInPlace(s,1,true);
            if (p < 100) continue; // discard exactly one second of startup
            x *= (65381./32768.) * (detector.gainQ15/32768.) * (gl/32767.);
            const double d0 = old[4*i]-x, d1 = wide[4*i]-x;
            baseErr += d0*d0;
            wideErr += d1*d1;
            changed += old[4*i] != wide[4*i];
            peak = std::max(peak,std::abs(int(wide[4*i])));
            assert(std::abs(d1) <= 0.5001);
        }
        assert(a.eqSoftClipSamples == expectedBase && b.eqSoftClipSamples == expectedWide);
        if (p >= 100) { softBase += expectedBase; softWide += expectedWide; }
    }
    assert(wideErr <= baseErr + 0.01 && peak <= SpeakerDrc::kCeiling);
    if (amplitude == 1000 && master == 100) assert(wideErr < baseErr * 0.4 && changed > 10000);
    if (frequency == 2250) assert(softBase && softWide);
    std::printf("speaker precision: eq=%d amp=%d hz=%d vol=%d rms_error_lsb=%.6f/%.6f changed=%u/48000 "
                "soft_samples=%u/%u peak=%d\n",eqOn,amplitude,frequency,master,
                std::sqrt(baseErr/rate),std::sqrt(wideErr/rate),changed,softBase,softWide,peak);
}

static void timing(bool eqOn, bool highPrecision) {
    Block input{};
    std::mt19937 rng(740);
    for (auto &x : input) x = int16_t(int(rng() & 65535u) - 32768);
    SpeakerEq eq{};
    SpeakerDrc drc{};
    int32_t left = 0, right = 0;
    std::array<uint64_t,1000> times{};
    uint64_t check = 0;
    unsigned over = 0;
    for (int i = -16; i < int(times.size()); ++i) {
        auto block = input;
        const auto start = std::chrono::steady_clock::now();
        auto p = renderPeriod(block.data(),480,eq,drc,eqOn,true,left,right,32767,32767,false,0,highPrecision);
        const auto end = std::chrono::steady_clock::now();
        check += p.outputPeak + p.gain.compressedFrames + p.eqSoftClipSamples + uint16_t(block[0]);
        if (i < 0) continue;
        times[i] = std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count();
        over += times[i] > PlaybackQuality::budgetNs;
    }
    assert(check);
    std::sort(times.begin(),times.end());
    // Host wall time includes scheduling. Never assert a device deadline here.
    std::printf("speaker host wall: eq=%d wide=%d periods=1000 p50_us=%.3f p99_us=%.3f max_us=%.3f over_10ms=%u\n",
                eqOn,highPrecision,times[499]/1e3,times[989]/1e3,times.back()/1e3,over);
}

int main() {
    assert(legacyDigest() == 0x40f34146f18004f4ull);
    bounds();
    checkLayout();
    toggleAndReset();
    for (bool eq : {false,true}) {
        accuracy(eq,1000,997,100);
        accuracy(eq,1000,997,50);
        accuracy(eq,12000,997,100);
        timing(eq,false);
        timing(eq,true);
    }
    accuracy(true,32767,2250,100);
    std::puts("speaker precision: fixed-point, prior digest, 65536 levels, route/volume, tail and ceiling PASS");
}
