// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional, bounded, sparse echo reducer for the denoised mic tap.
// The GLINK worker owns all signal state. Only the gate can change from
// another thread, serialized by the audio lock. No PCM in diagnostics.
#pragma once
#include <stdint.h>

namespace muyuaudio {
class EchoReference {
 public:
  static constexpr unsigned input = 240, output = 480; // 5 and 10 ms at 48 kHz
  static constexpr unsigned ring = 8192, stride = 4;
  static constexpr unsigned threshold = 26214; // squared correlation >~0.80
  static constexpr unsigned freshMs = 40;
  // Q15 fractions of centered mic energy explained by the model.
  static constexpr unsigned pairMin = 30802;       // 94%
  static constexpr unsigned reflectionMin = 31949; // 97.5%
  static constexpr unsigned fractionalMin = 32113; // 98%
  static constexpr unsigned cleanPath = 32440;     // 99%
  static_assert(!(ring & (ring - 1)) && !(input % stride) && !(output % stride));
  struct Stats {
    uint64_t referenceFrames = 0, captureFrames = 0, reducedFrames = 0;
    uint64_t resets = 0, unavailable = 0, searches = 0, bypassed = 0;
  } stats;

  // Separate, non-DMA memory. The control thread attaches it before
  // publishing the first enabled ticket. Only the worker can detach it
  // after disabling the gate and draining callbacks on final shutdown.
  struct Signal {
    int16_t far[ring], coarse[ring / stride + input / stride];
  };
  struct Storage {
    Signal feed[3]; // common signal, TDM slot 0, TDM slot 1
    int16_t result[input * 2];
  };
  static_assert(sizeof(Storage) <= 64 * 1024);
  bool hasStorage() const { return memory_ != nullptr; }
  bool attach(Storage *s) {
    if (!s || memory_) return false;
    memory_ = s;
    return true;
  }
  Storage *detach() {
    if (ticket() & 1u) return nullptr;
    service();
    auto *retired = memory_;
    memory_ = nullptr;
    return retired;
  }

  uint32_t ticket() const { return __atomic_load_n(&control_, __ATOMIC_ACQUIRE); }
  void arm(bool active, bool renew = false) {
    if (active && !memory_) return;
    const auto old = ticket();
    if (!renew && bool(old & 1u) == active) return;
    __atomic_store_n(&control_, ((old + 2u) & ~1u) | uint32_t(active), __ATOMIC_RELEASE);
  }
  void service() {
    const auto now = ticket();
    if (generation_ != now) {
      reset();
      generation_ = now;
    }
  }
  void clearOutput() {
    if (haveOutput_) {
      for (auto &v : memory_->result)
        v = 0;
      haveOutput_ = false;
    }
  }
  void forgetCapture() {
    for (auto &t : track_)
      t = {};
    haveInput_ = false;
  }
  // A mic return can precede the WRITE_DONE covering its samples. Only
  // defer a period if a prior match predicts an as-yet unconfirmed span.
  bool needsNextReference(uint32_t generation, uint32_t ms) const {
    if (generation != generation_ || !(generation & 1u) || !written_ || ms - lastOutputMs_ > 10u)
      return false;
    for (const auto &t : track_) {
      if (t.ready && (t.next + input > written_ || (t.otherGain && t.nextOther + input > written_)))
        return true;
    }
    return false;
  }
  void reset() {
    if (written_) {
      for (auto &feed : memory_->feed) {
        for (auto &v : feed.far)
          v = 0;
        for (auto &v : feed.coarse)
          v = 0;
      }
      ++stats.resets;
    }
    clearOutput();
    forgetCapture();
    written_ = lastStereo_ = 0;
    lastOutputMs_ = lastInputMs_ = sequence_ = 0;
  }

  // Only returned, correctly ticketed, full post-fader TDM periods.
  // Slots 0 and 1 carry opposite stereo sides in all four board rotations.
  // Prefer the common signal. Keep the two sides for asymmetric leakage.
  void reference(const int16_t *tdm, uint32_t generation, uint32_t sequence, uint32_t ms) {
    service();
    if (!(generation_ & 1u) || generation != generation_) return;
    if (!tdm) {
      reset();
      return;
    }
    if (written_ && (ms - lastOutputMs_ > freshMs || sequence - sequence_ != 1u)) reset();
    lastOutputMs_ = ms;
    sequence_ = sequence;
    for (unsigned i = 0; i < output; i += stride) {
      int32_t sums[3]{};
      for (unsigned j = 0; j < stride; ++j) {
        const auto *p = tdm + 4 * (i + j);
        const auto common = int16_t((int32_t(p[0]) + p[1] + p[2] + p[3]) / 4);
        const int16_t values[] = {common, p[0], p[1]};
        if (common && p[0] != p[1]) lastStereo_ = written_ + i + j + 1;
        for (unsigned k = 0; k < 3; ++k) {
          memory_->feed[k].far[index(written_ + i + j)] = values[k];
          sums[k] += values[k];
        }
      }
      // Mirror one coarse window to keep every search window contiguous.
      // Quantize once. The signed division is equivalent to dividing a
      // group average by 16, with truncation towards zero.
      const unsigned pos = index(written_ + i) / stride;
      for (unsigned k = 0; k < 3; ++k) {
        const auto value = int16_t(sums[k] / int32_t(stride * 16));
        auto *ref = memory_->feed[k].coarse;
        ref[pos] = value;
        if (pos < input / stride) ref[pos + ring / stride] = value;
      }
    }
    written_ += output;
    stats.referenceFrames += output;
  }

  const int16_t *reduce(const int16_t *stereo, unsigned n, uint32_t generation, uint32_t ms) {
    service();
    clearOutput();
    if (!(generation_ & 1u) || generation != generation_) return stereo;
    if (!stereo || n != input || !written_ || ms - lastOutputMs_ > freshMs) {
      ++stats.unavailable;
      reset();
      return stereo;
    }
    if (haveInput_ && ms - lastInputMs_ > freshMs) forgetCapture();
    haveInput_ = true;
    lastInputMs_ = ms;
    bool applied = false;
    for (unsigned ch = 0; ch < 2; ++ch) {
      auto &track = track_[ch];
      const auto *src = stereo + ch;
      const auto hit = locate(src, track, memory_->result + ch);
      // Consecutive matches must progress by one mic period and agree
      // on polarity and gain. An ambiguous or changing path bypasses.
      // Adjacent, same-polarity taps are one fractional delay. Test its
      // combined gain so a slow clock slip across a sample boundary does
      // not look like a reflector repeatedly appearing and disappearing.
      const bool interpolated = hit.otherGain && hit.feed == hit.second && hit.other == hit.at + 1;
      const uint64_t at = interpolated && mag(hit.otherGain) > mag(hit.gain) ? hit.other : hit.at;
      const int32_t gain = hit.gain + (interpolated ? hit.otherGain : 0);
      const int32_t otherGain = interpolated ? 0 : hit.otherGain;
      const int32_t tolerance = mag(track.gain) / 4 + 256;
      const bool stable =
          hit.score >= threshold && track.ready && hit.feed == track.feed && at + 2 >= track.next &&
          at <= track.next + 2 && ((gain < 0) == (track.gain < 0)) && mag(gain - track.gain) <= tolerance &&
          bool(otherGain) == bool(track.otherGain) &&
          (!otherGain || (hit.second == track.second && (otherGain < 0) == (track.otherGain < 0) &&
                          hit.other + 2 >= track.nextOther && hit.other <= track.nextOther + 2 &&
                          mag(otherGain - track.otherGain) <= mag(track.otherGain) / 4 + 256));
      if (hit.score >= threshold) {
        track.ready = true;
        track.feed = hit.feed;
        track.second = otherGain ? hit.second : 0;
        track.next = at + input;
        track.gain = gain;
        track.nextOther = otherGain ? hit.other + input : 0;
        track.otherGain = otherGain;
        track.skip = 0;
      } else
        track.ready = false;
      if (stable) {
        applied = true;
        subtract(src, memory_->result + ch, hit, track.applied, track.cluster);
      } else {
        for (unsigned i = 0; i < input; ++i)
          memory_->result[2 * i + ch] = src[2 * i];
      }
      track.applied = stable;
    }
    haveOutput_ = true;
    if (generation != ticket()) {
      service();
      return stereo;
    }
    stats.captureFrames += n;
    if (applied)
      stats.reducedFrames += n;
    else
      ++stats.bypassed;
    return applied ? memory_->result : stereo;
  }

 private:
  struct Match {
    uint64_t at = 0;
    uint32_t score = 0;
    int32_t gain = 0, otherGain = 0;
    uint64_t other = 0;
    unsigned feed = 0, second = 0;
  };
  // Additional, separated copies of the common reference may be present
  // in a room. Bounded matching pursuit, followed by a small coordinate
  // solve. Never run this fit on an uncorrelated first candidate.
  struct SparseFit {
    static constexpr unsigned limit = 5;
    struct Tap {
      uint64_t at = 0;
      int32_t gain = 0, dc = 0;
    };
    Tap path[limit]{};
    unsigned n = 0;
    uint32_t score = 0;
    bool insert(uint64_t at) {
      if (n >= limit) return false;
      for (unsigned i = 0; i < n; ++i) {
        const auto other = path[i].at;
        if (at + 8 > other && other + 8 > at) return false;
      }
      unsigned i = n++;
      while (i && at < path[i - 1].at) {
        path[i] = path[i - 1];
        --i;
      }
      path[i] = {at, 0, 0};
      return true;
    }
    int32_t sample(const Signal &signal, unsigned j, unsigned i) const {
      return signal.far[index(path[j].at + i)];
    }
    int64_t prediction(const Signal &signal, unsigned i) const {
      int64_t value = 0;
      for (unsigned j = 0; j < n; ++j)
        value += int64_t(sample(signal, j, i) - path[j].dc) * path[j].gain;
      return value;
    }
    bool solve(const Signal &signal, const int16_t *mic) {
      int64_t cov[limit][limit]{}, corr[limit]{}, sum[limit]{}, ySum = 0, energy = 0;
      for (unsigned i = 0; i < input; ++i) {
        const int y = mic[2 * i] / 16;
        int x[limit]{};
        energy += y * y;
        ySum += y;
        for (unsigned j = 0; j < n; ++j) {
          x[j] = sample(signal, j, i) / 16;
          sum[j] += x[j];
          corr[j] += x[j] * y;
          for (unsigned k = 0; k <= j; ++k)
            cov[j][k] += x[j] * x[k];
        }
      }
      energy -= ySum * ySum / input;
      if (energy < 16 * int(input)) return false;
      for (unsigned j = 0; j < n; ++j) {
        corr[j] -= sum[j] * ySum / input;
        path[j].dc = int32_t(sum[j] * 16 / input);
        for (unsigned k = 0; k <= j; ++k) {
          cov[j][k] -= sum[j] * sum[k] / input;
          cov[k][j] = cov[j][k];
        }
        if (cov[j][j] < 64 * int(input)) return false;
        for (unsigned k = 0; k < j; ++k) {
          if (cov[j][k] * cov[j][k] > cov[j][j] * cov[k][k] / 4) return false;
        }
      }
      // Products stay within 31+16 bits; cap each coordinate before reuse.
      for (unsigned pass = 0; pass < 5; ++pass)
        for (unsigned j = 0; j < n; ++j) {
          int64_t num = corr[j] * 32768;
          for (unsigned k = 0; k < n; ++k)
            if (j != k) num -= cov[j][k] * path[k].gain;
          const auto value = num / cov[j][j];
          if (value < -32768 || value > 32768) return false;
          path[j].gain = int32_t(value);
        }
      int total = 0, peak = 0;
      for (unsigned j = 0; j < n; ++j) {
        int g = mag(path[j].gain);
        total += g;
        if (g > peak) peak = g;
      }
      if (total > 33024 || !peak) return false;
      for (unsigned j = 0; j < n; ++j)
        if (mag(path[j].gain) * 12 < peak) return false;
      int64_t residual = 0;
      // Evaluate actual residual rather than inferring confidence from the
      // normal equations after a bounded number of iterations.
      for (unsigned i = 0; i < input; ++i) {
        const auto y = int64_t(mic[2 * i]) / 16 - ySum / input;
        const auto diff = y - prediction(signal, i) / (16 * 32768);
        residual += diff * diff;
      }
      score = residual < energy ? uint32_t(32768 - (32768 * residual) / energy) : 0;
      return true;
    }
    bool agrees(const SparseFit &prior) const {
      if (prior.n != n || n < 3) return false;
      for (unsigned j = 0; j < n; ++j) {
        const int32_t a = path[j].gain, b = prior.path[j].gain;
        if ((a < 0) != (b < 0) || mag(a - b) > mag(b) / 4 + 128) return false;
      }
      return true;
    }
    Match outer() const { return {path[0].at, score, path[0].gain, path[n - 1].gain, path[n - 1].at}; }
  };
  struct Track {
    SparseFit cluster;
    uint64_t next = 0;
    uint64_t nextOther = 0;
    int32_t gain = 0, otherGain = 0;
    unsigned skip = 0, review = 0;
    unsigned feed = 0, second = 0;
    bool ready = false, applied = false;
  } track_[2]{};
  Storage *memory_ = nullptr;
  uint32_t control_ = 0, generation_ = 0, lastOutputMs_ = 0, lastInputMs_ = 0, sequence_ = 0;
  bool haveInput_ = false, haveOutput_ = false;
  uint64_t written_ = 0, lastStereo_ = 0;
  static unsigned index(uint64_t n) { return unsigned(n) & (ring - 1u); }
  static int32_t mag(int32_t v) { return v < 0 ? -v : v; }

  // With 12-bit samples and n<=240 each centered energy is at most
  // 240*2048^2. Their product fits a signed 64-bit accumulator.
  static Match correlation(uint64_t at, unsigned k, int n, int64_t xx, int64_t yy, int64_t xy) {
    if (xx < n * 64 || yy < n * 16 || !xy) return {};
    const int64_t ratio = (xy * xy) / (1 + (xx * yy >> 15));
    const auto g = (xy * 32768) / xx;
    if (g < -32768 || g > 32768) return {};
    return {at, uint32_t(ratio > 32768 ? 32768 : ratio), int32_t(g), 0, 0, k, 0};
  }
  Match score(const int16_t *mic, uint64_t at, unsigned k) const {
    constexpr int n = input;
    int64_t sx = 0, sy = 0, xx = 0, yy = 0, xy = 0;
    for (int i = 0; i < n; ++i) {
      const int x = memory_->feed[k].far[index(at + i)] / 16;
      const int y = mic[2 * i] / 16;
      sx += x;
      sy += y;
      xx += x * x;
      yy += y * y;
      xy += x * y;
    }
    xx -= sx * sx / n;
    yy -= sy * sy / n;
    xy -= sx * sy / n;
    return correlation(at, k, n, xx, yy, xy);
  }
  Match fine(const int16_t *src, uint64_t pos, unsigned radius, unsigned k) const {
    const uint64_t first = written_ > ring ? written_ - ring : 0;
    const uint64_t last = written_ - input;
    uint64_t start = pos >= radius ? pos - radius : 0;
    if (start < first) start = first;
    Match best;
    for (uint64_t at = start; at <= last && at <= pos + radius; ++at) {
      const auto m = score(src, at, k);
      if (m.score > best.score) best = m;
    }
    return best;
  }
  // Joint least squares. Accept independent stereo sides or separated
  // reflections. Neighboring samples of the same reference must have
  // like-signed gains and pass a stricter fractional-delay test.
  Match pair(const int16_t *mic, uint64_t first, unsigned feed, uint64_t second, unsigned other) const {
    const bool forward = first < second || (first == second && feed < other);
    const auto a = forward ? first : second, b = forward ? second : first;
    const auto k = forward ? feed : other, l = forward ? other : feed;
    const bool neighbor = k == l && b - a == 1;
    if ((!neighbor && b - a < 8 && (k == l || !k || !l)) || (written_ > ring && a < written_ - ring) ||
        b > written_ - input)
      return {};
    int64_t sx = 0, sy = 0, sz = 0, xx = 0, yy = 0, zz = 0, xz = 0, xy = 0, zy = 0;
    for (unsigned i = 0; i < input; ++i) {
      const int x = memory_->feed[k].far[index(a + i)] / 16, z = memory_->feed[l].far[index(b + i)] / 16,
                y = mic[2 * i] / 16;
      sx += x;
      sy += y;
      sz += z;
      xx += x * x;
      yy += y * y;
      zz += z * z;
      xz += x * z;
      xy += x * y;
      zy += z * y;
    }
    xx -= sx * sx / input;
    yy -= sy * sy / input;
    zz -= sz * sz / input;
    xz -= sx * sz / input;
    xy -= sx * sy / input;
    zy -= sz * sy / input;
    const int64_t det = xx * zz - xz * xz;
    if (det <= xx * zz / (neighbor ? 5 : 2) || yy < int64_t(input * 16) || xx < int64_t(input * 64) ||
        zz < int64_t(input * 64))
      return {};
    // Scale the denominator first to avoid shifting 60-bit products.
    const int64_t divisor = (det + 32767) / 32768;
    const int64_t one = (xy * zz - zy * xz) / divisor, two = (zy * xx - xy * xz) / divisor;
    if (one < -32768 || one > 32768 || two < -32768 || two > 32768 || !one || !two ||
        mag(int32_t(one)) + mag(int32_t(two)) > 33024)
      return {};
    const int64_t confidence = (one * xy + two * zy) / yy;
    if (neighbor && ((one < 0) != (two < 0) || confidence < fractionalMin)) return {};
    if (confidence < pairMin) return {}; // >94% explained energy for a second path
    const int64_t xOnly = (xy * xy) / (1 + (xx * yy >> 15)), zOnly = (zy * zy) / (1 + (zz * yy >> 15));
    const int64_t single = xOnly > zOnly ? xOnly : zOnly;
    // Reject a weak second fit to uncorrelated near-end energy.
    if (confidence - single < 160 || 5 * (confidence - single) < 3 * (32768 - single)) return {};
    return {a, uint32_t(confidence > 32768 ? 32768 : confidence), int32_t(one), int32_t(two), b, k, l};
  }

  Match searchFeed(const int16_t *src, unsigned ref) const {
    constexpr unsigned n = input / stride, count = 8;
    static_assert(n * 2048u * 2048u < 0x7fffffffu);
    int16_t mic[n]{};
    int32_t sy = 0, yy = 0;
    for (unsigned i = 0; i < n; ++i) {
      int sum = 0;
      for (unsigned j = 0; j < stride; ++j)
        sum += src[2 * (i * stride + j)];
      const int y = sum / int32_t(stride * 16);
      mic[i] = int16_t(y);
      sy += y;
      yy += y * y;
    }
    yy -= int32_t(int64_t(sy) * sy / int(n));
    if (yy < int(n * 16)) return {};
    const auto first = written_ > ring ? written_ - ring : 0;
    const auto *samples = memory_->feed[ref].coarse;
    const auto *start = samples + index(first) / stride;
    int32_t sx = 0, xx = 0;
    for (unsigned i = 0; i < n; ++i) {
      sx += start[i];
      xx += start[i] * start[i];
    }
    Match peaks[count]{};
    for (uint64_t at = first; at + input <= written_; at += stride) {
      const auto *x = samples + index(at) / stride;
      int32_t dot = 0;
      for (unsigned i = 0; i < n; ++i)
        dot += x[i] * mic[i];
      const auto m =
          correlation(at, ref, int(n), xx - int64_t(sx) * sx / int(n), yy, dot - int64_t(sx) * sy / int(n));
      if (at + input + stride <= written_) {
        sx += x[n] - x[0];
        xx += x[n] * x[n] - x[0] * x[0];
      }
      if (m.score <= peaks[count - 1].score) continue;
      unsigned k = count - 1;
      while (k && peaks[k - 1].score < m.score) {
        peaks[k] = peaks[k - 1];
        --k;
      }
      peaks[k] = m;
    }
    Match best;
    for (unsigned k = 0; k < count && peaks[k].score; ++k) {
      const auto m = fine(src, peaks[k].at, stride, ref);
      if (m.score > best.score) best = m;
      if (best.score > cleanPath) break;
    }
    return best;
  }

  Match search(const int16_t *src) const {
    auto best = searchFeed(src, 0);
    if (lastStereo_ && written_ - lastStereo_ < ring && best.score <= cleanPath) {
      for (unsigned k = 1; k <= 2; ++k) {
        const auto candidate = searchFeed(src, k);
        if (candidate.score > best.score + 256) best = candidate;
      }
    }
    return best;
  }

  Match interpolate(const int16_t *src, Match m) const {
    if (m.otherGain || m.score < 12000 || m.score > 32608) return m;
    auto best = m;
    for (unsigned j = 0; j < 2; ++j) {
      if (!j && !m.at) continue;
      const auto adjacent = pair(src, m.at, m.feed, j ? m.at + 1 : m.at - 1, m.feed);
      if (adjacent.score > best.score) best = adjacent;
    }
    return best;
  }

  Match fitReflections(const int16_t *src, Track &track, int16_t *scratch, Match first, Match second) {
    SparseFit candidate;
    const auto &signal = memory_->feed[0];
    if (!candidate.insert(first.at) || !candidate.insert(second.at) || !candidate.solve(signal, src))
      return {};
    // Acquire with margin. Stopping at the tracking floor can lock
    // four of five paths and then drop the fit on each louder reflection.
    while (candidate.n < SparseFit::limit && candidate.score < cleanPath) {
      for (unsigned i = 0; i < input; ++i) {
        const int32_t r = src[2 * i] - int32_t(candidate.prediction(signal, i) / 32768);
        scratch[2 * i] = int16_t(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
      }
      ++stats.searches;
      auto next = searchFeed(scratch, 0);
      if (next.score < 8192 || !candidate.insert(next.at) || !candidate.solve(signal, src)) return {};
    }
    if (candidate.n < 3 || candidate.score < cleanPath || candidate.score <= first.score) return {};
    track.ready = false;
    track.cluster = candidate;
    return candidate.outer();
  }

  Match locate(const int16_t *src, Track &track, int16_t *scratch) {
    for (unsigned i = 0; i < input; ++i) {
      if (mag(src[2 * i]) >= 32000) {
        track.cluster = {};
        track.skip = 2;
        return {};
      }
    }
    Match best;
    if (track.cluster.n) {
      auto next = track.cluster;
      for (unsigned j = 0; j < next.n; ++j)
        next.path[j].at += input;
      if ((written_ <= ring || next.path[0].at >= written_ - ring) &&
          next.path[next.n - 1].at + input <= written_ && next.solve(memory_->feed[0], src) &&
          next.score >= reflectionMin && next.agrees(track.cluster)) {
        track.cluster = next;
        return next.outer();
      }
      track.cluster = {};
      return {};
    }
    if (track.ready) {
      auto m = track.otherGain ? pair(src, track.next, track.feed, track.nextOther, track.second)
                               : fine(src, track.next, 2, track.feed);
      if (track.otherGain && !m.score) {
        const auto a = fine(src, track.next, 2, track.feed),
                   b = fine(src, track.nextOther, 2, track.second);
        if (a.score && b.score) m = pair(src, a.at, a.feed, b.at, b.feed);
      }
      m = interpolate(src, m);
      if (m.score < threshold) {
        track.skip = 1;
        return {};
      }
      // A reflection may start after the direct path has already locked.
      // Revisit a partially explained single path at most once per 40 ms.
      if (m.otherGain || m.score > cleanPath || (++track.review & 7u) != 1u) return m;
      best = m;
    } else {
      if (track.skip) {
        --track.skip;
        return {};
      }
      ++stats.searches;
      best = interpolate(src, search(src));
      if (best.otherGain) return best;
    }
    if (best.score >= 8192 && best.score <= cleanPath) {
      // Search the residual, where a reflection can be visible even if
      // its own correlation with the original mic would be below 0.125.
      // The two gains are then fitted jointly against the ORIGINAL mic.
      // Borrow only this channel of the worker's unpublished output.
      const int scale = mag(best.gain) <= 1024 ? 4 : 1;
      for (unsigned i = 0; i < input; ++i) {
        const int32_t r = scale * (src[2 * i] - int32_t(memory_->feed[best.feed].far[index(best.at + i)]) *
                                                    best.gain / 32768);
        scratch[2 * i] = int16_t(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
      }
      ++stats.searches;
      const auto other = search(scratch);
      if (other.score >= 16384) {
        const auto combo = pair(src, best.at, best.feed, other.at, other.feed);
        if (combo.score > best.score) best = combo;
      }
      if (!best.otherGain && !best.feed && !other.feed && other.score >= 8192 && best.score < 31000) {
        const auto multi = fitReflections(src, track, scratch, best, other);
        if (multi.score) return multi;
      }
    }
    if (best.score < threshold) track.skip = 3;
    return best;
  }

  // Remove at most 7/8 of the correlated AC component. Project the
  // output onto [0,input] (or [input,0] when negative). A silent mic
  // cannot acquire output from this reference; polarity is preserved.
  void subtract(const int16_t *src, int16_t *dst, const Match &hit, bool sustained,
                const SparseFit &cluster) const {
    int32_t dc = 0, otherDc = 0;
    if (!cluster.n) {
      for (unsigned i = 0; i < input; ++i) {
        dc += memory_->feed[hit.feed].far[index(hit.at + i)];
        if (hit.otherGain) otherDc += memory_->feed[hit.second].far[index(hit.other + i)];
      }
      dc /= int32_t(input);
      otherDc /= int32_t(input);
    }
    // Back off as unexplained near-end energy grows.
    const int32_t residual = hit.score < 32730 ? 32730 - int32_t(hit.score) : 0;
    const int32_t amount = 28672 - (residual > 768 ? 12288 : residual * 16);
    for (unsigned i = 0; i < input; ++i) {
      const int32_t raw = src[2 * i];
      int64_t estimate;
      if (cluster.n) {
        estimate = cluster.prediction(memory_->feed[0], i);
      } else {
        estimate = int64_t(memory_->feed[hit.feed].far[index(hit.at + i)] - dc) * hit.gain;
        if (hit.otherGain)
          estimate +=
              int64_t(memory_->feed[hit.second].far[index(hit.other + i)] - otherDc) * hit.otherGain;
      }
      const unsigned ramp = sustained || i >= 31 ? 32u : i + 1u;
      const int32_t y = raw - int32_t(estimate * amount * int64_t(ramp) / (int64_t{1} << 35));
      dst[2 * i] = int16_t(raw >= 0 ? (y < 0 ? 0 : y > raw ? raw : y) : (y > 0 ? 0 : y < raw ? raw : y));
    }
  }
};
static_assert(sizeof(EchoReference) <= 512);
} // namespace muyuaudio
