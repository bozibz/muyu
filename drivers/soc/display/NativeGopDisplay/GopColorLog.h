// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeGopDisplay's Night Shift entry points on 27.3 and their logging helpers (tests/gop_host.cpp).
//   - set_matrix(location, const uint64_t (*)[3][3]) (slot 309): QuartzCore's update_color_matrix calls
//     IOMobileFramebufferSetMatrix(handle, 9, matrix) (user client selector 0x37) with nine words of two's-complement S31.32, row-major
//     out = M x in (1.0 = 0x0000000100000000, -1.0 = 0xffffffff00000000);
//   - setBrightnessCorrection(value) (slot 314): IOMobileFramebufferSetBrightnessCorrection, an unsigned 16.16 scale (selector 0x32);
//   - swap_set_color_matrix(matrix, function, arg): IOMobileFramebufferSwapSetColorMatrix (user client selector 0x45), whose 27.3 ABI-2
//     payload is 120 bytes: pre_offset[3], 3x3 S31.32 at +24, post_offset[3] at +96.
#pragma once
#include <stdint.h>
#include <string.h>

namespace gopcolor {

// Display P3 wide-gamut CIE 1931 xy chromaticity primaries (16.16 fixed-point, matching erhai 1fa90567):
//   Red   (0.680, 0.320) -> (44564, 20972)
//   Green (0.265, 0.690) -> (17367, 45220)
//   Blue  (0.150, 0.060) -> (9830, 3932)
//   White D65 (0.3127, 0.3290) -> (20493, 21561)
struct ChromaticityPoint {
  uint32_t x;
  uint32_t y;
};
constexpr ChromaticityPoint kDisplayP3Red{44564u, 20972u};
constexpr ChromaticityPoint kDisplayP3Green{17367u, 45220u};
constexpr ChromaticityPoint kDisplayP3Blue{9830u, 3932u};
constexpr ChromaticityPoint kDisplayP3WhiteD65{20493u, 21561u};

constexpr uint32_t kNightShiftLocation = 9;
constexpr bool nightShiftEnabled(uint32_t arg, bool external) { return arg == 1 && !external; }
// Default off (matching S8E): hardware backlight already carries display brightness, so forwarding
// setBrightnessCorrection to DPU PCC would scale pixels a second time (double-dimming).
constexpr bool nightShiftCorrEnabled(uint32_t arg, bool nightShiftOn) { return arg == 1 && nightShiftOn; }
// PianoDpu scans 8-bit BGRA: do not advertise fake 10-bit PQ/BT.2020 (ColorElements ID=101, SupportsPQEOTF,
// SupportsBT2020RGB) by default. Explicit native-gop-display-hdr=1|2 remains opt-in for HDR testing.
constexpr uint32_t kDefaultHdrEnabled = 0;
constexpr bool hdrEnabled(uint32_t bootArgHdr) { return bootArgHdr != 0; }
// Transient IOReturn codes that must NOT poison the gamma/color-matrix deduplication cache so early-boot
// or busy calls retry cleanly once PianoDpu is ready.
inline bool isTransientPccError(int32_t status)
{
  return status == static_cast<int32_t>(0xe00002d8u) ||   // kIOReturnNotReady
         status == static_cast<int32_t>(0xe00002d5u) ||   // kIOReturnBusy
         status == static_cast<int32_t>(0xe00002d7u);     // kIOReturnOffline
}

// A two's-complement S31.32 word in thousandths, rounded to nearest (exact for any 64-bit value: the integer part separately).
inline int64_t s3132ToMilli(uint64_t raw)
{
  const int64_t v = static_cast<int64_t>(raw);
  const int64_t whole = v >> 32;                                  // floor
  const uint64_t frac = static_cast<uint64_t>(v) & 0xffffffffull;  // 0 .. 2^32-1, adds to the floor
  return whole * 1000 + static_cast<int64_t>((frac * 1000 + 0x80000000ull) >> 32);
}

// An unsigned 16.16 value in thousandths.
inline uint32_t u1616ToMilli(uint32_t v) { return static_cast<uint32_t>((static_cast<uint64_t>(v) * 1000 + 0x8000) >> 16); }

// FNV-1a over the location and the nine words: the same matrix again (it may come with every frame) is only counted.
inline uint32_t matrixHash(uint32_t location, const uint64_t m[9])
{
  uint32_t h = 2166136261u;
  auto mix = [&](uint32_t w) { h = (h ^ w) * 16777619u; };
  mix(location);
  for (unsigned k = 0; k < 9; ++k) {
    mix(static_cast<uint32_t>(m[k]));
    mix(static_cast<uint32_t>(m[k] >> 32));
  }
  return h;
}

// What a matrix is, for the log: the identity, a diagonal (Night Shift's warm white point is close to one), or general.
enum class Shape : uint8_t { zero, identity, diagonal, general };
inline Shape shape(const uint64_t m[9])
{
  bool diag = true, ident = true, zero = true;
  for (unsigned r = 0; r < 3; ++r)
    for (unsigned c = 0; c < 3; ++c) {
      const uint64_t v = m[3 * r + c];
      zero &= v == 0;
      if (r != c && v) diag = ident = false;
      if (r == c && v != 0x0000000100000000ull) ident = false;
    }
  return zero ? Shape::zero : ident ? Shape::identity : diag ? Shape::diagonal : Shape::general;
}
inline const char *shapeName(Shape s)
{
  switch (s) {
    case Shape::zero: return "zero";
    case Shape::identity: return "identity";
    case Shape::diagonal: return "diagonal";
    case Shape::general: return "general";
  }
  return "unknown";
}

// Whether a call is logged: the first 16 changes, then every 100th (the console stays readable on a Night Shift ramp).
inline bool logged(uint32_t changes) { return changes <= 16 || changes % 100 == 0; }

// Decision for NativeGopDisplay::swap_set_color_matrix before DPU PCC dispatch.
enum class SwapColorMatrixAction : uint8_t { unsupported, noopIdentity, forwardToPcc };
constexpr uint32_t kSwapColorFunctions = 16;   // matches pianodpu::pcc::State::kFunctions (DpuSlices.cpp)

// Unpacks an IOMFBColorFixedMatrix into 9 row-major S31.32 words (null defaults to identity) and decides whether to
// reject it, accept it as a hardware no-op, or forward it to PianoDpu's PCC.
// When hasOffsets is true (NATIVE_GOP_IOMFB_ABI == 2: 120-byte struct with pre_offset[3] at +0, 3x3 S31.32 at +24,
// post_offset[3] at +96), any non-zero offset is rejected because PianoDpu's 3x3 PCC interface does not program
// constant offsets.
inline SwapColorMatrixAction planSwapColorMatrix(const void *matrix, bool hasOffsets, bool hasPcc,
                                                 uint32_t function, unsigned int arg, uint64_t raw[9])
{
  const uint64_t identity[9] = {
    1ull << 32, 0, 0,
    0, 1ull << 32, 0,
    0, 0, 1ull << 32,
  };
  if (!matrix) {
    memcpy(raw, identity, sizeof(identity));
  } else {
    const uint8_t *bytes = static_cast<const uint8_t *>(matrix);
    if (hasOffsets) {
      uint64_t offsets[6];
      memcpy(offsets, bytes, 24);
      memcpy(offsets + 3, bytes + 96, 24);
      for (uint64_t o : offsets)
        if (o)
          return SwapColorMatrixAction::unsupported;
      memcpy(raw, bytes + 24, sizeof(identity));
    } else {
      memcpy(raw, bytes, sizeof(identity));
    }
  }
  if (!hasPcc)
    return (function < kSwapColorFunctions && arg == 0 && shape(raw) == Shape::identity)
               ? SwapColorMatrixAction::noopIdentity
               : SwapColorMatrixAction::unsupported;
  return SwapColorMatrixAction::forwardToPcc;
}

}  // namespace gopcolor
