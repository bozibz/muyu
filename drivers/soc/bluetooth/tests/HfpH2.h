// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline framing and fragmentation fixture only. The kernel forwards
// transparent HCI media unchanged. Codec selection must be supplied separately.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace voice_test {
struct HfpH2 {
  enum class Codec : uint8_t { msbc, lc3 };
  static constexpr unsigned kBytes = 60, kIntervalUs = 7500;
  static constexpr uint8_t kSequence[4] = {0x08, 0x38, 0xc8, 0xf8};
  explicit HfpH2(Codec codec) : codec_(codec) {}
  unsigned audioBytes() const { return codec_ == Codec::msbc ? 57 : 58; }
  unsigned pcmBytes() const { return codec_ == Codec::msbc ? 240 : 480; }
  unsigned frames = 0, discontinuities = 0, rejected = 0, interruptions = 0;
  bool pack(const uint8_t *src, size_t count, uint8_t *dst, size_t room)
  {
    if (!src || !dst || room < kBytes || count != audioBytes() || (codec_ == Codec::msbc && src[0] != 0xad))
      return false;
    dst[0] = 1;
    dst[1] = kSequence[tx_];
    for (unsigned i = 0; i < count; ++i)
      dst[2 + i] = src[i];
    if (codec_ == Codec::msbc) dst[59] = 0;
    tx_ = (tx_ + 1) & 3u;
    return true;
  }
  void gap()
  {
    ++interruptions;
    used_ = 0;
    expected_ = 4;
    for (auto &b : buffer_)
      b = 0;
  }
  bool atBoundary() const { return !used_; }

  // Incremental H2 receiver. Test vectors may split a frame anywhere, or
  // contain several logical frames in one HCI payload. A sequence gap is
  // an observation only, not a count of lost RF packets modulo four.
  template <class Deliver> bool feed(const uint8_t *p, size_t n, Deliver &&deliver)
  {
    if (!p && n) return false;
    while (n--) {
      const uint8_t value = *p++;
      if (!used_ && value != 1) {
        ++rejected;
        continue;
      }
      if (used_ == 1) {
        rx_ = 0;
        while (rx_ < 4 && kSequence[rx_] != value)
          ++rx_;
        if (rx_ == 4) {
          ++rejected;
          used_ = value == 1 ? 1 : 0;
          continue;
        }
      }
      if (used_ == 2 && codec_ == Codec::msbc && value != 0xad) {
        ++rejected;
        used_ = value == 1 ? 1 : 0;
        continue;
      }
      buffer_[used_++] = value;
      if (used_ < kBytes) continue;
      if (expected_ < 4 && rx_ != expected_) ++discontinuities;
      expected_ = (rx_ + 1u) & 3u;
      used_ = 0;
      const bool ok = deliver(static_cast<const uint8_t *>(buffer_ + 2), audioBytes());
      for (auto &b : buffer_)
        b = 0;
      if (!ok) return false;
      ++frames;
    }
    return true;
  }

private:
  Codec codec_;
  uint8_t buffer_[kBytes]{};
  unsigned used_ = 0, tx_ = 0, rx_ = 0, expected_ = 4;
};
} // namespace voice_test
