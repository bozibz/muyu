// SPDX-License-Identifier: BSD-2-Clause-Patent
// Wave 3 Stage b: YUV (NV12/P010) ViG pipe scanout + QSEED4/QSEED3LITE scaling helper.
// Default-OFF modular building block for SM8635 cliffs DPU 10.x (PianoDpu).
//
// References (independent BSD-2-Clause-Patent implementation):
//   - erhai 48a2484: exact whole-pixel source split spans per ViG pipe, initial phase 0
//     (prevents duplicate-column vertical seams at non-200% scaling across split pipes).
//   - erhai 9a63df6: QSEED3LITE separable 4-tap, 33-phase, 10-row coefficient LUT format
//     (signed 8-bit taps [tap-1, tap0, tap+1, tap+2] summing to 256, 0x00 encodes lone 256)
//     and phase-step row thresholds.
//   - PROVENANCE: NO proprietary vendor/stock libqseed3.so coefficient bytes are copied.
//     Tables are generated mathematically from Keys cubic (Catmull-Rom), linear, and
//     progressive low-pass raised-cosine kernels with exact sum-to-256 normalization.
//
// Gate contract (default OFF):
//   boot-arg / MuyuConfig: piano-dpu-yuv=0, piano-dpu-qseed-exact=0
//   sysctl (runtime toggle): machdep.piano_dpu_yuv, machdep.piano_dpu_qseed_exact
//
// Pending live SM8635 hardware verification before enabling in production:
//   - kCsc10VerifiedOnSm8635 = false (CSC10 offset 0x1a00 / coefficient layout)
//   - kQseedVersionVerifiedOnSm8635 = false (read SSPP+0xa00 on live hardware)
#pragma once
#include <stdint.h>
#include "DpuHw.h"

namespace pianodpu {
namespace yuv_qseed {

// Verification gates: do not flip true without live SM8635 register readback / msm_drm.ko proof.
constexpr bool kCsc10VerifiedOnSm8635 = false;
constexpr bool kQseedVersionVerifiedOnSm8635 = false;

// Pixel format FourCCs for semi-planar YUV 4:2:0.
constexpr uint32_t kFourccNv12Video = 0x34323076u;  // '420v' 8-bit limited range
constexpr uint32_t kFourccNv12Full  = 0x34323066u;  // '420f' 8-bit full range
constexpr uint32_t kFourccP010Video = 0x78343230u;  // 'x420' 10-bit (MSB-aligned in 16b) limited range
constexpr uint32_t kFourccP010Full  = 0x78663230u;  // 'xf20' 10-bit full range

// SSPP sub-block offsets (relative to ViG pipe base).
constexpr uint32_t kQseedOffset = 0x0a00u;
constexpr uint32_t kQseedOpMode = 0x0a04u;
constexpr uint32_t kQseedLutY   = 0x0b00u;  // kQseedOffset + 0x100 (33 words)
constexpr uint32_t kQseedLutCtrl = 0x0a4cu;
constexpr uint32_t kQseedLutSwap = 1u;
constexpr uint32_t kCsc10Offset = 0x1a00u;

// Known QSEED hardware version IDs observed across Qualcomm DPU generations.
constexpr uint32_t kQseed4Sm8550Version = 0x3002u;  // DPU 9.0 (SM8550)
constexpr uint32_t kQseed4Sm8635Version = 0x3003u;  // DPU 10.0.1 (SM8635 cliffs, live winZ22-16k vig0/vig1)
constexpr uint32_t kQseed4Sm8750Version = 0x3004u;  // DPU 12.0 (SM8750)
constexpr uint32_t kQseed3LiteV110      = 0x100au;  // reference tag only

// Fixed-point Q11.21 phase step constants (matching DpuScale.h / erhai 9a63df6).
constexpr uint32_t kUnitStep = 1u << 21;
constexpr uint32_t kMaxPhaseStep = (1u << 24) - 1u;
constexpr uint32_t kMaxSourceDim = 8192u;
constexpr uint32_t kPreloadH4V2 = (2u << 24) | (4u << 16) | (2u << 8) | 4u;
// RGB8/YUV base opaque, separable filter from COEF_LUT (filter=2), blend + scaler enabled.
constexpr uint32_t kOpModeSeparableOpaque = (1u << 31) | (2u << 16) | (1u << 14) | 1u;

// Separable 1D coefficient LUT shape (4-tap, 33 phases, 10 scale bands).
constexpr unsigned kSepLuts = 10u;
constexpr unsigned kSepLutWords = 33u;
constexpr unsigned kSepTaps = 4u;

struct Config {
  bool yuvEnabled = false;           // piano-dpu-yuv (default 0 OFF)
  bool qseedExactEnabled = false;    // piano-dpu-qseed-exact (default 0 OFF)
  bool separableLutEnabled = false;  // write COEF_LUT + LUT_SWAP + filter=2 (default 0 OFF)
  bool allowUnverifiedHw = false;    // must remain false in production until SM8635 proof
};

// ---------------------------------------------------------------------------------------------------- YUV / CSC10
struct YuvPlaneDesc {
  uint64_t offset = 0;
  uint64_t row = 0;
  uint64_t width = 0;
  uint64_t height = 0;
  uint64_t element = 0;  // NV12: Y=1, UV=2; P010: Y=2, UV=4
  uint64_t size = 0;
};

struct YuvCrop {
  uint32_t sx = 0, sy = 0, sw = 0, sh = 0;
  uint32_t dx = 0, dy = 0, dw = 0, dh = 0;
};

struct YuvSurface {
  uint32_t yOffset = 0, uvOffset = 0;
  uint32_t yPitch = 0, uvPitch = 0;
  uint32_t totalBytes = 0;
  uint16_t matrix = 709u;  // 601, 709, or 2020
  bool tenBit = false;     // true: P010, false: NV12
  bool fullRange = false;  // true: full, false: video/limited

  constexpr bool enabled() const { return uvPitch != 0u; }
};

inline bool isYuvFourcc(uint32_t f)
{
  return f == kFourccNv12Video || f == kFourccNv12Full ||
         f == kFourccP010Video || f == kFourccP010Full;
}

inline bool validateYuv(uint32_t fourcc, const YuvCrop &g, const YuvPlaneDesc (&plane)[2],
                        uint64_t backingBytes, unsigned matrix, YuvSurface &out)
{
  out = {};
  if (!isYuvFourcc(fourcc) || !backingBytes || backingBytes > (64ull << 20)) return false;
  if (!g.sw || !g.sh || !g.dw || !g.dh) return false;
  // 4:2:0 chroma subsampling requires even source origin and dimensions.
  if ((g.sx | g.sy | g.sw | g.sh) & 1u) return false;
  if (uint64_t(g.sx) + g.sw > kMaxSourceDim || uint64_t(g.sy) + g.sh > kMaxSourceDim) return false;
  if (matrix != 601u && matrix != 709u && matrix != 2020u) return false;
  const bool ten = (fourcc == kFourccP010Video || fourcc == kFourccP010Full);
  uint64_t end = 0;
  for (unsigned i = 0; i < 2u; ++i) {
    const YuvPlaneDesc &p = plane[i];
    const uint64_t sample = (ten ? 2ull : 1ull) << i;
    const uint64_t w = (uint64_t(g.sx) + g.sw) >> i;
    const uint64_t h = (uint64_t(g.sy) + g.sh) >> i;
    if (p.element != sample || p.width < w || p.height < h ||
        (p.row & 15ull) || (p.offset & 63ull) || p.row > 0xffffull ||
        w * sample > p.row || p.offset < end || p.offset >= backingBytes ||
        !p.size || p.size > backingBytes - p.offset ||
        (h - 1ull) * p.row + w * sample > p.size)
      return false;
    end = p.offset + p.size;
  }
  out.yOffset = uint32_t(plane[0].offset);
  out.uvOffset = uint32_t(plane[1].offset);
  out.yPitch = uint32_t(plane[0].row);
  out.uvPitch = uint32_t(plane[1].row);
  out.totalBytes = uint32_t(end);
  out.matrix = uint16_t(matrix);
  out.tenBit = ten;
  out.fullRange = (fourcc == kFourccNv12Full || fourcc == kFourccP010Full);
  return true;
}

// Only ViG pipes carry CSC10 and QSEED blocks needed for YUV420 direct scanout.
inline bool pipeSupportsYuv(unsigned pipeIdx)
{
  return pipeIdx < kPipeCount && kPipes[pipeIdx].vig;
}

inline uint32_t encodeYuvSrcFormat(const YuvSurface &v)
{
  return (3u << 23) | (2u << 19) | (1u << 15) | (1u << 12) | (1u << 9) | 0x3fu |
         (v.tenBit ? ((1u << 14) | (1u << 18)) : (1u << 17));
}

// Signed S4.9 Y'CbCr -> RGB inverse matrices for CSC10 (10-bit normalized domain).
inline const int16_t *csc10Matrix(const YuvSurface &v)
{
  static constexpr int16_t k601[2][9] = {
    {596, 0, 817, 596, -201, -416, 596, 1033, 0},
    {512, 0, 718, 512, -176, -366, 512,  907, 0},
  };
  static constexpr int16_t k709[2][9] = {
    {596, 0, 918, 596, -109, -273, 596, 1082, 0},
    {512, 0, 806, 512,  -96, -240, 512,  950, 0},
  };
  static constexpr int16_t k2020[2][9] = {
    {596, 0, 860, 596,  -96, -333, 596, 1097, 0},
    {512, 0, 755, 512,  -84, -293, 512,  963, 0},
  };
  return v.matrix == 601u ? k601[v.fullRange] : (v.matrix == 2020u ? k2020[v.fullRange] : k709[v.fullRange]);
}

struct Csc10Regs {
  uint32_t opMode = 0;
  uint32_t coeff[5] = {};
  uint32_t preClamp[3] = {};
  uint32_t postClamp[3] = {};
  uint32_t preBias[3] = {};
  uint32_t postBias[3] = {};
};

inline Csc10Regs encodeCsc10Regs(const YuvSurface &v)
{
  Csc10Regs r{};
  if (!v.enabled()) return r;
  r.opMode = 3u;  // CSC_EN | SRC_DATA_FORMAT_YUV
  const int16_t *c = csc10Matrix(v);
  for (unsigned j = 0; j < 9u; j += 2u) {
    uint32_t w = uint32_t(c[j]) & 0x1fffu;
    if (j + 1u < 9u) w |= (uint32_t(c[j + 1u]) & 0x1fffu) << 16;
    r.coeff[j / 2u] = w;
  }
  for (unsigned j = 0; j < 3u; ++j) {
    r.preClamp[j] = v.fullRange ? 1023u : ((64u << 16) | (j ? 960u : 940u));
    r.postClamp[j] = 1023u;
    r.preBias[j] = j ? 0xfe00u : (v.fullRange ? 0u : 0xffc0u);
    r.postBias[j] = 0u;
  }
  return r;
}

// ---------------------------------------------------------------------------------------------------- QSEED exact split spans
// Mirrors erhai 48a2484: each split ViG pipe fetches exactly its own whole-pixel source
// range [floor(begin * source / panel), floor((begin + count) * source / panel)) with
// per-pipe step (src_count << 21) / dst_count and initial phase 0.
struct ExactAxis {
  uint32_t first = 0;
  uint32_t count = 0;
  uint32_t step = 0;
  uint32_t initPhase = 0;  // always 0 under exact whole-pixel split spans
};

inline bool withinRatio4x(uint32_t src, uint32_t dst)
{
  return src && dst && uint64_t(dst) <= uint64_t(src) * 4ull && uint64_t(src) <= uint64_t(dst) * 4ull;
}

inline bool splitAxisExact(uint32_t source, uint32_t panel, uint32_t begin, uint32_t count, ExactAxis &a)
{
  a = {};
  if (!source || !panel || !count || begin >= panel || count > panel - begin || source > kMaxSourceDim)
    return false;
  if (!withinRatio4x(source, panel)) return false;
  const uint32_t first = uint32_t((uint64_t(begin) * source) / panel);
  const uint32_t end = uint32_t((uint64_t(begin + count) * source) / panel);
  if (end <= first || end > source) return false;
  const uint32_t srcCount = end - first;
  const uint32_t step = uint32_t((uint64_t(srcCount) << 21) / count);
  if (!step || step > kMaxPhaseStep) return false;
  a = {first, srcCount, step, 0u};
  return true;
}

// Verify that an ordered partition of dst spans tiles [0, source) seamlessly with zero overlap and zero gaps.
inline bool verifySplitPartition(uint32_t source, uint32_t panel, const uint32_t *begins, const uint32_t *counts,
                                 unsigned pipes)
{
  if (!pipes || !source || !panel) return false;
  uint32_t expectedDst = 0;
  uint32_t expectedSrc = 0;
  for (unsigned i = 0; i < pipes; ++i) {
    if (begins[i] != expectedDst) return false;
    ExactAxis a{};
    if (!splitAxisExact(source, panel, begins[i], counts[i], a)) return false;
    if (a.first != expectedSrc || a.initPhase != 0u) return false;
    expectedSrc += a.count;
    expectedDst += counts[i];
  }
  return expectedDst == panel && expectedSrc == source;
}

// ---------------------------------------------------------------------------------------------------- QSEED3LITE separable LUT
// Select filter row from max(stepX, stepY) using the 10-band thresholds from erhai 9a63df6:
//   row 0: <= 1.0 (sharp / upscale)
//   row 1: (1.0, 1.25) (linear)
//   rows 2..5: [1.25, 1.5), [1.5, 1.75), [1.75, 2.0), [2.0, 2.5)
//   rows 6..9: [2.5, 3.0), [3.0, 3.5), [3.5, 4.0), >= 4.0 (widest anti-aliasing)
inline unsigned lutRow(uint32_t stepX, uint32_t stepY)
{
  static constexpr uint32_t kBelow[kSepLuts - 1] = {
    kUnitStep + 1u,
    kUnitStep * 5u / 4u,
    kUnitStep * 3u / 2u,
    kUnitStep * 7u / 4u,
    kUnitStep * 2u,
    kUnitStep * 5u / 2u,
    kUnitStep * 3u,
    kUnitStep * 7u / 2u,
    kUnitStep * 4u,
  };
  const uint32_t step = stepX > stepY ? stepX : stepY;
  unsigned row = 0;
  while (row < kSepLuts - 1u && step >= kBelow[row]) ++row;
  return row;
}

// Pack 4 taps [t_m1, t_0, t_p1, t_p2] into one hardware LUT word:
//   bits 31:24 (t_m1): signed int8
//   bits 23:16 (t_0):  unsigned uint8 (0x00 represents +256 when outer taps cancel to <= 0)
//   bits 15:8  (t_p1): unsigned uint8
//   bits 7:0   (t_p2): signed int8
constexpr uint32_t packSepTaps(int8_t tm1, uint8_t t0, uint8_t tp1, int8_t tp2)
{
  return (uint32_t(uint8_t(tm1)) << 24) |
         (uint32_t(t0) << 16) |
         (uint32_t(tp1) << 8) |
         uint32_t(uint8_t(tp2));
}

// Decode a packed LUT word back to tap sum (exact hardware interpretation).
inline int32_t sepLutWordSum(uint32_t w)
{
  if (w == 0u) return 256;
  const int32_t tm1 = int8_t((w >> 24) & 0xffu);
  const int32_t t0  = int32_t((w >> 16) & 0xffu);
  const int32_t tp1 = int32_t((w >> 8) & 0xffu);
  const int32_t tp2 = int8_t(w & 0xffu);
  int32_t sum = tm1 + t0 + tp1 + tp2;
  if (t0 == 0 && sum < 128) sum += 256;
  return sum;
}

// Pure integer/double-free fixed-point generator for clean-room separable 4-tap x 33-phase LUTs.
// Uses fixed-point Q16 math so it compiles identically in host tests and freestanding kernel code.
struct SepLutTable {
  uint32_t words[kSepLuts][kSepLutWords] = {};
};

inline int32_t absI32(int32_t v) { return v < 0 ? -v : v; }

// Keys cubic kernel (a = -0.5, Catmull-Rom) in Q16 where x is in Q16 (1.0 == 65536).
inline int64_t keysCubicQ16(int32_t xAbs)
{
  constexpr int64_t Q = 65536;
  if (xAbs >= 2 * Q) return 0;
  const int64_t x = xAbs;
  const int64_t x2 = (x * x) / Q;
  const int64_t x3 = (x2 * x) / Q;
  if (x < Q) {
    // 1.5*x^3 - 2.5*x^2 + 1
    return (3 * x3 - 5 * x2) / 2 + Q;
  }
  // -0.5*x^3 + 2.5*x^2 - 4*x + 2
  return (-x3 + 5 * x2) / 2 - 4 * x + 2 * Q;
}

// Tent (triangle) low-pass kernel of half-width `radiusQ16` in Q16.
inline int64_t tentQ16(int32_t xAbs, int32_t radiusQ16)
{
  if (xAbs >= radiusQ16) return 0;
  return (int64_t(radiusQ16 - xAbs) * 65536) / radiusQ16;
}

inline void normalizeTapsTo256(const int64_t raw[4], int32_t out[4])
{
  int64_t total = raw[0] + raw[1] + raw[2] + raw[3];
  if (total <= 0) {
    out[0] = 0; out[1] = 256; out[2] = 0; out[3] = 0;
    return;
  }
  int32_t sum = 0;
  unsigned peakIdx = 1;
  int64_t peakVal = raw[1];
  for (unsigned i = 0; i < 4; ++i) {
    const int64_t scaled = raw[i] * 256;
    const int64_t rounded = scaled >= 0 ? (scaled + total / 2) / total : (scaled - total / 2) / total;
    out[i] = int32_t(rounded);
    sum += out[i];
    if (raw[i] > peakVal) { peakVal = raw[i]; peakIdx = i; }
  }
  // Fold rounding residual into the dominant tap so sum == 256 exactly.
  out[peakIdx] += (256 - sum);
  // Clamp individual signed 8-bit hardware taps into [-127, 127] except identity 256 encoded as 0x00.
  if (out[peakIdx] == 256 && out[0] == 0 && out[2] == 0 && out[3] == 0) return;
  for (unsigned i = 0; i < 4; ++i) {
    if (out[i] > 127 && i == 1) {
      // Hardware byte 0x00 in tap 0 encodes 256 (only valid when residuals fit in int8).
      continue;
    }
    if (out[i] < -127) {
      const int32_t diff = -127 - out[i];
      out[i] = -127;
      out[peakIdx] -= diff;
    }
  }
}

inline SepLutTable buildCleanSeparableLuts()
{
  // Progressive low-pass filter half-widths (in Q16) for rows 2..9 matching scale bands 1.25x..4.0x+.
  static constexpr int32_t kTentRadiusQ16[8] = {
    78643,   // row 2: 1.20
    91750,   // row 3: 1.40
    104858,  // row 4: 1.60
    117965,  // row 5: 1.80
    144179,  // row 6: 2.20
    183501,  // row 7: 2.80
    262144,  // row 8: 4.00
    524288,  // row 9: near-box (8.00)
  };
  SepLutTable t{};
  constexpr int32_t Q = 65536;
  for (unsigned row = 0; row < kSepLuts; ++row) {
    for (unsigned p = 0; p < kSepLutWords; ++p) {
      // Phase covers [0.0, 0.5] in 32 steps (hardware mirrors the upper half [0.5, 1.0)).
      const int32_t frac = int32_t((int64_t(p) * (Q / 2)) / 32);
      int64_t raw[4] = {};
      if (row == 0u) {
        // Sharp Keys cubic (Catmull-Rom) for 1:1 and upscaling.
        raw[0] = keysCubicQ16(absI32(-Q - frac));
        raw[1] = keysCubicQ16(absI32(-frac));
        raw[2] = keysCubicQ16(absI32(Q - frac));
        raw[3] = keysCubicQ16(absI32(2 * Q - frac));
      } else if (row == 1u) {
        // Exact bilinear interpolation below 1.25x.
        raw[0] = 0;
        raw[1] = Q - frac;
        raw[2] = frac;
        raw[3] = 0;
      } else {
        const int32_t rad = kTentRadiusQ16[row - 2u];
        raw[0] = tentQ16(absI32(-Q - frac), rad);
        raw[1] = tentQ16(absI32(-frac), rad);
        raw[2] = tentQ16(absI32(Q - frac), rad);
        raw[3] = tentQ16(absI32(2 * Q - frac), rad);
      }
      int32_t q[4] = {};
      normalizeTapsTo256(raw, q);
      if (q[1] == 256 && q[0] == 0 && q[2] == 0 && q[3] == 0) {
        t.words[row][p] = 0u;
      } else {
        // Encode tap 0 value 256 -> byte 0x00 if overshoot produces >= 256.
        const int8_t b0 = int8_t(q[0]);
        const uint8_t b1 = uint8_t(q[1] >= 256 ? (q[1] - 256) : q[1]);
        const uint8_t b2 = uint8_t(q[2]);
        const int8_t b3 = int8_t(q[3]);
        t.words[row][p] = packSepTaps(b0, b1, b2, b3);
      }
    }
  }
  return t;
}

inline bool isSupportedQseedVersion(uint32_t ver)
{
  return ver == kQseed4Sm8550Version || ver == kQseed4Sm8635Version ||
         ver == kQseed4Sm8750Version || ver == kQseed3LiteV110;
}

// Default-OFF separable QSEED programming helper. Returns the selected LUT row [0..9],
// or kSepLuts when gated off / unsupported.
template <class Hw>
inline unsigned programExact(Hw &hw, uint64_t pipeBase, const Config &cfg,
                             uint32_t sw, uint32_t sh, uint32_t pw, uint32_t ph,
                             uint32_t dstBeginX, uint32_t dstCountX,
                             uint32_t dstBeginY, uint32_t dstCountY,
                             uint32_t cropX = 0, uint32_t cropY = 0)
{
  if (!cfg.qseedExactEnabled) return kSepLuts;
  if (!kQseedVersionVerifiedOnSm8635 && !cfg.allowUnverifiedHw) return kSepLuts;
  if (!isSupportedQseedVersion(hw.rd(pipeBase + kQseedOffset))) return kSepLuts;
  ExactAxis x{}, y{};
  if (!splitAxisExact(sw, pw, dstBeginX, dstCountX, x) ||
      !splitAxisExact(sh, ph, dstBeginY, dstCountY, y))
    return kSepLuts;

  const uint32_t size = (y.count << 16) | x.count;
  hw.wr(pipeBase + 0x000u, size);
  hw.wr(pipeBase + 0x008u, ((cropY + y.first) << 16) | (cropX + x.first));
  for (unsigned c = 0; c < 3u; ++c) {
    const uint32_t ext = 0x100u + c * 0x10u;
    hw.wr(pipeBase + ext, 0u);
    hw.wr(pipeBase + ext + 4u, 0u);
    hw.wr(pipeBase + ext + 8u, size);
  }
  hw.wr(pipeBase + 0xa10u, x.step);
  hw.wr(pipeBase + 0xa14u, y.step);
  hw.wr(pipeBase + 0xa18u, x.step);
  hw.wr(pipeBase + 0xa1cu, y.step);
  hw.wr(pipeBase + 0xa20u, kPreloadH4V2);
  hw.wr(pipeBase + 0xa40u, size);
  hw.wr(pipeBase + 0xa44u, size);
  hw.wr(pipeBase + 0xa48u, (dstCountY << 16) | dstCountX);
  hw.wr(pipeBase + 0xa90u, 0u);
  hw.wr(pipeBase + 0xa94u, 0u);
  hw.wr(pipeBase + 0xa98u, 0u);
  hw.wr(pipeBase + 0xa9cu, 0u);

  const unsigned row = lutRow(x.step, y.step);
  if (cfg.separableLutEnabled) {
    const SepLutTable lut = buildCleanSeparableLuts();
    for (unsigned i = 0; i < kSepLutWords; ++i)
      hw.wr(pipeBase + kQseedLutY + 4u * i, lut.words[row][i]);
    hw.wr(pipeBase + kQseedLutCtrl, kQseedLutSwap);
    hw.wr(pipeBase + kQseedOpMode, kOpModeSeparableOpaque);
  } else {
    // Bilinear fallback (filter=3) if separable LUT write is not opted in.
    constexpr uint32_t kOpModeBilinearOpaque = (1u << 31) | (3u << 16) | (1u << 14) | 1u;
    hw.wr(pipeBase + kQseedOpMode, kOpModeBilinearOpaque);
  }
  return row;
}

}  // namespace yuv_qseed
}  // namespace pianodpu
