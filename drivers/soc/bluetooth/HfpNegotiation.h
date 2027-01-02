// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline HFP codec trace checker. One instance per SLC. No RFCOMM, HCI or
// terminal I/O. Input is a single preselected line without CR, LF or NUL.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace sm8750bt {

struct HfpNegotiation {
  enum class Direction : uint8_t { hfToAg, agToHf };
  enum class Codec : uint8_t { none = 0, cvsd = 1, msbc = 2, lc3 = 3 };
  enum class Result : uint8_t { accepted, malformed, outOfOrder, unsupported, timedOut, failed, inactive };

  static constexpr uint32_t kTimeoutMs = 5000;
  static constexpr size_t kMaxLine = 16;
  bool active = false, featuresReady = false;
  uint16_t hfFeatures = 0, agFeatures = 0;
  // Confirmed BAC list. Bit 0 = CVSD, bit 1 = mSBC, bit 2 = LC3-SWB.
  uint8_t advertised = 0;
  Codec proposed = Codec::none, selected = Codec::none;

  void reset() { *this = HfpNegotiation{}; }

  void start(bool allowLc3 = false)
  {
    reset();
    active = true;
    lc3Allowed_ = allowLc3;
  }

  bool pending() const { return active && stage_ != Stage::idle; }

  bool mutuallySupported() const
  {
    return active && featuresReady && (hfFeatures & (1u << 7)) && (agFeatures & (1u << 9));
  }

  // The baseline is not proof of a codec selection or of an audio link.
  Codec effective() const
  {
    if (!active || !featuresReady) return Codec::none;
    return selected == Codec::none ? Codec::cvsd : selected;
  }

  bool expire(uint32_t nowMs)
  {
    if (!pending() || nowMs - started_ < kTimeoutMs) return false;
    cancel();
    return true;
  }

  Result feed(Direction direction, const char *line, size_t length, uint32_t nowMs)
  {
    if (!active) return Result::inactive;
    if (expire(nowMs)) return Result::timedOut;
    if (!line || !length || length > kMaxLine) return reject(Result::malformed);
    const bool hf = direction == Direction::hfToAg;
    if (!hf && direction != Direction::agToHf) return reject(Result::malformed);
    Line in{line, length};

    if (in.exact("OK") || in.exact("ERROR")) {
      if (hf || stage_ == Stage::idle) return reject(Result::outOfOrder);
      if (in.exact("ERROR")) return reject(Result::failed);
      switch (stage_) {
      case Stage::featuresOk:
        featuresReady = true;
        break;
      case Stage::listOk:
        advertised = pendingList_;
        if (selected != Codec::none && !(advertised & bit(selected))) selected = Codec::none;
        break;
      case Stage::requestOk:
        stage_ = Stage::offer;
        return Result::accepted;
      case Stage::selectionOk:
        selected = proposed;
        break;
      default:
        return reject(Result::outOfOrder);
      }
      cancel();
      return Result::accepted;
    }

    // Feature exchange belongs to this SLC only. A new connection must
    // explicitly start a fresh trace, never silently restart a live one.
    if (in.consume("AT+BRSF=")) {
      if (!hf || featuresReady || stage_ != Stage::idle) return reject(Result::outOfOrder);
      if (!in.feature(hfFeatures)) return reject(Result::malformed);
      stage_ = Stage::agFeatures;
      started_ = nowMs;
      return Result::accepted;
    }
    if (in.consume("+BRSF:")) {
      if (hf || stage_ != Stage::agFeatures) return reject(Result::outOfOrder);
      in.consume(" ");
      if (!in.feature(agFeatures)) return reject(Result::malformed);
      stage_ = Stage::featuresOk;
      return Result::accepted;
    }

    if (in.consume("AT+BAC=")) {
      if (!hf || !featuresReady ||
          (stage_ != Stage::idle && stage_ != Stage::reply && stage_ != Stage::offer))
        return reject(Result::outOfOrder);
      if (!mutuallySupported()) return reject(Result::unsupported);
      uint8_t mask = 0;
      for (;;) {
        Codec id{};
        const auto r = in.codec(id);
        if (r != Result::accepted) return reject(r);
        if (mask & bit(id)) return reject(Result::malformed);
        mask |= bit(id);
        if (!in.left) break;
        if (!in.consume(",")) return reject(Result::malformed);
      }
      if (!(mask & bit(Codec::cvsd))) return reject(Result::unsupported);
      // HF may replace an unsuitable proposal with an updated codec list.
      proposed = Codec::none;
      pendingList_ = mask;
      stage_ = Stage::listOk;
      started_ = nowMs;
      return Result::accepted;
    }

    if (in.exact("AT+BCC")) {
      if (!hf || !featuresReady || stage_ != Stage::idle) return reject(Result::outOfOrder);
      if (!mutuallySupported()) return reject(Result::unsupported);
      if (!advertised) return reject(Result::outOfOrder);
      stage_ = Stage::requestOk;
      started_ = nowMs;
      return Result::accepted;
    }

    const bool offer = in.consume("+BCS:");
    if (offer || in.consume("AT+BCS=")) {
      if (hf == offer || !featuresReady) return reject(Result::outOfOrder);
      if (!mutuallySupported()) return reject(Result::unsupported);
      if (!advertised || (offer ? (stage_ != Stage::idle && stage_ != Stage::offer) : stage_ != Stage::reply))
        return reject(Result::outOfOrder);
      if (offer) in.consume(" ");
      Codec id{};
      const auto r = in.codec(id);
      if (r != Result::accepted) return reject(r);
      if (in.left) return reject(Result::malformed);
      if (!(advertised & bit(id)) || (id == Codec::lc3 && !lc3Allowed_)) return reject(Result::unsupported);
      if (offer) {
        proposed = id;
        stage_ = Stage::reply;
        started_ = nowMs;
      } else {
        if (id != proposed) return reject(Result::outOfOrder);
        stage_ = Stage::selectionOk;
      }
      return Result::accepted;
    }
    return reject(Result::malformed);
  }

private:
  enum class Stage : uint8_t { idle, agFeatures, featuresOk, listOk, requestOk, offer, reply, selectionOk };
  Stage stage_ = Stage::idle;
  bool lc3Allowed_ = false;
  uint8_t pendingList_ = 0;
  uint32_t started_ = 0;

  static constexpr uint8_t bit(Codec c) { return c == Codec::none ? 0 : uint8_t(1u << (unsigned(c) - 1u)); }

  void cancel()
  {
    if (!featuresReady) hfFeatures = agFeatures = 0;
    stage_ = Stage::idle;
    proposed = Codec::none;
    pendingList_ = 0;
    started_ = 0;
  }

  Result reject(Result reason)
  {
    cancel();
    return reason;
  }

  // Byte ranges only. No parsing of arbitrary AT arguments or logging.
  struct Line {
    const char *p;
    size_t left;
    template <size_t N> bool consume(const char (&literal)[N])
    {
      if (left < N - 1) return false;
      for (size_t i = 0; i < N - 1; ++i)
        if (p[i] != literal[i]) return false;
      p += N - 1;
      left -= N - 1;
      return true;
    }
    template <size_t N> bool exact(const char (&literal)[N]) const
    {
      Line copy = *this;
      return copy.left == N - 1 && copy.consume(literal);
    }
    bool feature(uint16_t &value) const
    {
      if (!left || left > 5) return false;
      uint32_t n = 0;
      for (size_t i = 0; i < left; ++i) {
        if (p[i] < '0' || p[i] > '9') return false;
        n = 10u * n + unsigned(p[i] - '0');
      }
      if (n > UINT16_MAX) return false;
      value = uint16_t(n);
      return true;
    }
    Result codec(Codec &out)
    {
      if (!left || *p < '0' || *p > '9') return Result::malformed;
      if (*p < '1' || *p > '3') return Result::unsupported;
      out = Codec(*p++ - '0');
      --left;
      return Result::accepted;
    }
  };
};

} // namespace sm8750bt
