// SPDX-License-Identifier: BSD-2-Clause-Patent
// Per-stage microsecond latency histograms for 4K60 VideoToolbox / Iris 3.0 pipeline diagnosis.
#pragma once
#include <stdint.h>

namespace pianovideo {
namespace timing {

enum class Stage : uint8_t {
  AcceptSubmit = 0,
  SubmitEbd = 1,
  SubmitFbd = 2,
  FbdDirect = 3,
  ReadyAck = 4,
};
constexpr unsigned kStageCount = 5u;
constexpr unsigned kBucketCount = 8u;
constexpr uint32_t kBucketUpperUs[kBucketCount] = {500u, 1000u, 2000u, 4000u, 8000u, 16000u, 33000u, UINT32_MAX};

struct Histogram {
  uint32_t buckets[kBucketCount] = {};
  uint32_t count = 0;
  uint32_t lateCount = 0;
  uint64_t sumUs = 0;
  uint64_t minUs = UINT64_MAX;
  uint64_t maxUs = 0;

  void reset() { *this = Histogram{}; }

  void record(uint64_t deltaUs, uint64_t lateThresholdUs = 16667ull)
  {
    unsigned b = kBucketCount - 1u;
    for (unsigned i = 0; i + 1u < kBucketCount; ++i) {
      if (deltaUs < kBucketUpperUs[i]) {
        b = i;
        break;
      }
    }
    ++buckets[b];
    ++count;
    sumUs += deltaUs;
    if (deltaUs < minUs) minUs = deltaUs;
    if (deltaUs > maxUs) maxUs = deltaUs;
    if (lateThresholdUs && deltaUs > lateThresholdUs) ++lateCount;
  }

  uint64_t avgUs() const { return count ? (sumUs / count) : 0ull; }

  uint32_t p95BucketUpperUs() const
  {
    if (!count) return 0u;
    const uint32_t target = (count * 95u + 99u) / 100u;
    const uint32_t clampedMax = (maxUs > UINT32_MAX) ? UINT32_MAX : uint32_t(maxUs);
    uint32_t acc = 0;
    for (unsigned i = 0; i < kBucketCount; ++i) {
      acc += buckets[i];
      if (acc >= target) return (i + 1u == kBucketCount) ? clampedMax : kBucketUpperUs[i];
    }
    return clampedMax;
  }
};

struct FrameStamps {
  uint64_t token = 0;
  uint64_t acceptUs = 0;
  uint64_t submitUs = 0;
  uint64_t ebdUs = 0;
  uint64_t fbdUs = 0;
  uint64_t directDoneUs = 0;
  uint64_t emitUs = 0;
  bool active = false;
};

struct PipelineTiming {
  static constexpr unsigned kSlots = 8u;
  Histogram stages[kStageCount] = {};
  FrameStamps slots[kSlots] = {};
  uint64_t lateThresholdUs = 16667ull;

  void reset(uint64_t frameBudgetUs = 16667ull)
  {
    for (auto &h : stages) h.reset();
    for (auto &s : slots) s = FrameStamps{};
    lateThresholdUs = frameBudgetUs ? frameBudgetUs : 16667ull;
  }

  FrameStamps *find(uint64_t token)
  {
    for (auto &s : slots)
      if (s.active && s.token == token) return &s;
    return nullptr;
  }

  void onAccept(uint64_t token, uint64_t nowUs)
  {
    if (FrameStamps *existing = find(token)) {
      *existing = FrameStamps{token, nowUs, 0, 0, 0, 0, 0, true};
      return;
    }
    unsigned victim = 0u;
    for (unsigned i = 0; i < kSlots; ++i) {
      if (!slots[i].active) {
        victim = i;
        break;
      }
      if (slots[i].acceptUs < slots[victim].acceptUs) victim = i;
    }
    slots[victim] = FrameStamps{token, nowUs, 0, 0, 0, 0, 0, true};
  }

  void onSubmit(uint64_t token, uint64_t nowUs)
  {
    FrameStamps *s = find(token);
    if (!s) return;
    s->submitUs = nowUs;
    if (s->acceptUs && nowUs >= s->acceptUs)
      stages[unsigned(Stage::AcceptSubmit)].record(nowUs - s->acceptUs, lateThresholdUs);
  }

  void onEbd(uint64_t token, uint64_t nowUs)
  {
    FrameStamps *s = find(token);
    if (!s || s->ebdUs || !s->submitUs) return;
    s->ebdUs = nowUs;
    if (nowUs >= s->submitUs)
      stages[unsigned(Stage::SubmitEbd)].record(nowUs - s->submitUs, lateThresholdUs);
  }

  void onFbd(uint64_t token, uint64_t nowUs)
  {
    FrameStamps *s = find(token);
    if (!s) return;
    s->fbdUs = nowUs;
    if (s->submitUs && nowUs >= s->submitUs)
      stages[unsigned(Stage::SubmitFbd)].record(nowUs - s->submitUs, lateThresholdUs);
  }

  void onDirectOrCopyDone(uint64_t token, uint64_t nowUs)
  {
    FrameStamps *s = find(token);
    if (!s) return;
    s->directDoneUs = nowUs;
    if (s->fbdUs && nowUs >= s->fbdUs)
      stages[unsigned(Stage::FbdDirect)].record(nowUs - s->fbdUs, lateThresholdUs);
  }

  void onEmit(uint64_t token, uint64_t nowUs)
  {
    FrameStamps *s = find(token);
    if (s) s->emitUs = nowUs;
  }

  void onAck(uint64_t token, uint64_t nowUs)
  {
    FrameStamps *s = find(token);
    if (!s) return;
    if (s->emitUs && nowUs >= s->emitUs)
      stages[unsigned(Stage::ReadyAck)].record(nowUs - s->emitUs, lateThresholdUs);
    *s = FrameStamps{};
  }
};

}  // namespace timing
}  // namespace pianovideo
