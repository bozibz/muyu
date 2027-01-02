// SPDX-License-Identifier: BSD-2-Clause-Patent
// Deterministic 48 kHz non-musical excitation. No devices, PCM files or recordings.
#include "echo_fixture.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <vector>

namespace {
using Echo = TestEcho;
using Mic = std::array<int16_t, Echo::input * 2>;
using Tdm = std::array<int16_t, Echo::output * 4>;
static_assert(Echo::input == 240 && Echo::output == 480);
static_assert(Echo::stride == 4 && Echo::ring == 8192);

#define CHECK(expr)                                                                                        \
  do {                                                                                                     \
    if (!(expr)) {                                                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);                                 \
      std::exit(1);                                                                                        \
    }                                                                                                      \
  } while (0)

// Indexable noise keeps the acoustic delay independent of the reducer's ring.
int noise(int64_t t, uint32_t seed = 0x92b7a5c1u) {
  if (t < 0) return 0;
  uint32_t x = uint32_t(t) + seed;
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return (int(x >> 16) - 32768) / 2;
}

// A separate band-limited, amplitude-modulated noise source models near
// activity. No inference about real speech intelligibility is made here.
int nearNoise(int64_t t, unsigned ch) {
  const uint32_t seed = 0x17894719u + ch * 0xf671c1u;
  const int envelope = 8 + (noise(t / 720, 0x23ac41u) + 16384) / 4096;
  const int smooth = noise(t, seed) + 2 * noise(t - 1, seed) + noise(t - 2, seed);
  return (smooth * envelope) / 64;
}

Tdm speaker(int64_t start) {
  Tdm tdm{};
  for (unsigned i = 0; i < Echo::output; ++i) {
    const auto t = start + i;
    const int a = noise(t);
    const int b = noise(t, 0xb500c71du) / 2;
    // A different stereo side signal on every sample, two slots per side.
    tdm[4 * i] = tdm[4 * i + 2] = int16_t(a + b);
    tdm[4 * i + 1] = tdm[4 * i + 3] = int16_t(a - b);
  }
  return tdm;
}

struct Path {
  int delay;
  int gain16;
};

Mic echoes(int64_t start, Path left = {0, 8}, Path right = {0, -4}) {
  Mic mic{};
  for (unsigned i = 0; i < Echo::input; ++i) {
    mic[2 * i] = int16_t(noise(start + i - left.delay) * left.gain16 / 16);
    mic[2 * i + 1] = int16_t(noise(start + i - right.delay) * right.gain16 / 16);
  }
  return mic;
}

void bounded(const Mic &in, const int16_t *out) {
  CHECK(out);
  for (size_t i = 0; i < in.size(); ++i) {
    const int x = in[i], y = out[i];
    CHECK(x >= 0 ? (y >= 0 && y <= x) : (y <= 0 && y >= x));
  }
}

const int16_t *reduce(Echo &e, const Mic &mic, uint32_t ms) {
  const auto before = mic;
  const int16_t *out = e.reduce(mic.data(), Echo::input, e.ticket(), ms);
  CHECK(before == mic);
  bounded(mic, out);
  return out;
}

struct Energy {
  uint64_t before = 0, after = 0, count = 0;
  void add(int x, int y) {
    before += uint64_t(x * x);
    after += uint64_t(y * y);
    ++count;
  }
  double erle() const {
    CHECK(count && before && after);
    return 10.0 * std::log10(double(before) / double(after));
  }
  double rms(uint64_t energy) const { return std::sqrt(double(energy) / double(count)); }
};

void singlePath(Path left, Path right, unsigned periods) {
  Echo e{};
  e.arm(true);
  Energy all[2]{}, steady[2]{};
  // Both uint32 counters wrap in each run. Do not index the source with them.
  const uint32_t epoch = UINT32_MAX - 29;
  uint32_t seq = UINT32_MAX - 4;
  for (unsigned n = 0; n < periods; ++n) {
    const int64_t base = int64_t(n) * Echo::output;
    const uint32_t ms = epoch + n * 10;
    const auto tdm = speaker(base);
    e.reference(tdm.data(), e.ticket(), seq++, ms);
    for (unsigned half = 0; half < 2; ++half) {
      const int64_t time = base + half * Echo::input;
      const auto mic = echoes(time, left, right);
      const auto *out = reduce(e, mic, ms + half * 5);
      for (unsigned i = 0; i < mic.size(); ++i) {
        all[i & 1].add(mic[i], out[i]);
        if (time >= 2 * Echo::ring) steady[i & 1].add(mic[i], out[i]);
      }
    }
  }
  CHECK(e.stats.resets == 0 && e.stats.unavailable == 0);
  CHECK(e.stats.referenceFrames == uint64_t(periods) * Echo::output);
  CHECK(e.stats.captureFrames == e.stats.referenceFrames);
  CHECK(e.stats.reducedFrames + e.stats.bypassed * Echo::input == e.stats.captureFrames);
  std::printf("single path: delay=%d/%d samples gain=%d/%d sixteenths wraps=%llu "
              "RMS %.2f/%.2f -> %.2f/%.2f ERLE all=%.2f/%.2f steady=%.2f/%.2f dB\n",
              left.delay, right.delay, left.gain16, right.gain16,
              static_cast<unsigned long long>(e.stats.referenceFrames / Echo::ring),
              all[0].rms(all[0].before), all[1].rms(all[1].before), all[0].rms(all[0].after),
              all[1].rms(all[1].after), all[0].erle(), all[1].erle(), steady[0].erle(), steady[1].erle());
  // The design removes up to 7/8 of the correlated AC. Demand at least
  // a fourfold RMS reduction on each clean, stationary path after settling.
  for (const auto &m : steady)
    CHECK(16 * m.after <= m.before);
}

void disabledAndInvalid() {
  muyuaudio::EchoReference unbound{};
  CHECK(!unbound.hasStorage() && !unbound.attach(nullptr));
  unbound.arm(true);
  CHECK(!unbound.ticket() && !unbound.detach());
  Echo e{};
  const auto far = speaker(0);
  const auto mic = echoes(0);
  CHECK(!(e.ticket() & 1u));
  e.reference(far.data(), e.ticket(), 0, 0);
  CHECK(reduce(e, mic, 0) == mic.data());
  CHECK(!e.stats.referenceFrames && !e.stats.captureFrames && !e.stats.searches);
  e.arm(true);
  const uint32_t id = e.ticket();
  e.arm(true);
  CHECK(e.ticket() == id && reduce(e, mic, 1) == mic.data());
  CHECK(e.stats.unavailable == 1);
  e.reference(far.data(), id, 0, 10);
  CHECK(e.reduce(nullptr, Echo::input, id, 10) == nullptr);
  CHECK(e.stats.resets == 1);
  for (unsigned n = 0; n <= Echo::input + 1; ++n) {
    if (n == Echo::input) continue;
    // Exact backing sizes make a short-frame overread visible to ASan.
    const std::vector<int16_t> shortMic(2u * n, 1);
    e.reference(far.data(), id, n, n);
    CHECK(e.reduce(shortMic.data(), n, id, n) == shortMic.data());
    CHECK(!e.stats.captureFrames);
  }
  e.reference(nullptr, id, 0, 0);
  CHECK(e.stats.unavailable == Echo::input + 3);
  CHECK(!e.stats.searches && !e.stats.reducedFrames);
  CHECK(e.hasStorage() && !e.attach(&e.memory) && !e.detach());
  e.reference(far.data(), e.ticket(), 7, 500);
  (void)reduce(e, mic, 500);
  e.arm(false);
  CHECK(e.detach() == &e.memory && !e.hasStorage());
  for (const auto &signal : e.memory.feed) {
    for (auto x : signal.far)
      CHECK(!x);
    for (auto x : signal.coarse)
      CHECK(!x);
  }
  for (auto x : e.memory.result)
    CHECK(!x);
  e.arm(true);
  CHECK(!(e.ticket() & 1u));
  CHECK(e.attach(&e.memory));
  e.arm(true);
  CHECK(e.ticket() & 1u);
}

void train(Echo &e, uint32_t seq, uint32_t ms, int64_t start) {
  const auto tdm = speaker(start);
  e.reference(tdm.data(), e.ticket(), seq, ms);
  const auto a = echoes(start), b = echoes(start + Echo::input);
  CHECK(reduce(e, a, ms) == a.data());
  CHECK(reduce(e, b, ms + 5) != b.data());
}

void epochsAndGaps() {
  // A repeated, missing or reversed slot begins a new reference history.
  for (unsigned next : {90u, 92u, 89u}) {
    Echo e{};
    e.arm(true);
    train(e, 90, 10, 0);
    train(e, next, 20, 480);
    CHECK(e.stats.resets == 1 && e.stats.reducedFrames == 2 * Echo::input);
  }
  Echo e{};
  e.arm(true);
  train(e, 10, 10, 0);
  train(e, 11, 10 + Echo::freshMs + 1, 480);
  CHECK(e.stats.resets == 1);
  e.reset();
  const auto far = speaker(0);
  const auto mic = echoes(0);
  e.reference(far.data(), e.ticket(), 0, 200);
  const auto available = e.stats.captureFrames;
  CHECK(reduce(e, mic, 200 + Echo::freshMs) == mic.data());
  CHECK(e.stats.captureFrames == available + Echo::input);
  CHECK(reduce(e, mic, 201 + Echo::freshMs) == mic.data());
  CHECK(e.stats.unavailable == 1 && e.stats.resets == 3);
  e.reference(far.data(), e.ticket(), 1, 300);
  e.reference(nullptr, e.ticket(), 2, 310);
  CHECK(reduce(e, mic, 311) == mic.data() && e.stats.unavailable == 2);

  train(e, 1, 500, 0);
  const auto a = echoes(480);
  const uint32_t old = e.ticket();
  e.arm(true, true);
  CHECK(e.ticket() != old);
  e.reference(far.data(), old, 2, 510);
  CHECK(e.reduce(a.data(), Echo::input, old, 510) == a.data());
  CHECK(reduce(e, a, 510) == a.data() && e.stats.unavailable == 3);
  train(e, 1, 600, 0);
  e.arm(false);
  e.service();
  CHECK(reduce(e, a, 610) == a.data());
  e.arm(true);
  train(e, 0, 620, 0);

  // A returned null slot from the former generation cannot invalidate a
  // newer reference. A capture gap alone still requires reconfirmation.
  const auto warm = speaker(480);
  const auto later = speaker(960);
  e.reference(nullptr, old, 1, 621);
  e.reference(warm.data(), e.ticket(), 1, 650);
  e.reference(later.data(), e.ticket(), 2, 670);
  const auto c = echoes(480), d = echoes(720);
  CHECK(reduce(e, c, 671) == c.data());
  CHECK(reduce(e, d, 676) != d.data());
}

void gates() {
  enum Gate {
    Silent,
    Constant,
    WeakReference,
    ZeroMic,
    WeakMic,
    Clipped,
    TooOld,
    ExcessGain,
    OppositeSides,
    GateCount
  };
  for (unsigned mode = 0; mode < GateCount; ++mode) {
    Echo e{};
    e.arm(true);
    for (unsigned n = 0; n < 48; ++n) {
      const int64_t base = n * Echo::output;
      auto far = speaker(base);
      if (mode == Silent) far.fill(0);
      if (mode == Constant) far.fill(28000);
      if (mode == WeakReference || mode == ExcessGain || mode == OppositeSides) {
        for (unsigned i = 0; i < far.size(); ++i) {
          const int value = noise(base + i / 4);
          far[i] = int16_t(mode == WeakReference ? value / 144
                           : mode == ExcessGain  ? value / 4
                                                 : (i & 1 ? -value : value));
        }
      }
      e.reference(far.data(), e.ticket(), n, n * 10);
      for (unsigned h = 0; h < 2; ++h) {
        const int64_t at = base + h * Echo::input;
        auto mic = echoes(at);
        if (mode == WeakReference) {
          for (unsigned i = 0; i < Echo::input; ++i)
            mic[2 * i] = mic[2 * i + 1] = int16_t(noise(at + i) / 144);
        }
        if (mode == ExcessGain) mic = echoes(at, {0, 8}, {0, -8});
        if (mode == ZeroMic) mic.fill(0);
        if (mode == WeakMic) {
          for (auto &x : mic)
            x = int16_t(x / 192);
        }
        if (mode == Clipped) {
          const unsigned k = 2 * ((17 * n + 79 * h) % Echo::input);
          mic[k] = h ? INT16_MAX : 32000;
          mic[k + 1] = h ? INT16_MIN : -32000;
        }
        if (mode == TooOld) mic = echoes(at, {9001, 8}, {9123, -4});
        CHECK(reduce(e, mic, n * 10 + 5 * h) == mic.data());
      }
    }
    CHECK(!e.stats.reducedFrames && e.stats.bypassed == 96);
  }
}

void isolatedClipAndZeros() {
  Echo e{};
  e.arm(true);
  train(e, 0, 0, 0);
  for (unsigned n = 1; n < 8; ++n) {
    const auto far = speaker(n * Echo::output);
    e.reference(far.data(), e.ticket(), n, n * 10);
    for (unsigned h = 0; h < 2; ++h) {
      auto mic = echoes(n * Echo::output + h * Echo::input);
      const unsigned period = 2 * n + h;
      if (period == 2) mic[2 * (Echo::input - 1)] = INT16_MIN;
      if (period == 3 || period == 4)
        for (unsigned i = 0; i < Echo::input; ++i)
          mic[2 * i] = 0;
      const auto *out = reduce(e, mic, n * 10 + h * 5);
      unsigned changed[2]{};
      for (unsigned i = 0; i < mic.size(); ++i)
        changed[i & 1] += out[i] != mic[i];
      CHECK(changed[1] > 0);
      if (period <= 5) CHECK(changed[0] == 0);
      if (period >= 8) CHECK(changed[0] > 0);
    }
  }
}

void fullScaleReference() {
  // Stress the centered-energy products close to their signed 64-bit bound.
  Echo e{};
  e.arm(true);
  for (unsigned n = 0; n < 32; ++n) {
    Tdm far{};
    for (unsigned i = 0; i < Echo::output; ++i) {
      const auto x = noise(n * Echo::output + i) < 0 ? INT16_MIN : INT16_MAX;
      for (unsigned j = 0; j < 4; ++j)
        far[4 * i + j] = int16_t(x);
    }
    e.reference(far.data(), e.ticket(), n, n * 10);
    for (unsigned h = 0; h < 2; ++h) {
      Mic mic{};
      for (unsigned i = 0; i < Echo::input; ++i) {
        mic[2 * i] = far[4 * (h * Echo::input + i)] < 0 ? -31999 : 31999;
        mic[2 * i + 1] = int16_t(-mic[2 * i]);
      }
      const auto *out = reduce(e, mic, n * 10 + h * 5);
      CHECK((out != mic.data()) == bool(n || h));
    }
  }
}

void pathChange() {
  Echo e{};
  e.arm(true);
  for (unsigned n = 0; n < 80; ++n) {
    const auto far = speaker(n * Echo::output);
    e.reference(far.data(), e.ticket(), n, n * 10);
    for (unsigned h = 0; h < 2; ++h) {
      const int64_t t = n * Echo::output + h * Echo::input;
      auto mic = echoes(t, {n < 30 ? 0 : 321, 8}, {0, -4});
      const auto *out = reduce(e, mic, n * 10 + h * 5);
      unsigned changed[2]{};
      for (unsigned i = 0; i < mic.size(); ++i)
        changed[i & 1] += out[i] != mic[i];
      if (n == 30) CHECK(!changed[0] && changed[1]);
      if (n >= 60) CHECK(changed[0] && changed[1]);
    }
  }
}

void twoPathObservation() {
  // Two independently delayed components of either polarity.
  Echo e{};
  e.arm(true);
  Energy total{};
  unsigned modified = 0;
  for (unsigned n = 0; n < 96; ++n) {
    const auto far = speaker(n * Echo::output);
    e.reference(far.data(), e.ticket(), n, n * 10);
    for (unsigned h = 0; h < 2; ++h) {
      const int64_t t = n * Echo::output + h * Echo::input;
      Mic mic{};
      for (unsigned i = 0; i < Echo::input; ++i) {
        const int x = noise(t + i) / 3, y = noise(t + i - 97) / 3;
        mic[2 * i] = int16_t(x + y);
        mic[2 * i + 1] = int16_t(x - y);
      }
      const auto *out = reduce(e, mic, n * 10 + h * 5);
      for (unsigned i = 0; i < mic.size(); ++i) {
        total.add(mic[i], out[i]);
        modified += out[i] != mic[i];
      }
    }
  }
  CHECK(total.erle() > 10.0 && modified > total.count / 2);
  std::printf("two equal paths: delay=0/97 samples ERLE=%.2f dB modified=%u/%llu samples\n", total.erle(),
              modified, static_cast<unsigned long long>(total.count));
}

void unequalReflections() {
  for (int weight = 1; weight <= 8; ++weight) {
    Echo e{};
    e.arm(true);
    Energy steady{};
    unsigned skipped = 0;
    for (unsigned n = 0; n < 500; ++n) {
      const int64_t base = int64_t(n) * Echo::output;
      const auto far = speaker(base);
      e.reference(far.data(), e.ticket(), n, 10 * n);
      for (unsigned h = 0; h < 2; ++h) {
        Mic mic{};
        for (unsigned i = 0; i < Echo::input; ++i) {
          const auto t = base + h * Echo::input + i;
          const int sum = noise(t) / 2 + noise(t - 97) * weight / 16;
          mic[i * 2] = int16_t(sum);
          mic[i * 2 + 1] = int16_t(-sum);
        }
        const auto *out = reduce(e, mic, 10 * n + 5 * h);
        if (n < 64) continue;
        skipped += out == mic.data();
        for (unsigned i = 0; i < mic.size(); ++i)
          steady.add(mic[i], out[i]);
      }
    }
    CHECK(steady.erle() > 15 && !skipped);
    std::printf("two reflections: gain=8/%d delay=0/97 steady=%.3f dB bypass=%u/872\n", weight,
                steady.erle(), skipped);
  }
}

void lowGainPolarity() {
  // At +/-128 Q15, an absolute tolerance of 256 could otherwise admit
  // a complete sign reversal. Exercise both orders of the pair.
  auto source = [](int t) { return t < 0 ? 0 : (noise(t) > 0 ? 28672 : -28672); };
  for (int which : {0, 1}) {
    Echo e{};
    e.arm(true);
    unsigned earlier = 0;
    for (int n = 0; n < 120; ++n) {
      Tdm far{};
      for (unsigned i = 0; i < far.size(); ++i)
        far[i] = int16_t(source(480 * n + int(i / 4)));
      e.reference(far.data(), e.ticket(), n, n * 10);
      for (int h = 0; h < 2; ++h) {
        Mic mic{};
        for (int i = 0; i < 240; ++i) {
          const int t = 480 * n + 240 * h + i;
          const int sign = n >= 32 && h ? -1 : 1;
          mic[i * 2] = mic[i * 2 + 1] =
              int16_t((source(t) * (which ? sign : 1) + source(t - 96) * (which ? 1 : sign)) / 256);
        }
        const auto *out = reduce(e, mic, n * 10 + 5 * h);
        if (n < 32) earlier += out != mic.data();
        if (n > 32 || (n == 32 && h)) CHECK(out == mic.data());
      }
    }
    CHECK(earlier > 0);
  }
}

void nearAndDoubleTalk() {
  Echo e{};
  e.arm(true);
  Energy nearOnly{}, doubleTalk{}, cleanSide{};
  for (unsigned n = 0; n < 180; ++n) {
    const auto far = speaker(n * Echo::output);
    e.reference(far.data(), e.ticket(), n, 10 * n);
    for (unsigned half = 0; half < 2; ++half) {
      const int64_t t = n * Echo::output + half * Echo::input;
      auto mic = echoes(t, {0, 4}, {0, -4});
      for (unsigned i = 0; i < Echo::input; ++i) {
        const int local = nearNoise(t + i, 1);
        if (n < 60)
          mic[2 * i + 1] = int16_t(local);
        else if (n >= 80 && n < 140)
          mic[2 * i + 1] = int16_t(mic[2 * i + 1] + local);
      }
      const auto *out = reduce(e, mic, 10 * n + 5 * half);
      for (unsigned i = 0; i < Echo::input; ++i) {
        cleanSide.add(mic[2 * i], out[2 * i]);
        if (n < 60 || (n >= 80 && n < 140)) {
          CHECK(out[2 * i + 1] == mic[2 * i + 1]);
          (n < 60 ? nearOnly : doubleTalk).add(mic[2 * i + 1], out[2 * i + 1]);
        }
      }
    }
  }
  CHECK(nearOnly.before && nearOnly.before == nearOnly.after);
  CHECK(doubleTalk.before && doubleTalk.before == doubleTalk.after);
  CHECK(cleanSide.erle() > 12.0);
  std::printf("independent channels: near-only=%llu near-dominant double-talk=%llu unchanged samples, "
              "other mic ERLE=%.2f dB\n",
              static_cast<unsigned long long>(nearOnly.count),
              static_cast<unsigned long long>(doubleTalk.count), cleanSide.erle());
}

// Report the weak near source separately. On a mixture dominated by echo,
// a correlation gate may still pass, so a bit-exact near claim is invalid.
void weakNearSource() {
  Echo e{};
  e.arm(true);
  double nn = 0, ee = 0, ne = 0, yn = 0, ye = 0, error = 0;
  uint64_t count = 0, changed = 0;
  for (unsigned n = 0; n < 160; ++n) {
    const auto far = speaker(n * Echo::output);
    e.reference(far.data(), e.ticket(), n, n * 10);
    for (unsigned h = 0; h < 2; ++h) {
      const int64_t at = n * Echo::output + h * Echo::input;
      const auto echo = echoes(at, {0, 8}, {0, -8});
      auto mix = echo;
      for (unsigned i = 0; i < mix.size(); ++i)
        mix[i] = int16_t(echo[i] + nearNoise(at + i / 2, i & 1) / 8);
      const auto *out = reduce(e, mix, 10 * n + 5 * h);
      for (unsigned i = 0; i < mix.size(); ++i) {
        const double x = echo[i], local = mix[i] - x, y = out[i];
        nn += local * local;
        ee += x * x;
        ne += local * x;
        yn += y * local;
        ye += y * x;
        error += (y - local) * (y - local);
        changed += out[i] != mix[i];
        ++count;
      }
    }
  }
  // Fit y = a * echo + b * near over both known independent inputs.
  CHECK(nn * ee > ne * ne && changed && count);
  const double nearGain = (yn * ee - ye * ne) / (nn * ee - ne * ne);
  CHECK(nearGain > 0.90 && nearGain <= 1.02 && error < ee * 0.2);
  std::printf("echo-dominant double-talk: near projection 1.000 -> %.3f "
              "error wrt isolated near RMS %.2f -> %.2f (not ERLE)\n",
              nearGain, std::sqrt(ee / count), std::sqrt(error / count));
}

void transitions() {
  Echo a{}, b{};
  a.arm(true);
  b.arm(true);
  for (unsigned n = 0; n < 64; ++n) {
    const bool quiet = n >= 20 && n < 40;
    auto far = speaker(n * Echo::output);
    if (quiet) far.fill(0);
    a.reference(far.data(), a.ticket(), n, n * 10);
    for (unsigned i = 0; i < Echo::output; ++i) {
      std::rotate(far.begin() + 4 * i, far.begin() + 4 * i + (n % 4), far.begin() + 4 * i + 4);
    }
    b.reference(far.data(), b.ticket(), n, n * 10);
    for (unsigned h = 0; h < 2; ++h) {
      const int64_t t = n * Echo::output + h * Echo::input;
      auto mic = echoes(t, {0, n < 10 ? 8 : -8}, {0, n < 10 ? 4 : 12});
      if (quiet) mic.fill(0);
      const auto *x = reduce(a, mic, n * 10 + h * 5);
      const auto *y = reduce(b, mic, n * 10 + h * 5);
      CHECK(std::equal(x, x + mic.size(), y));
      if (quiet || (n == 10 && !h)) CHECK(x == mic.data());
      if (n == 10 && h) CHECK(x != mic.data());
      if (n == 63 && h) {
        CHECK(x != mic.data());
        a.clearOutput();
        CHECK(std::all_of(x, x + mic.size(), [](int16_t v) { return !v; }));
        b.reset();
        CHECK(std::all_of(y, y + mic.size(), [](int16_t v) { return !v; }));
      }
    }
  }
}

uint64_t cpuNs() {
  timespec ts{};
  CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0);
  return uint64_t(ts.tv_sec) * 1000000000u + uint64_t(ts.tv_nsec);
}

struct Timings {
  std::vector<uint64_t> samples;
  void report(const char *label, unsigned budgetUs) {
    CHECK(!samples.empty());
    std::sort(samples.begin(), samples.end());
    uint64_t total = 0;
    unsigned over = 0;
    for (auto v : samples) {
      total += v;
      over += v > budgetUs * 1000u;
    }
    const auto p99 = samples[(samples.size() * 99 - 1) / 100];
    std::printf("host thread CPU %s: n=%zu avg=%.2f p99=%.2f max=%.2f us "
                "over %u us=%u (informational)\n",
                label, samples.size(), double(total) / samples.size() / 1000., p99 / 1000.,
                samples.back() / 1000., budgetUs, over);
  }
};

void budget() {
  Echo e{};
  e.arm(true);
  Timings refs, locked, search, bypass;
  for (unsigned n = 0; n < 600; ++n) {
    const int64_t base = n * Echo::output;
    const auto far = speaker(base);
    auto start = cpuNs();
    e.reference(far.data(), e.ticket(), n, n * 10);
    const auto cost = cpuNs() - start;
    if (n >= 32) refs.samples.push_back(cost);
    for (unsigned h = 0; h < 2; ++h) {
      auto mic = echoes(base + h * Echo::input);
      if (n >= 300) {
        for (unsigned i = 0; i < Echo::input; ++i)
          for (unsigned ch = 0; ch < 2; ++ch)
            mic[2 * i + ch] = int16_t(nearNoise(base + h * Echo::input + i, ch));
      }
      const auto searches = e.stats.searches;
      start = cpuNs();
      const auto *out = e.reduce(mic.data(), Echo::input, e.ticket(), n * 10 + h * 5);
      const auto elapsed = cpuNs() - start;
      bounded(mic, out);
      if (n < 32) continue;
      if (n < 300) {
        CHECK(out != mic.data());
        locked.samples.push_back(elapsed);
      } else {
        CHECK(out == mic.data());
        if (searches != e.stats.searches)
          search.samples.push_back(elapsed);
        else
          bypass.samples.push_back(elapsed);
      }
    }
  }
  refs.report("TDM4 reference", 10000);
  locked.report("dual mic tracking", 5000);
  search.report("dual mic full search", 5000);
  bypass.report("dual mic bypass", 5000);
}
} // namespace

int main() {
  disabledAndInvalid();
  epochsAndGaps();
  gates();
  isolatedClipAndZeros();
  fullScaleReference();
  pathChange();
  singlePath({0, 8}, {1, -4}, 128);
  singlePath({2, -12}, {3, 10}, 128);
  singlePath({239, 4}, {241, -7}, 128);
  singlePath({480, 16}, {961, -16}, 128);
  singlePath({1729, 7}, {3599, -10}, 3000);
  singlePath({4801, -6}, {7202, 5}, 128);
  singlePath({7712, 8}, {7709, -8}, 128);
  nearAndDoubleTalk();
  weakNearSource();
  twoPathObservation();
  unequalReflections();
  lowGainPolarity();
  transitions();
  budget();
  std::puts("echo reference: synthetic assertions PASS (no device measurement)");
  return 0;
}
