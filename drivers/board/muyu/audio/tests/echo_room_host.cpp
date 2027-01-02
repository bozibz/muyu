// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic transfer limits. No audio devices or sampled speech.
#include "echo_fixture.h"
#include "SpeakerRoute.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cassert>
#include <cstring>

using Mic = std::array<int16_t, 480>;
using Speaker = std::array<int16_t, 1920>;
static_assert(sizeof(TestEcho::Storage) == 62760);
static uint32_t variety = 0;
static int noise(int t, uint32_t seed = 0) {
  if (t < 0) return 0;
  uint32_t x = uint32_t(t) + seed + 0x4169161u + variety * 0x019410bdu;
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return int(x >> 17) - 16384;
}
static int sample(int t, int side) {
  const uint32_t seed = side ? 0x24527692u : 0;
  return (noise(t - 1, seed) + 2 * noise(t, seed) + noise(t + 1, seed)) / 4;
}
static int mean(int t) {
  return (sample(t, 0) + sample(t, 1)) / 2;
}
static int component(int t, int channel, int mode) {
  const int a = sample(t, channel), b = sample(t, 1 - channel);
  switch (mode) {
  case 0:
    return mean(t) / 2;
  case 1:
    return (a * 9 + b) / 20;
  case 2:
    return a / 2;
  case 3:
    return a / 3 + sample(t - 117, 1 - channel) / 4;
  case 4:
    return (a - b) / 4;
  case 5:
    return mean(t) / 3 + mean(t - 89) / 4 + mean(t - 271) / 4;
  case 6:
    return (mean(t) * 6 + mean(t - 89) * 2 + mean(t - 271) + mean(t - 419) + mean(t - 1493)) / 16;
  case 7:
    return mean(t) / 2 + noise(t, 934843u + uint32_t(channel)) / 64;
  case 8:
    return noise(t, 324917u + uint32_t(channel)) / 3 + mean(t) / 6;
  case 9:
    return noise(t, 449u + uint32_t(channel)) / 2;
  case 10:
    return mean(t) / 2;
  case 11:
    return mean(t) / 2;
  }
  return 0;
}
// Pin the complementary pair of TDM slots used in EchoReference. These
// slots always carry the two sides, although their order is not fixed.
static void routing() {
  for (unsigned rotation : {0u, 90u, 180u, 270u}) {
    for (unsigned swap = 0; swap < 2; ++swap) {
      int16_t frame[4]{};
      muyu_speaker_frame(frame, 123, -456, muyu_speaker_route_for(rotation), int(swap));
      assert(frame[0] != frame[1] && frame[2] != frame[3] && frame[0] + frame[1] == 123 - 456);
    }
  }
}

static void boundaries() {
  // Hold five paths, change one polarity, inject an unrelated near block
  // and then retire the playback generation under an active tap.
  TestEcho echo;
  echo.arm(true);
  for (int n = 0; n < 96; ++n) {
    Speaker far{};
    for (int i = 0; i < 480; ++i) {
      const auto t = 480 * n + i;
      muyu_speaker_frame(&far[i * 4], int16_t(sample(t, 0)), int16_t(sample(t, 1)),
                         muyu_speaker_route_for(90), 0);
    }
    const auto old = echo.ticket();
    if (n == 80) echo.arm(true, true);
    echo.reference(far.data(), n == 80 ? old : echo.ticket(), n, n * 10);
    for (int h = 0; h < 2; ++h) {
      Mic in{};
      for (int i = 0; i < 240; ++i) {
        const int t = 480 * n + 240 * h + i - 720;
        const int direct = component(t, 0, 6);
        int x = direct;
        if (n == 55 && !h) x = direct - mean(t - 271) / 8;
        if (n >= 60 && n < 70) x = noise(t, 135u) / 2;
        in[2 * i] = int16_t(x);
        in[2 * i + 1] = int16_t(direct);
      }
      const auto *out = echo.reduce(in.data(), 240, echo.ticket(), n * 10 + h * 5);
      unsigned changed[2]{};
      for (unsigned i = 0; i < in.size(); ++i)
        changed[i & 1] += in[i] != out[i];
      if (n >= 32 && n < 55) assert(changed[0] && changed[1]);
      if ((n == 55 && !h) || (n >= 60 && n < 70)) assert(!changed[0] && changed[1]);
      if (n == 80 || (n == 81 && !h)) assert(!changed[0] && !changed[1]);
      if (n >= 91) assert(changed[0] && changed[1]);
      echo.clearOutput();
    }
  }
}

static void run(int delayBase, unsigned periods, unsigned settle) {
  const char *names[] = {"mono",          "stereo90_10", "one_side",     "cross_reflection",
                         "difference",    "three_paths", "five_paths",   "added_hiss",
                         "near_dominant", "near_only",   "clock_100ppm", "clock_-100ppm"};
  for (unsigned m = 0; m < 12; ++m) {
    TestEcho echo;
    echo.arm(true);
    uint64_t before = 0, after = 0, mods = 0, blocks = 0;
    for (unsigned period = 0; period < periods; ++period) {
      Speaker far{};
      int base = int(period) * 480;
      for (int i = 0; i < 480; ++i) {
        far[4 * i] = far[4 * i + 2] = int16_t(sample(base + i, 0));
        far[4 * i + 1] = far[4 * i + 3] = int16_t(sample(base + i, 1));
      }
      echo.reference(far.data(), echo.ticket(), period, period * 10u);
      for (unsigned half = 0; half < 2; ++half) {
        Mic in{};
        for (int i = 0; i < 240; ++i)
          for (int c = 0; c < 2; ++c) {
            int at = base + int(half) * 240 + i;
            const int delay = delayBase + 3 * c;
            int q = component(at - delay, c, int(m));
            if (m == 10 || m == 11) {
              // Synthesize slow fractional delay using linear interpolation.
              int skew = (m == 10 ? at : -at);
              int whole = skew / 10000;
              int frac = skew % 10000;
              if (frac < 0) {
                frac += 10000;
                --whole;
              }
              q = ((10000 - frac) * mean(at - delay + whole) + frac * mean(at - delay + whole + 1)) / 20000;
            }
            in[i * 2 + c] = int16_t(q);
          }
        const auto clone = in;
        auto *out = echo.reduce(in.data(), 240, echo.ticket(), period * 10u + 5u * half);
        assert(in == clone);
        if (period >= settle) {
          blocks++;
          for (unsigned i = 0; i < in.size(); ++i) {
            int x = in[i], y = out[i];
            assert((x >= 0 && y >= 0 && x >= y) || (x <= 0 && y <= 0 && x <= y));
            before += uint64_t(x * x);
            after += uint64_t(y * y);
            mods += x != y;
          }
        }
        echo.clearOutput();
      }
    }
    assert(blocks == (periods - settle) * 2 && before && after && after <= before);
    if (m == 8 || m == 9) {
      assert(!mods && before == after);
    } else {
      // At least 12 dB in the added-noise fixture, 14 dB elsewhere.
      assert(before >= (m == 7 ? 16 : 26) * after && mods > 0);
    }
    echo.arm(false);
    echo.service();
    for (const auto &signal : echo.memory.feed) {
      for (auto x : signal.far)
        assert(!x);
      for (auto x : signal.coarse)
        assert(!x);
    }
    for (auto x : echo.memory.result)
      assert(!x);
    std::printf("%-18s energy_change_db %6.3f changed %llu blocks %llu\n", names[m],
                10 * std::log10(double(before) / double(after)), (unsigned long long)mods,
                (unsigned long long)blocks);
  }
}

int main(int argc, char **argv) {
  if (argc != 1 && (argc != 2 || std::strcmp(argv[1], "--sweep"))) return 2;
  routing();
  boundaries();
  if (argc == 1) {
    run(739, 500, 60);
  } else {
    for (variety = 0; variety < 64; ++variety)
      run(317 + int(variety) * 43, 210, 50);
  }
}
