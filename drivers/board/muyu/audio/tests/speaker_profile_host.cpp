// SPDX-License-Identifier: BSD-2-Clause-Patent
// No audio endpoint or sample file. Compare an independently prewarped
// analog model, the quantized transfer, and the production TDM renderer.
#include "PlaybackQuality.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <numbers>

namespace {
using namespace muyuaudio;
using Complex = std::complex<double>;
using Block = std::array<int16_t, 4 * 480>;
constexpr double pi = std::numbers::pi_v<double>;
constexpr unsigned centers[] = {47,   141,  234,  328,  469,  656,  844,  1031,  1313,  1688,
                                2250, 3000, 3750, 4688, 5813, 7125, 9000, 11250, 13875, 19688};
using Measurement = std::array<double, 20>;
struct Design {
  double frequency, q, db;
};
constexpr Design fit[] = {{79, .7, 0},       {447, 1.61, -3.75},    {804, 2.39, -2.8125},
                          {1930, 5, -.1875}, {2608, 2.48, -2.5625}, {3659, 3.34, -5.25},
                          {4500, 5, -2.4375}};

double reference(double hz) {
  Complex h = std::pow(10., -.25 / 20.);
  for (unsigned i = 0; i < 7; ++i) {
    const auto &d = fit[i];
    const Complex s{0., std::tan(pi * hz / 48000.) / std::tan(pi * d.frequency / 48000.)};
    const double a = std::pow(10., d.db / 40.);
    h *= (i ? s * s + s * a / d.q + 1. : s * s) / (s * s + s / (a * d.q) + 1.);
  }
  return 20 * std::log10(std::abs(h));
}

double transfer(unsigned hz, bool board) {
  const auto *table = board ? kO81SpeakerStages : kSpeakerEqStagesTable;
  const auto z = std::polar(1., -2 * pi * hz / 48000.);
  const double q = double(1 << 27);
  Complex h = double(board ? kO81PreGainQ15 : kSpeakerEqPreGainQ15) / 32768.;
  for (unsigned i = 0; i < 7; ++i) {
    const auto &v = table[i];
    h *= (double(v.b0) + z * (double(v.b1) + z * double(v.b2))) /
         (q - z * (double(v.ma1) + z * double(v.ma2)));
  }
  return 20 * std::log10(std::abs(h));
}

double render(unsigned hz, bool wide, bool compress) {
  SpeakerEq eq{};
  eq.o81 = true;
  SpeakerDrc drc{};
  int32_t l = 32767, r = l;
  uint64_t src = 0, dst = 0;
  Block block{};
  for (unsigned n = 0; n < 110; ++n) {
    for (unsigned i = 0; i < 480; ++i) {
      const int sample = int(std::lround(4096 * std::sin(2 * pi * hz * (480 * n + i) / 48000.)));
      block[960 + 2 * i] = int16_t(sample);
      block[961 + 2 * i] = int16_t(-sample);
      if (n >= 10) src += uint64_t(sample * sample);
    }
    const auto info = renderPeriod(block.data(), 480, eq, drc, true, compress, l, r, l, r, false, 0, wide);
    assert(!info.railSamples && !info.eqSoftClipSamples && !info.gain.compressedFrames);
    for (unsigned i = 0; i < 480; ++i) {
      const auto *p = block.data() + 4 * i;
      assert(p[0] == p[2] && p[1] == p[3] && p[0] == -int32_t(p[1]));
      if (n >= 10) dst += uint64_t(int(p[0]) * p[0]);
    }
  }
  assert(src && dst);
  return 10 * std::log10(double(dst) / double(src));
}

struct Stress {
  unsigned peak = 0, clipped = 0, limited = 0;
  uint64_t tested = 0;
  void run() {
    for (bool wide : {false, true})
      for (unsigned rot : {0, 90, 180, 270})
        for (bool swap : {false, true}) {
          SpeakerEq eq{};
          eq.o81 = true;
          SpeakerDrc drc{};
          int32_t l = 32767, r = l;
          const auto *route = muyu_speaker_route_for(rot);
          Block block{};
          for (unsigned n = 0; n < 188; ++n) {
            const unsigned frames = n < 137 ? 480u : (n * 117u) % 481u;
            for (unsigned i = 0; i < 480; ++i) {
              const auto sample =
                  n < 137 ? int16_t((n * 480 + i) % 65536u - 32768) : int16_t(i % 48 < 24 ? 32767 : -32768);
              block[960 + 2 * i] = sample;
              block[961 + 2 * i] = 0;
            }
            auto data = renderPeriod(block.data(), frames, eq, drc, true, true, l, r, 32767, 32767, swap,
                                     rot, wide);
            assert(data.frames == frames && !data.railSamples &&
                   data.outputPeak <= unsigned(SpeakerDrc::kCeiling));
            for (unsigned j = 0; j < 480 * 4; ++j)
              if (j / 4 >= frames || (route[j % 4] ^ swap)) assert(!block[j]);
            peak = std::max(peak, data.outputPeak);
            limited += data.gain.limitedFrames;
            clipped += data.eqSoftClipSamples;
            tested += frames;
          }
          // Two bypass states must match sample for sample, including
          // all four permutations and a partial period.
          for (bool onlyDrc : {false, true}) {
            Block a{}, b{};
            for (unsigned i = 0; i < a.size(); ++i)
              a[i] = b[i] = int16_t(7919 * i);
            SpeakerEq ordinary{};
            SpeakerDrc x{}, y{};
            int32_t al = 31789, ar = 21111, bl = al, br = ar;
            renderPeriod(a.data(), 277, eq, x, false, onlyDrc, al, ar, 19482, 28171, swap, rot, wide);
            renderPeriod(b.data(), 277, ordinary, y, false, onlyDrc, bl, br, 19482, 28171, swap, rot, wide);
            assert(a == b && al == bl && ar == br);
          }
          // A new graph cannot inherit a previous biquad tail.
          eq.reset();
          drc.reset();
          block.fill(0);
          auto quiet = renderPeriod(block.data(), 480, eq, drc, true, true, l, r, 0, 0, swap, rot, wide);
          assert(!quiet.inputPeak && !quiet.outputPeak && !l && !r);
        }
    assert(peak && clipped && limited);
  }
};

template <class T> void column(const char *key, const T &values) {
  std::printf("\"%s\":[", key);
  bool comma = false;
  for (auto value : values) {
    std::printf("%s%.7g", comma ? "," : "", double(value));
    comma = true;
  }
  std::printf("],");
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 1 && !(argc == 2 && !std::strcmp(argv[1], "--json"))) return 2;
  Stress stress;
  stress.run();
  Measurement ref{}, quantized{}, old{}, measured[4]{};
  double maxModel = 0, maxRender = 0, peak = -999;
  for (unsigned i = 0; i < 20; ++i) {
    const unsigned hz = centers[i];
    ref[i] = reference(hz);
    quantized[i] = transfer(hz, true);
    old[i] = transfer(hz, false);
    maxModel = std::max(maxModel, std::abs(ref[i] - quantized[i]));
    for (unsigned j = 0; j < 4; ++j) {
      const double gain = render(hz, j & 1u, j & 2u);
      measured[j][i] = gain;
      assert(std::isfinite(gain) && gain < 0.);
      maxRender = std::max(maxRender, std::abs(quantized[i] - gain));
    }
  }
  for (unsigned hz = 1; hz <= 24000; hz++) {
    auto db = transfer(hz, true);
    assert(std::isfinite(db) && db < -.24);
    peak = std::max(peak, db);
  }
  assert(maxModel < .005 && maxRender < .01);
  if (argc == 2) {
    std::printf("{");
    column("hz", centers);
    column("reference_db", ref);
    column("q27_db", quantized);
    column("previous_eq_db", old);
    column("measured_db", measured[0]);
    column("wide_db", measured[1]);
    column("drc_db", measured[2]);
    column("wide_drc_db", measured[3]);
    std::printf("\"max_model_db\":%.8g,\"max_render_db\":%.8g,\"peak_db\":%.8g,"
                "\"full_scale_peak\":%u,\"limited_frames\":%u,\"soft_knee_samples\":%u,"
                "\"stress_frames\":%llu}\n",
                maxModel, maxRender, peak, stress.peak, stress.limited, stress.clipped,
                static_cast<unsigned long long>(stress.tested));
  } else {
    std::printf("O81 speaker: 20 centers x 4 modes, peak %.5f dB, render error %.6f dB, "
                "max output %u, limited %u PASS\n",
                peak, maxRender, stress.peak, stress.limited);
  }
}
