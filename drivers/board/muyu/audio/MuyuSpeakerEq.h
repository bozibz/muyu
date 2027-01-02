// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 xiaomipad7pro-macos contributors.
//
// Clean-room 7-band Q5.27 software biquad speaker EQ for Xiaomi Pad 7 Pro (muyu)
// built-in quad-speaker output (48 kHz interleaved S16 stereo), referencing the
// BSD-2-Clause-Patent ShengStockFallbackEq.h architecture:
//   - 7 cascaded Transposed Direct Form II biquads in Q5.27 fixed point
//   - -2.16 dB pre-gain on the original curve, -0.25 dB on the O81 candidate
//   - Saturation-safe bounded Q16 internal arithmetic (guaranteed UB-free int64_t)
//   - Anti-denormal / fixed-point limit-cycle flush on quiescent stages
//   - Transparent asymptotic soft-clipper above -1.16 dBFS (knee 28672, headroom 4095)
//   - Strictly opt-in (`muyu-audio-eq=1`, default `0` = bit-exact bypass)
#ifndef MUYU_AUDIO_SPEAKER_EQ_H
#define MUYU_AUDIO_SPEAKER_EQ_H

#include <stddef.h>
#include <stdint.h>

namespace muyuaudio {

constexpr unsigned kSpeakerEqStages = 7u;
constexpr unsigned kSpeakerEqQShift = 27u;
constexpr int64_t kSpeakerEqPreGainQ15 = 25566LL;         // round(10^(-2.16/20) * 32768)
constexpr int64_t kSpeakerEqSoftClipKnee = 28672LL;      // -1.16 dBFS
constexpr int64_t kSpeakerEqSoftClipHeadroom = 4095LL;   // 32767 - 28672
// Internal Q16 bound (4x full-scale S16). With |coeff| < 2^28, |c*x| < 2^61 so
// sum of two products stays strictly < 2^62 < INT64_MAX — zero overflow UB.
constexpr int64_t kSpeakerEqStateLimit = (1LL << 33);
// Anti-denormal / integer limit-cycle flush threshold (~0.004 LSB in Q16, ~-138 dBFS).
constexpr int64_t kSpeakerEqDenormalFloor = 256LL;

struct SpeakerBiquadQ27 {
  int32_t b0;
  int32_t b1;
  int32_t b2;
  int32_t ma1;  // -a1
  int32_t ma2;  // -a2
};

// 48 kHz 7-stage Q5.27 speaker compensation fit (BSD-2-P reference table).
inline constexpr SpeakerBiquadQ27 kSpeakerEqStagesTable[kSpeakerEqStages] = {
    { 133699076, -267398152,  133699076,  267396132, -133182445},  // HP   42 Hz  0.0 dB Q=0.71
    { 134517870, -265150748,  130733088,  265150748, -131033231},  // PK  210 Hz +1.5 dB Q=1.05
    { 130837764, -254640066,  124348676,  254640066, -120968712},  // PK  500 Hz -6.2 dB Q=0.90
    { 138808099, -230535313,  102100665,  230535313, -106691036},  // PK 2250 Hz +2.5 dB Q=1.10
    { 130433312, -193827722,  106651152,  193827722, -102866736},  // PK 4688 Hz -2.4 dB Q=2.50
    { 119062578,  -78000018,   84761292,   78000018,  -69606142},  // PK 9000 Hz -5.5 dB Q=2.00
    {  77894100,  -30176782,   21924668,  114080307,  -49504565},  // HS 8200 Hz -7.2 dB Q=0.85
};

// O81 Music candidate. Our own seven sections fitted to a capped,
// attenuation-only target derived from the four identical ODM speaker
// curves. No positive bands or virtual bass. See tests/fit_muyu_speaker.py.
constexpr int64_t kO81PreGainQ15 = 31838; // -0.25 dB
inline constexpr SpeakerBiquadQ27 kO81SpeakerStages[kSpeakerEqStages] = {
    {133230056, -266460112, 133230056, 266452988, -132249507}, // HP 79 Hz
    {133180539, -262069851, 129338574, 262069851, -128301385}, // PK 447 Hz
    {133282604, -260226201, 128391432, 260226201, -127456308}, // PK 804 Hz
    {134147091, -253509041, 127672957, 253509041, -127602320}, // PK 1930 Hz
    {131729909, -234592863, 117230083, 234592863, -114742264}, // PK 2608 Hz
    {129020357, -217892595, 116499680, 217892595, -111302309}, // PK 3659 Hz
    {132244433, -209785227, 120062114, 209785227, -118088819}, // PK 4500 Hz
};
static_assert([] {
  constexpr int64_t one = int64_t{1} << kSpeakerEqQShift;
  for (auto c : kO81SpeakerStages) {
    const int32_t numbers[] = {c.b0, c.b1, c.b2, c.ma1, c.ma2};
    for (auto n : numbers) if (n <= -2 * one || n >= 2 * one) return false;
    if (c.ma2 <= -one || c.ma2 >= one || one - c.ma2 <= c.ma1 || one - c.ma2 <= -c.ma1)
      return false;
  }
  return true;
}(), "Q27 product bounds and stable poles");

inline int64_t speakerEqClamp(int64_t v, int64_t lo, int64_t hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

inline int64_t speakerEqRshiftRound(int64_t v, unsigned shift) {
  const int64_t half = int64_t{1} << (shift - 1u);
  if (v >= 0) {
    return static_cast<int64_t>((static_cast<uint64_t>(v) + static_cast<uint64_t>(half)) >> shift);
  }
  const uint64_t mag = static_cast<uint64_t>(-(v + 1)) + 1ULL;
  return -static_cast<int64_t>((mag + static_cast<uint64_t>(half)) >> shift);
}

inline int16_t speakerEqSoftClip(int64_t x) {
  if (x > kSpeakerEqSoftClipKnee) {
    const int64_t d = x - kSpeakerEqSoftClipKnee;
    const int64_t out =
        kSpeakerEqSoftClipKnee + (d * kSpeakerEqSoftClipHeadroom) / (d + kSpeakerEqSoftClipHeadroom);
    return static_cast<int16_t>(out > 32767LL ? 32767LL : out);
  }
  if (x < -kSpeakerEqSoftClipKnee) {
    const int64_t d = (-x) - kSpeakerEqSoftClipKnee;
    const int64_t out =
        -(kSpeakerEqSoftClipKnee + (d * kSpeakerEqSoftClipHeadroom) / (d + kSpeakerEqSoftClipHeadroom));
    return static_cast<int16_t>(out < -32767LL ? -32767LL : out);
  }
  return static_cast<int16_t>(x);
}

inline bool speakerEqIsTiny(int64_t v) {
  return v >= -kSpeakerEqDenormalFloor && v <= kSpeakerEqDenormalFloor;
}

// Single-stage TDF-II Q5.27 biquad step with saturation clamping and anti-denormal flush.
inline int64_t speakerEqBiquadStep(const SpeakerBiquadQ27 &c, int64_t x, int64_t &z1, int64_t &z2) {
  x = speakerEqClamp(x, -kSpeakerEqStateLimit, kSpeakerEqStateLimit);
  const int64_t yRaw = speakerEqRshiftRound(int64_t{c.b0} * x, kSpeakerEqQShift) + z1;
  const int64_t y = speakerEqClamp(yRaw, -kSpeakerEqStateLimit, kSpeakerEqStateLimit);
  const int64_t nz1Raw =
      speakerEqRshiftRound(int64_t{c.b1} * x + int64_t{c.ma1} * y, kSpeakerEqQShift) + z2;
  const int64_t nz2Raw =
      speakerEqRshiftRound(int64_t{c.b2} * x + int64_t{c.ma2} * y, kSpeakerEqQShift);
  int64_t nz1 = speakerEqClamp(nz1Raw, -kSpeakerEqStateLimit, kSpeakerEqStateLimit);
  int64_t nz2 = speakerEqClamp(nz2Raw, -kSpeakerEqStateLimit, kSpeakerEqStateLimit);
  if (x == 0 && speakerEqIsTiny(nz1) && speakerEqIsTiny(nz2)) {
    nz1 = 0;
    nz2 = 0;
  }
  z1 = nz1;
  z2 = nz2;
  return y;
}

struct SpeakerEq {
  bool o81 = false;
  int64_t z1[2][kSpeakerEqStages] = {};
  int64_t z2[2][kSpeakerEqStages] = {};

  void reset() {
    for (unsigned ch = 0; ch < 2u; ++ch) {
      for (unsigned s = 0; s < kSpeakerEqStages; ++s) {
        z1[ch][s] = 0;
        z2[ch][s] = 0;
      }
    }
  }

  int64_t filterQ16(unsigned ch, int16_t sample) {
    const auto *table = o81 ? kO81SpeakerStages : kSpeakerEqStagesTable;
    int64_t x = int64_t{sample} * (o81 ? kO81PreGainQ15 : kSpeakerEqPreGainQ15) * 2LL;
    for (unsigned s = 0; s < kSpeakerEqStages; ++s) {
      x = speakerEqBiquadStep(table[s], x, z1[ch][s], z2[ch][s]);
    }
    return x;
  }

  int16_t processChannelSample(unsigned ch, int16_t sample, uint32_t *softClipSamples = nullptr) {
    const int64_t rounded = speakerEqRshiftRound(filterQ16(ch, sample), 16u);
    if (softClipSamples && (rounded > kSpeakerEqSoftClipKnee || rounded < -kSpeakerEqSoftClipKnee))
      ++*softClipSamples;
    return speakerEqSoftClip(rounded);
  }

  // Processes interleaved 16-bit stereo 48 kHz frames in-place.
  // When `enabled` is false (default opt-in gate), returns immediately as a bit-exact bypass.
  void processStereoInPlace(int16_t *pcm, uint32_t frames, bool enabled,
                            uint32_t *softClipSamples = nullptr) {
    if (!enabled || !pcm || frames == 0u) return;
    for (uint32_t i = 0; i < frames; ++i) {
      pcm[2u * i + 0u] = processChannelSample(0u, pcm[2u * i + 0u], softClipSamples);
      pcm[2u * i + 1u] = processChannelSample(1u, pcm[2u * i + 1u], softClipSamples);
    }
  }
};

}  // namespace muyuaudio

#endif  // MUYU_AUDIO_SPEAKER_EQ_H
