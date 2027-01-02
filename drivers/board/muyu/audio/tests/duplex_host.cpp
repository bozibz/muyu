// SPDX-License-Identifier: BSD-2-Clause-Patent
// In-memory loop from the real post-fader TDM renderer through a synthetic
// dual-mic echo path and the optional PTAP reader. No device or audio file.
// userland/audio-mic-ns/build.sh links the production C core and RNNoise.
#include "echo_fixture.h"
#include "PlaybackQuality.h"
#include "MicNsCore.h"
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace muyuaudio;
namespace {
constexpr unsigned period = EchoReference::output;
constexpr unsigned halfPeriod = EchoReference::input;
static_assert(period == MICNS_BLOCK && period == PIANO_AUDIO_PERIOD_FRAMES && period == 2 * halfPeriod);

struct Ring {
    PianoTapHeader header;
    int16_t samples[PIANO_TAP_FRAMES * PIANO_TAP_CHANNELS];
};
static_assert(sizeof(Ring) == PIANO_TAP_BYTES);

struct Reader {
    Ring ring{};
    MicNs ns{};
    float out[period]{};
    Reader() {
        audio_tap_init(&ring.header);
        assert(micns_init(&ns, &ring.header, 0, nullptr) == 0);
        read(true);
    }
    ~Reader() { micns_free(&ns); }
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;
    double read(bool requireQuiet) {
        std::memset(out, 0x55, sizeof(out));
        const auto n = micns_read(&ns, out, period);
        assert(n == period || !n);
        double sum = 0;
        for (const auto sample : out) {
            assert(std::isfinite(sample) && std::fabs(sample) <= 1.0f);
            if (requireQuiet || !n) assert(sample == 0.0f);
            sum += double(sample) * sample;
        }
        return sum;
    }
    void put(const int16_t *src, uint32_t ms, bool mute = false) {
        audio_tap_write2(&ring.header, src, halfPeriod, 32767u, mute, ms);
    }
    void checkErased() {
        for (const auto s : ring.samples)
            assert(!s);
        assert(!micns_current(&ns));
        read(true);
    }
};

struct Duplex {
    TestEcho echo;
    SpeakerEq eq;
    SpeakerDrc drc;
    Reader reference, filtered;
    uint32_t rng = 789341u;
    uint32_t seq = 0;
    int32_t gainL = 29000, gainR = 25500;
    int16_t far[4096]{};
    uint32_t pos = 0;
    double dry = 0, wet = 0, dryNs = 0, wetNs = 0;
    int16_t noise() {
        rng = rng * 1664525u + 1013904223u;
        return int16_t(int(rng >> 17) - 16384);
    }
    void run(bool active, unsigned periods) {
        echo.arm(active);
        for (unsigned k = 0; k < periods; ++k) {
            int16_t tdm[4 * period]{};
            for (unsigned i = 2 * period; i < 4 * period; ++i)
                tdm[i] = noise();
            const auto p = renderPeriod(tdm, period, eq, drc, true, true, gainL, gainR, 29000, 25500, k % 2,
                                        (k % 4) * 90, k % 3 != 0);
            assert(p.frames == period && p.outputPeak <= SpeakerDrc::kCeiling);
            const uint32_t ms = ++seq * 10u;
            const auto ticket = echo.ticket();
            echo.reference(tdm, ticket, seq, ms);
            for (unsigned j = 0; j < period; j += halfPeriod) {
                std::array<int16_t, 2 * halfPeriod> mic{};
                for (unsigned i = 0; i < halfPeriod; ++i) {
                    const auto *f = tdm + 4 * (j + i);
                    far[pos & 4095u] = int16_t((int(f[0]) + f[1] + f[2] + f[3]) / 4);
                    mic[2 * i] = far[(pos - 733u) & 4095u] / 2;
                    mic[2 * i + 1] = far[(pos - 736u) & 4095u] / 3;
                    ++pos;
                }
                const auto raw = mic;
                const auto stamp = ms + (j ? 5u : 0u);
                const auto *pair = echo.reduce(mic.data(), halfPeriod, ticket, stamp);
                assert(mic == raw && (active || pair == mic.data()));
                for (unsigned i = 0; i < mic.size(); ++i) {
                    assert(std::abs(pair[i]) <= std::abs(raw[i]));
                    if (active && k >= 10u) {
                        dry += double(raw[i]) * raw[i];
                        wet += double(pair[i]) * pair[i];
                    }
                }
                reference.put(mic.data(), stamp);
                filtered.put(pair, stamp);
                echo.clearOutput();
            }
            const auto a = reference.read(false);
            const auto b = filtered.read(false);
            if (!active) assert(!std::memcmp(reference.out, filtered.out, sizeof(reference.out)));
            if (active && k >= 15u) {
                dryNs += a;
                wetNs += b;
            }
        }
    }
    void boundary(bool mute) {
        auto *tap = &filtered.ring.header;
        echo.arm(false);
        echo.service();
        if (mute)
            audio_tap_control(tap, 32767u, 1);
        else
            audio_tap_discard(tap);
        filtered.checkErased();
        int16_t s[2 * halfPeriod]{};
        if (mute) {
            for (auto &v : s)
                v = noise();
            for (unsigned k = 0; k < 24; ++k) {
                filtered.put(s, ++seq * 10u, true);
                filtered.put(s, seq * 10u + 5u, true);
                filtered.read(true);
            }
            audio_tap_control(tap, 32767u, 0);
            filtered.checkErased();
            for (auto &v : s)
                v = 0;
        }
        echo.arm(true);
        for (unsigned k = 0; k < 20; ++k) {
            const auto ms = ++seq * 10u;
            assert(echo.reduce(s, halfPeriod, echo.ticket(), ms) == s);
            filtered.put(s, ms);
            filtered.put(s, ms + 5u);
            filtered.read(true);
        }
        assert(filtered.ns.primed && filtered.ns.s.missing == 0);
    }
};
} // namespace

int main() {
    Duplex d{};
    d.eq.o81 = true;
    d.run(false, 100);
    assert(!d.echo.stats.referenceFrames && !d.echo.stats.reducedFrames);
    d.run(true, 500);
    assert(d.dry > 0 && d.wet > 0 && d.wet < d.dry / 20);
    assert(d.dryNs > 0 && d.wetNs > 0 && d.wetNs < d.dryNs);
    assert(d.echo.stats.reducedFrames > 490 * period);
    assert(!d.filtered.ns.s.missing && !d.filtered.ns.s.lapped && d.filtered.ns.s.spatial > 590);
    std::printf("Duplex TDM4 -> dual mic -> PTAP -> RNNoise: pre-NS ERLE=%.2f dB, "
                "post-NS dry/wet energy ratio=%.2f dB (synthetic echo only)\n",
                10 * std::log10(d.dry / d.wet), 10 * std::log10(d.dryNs / d.wetNs));
    d.boundary(true);
    d.run(true, 40);
    d.boundary(false);
    std::puts("Duplex default identity, raw isolation, mute and new-session silence PASS");
}
