// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real period renderer, including the overlapping stereo source on the TDM4
// page. No device, real-time waits, speaker output or recorded audio.
#include "PlaybackQuality.h"
#include "output/PacedClock.h"
#include "output/AudioPcm.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <random>

using namespace muyuaudio;
using Tdm = std::array<int16_t, 480*4>;
using Stereo = std::array<int16_t, 480*2>;

static void exerciseRenderer() {
    std::mt19937 rng(735);
    const unsigned sizes[] = {0, 1, 33, 95, 96, 97, 239, 240, 241, 479, 480, 481};
    unsigned blocks = 0;
    for (bool eqOn : {false, true}) for (bool drcOn : {false, true})
    for (bool swap : {false, true}) for (unsigned rotation : {0u, 90u, 180u, 270u}) {
        SpeakerEq eq{}, refEq{};
        SpeakerDrc drc{}, refDrc{};
        int32_t left = 0, right = 0;
        for (unsigned test = 0; test < 96; ++test) {
            const unsigned requested = sizes[test % std::size(sizes)];
            const unsigned n = std::min(480u, requested);
            Stereo source{};
            for (unsigned j = 0; j < 480; ++j) {
                int16_t v = int16_t(rng());
                switch (test / 12) {
                    case 0: v = 0; break;
                    case 1: v = j ? 0 : 32767; break;
                    case 2: v = j % 2 ? 32767 : -32768; break;
                    case 3: v = int16_t(29000 * std::sin(0.0025 * j * j)); break;
                    case 4: v = 123; break;
                }
                source[2*j] = v;
                source[2*j+1] = test / 12 == 1 ? 0 : (v == -32768 ? 32767 : int16_t(-v));
            }
            const int32_t toL = muyu_channel_gain_q15(100, test % 101, test % 13 == 0);
            const int32_t toR = muyu_channel_gain_q15(100, 100 - test % 101, test % 17 == 0);
            Tdm expected{}, actual{};
            actual.fill(0x51a7);
            memcpy(actual.data()+960, source.data(), sizeof source);
            const auto before = peakS16(source.data(), n*2);
            refEq.processStereoInPlace(source.data(), n, eqOn);
            const auto afterEq = peakS16(source.data(), n*2);
            refDrc.processStereoInPlace(source.data(), n, drcOn);
            muyu_mix_stereo_to_tdm4_smooth(expected.data(), source.data(), n, left, toL, right, toR,
                                           swap, kSoftRampFrames, rotation);
            const auto targetL = muyu_ramp_end_gain_q15(left, toL, n);
            const auto targetR = muyu_ramp_end_gain_q15(right, toR, n);
            const auto m = renderPeriod(actual.data(), requested, eq, drc, eqOn, drcOn,
                                        left, right, toL, toR, swap, rotation);
            assert(actual == expected && m.frames == n && left == targetL && right == targetR);
            assert(m.inputPeak == before && m.eqPeak == afterEq &&
                   m.outputPeak == peakS16(expected.data(), 4*n));
            assert(m.gain.limitedFrames <= m.gain.compressedFrames && m.gain.compressedFrames <= n);
            assert(drc.env == refDrc.env && drc.gainQ15 == refDrc.gainQ15);
            if (!drcOn) assert(m.gain.minGainQ15 == SpeakerDrc::kUnityQ15 && m.gain.compressedFrames == 0);
            if (drcOn) assert(m.outputPeak <= SpeakerDrc::kCeiling && m.railSamples == 0);
            if (test == 48) {
                eq.reset(); refEq.reset();
                drc.reset(); refDrc.reset();
            }
            ++blocks;
        }
    }
    std::printf("playback: %u reference blocks bit-exact including ramps, rotation, short tails and bypass\n", blocks);
}

static void testLevelsAndTiming() {
    SpeakerEq eq{};
    SpeakerDrc drc{};
    Tdm samples{};
    int32_t l = 32767, r = 32767;
    for (unsigned i = 0; i < 480; ++i) {
        samples[960+2*i] = -32768;
        samples[961+2*i] = 32767;
    }
    auto dry = renderPeriod(samples.data(), 480, eq, drc, false, false, l, r, l, r, false, 0);
    assert(dry.railSamples == 1920 && dry.outputPeak == 32768 && dry.inputPeak == 32768);
    auto wet = renderPeriod(samples.data(), 480, eq, drc, false, true, l, r, l, r, false, 0);
    assert(wet.gain.compressedFrames == 480 && wet.gain.limitedFrames > 0);
    assert(wet.gain.minGainQ15 < 32768 && wet.outputPeak <= 30929 && !wet.railSamples);
    PlaybackQuality q{};
    constexpr uint64_t deadline = PlaybackQuality::budgetNs;
    static_assert(deadline == 10000000);
    q.record(wet, deadline, deadline - 1);
    q.record(wet, deadline+1, deadline);
    q.record(dry, deadline+999, deadline+1);
    assert(q.sum.periods == 3 && q.sum.wallOver == 2 && q.sum.cpuOver == 1);
    assert(q.sum.compressed == 960 && q.sum.limited == 2 * wet.gain.limitedFrames);
    assert(q.sum.minGainQ15 == wet.gain.minGainQ15 && q.sum.rails == 1920);
    assert(q.sum.outputPeak == 32768 && q.sum.drcFrames == 960 && q.sum.eqFrames == 0);
    assert(q.events[0].flags == PlaybackQuality::Drc);
    assert(q.events[1].flags == (PlaybackQuality::Drc|PlaybackQuality::OverWall));
    auto empty = renderPeriod(samples.data(), 0, eq, drc, true, false, l, r, 0, 0, false, 90);
    assert(empty.inputPeak == 0 && empty.outputPeak == 0);
    for (auto s : samples) assert(!s);
    for (unsigned i=3; i<259; ++i) q.record(empty, 8000, 4000);
    assert(q.validEvents() == 128 && q.events[2].sequence == 258 && q.events[3].sequence == 131);
    assert(q.events[3].flags == (PlaybackQuality::Eq | PlaybackQuality::Short));
    assert(q.events[3].cpuUs == 4 && q.events[3].wallUs == 8);
    q.reset();
    assert(q.validEvents() == 0 && q.sum.rails == 0 && q.sum.minGainQ15 == SpeakerDrc::kUnityQ15);
    q.record(empty, 400, 300);
    assert(q.validEvents() == 1 && !q.events[0].sequence && !q.sum.cpuOver);
    std::puts("playback: per-frame DRC, clipping, bounded timing history and 10 ms budget passed");
}

static void testClock() {
    PacedClock pc{};
    constexpr uint32_t ring = PIANO_AUDIO_RING_FRAMES;
    constexpr uint64_t span = 160000000, maxStep = 250000;
    for (unsigned epoch = 0; epoch < 32; ++epoch) {
        const uint64_t start = (1ull << 43) + epoch * 20000000000ull;
        const unsigned batch = epoch % 2 ? 240 : 480;
        pc.start(start);
        assert(!pc.sample && pc.host == start && !pc.measured);
        for (uint64_t done = batch; done <= ring * 100u; done += batch) {
            const uint64_t old = pc.host, oldSample = pc.sample;
            uint64_t time = start + piano_audio_frames_to_ns(done);
            if (done % 7 == 0) time += 12000000;    // burst delay
            if (done % 13 == 0) time = pc.lastCompletion;   // coalesced IRQ
            if (done % 11 == 0) time = start - 1;   // late previous generation
            const bool publish = pc.observe(done, time, piano_audio_frames_to_ns(done - pc.sample), ring, span, maxStep);
            assert(publish == (done % ring == 0));
            if (publish) {
                assert(pc.sample == done && pc.host > old);
                assert(pc.host - old >= span-maxStep && pc.host - old <= span+maxStep);
            } else assert(pc.sample == oldSample && pc.host == old);
        }
    }
    pc.start(1000);
    assert(pc.observe(ring, 999, span, ring, span, maxStep));
    assert(pc.host == 1000 + span); // stale sample did not steer the host time
    assert(!pc.observe(ring, 0, 0, ring, span, maxStep));
    assert(!pc.observe(2*ring, 0, 0, 0, span, maxStep));
    assert(pc.observe(3*ring, 0, 2*span, ring, span, maxStep));
    assert(pc.host == 1000 + 3*span && pc.sample == 3*ring);
    pc.start(UINT64_MAX - 20);
    assert(!pc.observe(ring, UINT64_MAX, span, ring, span, maxStep));
    assert(pc.host == UINT64_MAX-20 && !pc.sample);
    std::puts("playback: 3200 clock wraps, coalesced, delayed and stale timestamps passed");
}

// Fake transport retains sink copies across closes. Invoke the callbacks
// in the unfavorable order, including synchronous replies during StartIO.
// No fake context pointer is dereferenced, including in the delayed path.
struct MockSpeaker {
    PacedSession session{};
    bool starting = false, running = false, stopped = false;
    unsigned seeds = 0, samples = 0;
    static MockSpeaker *device;

    PianoOutputSink start() {
        assert(!running && !starting && session.begin());
        starting = true;
        stopped = false;
        return {session.context(), ready, fail, pull};
    }
    void close() {
        session.end();
        starting = running = false;
    }
    static void ready(void *cookie, uint64_t host) {
        auto &d = *device;
        if (!d.session.acceptReady(cookie, host, d.starting, d.running)) return;
        ++d.seeds;
        d.samples = 0;
        d.running = true;
    }
    static void fail(void *cookie, int) {
        auto &d = *device;
        if (d.starting && d.session.failStart(cookie)) d.stopped = true;
    }
    static uint32_t pull(void *cookie, int16_t *dst, uint32_t count, uint64_t) {
        auto &d = *device;
        if (!d.running || !d.session.canPull(cookie)) return 0;
        d.samples += count;
        if (count) dst[0] = 42;
        return count;
    }
};
MockSpeaker *MockSpeaker::device = nullptr;

static void testSessionIsolation() {
    MockSpeaker d;
    MockSpeaker::device = &d;
    auto expired = d.start();
    assert(expired.context && !d.session.begin());
    d.close(); // StartIO timed out before the initial callback
    expired.ready(expired.context, 100);
    assert(!d.running && !d.seeds);
    int16_t dst[2] = {};
    for (unsigned i = 0; i < 4096; ++i) {
        const auto newSink = d.start();
        const unsigned before = d.seeds;
        const uint64_t anchor = 1000000ull * (i + 1);
        assert(newSink.context && newSink.context != expired.context);
        expired.ready(expired.context, anchor + 123);
        expired.stopped(expired.context, 1);
        assert(!d.running && !d.stopped && d.seeds == before);
        assert(!newSink.pull(newSink.context, dst, 1, anchor));
        newSink.ready(newSink.context, anchor);
        newSink.ready(newSink.context, anchor + 1); // still starting
        newSink.stopped(newSink.context, 1);
        assert(d.running && !d.stopped && d.seeds == before + 1);
        d.starting = false;
        assert(newSink.pull(newSink.context, dst, 1, anchor) == 1 && dst[0] == 42);
        dst[0] = 17;
        assert(!expired.pull(expired.context, dst, 1, anchor + 20));
        assert(!newSink.pull(nullptr, dst, 1, anchor + 20));
        expired.ready(expired.context, anchor + 200);
        newSink.ready(newSink.context, anchor);
        newSink.ready(newSink.context, anchor - 1);
        assert(dst[0] == 17 && d.samples == 1 && d.seeds == before + 1);
        newSink.ready(newSink.context, anchor + 1000); // valid graph recovery
        assert(!d.samples && d.seeds == before + 2);
        d.close();
        assert(!newSink.pull(newSink.context, dst, 1, anchor + 3000));
        expired = newSink;
    }
    const auto rejected = d.start();
    rejected.stopped(rejected.context, 1);
    rejected.ready(rejected.context, 7777);
    assert(d.stopped && !d.running && !d.session.context());
    d.close();
    d.session.sequence = UINTPTR_MAX;
    assert(!d.session.begin() && !d.session.canPull(expired.context));
    MockSpeaker::device = nullptr;
    std::puts("playback: 4096 output reopens, duplicate and stale ready/stopped/pull passed");
}

int main() {
    testSessionIsolation();
    exerciseRenderer();
    testLevelsAndTiming();
    testClock();
}
