// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeGopDisplay's composition and swap pipeline, portable and host-tested (tests/gop_host.cpp): no kernel header, no allocation,
// surfaces are opaque pointers. NativeGopDisplay.cpp is the kernel side: it reads the family's swap request, maps the IOSurfaces, holds
// the references and the lock, and calls these pieces.
//
//   - Geometry: rectangles, clipping at the panel's edges, the damage of a cursor change (its old and new rectangles).
//   - Pixels: the base formats ('BGRA', 'RGhA' half float, 'b3a8' extended range) into the panel's 0xAARRGGBB, premultiplied 'BGRA'
//     over an opaque pixel, one composed row (the base, black where it has no pixel, the overlay blended over it).
//   - Layers: what a swap does to each of the family's four layers (bit set with a surface: shown; bit set without: off; bit clear:
//     unchanged) and which surfaces it takes off the screen.
//   - The pipeline: the copy thread's one waiting job (newest state wins, a refresh never displaces a swap's job), the job the copy
//     thread is drawing, and the rules that close the race of 2026-11-11: by default a swap completes only once its own job is done
//     (the family hands the surface the swap replaces back to WindowServer at the completion, and WindowServer draws its next frame
//     into it at once; no read of it is left by then); with native-gop-display-defer=1 only a swap that takes a surface off the
//     screen while the copy thread reads it waits. A refresh copy in the way stops at its next row.
//   - The fence rule: a job is drawn only once the GPU retired the fence of its swap (never a frame still being drawn: the previous
//     one stays on the panel); a frame whose wait hit the hang guard is retried on the next ticks.
//   - The panel (copy thread): flipped or not, whether the boot framebuffer holds the composition, where the cursor was drawn; the
//     plan of a job (flip it, compose the whole panel, or only the cursor's old and new rectangles).
//   - Refresh copies: the ticks after a frame (1, 2, 4, 8, 16, 30) and which of them a fence-covered frame still needs.
//   - Damage (2026-11-12): the swap's dirty region (IOMFBSwapRec's, as the family keeps it in the request), so a frame whose GPU work
//     was fence-covered recomposes only what changed since the frame before it; the audit points that check the region against the
//     panel, and the plan's rules for when the whole panel is composed instead.
//   - The panel before the first frame: left to a verbose boot's text console, black otherwise (startPlan).
#pragma once
#include <stdint.h>
#include <string.h>
#if __has_include("SurfacePixels.h")
#include "SurfacePixels.h"
#else
#include "../../../common/include/SurfacePixels.h"
#endif

namespace gopcompose {

constexpr uint32_t fourcc(char a, char b, char c, char d)
{
  return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) | (uint32_t(uint8_t(c)) << 8) | uint32_t(uint8_t(d));
}
static constexpr uint32_t kFormatBGRA = fourcc('B', 'G', 'R', 'A');
static constexpr uint32_t kFormatRGhA = fourcc('R', 'G', 'h', 'A');
static constexpr uint32_t kFormatB3A8 = fourcc('b', '3', 'a', '8');
static constexpr uint32_t kFormatW30R = fourcc('w', '3', '0', 'r');
static constexpr uint32_t kFormatL10R = fourcc('l', '1', '0', 'r');
static constexpr uint32_t kFormatR10K = fourcc('R', '1', '0', 'k');
// '&BGA': Apple's lossless-compressed spelling of BGRA, one plane. macOS 27.3's WindowServer takes it for its framebuffers on the
// Mac17,11 identity (2026-11-13, ram-k273-desk-dev-s1b: "a frame surface 3200x2136 format 0x26424741 row 3200 ... is not read").
// Nothing here compresses: the Metal plugin's frontend renders a planar surface at its plane's address and rows, so plane 0 holds
// plain BGRA rows (NativeGopDisplay::openSource reads it as such).
static constexpr uint32_t kFormatBGRALossless = fourcc('&', 'B', 'G', 'A');

// Single-pipe Source-Split DMA0 HW cursor default (Z53b): enabled by default; piano-dpu-cursor=0
// or native-gop-display-hw-cursor=0 remains available as an emergency override.
static constexpr unsigned kDefaultHwCursorEnabled = 1u;

constexpr bool resolveHwCursorMode(bool flipMode, unsigned cursorMode, unsigned hwCursorArg)
{
    return flipMode && (hwCursorArg != 0u) && (cursorMode != 0u);
}

// The layout a zero-copy flip offers PianoDpu (native-gop-display-flip-lossless=1): an '&BGA' surface with
// one plane of 4-byte elements is offered as plain 'BGRA' at plane 0's offset and rows (the top-level row of such a surface is not its
// pixel pitch: flip4 logged "row 3200" for a 3200-wide frame); every other surface keeps its top-level layout and format, which
// PianoDpu refuses or takes exactly as before. Nothing is read or decoded here; PianoDpu's checks stay the bounds authority.
struct FlipLayout {
    uint64_t offset, rowBytes;
    uint32_t format;
    bool ubwc = false;
    uint64_t metaOffset = 0;
    uint32_t metaRowBytes = 0;
};

inline FlipLayout flipLayout(uint32_t format, uint32_t planes, uint64_t baseOffset, uint64_t baseRowBytes, uint64_t planeOffset,
                             uint64_t planeRowBytes, uint64_t planeBytesPerElement, bool losslessEnabled,
                             bool ubwcEnabled = false, uint64_t metaOffset = 0, uint64_t metaRowBytes = 0,
                             uint64_t metaBytesPerElement = 0)
{
    if (ubwcEnabled && format == kFormatBGRALossless && planes == 2 &&
        planeBytesPerElement == 4 && metaBytesPerElement == 1 &&
        (planeOffset & 4095u) == 0 && (planeRowBytes % 256) == 0 &&
        (metaOffset & 4095u) == 0 && (metaRowBytes % 64) == 0 && metaRowBytes <= 0xffffu)
        return {planeOffset, planeRowBytes, kFormatBGRA, true, metaOffset, uint32_t(metaRowBytes)};
    if (losslessEnabled && format == kFormatBGRALossless && planes == 1 && planeBytesPerElement == 4)
        return {planeOffset, planeRowBytes, kFormatBGRA, false, 0, 0};
    return {baseOffset, baseRowBytes, format, false, 0, 0};
}

// Producer-tagged &BGA can expose a pixel count as its base stride. Never
// reinterpret a linear surface or use this fallback without a GPU tag.
inline bool taggedPitchMatches(uint32_t format, uint64_t width, uint64_t baseRowBytes, uint64_t pixelPitch)
{
    if (!width || width > 8192 || pixelPitch < width * 4) return false;
    return !baseRowBytes || baseRowBytes == pixelPitch ||
           (format == kFormatBGRALossless && baseRowBytes == width && pixelPitch == ((width * 4 + 255) & ~255ull));
}

struct CursorLayout {
    uint64_t offset = 0, rowBytes = 0;
    uint32_t format = 0;
    bool ok = false;
};

inline CursorLayout cursorLayout(uint32_t format, uint32_t planes, uint64_t baseOffset, uint64_t baseRowBytes,
                                 uint64_t plane0Offset, uint64_t plane0RowBytes, uint64_t plane0Bpe)
{
    if (planes > 1)
        return {};
    if (format == kFormatBGRA) {
        if (planes == 1 && plane0RowBytes)
            return {plane0Offset, plane0RowBytes, kFormatBGRA, true};
        return {baseOffset, baseRowBytes, kFormatBGRA, true};
    }
    if (format == kFormatBGRALossless && planes == 1 && plane0Bpe == 4 && plane0RowBytes)
        return {plane0Offset, plane0RowBytes, kFormatBGRA, true};
    return {};
}

// Explicitly producer-tagged single-buffer packed UBWC4 layout matching ubwc_a740.h
// (flag/meta plane at offset 0, macrotile pixel plane at 4 KiB-aligned flag end).
inline FlipLayout ubwcPackedFlipLayout(uint32_t format, uint32_t width, uint32_t height, uint64_t allocBytes,
                                       bool ubwcEnabled, bool producerTagged)
{
    if (!ubwcEnabled || !producerTagged || (format != kFormatBGRA && format != kFormatBGRALossless) ||
        width < 16 || height < 16 || width > 8192 || height > 8192)
        return {};
    const uint64_t flagPitch = (((uint64_t(width) + 15u) / 16u) + 63u) & ~63ull;
    const uint64_t flagRows = (((uint64_t(height) + 3u) / 4u) + 15u) & ~15ull;
    const uint64_t flagBytes = (flagPitch * flagRows + 4095u) & ~4095ull;
    const uint64_t pixelPitch = (uint64_t(width) * 4u + 255u) & ~255ull;
    const uint64_t pixelRows = (uint64_t(height) + 15u) & ~15ull;
    const uint64_t pixelBytes = (pixelPitch * pixelRows + 4095u) & ~4095ull;
    if (pixelPitch > 0xffffu || flagPitch > 0xffffu || allocBytes < flagBytes + pixelBytes)
        return {};
    return {flagBytes, pixelPitch, kFormatBGRA, true, 0, uint32_t(flagPitch)};
}

// Deterministic SurfacePixels.h -> FlipLayout resolution for TurnipMetal (GpuFrame active).
// For 1-plane '&BGA' surfaces, SurfacePixels.h places UBWC 4.0 metadata flags at plane.offset
// and macrotile pixels at plane.offset + flagsBytes (zero PA-registry queries).
inline FlipLayout surfacePixelsFlipLayout(uint32_t format, const SurfacePlane &plane0,
                                          uint64_t baseOffset, uint64_t baseRowBytes,
                                          bool losslessEnabled, bool ubwcEnabled)
{
    if (format == kFormatBGRALossless && plane0.planes == 1) {
        const SurfacePixels px = surfacePixels(plane0);
        if (px.flagsBytesPerRow != 0) {
            if (!ubwcEnabled)
                return {baseOffset, baseRowBytes, format, false, 0, 0};
            return {px.offset, px.bytesPerRow, kFormatBGRA, true,
                    px.offset - px.flagsBytes, px.flagsBytesPerRow};
        }
        if (losslessEnabled && px.bytesPerPixel == 4)
            return {px.offset, px.bytesPerRow, kFormatBGRA, false, 0, 0};
    }
    return {baseOffset, baseRowBytes, format, false, 0, 0};
}

// Classify a GpuFrame callPlatformFunction probe/wait status:
//   - kIOReturnUnsupported (0xe00002c7) -> legacy NativeAdrenoMetalV2 fallback
//   - any other status (Success, Timeout, NotReady, NotResponding) -> GpuFrame active
constexpr int32_t kIOReturnUnsupportedCode = static_cast<int32_t>(0xe00002c7u);
constexpr int32_t kIOReturnTimeoutCode = static_cast<int32_t>(0xe00002d6u);

struct GpuFrameOutcome {
    bool active = false;
    bool retired = true;
    bool covered = false;
    bool answered = false;
};

constexpr GpuFrameOutcome classifyGpuFrameStatus(int32_t status)
{
    if (status == kIOReturnUnsupportedCode)
        return {false, true, false, false};
    const bool ok = status == 0;
    const bool timedOut = status == kIOReturnTimeoutCode;
    return {true, !timedOut, ok, ok || timedOut};
}
static constexpr uint32_t kBlack = 0xff000000u;
static constexpr unsigned kLayers = 4;         // the family's layers in a swap (IOMFBSwapIORequest: surfaces at 2944 + 8 * i)
static constexpr unsigned kRefreshTicks = 30;  // refresh copies on ticks 1, 2, 4, 8, 16 and 30 after a frame

inline int64_t min64(int64_t a, int64_t b) {return a < b ? a : b;}
inline int64_t max64(int64_t a, int64_t b) {return a > b ? a : b;}

// ------------------------------------------------------------------------------------------------------------------- geometry
struct Rect {
  int32_t x = 0, y = 0, w = 0, h = 0;
  bool empty() const {return w <= 0 || h <= 0;}
  int64_t right() const {return int64_t(x) + w;}
  int64_t bottom() const {return int64_t(y) + h;}
  int64_t area() const {return empty() ? 0 : int64_t(w) * h;}
  bool operator==(const Rect &o) const {return x == o.x && y == o.y && w == o.w && h == o.h;}
};
// [x0, x1) x [y0, y1), empty when either side is; coordinates far outside any panel are clamped first.
inline Rect makeRect(int64_t x0, int64_t y0, int64_t x1, int64_t y1)
{
  const int64_t limit = int64_t(1) << 29;   // a width or height up to 2^30 still fits int32_t
  x0 = max64(-limit, min64(limit, x0));
  y0 = max64(-limit, min64(limit, y0));
  x1 = max64(-limit, min64(limit, x1));
  y1 = max64(-limit, min64(limit, y1));
  if (x1 <= x0 || y1 <= y0) return {};
  return {int32_t(x0), int32_t(y0), int32_t(x1 - x0), int32_t(y1 - y0)};
}
inline Rect panelRect(uint32_t width, uint32_t height) {return makeRect(0, 0, width, height);}
inline Rect intersect(const Rect &a, const Rect &b)
{
  if (a.empty() || b.empty()) return {};
  return makeRect(max64(a.x, b.x), max64(a.y, b.y), min64(a.right(), b.right()), min64(a.bottom(), b.bottom()));
}
// The bounding box (an empty side is ignored).
inline Rect unite(const Rect &a, const Rect &b)
{
  if (a.empty()) return b;
  if (b.empty()) return a;
  return makeRect(min64(a.x, b.x), min64(a.y, b.y), max64(a.right(), b.right()), max64(a.bottom(), b.bottom()));
}

struct BaseGeometry {
  Rect source, destination;
};

// What a cursor change redraws: where the cursor was drawn and where it is now (both on the panel already). One rectangle when they
// overlap or their bounding box is at most twice the two, else the two apart (a jump across the screen redraws 2 x 128 x 128 pixels,
// not the box between them).
struct Damage {
  unsigned count = 0;
  Rect rect[2];
};
inline Damage cursorDamage(const Rect &drawn, const Rect &now)
{
  Damage d;
  if (drawn.empty() && now.empty()) return d;
  if (drawn.empty() || now.empty()) {
    d.rect[d.count++] = drawn.empty() ? now : drawn;
    return d;
  }
  const Rect box = unite(drawn, now);
  if (!intersect(drawn, now).empty() || box.area() <= 2 * (drawn.area() + now.area())) {
    d.rect[d.count++] = box;
    return d;
  }
  d.rect[0] = drawn;
  d.rect[1] = now;
  d.count = 2;
  return d;
}

// --------------------------------------------------------------------------------------------------------------------- pixels
// round(a * b / 255) for a, b in [0, 255], exactly.
inline uint32_t mul255(uint32_t a, uint32_t b)
{
  const uint32_t t = a * b + 128;
  return (t + (t >> 8)) >> 8;
}
// Straight-alpha 'BGRA' pixel (the little-endian word 0xAARRGGBB, what WindowServer Layer 1 cursor surfaces hold)
// over an opaque panel pixel: each channel (src * alpha + dst * (255 - alpha)) / 255, matching DpuCursor
// DRM_MODE_BLEND_COVERAGE (0x00000602u). Fully transparent (alpha == 0): dst as it is.
inline uint32_t blendOver(uint32_t dst, uint32_t src)
{
  const uint32_t alpha = src >> 24;
  if (alpha == 255) return src;
  if (!alpha) return dst;
  const uint32_t inverse = 255 - alpha;
  uint32_t out = kBlack;
  for (unsigned shift = 0; shift < 24; shift += 8) {
    const uint32_t t = (src >> shift & 255) * alpha + (dst >> shift & 255) * inverse + 128;
    out |= ((t + (t >> 8)) >> 8) << shift;
  }
  return out;
}
inline void blendSpan(uint32_t *dst, const uint32_t *src, uint32_t count)
{
  for (uint32_t i = 0; i < count; i++) dst[i] = blendOver(dst[i], src[i]);
}

// A half float's value in [0, 1] as a byte, in integer arithmetic (no floating point in the kernel).
inline uint8_t halfToByte(uint16_t half)
{
  const unsigned exponent = (half >> 10) & 31, mantissa = half & 1023;
  if (half & 0x8000 || (exponent == 31 && mantissa)) return 0;   // negative or NaN
  if (exponent >= 15) return 255;                                 // 1.0 and above
  const uint32_t scaled = (exponent ? 1024 + mantissa : mantissa) * 255;   // value * 255 = scaled * 2^(exponent - 25), subnormals 2^-24
  const unsigned shift = exponent ? 25 - exponent : 24;
  return static_cast<uint8_t>((scaled + (1u << (shift - 1))) >> shift);
}
// Perceptual HDR tone-mapping (pure integer arithmetic; SDR [0..0.85] untouched, highlights compressed smoothly into [217..255]).
inline uint8_t halfToByteHdr(uint16_t half)
{
  const unsigned exponent = (half >> 10) & 31, mantissa = half & 1023;
  if (half & 0x8000 || (exponent == 31 && mantissa)) return 0;   // negative or NaN
  if (exponent == 31) return 255;                                 // +Inf
  uint32_t v10 = 0;                                               // 1024 == 1.0
  if (exponent < 15) {
    const unsigned shift = exponent ? 15 - exponent : 14;
    const uint32_t sig = exponent ? (1024u + mantissa) : mantissa;
    v10 = (sig + (1u << (shift - 1))) >> shift;
  } else {
    const unsigned expShift = exponent - 15;
    v10 = expShift >= 6 ? 65535u : ((1024u + mantissa) << expShift);
  }
  if (v10 <= 870u) return halfToByte(half);
  const uint32_t ex = v10 - 870u;
  const uint32_t out = 217u + (38u * ex + (ex + 340u) / 2u) / (ex + 340u);
  return static_cast<uint8_t>(out > 255u ? 255u : out);
}
inline uint8_t xr10ToByteHdr(uint32_t value)
{
  if (value <= 384u) return 0;
  if (value <= 817u) return static_cast<uint8_t>((value - 384u) * 255u / 510u);
  const uint32_t ex = value - 817u;
  const uint32_t out = 217u + (38u * ex) / (ex + 85u);
  return static_cast<uint8_t>(out > 255u ? 255u : out);
}
// ST 2084 PQ (10-bit code [0..1023]) -> BT.2390-style highlight rolloff -> sRGB 8-bit byte.
inline uint8_t pq10ToByte(uint32_t code10)
{
  static constexpr uint8_t kKnots[17] = {0, 2, 10, 25, 44, 68, 98, 134, 180, 222, 234, 242, 248, 251, 253, 254, 255};
  if (code10 >= 1023u) return 255;
  const uint32_t seg = code10 >> 6, rem = code10 & 63u;
  const uint32_t lo = kKnots[seg], hi = kKnots[seg + 1u];
  return static_cast<uint8_t>(lo + ((hi - lo) * rem + 32u) / 64u);
}
// The conversion tables, made once.
struct Tables {
  uint8_t half[16384];   // 'RGhA': indexed by a half float >> 2 (8 bits of mantissa left, finer than a byte's step in [0, 1]);
                         // +infinity shares its index with NaNs and reads 0 (Core Animation's frames hold none)
  uint8_t xr10[1024];    // 'b3a8'/'w30r': a 10-bit extended-range channel (384 is 0.0, 894 is 1.0)
  uint8_t rgb10[1024];   // 'l10r'/'R10k': straight 10-bit or PQ ST 2084 10-bit channel -> 8-bit panel byte
  void init(bool hdrToneMap = false, bool pqMode = false)
  {
    for (uint32_t index = 0; index < 16384; index++) {
      const uint16_t h = static_cast<uint16_t>(index << 2 | 2);
      half[index] = hdrToneMap ? halfToByteHdr(h) : halfToByte(h);
    }
    for (uint32_t value = 0; value < 1024; value++) {
      xr10[value] = hdrToneMap
          ? xr10ToByteHdr(value)
          : (value <= 384 ? 0 : value >= 894 ? 255 : static_cast<uint8_t>((value - 384) * 255 / 510));
      rgb10[value] = pqMode ? pq10ToByte(value) : static_cast<uint8_t>((value * 255u + 511u) / 1023u);
    }
  }
};
// Apple's spellings for a compressed layout: the pixel format of its plain rows, when it holds such (SurfacePixels.h).
inline uint32_t plainFormat(uint32_t format)
{
  switch (format) {
  case kFormatBGRALossless: return kFormatBGRA;
  case fourcc('&', 'R', 'h', 'A'): return kFormatRGhA;
  case fourcc('&', 'b', '3', '8'): return kFormatB3A8;
  default: return format;
  }
}
inline bool baseFormat(uint32_t format)
{
  return format == kFormatBGRA || format == kFormatRGhA || format == kFormatB3A8 ||
         format == kFormatW30R || format == kFormatL10R || format == kFormatR10K;
}
inline unsigned bytesPerPixel(uint32_t format) {return format == kFormatRGhA ? 8 : 4;}

// Only visible bytes of the final row need to be mapped.
inline bool surfaceRowsFit(uint64_t length, uint64_t offset, uint64_t stride, uint64_t rowBytes, uint64_t height)
{
  if (!height || stride < rowBytes || offset > length || rowBytes > length - offset) return false;
  return height == 1 || stride <= (length - offset - rowBytes) / (height - 1);
}

// count pixels as read from a base surface into out (0xAARRGGBB). 'BGRA', 'b3a8', 'w30r', 'l10r', 'R10k' may convert in place.
inline void convertSpan(uint32_t format, const void *src, uint32_t *out, uint32_t count, const Tables &t)
{
  if (format == kFormatBGRA) {
    if (src != out) memmove(out, src, size_t(count) * 4);
    return;
  }
  if (format == kFormatB3A8 || format == kFormatW30R) {   // blue in the low bits, as BGR10A2; alpha (the second plane) is not shown
    const uint8_t *p = static_cast<const uint8_t *>(src);
    for (uint32_t x = 0; x < count; x++) {
      uint32_t bgr;
      memcpy(&bgr, p + size_t(x) * sizeof(bgr), sizeof(bgr));
      out[x] = kBlack | uint32_t(t.xr10[bgr >> 20 & 1023]) << 16 | uint32_t(t.xr10[bgr >> 10 & 1023]) << 8 | t.xr10[bgr & 1023];
    }
    return;
  }
  if (format == kFormatL10R) {   // little-endian A2R10G10B10: R[29:20] G[19:10] B[9:0]
    const uint8_t *p = static_cast<const uint8_t *>(src);
    for (uint32_t x = 0; x < count; x++) {
      uint32_t rgb;
      memcpy(&rgb, p + size_t(x) * sizeof(rgb), sizeof(rgb));
      out[x] = kBlack | uint32_t(t.rgb10[rgb >> 20 & 1023]) << 16 | uint32_t(t.rgb10[rgb >> 10 & 1023]) << 8 | t.rgb10[rgb & 1023];
    }
    return;
  }
  if (format == kFormatR10K) {   // big-endian 30RGB: R[31:22] G[21:12] B[11:2]
    const uint8_t *p = static_cast<const uint8_t *>(src);
    for (uint32_t x = 0; x < count; x++) {
      const uint8_t *q = p + size_t(x) * 4;
      const uint32_t be = (uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | uint32_t(q[3]);
      out[x] = kBlack | uint32_t(t.rgb10[be >> 22 & 1023]) << 16 | uint32_t(t.rgb10[be >> 12 & 1023]) << 8 | t.rgb10[be >> 2 & 1023];
    }
    return;
  }
  uint64_t rgba;   // 'RGhA': red in the low half
  for (uint32_t x = 0; x < count; x++) {
    memcpy(&rgba, static_cast<const uint8_t *>(src) + size_t(x) * 8, 8);
    out[x] = kBlack | uint32_t(t.half[rgba >> 2 & 0x3fff]) << 16 | uint32_t(t.half[rgba >> 18 & 0x3fff]) << 8 | t.half[rgba >> 34 & 0x3fff];
  }
}

// A surface's pixels as the composition reads them.
struct RowSource {
  const uint8_t *bytes = nullptr;   // pixel (0, 0) (base offset, or plane 0's offset for 'b3a8', applied)
  uint64_t rowBytes = 0;
  uint32_t width = 0, height = 0, format = 0;
};

// The overlay: layer 1, WindowServer's cursor.
struct Overlay {
  bool visible = false;        // layer 1 has a surface
  int32_t x = 0, y = 0;        // where the surface's pixel (0, 0) is on the panel (the swap's layer-1 origin)
  Rect glyph;                  // the part of the surface drawn (surface coordinates)
  int32_t hotX = 0, hotY = 0;  // its hot spot (surface coordinates, inside the glyph): logged; drawing the glyph at its place puts it
                               // where WindowServer wants it
};
// IOSurface::getImageOriginAndExtents's six words, as AppleParavirtDisplay::program_hardware_cursor_gated uses them: the glyph's
// rectangle in the surface (x, y, width, height), then the hot spot (x, y) inside it. A missing or empty rectangle, one that starts
// outside the surface, or a hot spot outside it (AppleParavirtDisplay refuses such a cursor): the whole surface; one that runs past the
// surface is cut.
inline Rect glyphRect(uint32_t width, uint32_t height, const uint32_t *words)
{
  const Rect all = makeRect(0, 0, width, height);
  if (!words || !words[2] || !words[3] || words[0] >= width || words[1] >= height) return all;
  const Rect glyph = makeRect(words[0], words[1], int64_t(words[0]) + min64(words[2], int64_t(width) - words[0]),
                              int64_t(words[1]) + min64(words[3], int64_t(height) - words[1]));
  if (words[4] < words[0] || words[4] >= glyph.right() || words[5] < words[1] || words[5] >= glyph.bottom()) return all;
  return glyph;
}
// True iff IOSurface::getImageOriginAndExtents() returned a valid non-empty cursor glyph + in-bounds hotspot.
// WindowServer sets these on detached hardware cursor IOSurfaces; regular content windows (PiP/banners) leave them zeroed.
inline bool hasValidCursorExtents(uint32_t width, uint32_t height, const uint32_t *words)
{
  if (!words || !words[2] || !words[3] || words[0] >= width || words[1] >= height) return false;
  const int64_t right = int64_t(words[0]) + min64(words[2], int64_t(width) - words[0]);
  const int64_t bottom = int64_t(words[1]) + min64(words[3], int64_t(height) - words[1]);
  return words[4] >= words[0] && int64_t(words[4]) < right &&
         words[5] >= words[1] && int64_t(words[5]) < bottom;
}
inline void hotSpot(const uint32_t *words, int32_t *x, int32_t *y)
{
  *x = words ? int32_t(words[4] & 0x7fffffff) : 0;
  *y = words ? int32_t(words[5] & 0x7fffffff) : 0;
}
// The glyph's rectangle on the panel, clipped at its edges; empty when hidden or entirely off the panel.
inline Rect overlayOnPanel(const Overlay &o, uint32_t panelWidth, uint32_t panelHeight)
{
  if (!o.visible || o.glyph.empty()) return {};
  return intersect(makeRect(int64_t(o.x) + o.glyph.x, int64_t(o.y) + o.glyph.y, int64_t(o.x) + o.glyph.right(),
                            int64_t(o.y) + o.glyph.bottom()),
                   panelRect(panelWidth, panelHeight));
}
// Where row y of the panel meets the overlay within [x0, x1): the panel span [from, to) and the surface pixel (sx, sy) at from.
struct Span {
  int32_t from = 0, to = 0, sx = 0, sy = 0;
  bool empty() const {return to <= from;}
};
inline Span overlaySpan(const Overlay &o, const Rect &onPanel, int32_t y, int32_t x0, int32_t x1)
{
  Span s;
  if (onPanel.empty() || y < onPanel.y || y >= onPanel.bottom()) return s;
  s.from = int32_t(max64(x0, onPanel.x));
  s.to = int32_t(min64(x1, onPanel.right()));
  if (s.to <= s.from) return {};
  s.sx = int32_t(int64_t(s.from) - o.x);
  s.sy = int32_t(int64_t(y) - o.y);
  return s;
}

// One row y of a panel rectangle [x0, x1), in three steps the kernel times apart. line is indexed by panel x (the panel's width);
// scratch holds (x1 - x0) * 8 bytes. Uncached memory is read once per row, in one run (single uncached loads are the copy's cost).
// 1. The base's part of the row: into line for 4-byte formats, into scratch for 'RGhA'. Returns its pixels from x0 (0: none there).
inline uint32_t readBaseSpan(uint32_t *line, void *scratch, int32_t y, int32_t x0, int32_t x1, const RowSource *base)
{
  if (!base || !base->bytes || !baseFormat(base->format) || y < 0 || uint32_t(y) >= base->height || x0 < 0 || x1 <= x0 ||
      uint32_t(x0) >= base->width)
    return 0;
  const uint32_t count = uint32_t(min64(x1, base->width) - x0);
  const unsigned pixelBytes = bytesPerPixel(base->format);
  const uint8_t *src = base->bytes + uint64_t(y) * base->rowBytes + uint64_t(x0) * pixelBytes;
  memcpy(base->format == kFormatRGhA ? scratch : static_cast<void *>(line + x0), src, size_t(count) * pixelBytes);
  return count;
}
// 2. Converted in place; black where the base has no pixel.
inline void convertBaseSpan(uint32_t *line, const void *scratch, int32_t x0, int32_t x1, uint32_t count, const RowSource *base,
                            const Tables &t)
{
  if (count) convertSpan(base->format, base->format == kFormatRGhA ? scratch : line + x0, line + x0, count, t);
  for (int64_t x = int64_t(x0) + count; x < x1; x++) line[x] = kBlack;
}
// 3. The overlay over it: its part of the row read in one run into scratch (4 bytes a pixel), blended. Returns the pixels blended.
inline uint32_t blendOverlayRow(uint32_t *line, void *scratch, int32_t y, int32_t x0, int32_t x1, const RowSource *overlay,
                                const Overlay &o, const Rect &onPanel)
{
  if (!overlay || !overlay->bytes || overlay->format != kFormatBGRA) return 0;
  const Span s = overlaySpan(o, onPanel, y, x0, x1);
  if (s.empty() || s.sx < 0 || s.sy < 0 || uint32_t(s.sy) >= overlay->height || int64_t(s.sx) + (s.to - s.from) > overlay->width)
    return 0;
  const uint32_t count = uint32_t(s.to - s.from);
  memcpy(scratch, overlay->bytes + uint64_t(s.sy) * overlay->rowBytes + uint64_t(s.sx) * 4, size_t(count) * 4);
  blendSpan(line + s.from, static_cast<const uint32_t *>(scratch), count);
  return count;
}
// The three at once (the host tests' composition).
inline void composeRow(uint32_t *line, void *scratch, int32_t y, int32_t x0, int32_t x1, const RowSource *base, const RowSource *overlay,
                       const Overlay &o, const Rect &onPanel, const Tables &t)
{
  const uint32_t count = readBaseSpan(line, scratch, y, x0, x1, base);
  convertBaseSpan(line, scratch, x0, x1, count, base, t);
  blendOverlayRow(line, scratch, y, x0, x1, overlay, o, onPanel);
}

// --------------------------------------------------------------------------------------------------------------------- damage
// The swap's dirty region (2026-11-12): IOMobileFramebufferLegacy::swap_submit copies 16 bytes of the client's IOMFBSwapRec (+664)
// into the request at +417 and the low bit of rec +716 to +552; getCurrentDirtyRegion_gated() hands +417 out when that bit is set
// (the k27 collection's IOMobileGraphicsFamily, read with the k27 tree's scripts/kc-disasm.py). The 16 bytes are an IOMFBRect, the type
// of the layers' rectangles beside it (+17 + 16 i source, +81 + 16 i destination, whose words AppleParavirtDisplay passes as ints):
// x, y, width, height in panel pixels. What the region means is WindowServer's: taken as the part of the frame that differs from the
// frame swapped before it (a panel's partial update); the audit below checks that against the panel and turns damage off if not.
// Words that cannot be panel pixels (a coordinate or size past 2^16: a float, a flag word) are no region: the frame is composed whole.
struct DirtyRegion {
  bool known = false;   // the swap says what changed (its bit, sane words)
  Rect rect;            // with known: clipped to the panel; empty means nothing in layer 0 changed
};
inline DirtyRegion dirtyRegion(bool valid, const uint32_t *words, uint32_t panelWidth, uint32_t panelHeight)
{
  DirtyRegion d;
  if (!valid || !words) return d;
  const uint32_t limit = 1u << 16;
  if (words[0] >= limit || words[1] >= limit || words[2] > limit || words[3] > limit) return d;
  d.known = true;
  d.rect = intersect(makeRect(words[0], words[1], int64_t(words[0]) + words[2], int64_t(words[1]) + words[3]),
                     panelRect(panelWidth, panelHeight));
  return d;
}
// The swaps programmed must follow one another: a region names what changed since the frame before it, so a swap that never reached
// the driver (the family drops obsolete, aborted, no-op and dummy swaps in clean_queue_gated, the driver those with drop reasons; a
// cancelled one never comes) takes its change along. The family numbers the swaps it starts (+980, one after the other, cursor swaps
// included): a programmed swap whose number does not follow the last one makes the next frame whole (the gap may have been a frame
// even when the swap after it moves only the cursor; also the first swap, and a number that goes back). Spurious gaps (a cancelled
// swap) only cost a whole composition.
struct SwapSequence {
  bool have = false, gap = true;
  uint32_t last = 0;
  void next(uint32_t id)   // every programmed swap, in order
  {
    if (!have || id != last + 1) gap = true;
    have = true;
    last = id;
  }
  bool takeGap()           // a new frame: whether a swap went missing since the last frame (then it is whole)
  {
    const bool g = gap;
    gap = false;
    return g;
  }
};
// Up to kAuditPoints panel pixels outside a plan's rectangles and the cursor's old and new rectangles (where the panel must still
// show the frame before: the dirty region said nothing changed there), spread over the panel by a small generator whose state the
// caller keeps (each job samples other points). The caller compares each point's composition from the new frame with the panel.
static constexpr unsigned kAuditPoints = 32;
struct AuditPoints {
  unsigned count = 0;
  int32_t x[kAuditPoints], y[kAuditPoints];
};
inline uint32_t auditRandom(uint32_t &state)
{
  state = state * 1664525u + 1013904223u;   // Numerical Recipes' LCG; the high bits are the usable ones
  return state >> 8;
}
inline bool inside(const Rect &r, int32_t x, int32_t y) {return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();}
inline AuditPoints auditPoints(uint32_t &state, uint32_t panelWidth, uint32_t panelHeight, const Rect *exclude, unsigned excludeCount,
                               unsigned want = kAuditPoints)
{
  AuditPoints p;
  if (!panelWidth || !panelHeight) return p;
  if (want > kAuditPoints) want = kAuditPoints;
  for (unsigned tries = 0; tries < 4 * want && p.count < want; tries++) {
    const int32_t x = int32_t(auditRandom(state) % panelWidth), y = int32_t(auditRandom(state) % panelHeight);
    bool excluded = false;
    for (unsigned i = 0; i < excludeCount && !excluded; i++) excluded = inside(exclude[i], x, y);
    if (excluded) continue;
    p.x[p.count] = x;
    p.y[p.count] = y;
    p.count++;
  }
  return p;
}

// --------------------------------------------------------------------------------------------------------------------- layers
// One swap as the family hands it over (IOMFBSwapIORequest): bit i of the mask (+984) says layer i is part of it; its surface (+2944
// + 8 * i) is what the layer shows from then on, nullptr turning it off (AppleParavirtDisplay: a null layer-1 surface hides its host
// cursor); a layer whose bit is clear stays as it is. A layer's rectangles are read when its bit is set. dirty: the swap's dirty region
// (above), used for a new frame on layer 0.
struct SwapLayers {
  BaseGeometry geometry;
  uint32_t mask = 0;
  uint8_t geometryMask = 0;
  Rect source[kLayers];
  Rect destination[kLayers];
  const void *surface[kLayers] = {};
  BaseGeometry cursor;              // layer 1's source and destination rectangles
  BaseGeometry contentOverlayGeom;  // logical layer 2's source and destination rectangles (3-layer MPO)
  bool contentOverlayValid = false; // true when layer 2 carries an active/cleared hardware overlay role
  DirtyRegion dirty;
};
struct LayerState {
  BaseGeometry geometry;   // what each layer shows
  const void *surface[kLayers] = {};
  BaseGeometry cursor;              // layer 1's source and destination rectangles
  BaseGeometry contentOverlayGeom;  // logical layer 2's source and destination rectangles (3-layer MPO)
  bool contentOverlayActive = false; // true ONLY when layer 2 holds an active 3-layer MPO overlay (swap.contentOverlayValid)
};
struct LayerChange {
  bool base = false;        // layer 0 has a new frame (a surface, possibly the same one again)
  bool baseOff = false;     // layer 0 was turned off: the panel shows black under the overlay
  bool overlay = false;     // layer 1 (cursor) was shown, moved, given another image or hidden
  bool contentOverlay = false;    // logical layer 2 (MPO overlay) was shown, moved, updated, or hidden
  bool contentOverlayOff = false; // logical layer 2 (MPO overlay) was turned off
  bool other = false;       // layer 2 (non-MPO) or 3 is part of the swap
  const void *taken[kLayers] = {};      // the surface each layer takes on (the state's new references)
  const void *released[kLayers] = {};   // the surface each layer gives up: off the screen once the swap completes
};
inline LayerChange applySwap(LayerState &state, const SwapLayers &swap)
{
  LayerChange c;
  for (unsigned i = 0; i < kLayers; i++) {
    if (!(swap.mask >> i & 1)) continue;
    const void *next = swap.surface[i], *previous = state.surface[i];
    if (next != previous) {
      c.taken[i] = next;
      c.released[i] = previous;
    }
    if (i == 0) {
      state.geometry = swap.geometry;
      c.base = next != nullptr;
      c.baseOff = !next && previous;
    } else if (i == 1) {
      c.overlay = next || previous;   // hidden -> hidden changes nothing
      if (next) {
        state.cursor = swap.cursor;
      }
    } else if (i == 2 && swap.contentOverlayValid) {
      const bool wasActive = state.contentOverlayActive && previous != nullptr;
      c.contentOverlay = (next != nullptr) || wasActive;
      c.contentOverlayOff = !next && wasActive;
      state.contentOverlayActive = (next != nullptr);
      if (next) {
        state.contentOverlayGeom = swap.contentOverlayGeom;
      } else {
        state.contentOverlayGeom = {};
      }
    } else {
      if (i == 2) {
        state.contentOverlayActive = false;
        state.contentOverlayGeom = {};
      }
      c.other = true;
    }
    state.surface[i] = next;
  }
  return c;
}

// Fail-closed 3-layer hardware overlay / MPO swap validator (runs in NativeGopDisplay::verify_swap
// when piano-dpu-multilayer=1). Returns false to reject ineligible multi-layer swaps back to
// QuartzCore/WindowServer GPU single-layer composition before hardware programming.
struct OverlaySwapCheck {
  uint32_t format = 0;
  uint32_t planes = 0;
  uint64_t width = 0, height = 0;
  uint64_t offset = 0, rowBytes = 0, allocBytes = 0;
  bool ubwcCompressed = false;
  Rect src{};
  Rect dst{};
  uint32_t rotation = 0;
  uint32_t uiEdgeMode = 0;
  uint32_t uiSoftEdgeBits = 0;
  uint8_t edrCompEnable = 0;
};

enum class MultiLayerReject : uint8_t {
  none = 0,
  tooManyLayers,
  unsupportedTransform,
  unsupportedBlendOrEdr,
  unsupportedFormat,
  ubwcOverlayUnsupported,
  scaledNotAllowed,
  geometryOutOfBounds,
  strideOrAlignInvalid,
  slotOverflow,
  seamSliverTooNarrow,
};

// Per-reason verify_swap() refusal counters so multi-layer fallback causes remain visible
// via sysctl (machdep.native_gop_verify_swap_stats) even after the initial per-reason boot logs.
enum class VerifySwapRefusal : uint8_t {
  SlotKindOther = 0,
  TopologyZOrder = 1,
  OverlayRuntimeOff = 2,
  BaseOrCursorAttrs = 3,
  UnknownRetainedBase = 4,
  BaseFormatLayout = 5,
  OverlayAttrsOrTransform = 6,
  OverlayUbwc = 7,
  OverlayFormat = 8,
  OverlayScaled = 9,
  OverlayGeometry = 10,
  Count = 11,
};

constexpr const char *verifySwapRefusalName(VerifySwapRefusal r)
{
  switch (r) {
  case VerifySwapRefusal::SlotKindOther:           return "kind_other";
  case VerifySwapRefusal::TopologyZOrder:          return "topo";
  case VerifySwapRefusal::OverlayRuntimeOff:       return "ov_rt_off";
  case VerifySwapRefusal::BaseOrCursorAttrs:       return "bc_attr";
  case VerifySwapRefusal::UnknownRetainedBase:     return "unk_base";
  case VerifySwapRefusal::BaseFormatLayout:        return "base_fmt";
  case VerifySwapRefusal::OverlayAttrsOrTransform: return "ov_attr";
  case VerifySwapRefusal::OverlayUbwc:             return "ov_ubwc";
  case VerifySwapRefusal::OverlayFormat:           return "ov_fmt";
  case VerifySwapRefusal::OverlayScaled:           return "ov_scale";
  case VerifySwapRefusal::OverlayGeometry:         return "ov_geom";
  case VerifySwapRefusal::Count:
  default:                                         return "none";
  }
}

constexpr VerifySwapRefusal classifyOverlayReject(MultiLayerReject rej)
{
  switch (rej) {
  case MultiLayerReject::unsupportedTransform:
  case MultiLayerReject::unsupportedBlendOrEdr:
    return VerifySwapRefusal::OverlayAttrsOrTransform;
  case MultiLayerReject::ubwcOverlayUnsupported:
    return VerifySwapRefusal::OverlayUbwc;
  case MultiLayerReject::unsupportedFormat:
    return VerifySwapRefusal::OverlayFormat;
  case MultiLayerReject::scaledNotAllowed:
    return VerifySwapRefusal::OverlayScaled;
  case MultiLayerReject::tooManyLayers:
    return VerifySwapRefusal::TopologyZOrder;
  case MultiLayerReject::geometryOutOfBounds:
  case MultiLayerReject::strideOrAlignInvalid:
  case MultiLayerReject::slotOverflow:
  case MultiLayerReject::seamSliverTooNarrow:
  case MultiLayerReject::none:
  default:
    return VerifySwapRefusal::OverlayGeometry;
  }
}

struct VerifySwapStats {
  static constexpr unsigned kReasonCount = static_cast<unsigned>(VerifySwapRefusal::Count);
  static constexpr uint64_t kPerReasonLogBurst = 4ull;
  static constexpr uint64_t kPerReasonLogStride = 500ull;

  uint64_t totalCalls = 0;
  uint64_t accepted = 0;
  uint64_t rejected = 0;
  uint64_t byReason[kReasonCount]{};
  uint32_t lastRejectSwapID = 0;
  uint32_t lastRejectDetail = 0;
  uint32_t lastReason = kReasonCount;

  void reset()
  {
    totalCalls = accepted = rejected = 0;
    for (uint64_t &c : byReason) c = 0;
    lastRejectSwapID = 0;
    lastRejectDetail = 0;
    lastReason = kReasonCount;
  }

  void noteAccept()
  {
    __atomic_fetch_add(&totalCalls, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&accepted, 1ull, __ATOMIC_RELAXED);
  }

  // Records a rejection and returns true when the caller should emit a rate-limited GOPLOG
  // (first 4 occurrences per distinct reason, then every 500th occurrence of that reason).
  bool noteReject(VerifySwapRefusal reason, uint32_t swapID = 0, uint32_t detail = 0)
  {
    __atomic_fetch_add(&totalCalls, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&rejected, 1ull, __ATOMIC_RELAXED);
    const unsigned idx = static_cast<unsigned>(reason);
    uint64_t n = 0;
    if (idx < kReasonCount)
      n = __atomic_add_fetch(&byReason[idx], 1ull, __ATOMIC_RELAXED);
    __atomic_store_n(&lastRejectSwapID, swapID, __ATOMIC_RELAXED);
    __atomic_store_n(&lastRejectDetail, detail, __ATOMIC_RELAXED);
    __atomic_store_n(&lastReason, idx, __ATOMIC_RELEASE);
    return n <= kPerReasonLogBurst || (n % kPerReasonLogStride) == 0ull;
  }

  uint64_t countOf(VerifySwapRefusal reason) const
  {
    const unsigned idx = static_cast<unsigned>(reason);
    return idx < kReasonCount ? __atomic_load_n(&byReason[idx], __ATOMIC_RELAXED) : 0ull;
  }
};

inline MultiLayerReject validateLayerAttributes(uint32_t rotation, uint32_t uiEdgeMode,
                                                uint32_t uiSoftEdgeBits, uint8_t edrCompEnable)
{
  if (rotation != 0u) return MultiLayerReject::unsupportedTransform;
  if (uiEdgeMode > 1u || (uiSoftEdgeBits & 0x7fffffffu) != 0u || (edrCompEnable & 1u) != 0u)
    return MultiLayerReject::unsupportedBlendOrEdr;
  return MultiLayerReject::none;
}

// Validate the base layer of a proposed 2-content-layer swap: PianoDpu only scans 'BGRA' / '&BGA'
// (linear 0/1-plane or UBWC4 when ubwcEnabled). HDR 'RGhA', 10-bit 'b3a8'/'w30r'/'l10r'/'R10k', etc.
// MUST be rejected in verify_swap() before accepting an overlay, because CPU compose() never draws layer 2.
inline MultiLayerReject validateMultiLayerBase(uint32_t format, uint32_t planes, bool ubwcCompressed,
                                               bool ubwcEnabled, bool linearLayoutOk)
{
  if (format != kFormatBGRA && format != kFormatBGRALossless)
    return MultiLayerReject::unsupportedFormat;
  if (ubwcCompressed)
    return ubwcEnabled ? MultiLayerReject::none : MultiLayerReject::unsupportedFormat;
  if (format == kFormatBGRA)
    return (planes <= 1u && linearLayoutOk) ? MultiLayerReject::none : MultiLayerReject::unsupportedFormat;
  return (planes == 1u && linearLayoutOk) ? MultiLayerReject::none : MultiLayerReject::unsupportedFormat;
}

inline MultiLayerReject validateOverlayLayer(const OverlaySwapCheck &o, uint32_t panelWidth, uint32_t panelHeight,
                                             uint64_t maxSlotBytes = (32ull << 20) - 4ull * 4096ull)
{
  const MultiLayerReject attrRej = validateLayerAttributes(o.rotation, o.uiEdgeMode, o.uiSoftEdgeBits, o.edrCompEnable);
  if (attrRej != MultiLayerReject::none) return attrRej;
  if (o.ubwcCompressed) return MultiLayerReject::ubwcOverlayUnsupported;
  if (o.format != kFormatBGRA || o.planes > 1u) return MultiLayerReject::unsupportedFormat;
  if (o.src.empty() || o.dst.empty() || o.src.x < 0 || o.src.y < 0 || o.dst.x < 0 || o.dst.y < 0 ||
      uint64_t(o.src.x) + uint64_t(o.src.w) > o.width || uint64_t(o.src.y) + uint64_t(o.src.h) > o.height ||
      uint64_t(o.dst.x) + uint64_t(o.dst.w) > panelWidth || uint64_t(o.dst.y) + uint64_t(o.dst.h) > panelHeight ||
      o.width > 8192u || o.height > 8192u)
    return MultiLayerReject::geometryOutOfBounds;
  if (o.src.w != o.dst.w || o.src.h != o.dst.h) return MultiLayerReject::scaledNotAllowed;
  if (o.rowBytes > 0xffffu || o.rowBytes < o.width * 4ull || (o.rowBytes % 64ull) != 0ull || (o.offset % 64ull) != 0ull)
    return MultiLayerReject::strideOrAlignInvalid;
  const uint64_t need = (uint64_t(o.src.y) + uint64_t(o.src.h) - 1ull) * o.rowBytes +
                        (uint64_t(o.src.x) + uint64_t(o.src.w)) * 4ull;
  if (o.offset > maxSlotBytes || need + 4096ull > maxSlotBytes - o.offset ||
      (o.allocBytes && (o.offset > o.allocBytes || need > o.allocBytes - o.offset)))
    return MultiLayerReject::slotOverflow;
  const uint32_t seamX = panelWidth / 2u;
  if (uint32_t(o.dst.x) < seamX && uint32_t(o.dst.x + o.dst.w) > seamX && uint32_t(o.dst.w) > seamX) {
    const uint32_t leftW = seamX - uint32_t(o.dst.x);
    const uint32_t rightW = uint32_t(o.dst.x + o.dst.w) - seamX;
    if (leftW < 4u || rightW < 4u) return MultiLayerReject::seamSliverTooNarrow;
  }
  return MultiLayerReject::none;
}

// --------------------------------------------------------------------------------------------------------------------- the jobs
// What the copy thread draws: a snapshot of the layers (the caller holds a reference to base, overlay, and contentOverlay for the job's life).
struct Job {
  BaseGeometry geometry;
  enum Kind : uint8_t {kNone = 0, kCursor = 1, kFull = 2};
  Kind kind = kNone;
  bool refresh = false;   // a refresh copy (no swap waits for it)
  bool last = false;      // the countdown's last refresh (tick 30): it runs even after a fence-covered frame
  bool fenced = false;    // wait for the GPU's fence first
  uint32_t fence = 0;
  bool flip = false;      // flip mode: a full job may be shown by the DPU itself
  // What of layer 0 the job must compose (damage, 2026-11-12): frameAll, the whole panel (a frame without a dirty region, layer 0
  // off, a forced refresh); else only frameDamage (a frame's dirty region, possibly empty; a cursor job's is empty). A refresh of the
  // countdown has neither: the copy thread recomposes what it drew since its last whole composition, or the whole panel (planJob).
  bool frameAll = true;
  Rect frameDamage;
  bool overlayChanged = false;        // layer 1 (cursor) was shown, moved, given another image or hidden
  bool contentOverlayChanged = false; // logical layer 2 (MPO overlay) was shown, moved, updated, or hidden
  // A swap of the job changed layer 1 together with layer 0, or showed or hid it: WindowServer moves the pointer between its layer and
  // the frame this way, so that change is only right with the job's own frame (erhai PR #571).
  bool ordered = false;
  const void *base = nullptr;           // layer 0 (nullptr: black)
  const void *overlay = nullptr;        // layer 1 cursor (nullptr: hidden)
  const void *contentOverlay = nullptr; // logical layer 2 MPO overlay (nullptr: hidden)
  BaseGeometry cursor;                  // layer 1's source and destination rectangles
  BaseGeometry contentOverlayGeom;      // logical layer 2's source and destination rectangles
  uint64_t serial = 0;    // the order of the jobs: they run in increasing serials
  uint64_t baseSerial = 0;  // newest kFull job's serial carried by this job (0: cursor-only / refresh)
  uint64_t content = 0;   // unchanged by refresh/retry; one presentation per new swap state
  uint64_t cursorContent = 0;   // that of cursor swaps takeCursor moved into the job (0: none); content stays the frame's
  uint64_t holdWatermark = 0;   // active GPU display-hold watermark at swap admission (0: none)
  uint64_t newestContent() const { return cursorContent ? cursorContent : content; }
};
// Per-swap GPU sync state captured at swap_submit() admission time, before IOMobileFramebufferLegacy queues the swap behind an
// earlier frame's VSync/flip. program_hardware_gated() consumes it by swapID so a delayed program step never captures a later
// frame's DisplayHold watermark or fence.
struct SwapSync {
  uint32_t swapID = 0;
  bool valid = false;
  uint64_t holdWatermark = 0;
  bool fenced = false;
  uint32_t fence = 0;
};
struct SwapSyncTable {
  static constexpr unsigned kSlots = 16;   // matches NativeGopDisplay::fSubmitTime[16]
  SwapSync slots[kSlots]{};

  void reset()
  {
    for (unsigned i = 0; i < kSlots; ++i) slots[i] = SwapSync{};
  }
  void record(uint32_t swapID, uint64_t holdWatermark, bool fenced, uint32_t fence)
  {
    if (!swapID || (!holdWatermark && !fenced)) return;
    SwapSync &s = slots[swapID & (kSlots - 1)];
    s.swapID = swapID;
    s.valid = true;
    s.holdWatermark = holdWatermark;
    s.fenced = fenced;
    s.fence = fence;
  }
  void cancel(uint32_t swapID)
  {
    if (!swapID) return;
    SwapSync &s = slots[swapID & (kSlots - 1)];
    if (s.valid && s.swapID == swapID) s = SwapSync{};
  }
  bool take(uint32_t swapID, SwapSync *out)
  {
    if (!swapID || !out) return false;
    SwapSync &s = slots[swapID & (kSlots - 1)];
    if (!s.valid || s.swapID != swapID) return false;
    *out = s;
    s = SwapSync{};
    return true;
  }
};
// Tracks the newest ring-0 GPU fence already waited while draining job.holdWatermark so a merged job carrying both
// holdWatermark and fenced waits on job.fence iff the hold retired cleanly and ring 0 has not already covered job.fence.
struct HoldFenceCover {
  uint32_t waitedRing0 = 0;
  bool hasRing0 = false;

  void noteWaited(uint32_t ring, uint32_t seqno)
  {
    if (ring == 0 && (!hasRing0 || static_cast<int32_t>(seqno - waitedRing0) > 0)) {
      waitedRing0 = seqno;
      hasRing0 = true;
    }
  }
  bool needsFence(const Job &job, bool holdRetired) const
  {
    return holdRetired && job.fenced && (!hasRing0 || static_cast<int32_t>(job.fence - waitedRing0) > 0);
  }
  static void syncJobFence(Job &job, bool tracedFenced, uint32_t tracedFence)
  {
    if (!tracedFenced)
      return;
    if (!job.fenced || (tracedFence && (!job.fence || static_cast<int32_t>(tracedFence - job.fence) > 0))) {
      job.fenced = true;
      if (tracedFence)
        job.fence = tracedFence;
    }
  }
};
// A waiting job and a newer one: the newer state, the larger kind, a refresh only if both were, the fence of whichever has one, the
// union of what both had to compose of layer 0 (the frames merged were never drawn, so each one's change is still to show).
inline Job mergeJobs(const Job &older, const Job &newer)
{
  Job j = newer;
  if (older.kind > j.kind) j.kind = older.kind;
  j.refresh = older.refresh && newer.refresh;
  j.last = j.refresh && (older.last || newer.last);
  if (!newer.fenced && older.fenced) {
    j.fenced = true;
    j.fence = older.fence;
  }
  j.overlayChanged = older.overlayChanged || newer.overlayChanged;
  j.contentOverlayChanged = older.contentOverlayChanged || newer.contentOverlayChanged;
  j.ordered = older.ordered || newer.ordered;
  j.frameAll = older.frameAll || newer.frameAll;
  j.frameDamage = j.frameAll ? Rect() : unite(older.frameDamage, newer.frameDamage);
  if (older.holdWatermark > j.holdWatermark) j.holdWatermark = older.holdWatermark;
  if (!j.baseSerial) j.baseSerial = older.baseSerial;
  return j;
}
struct Slot {   // the copy thread's one waiting job (under the caller's lock)
  bool busy = false;
  Job job;
};
enum class Offer : uint8_t {Taken, Merged, Dropped};
// A refresh never displaces a swap's job (that job draws a newer state anyway); anything else is merged into what waits. Merged: the
// waiting job's references are the caller's to drop (*displaced); Dropped: the new job's.
inline Offer offer(Slot &slot, const Job &job, Job *displaced)
{
  if (!slot.busy) {
    slot.busy = true;
    slot.job = job;
    return Offer::Taken;
  }
  if (job.refresh && !slot.job.refresh) return Offer::Dropped;
  *displaced = slot.job;
  slot.job = mergeJobs(slot.job, job);
  return Offer::Merged;
}
struct Busy {   // the job the copy thread is drawing (under the caller's lock)
  uint64_t serial = 0;   // 0: none
  const void *base = nullptr, *overlay = nullptr, *contentOverlay = nullptr;
  bool refresh = false;  // a refresh copy: it may stop at the next row (abortBusy)
  uint64_t cursor = 0;   // the newest swap whose layer 1 the job has
};
// Whether completing the swap now would hand a surface back to WindowServer that the copy thread is reading.
inline bool readsReleased(const Busy &busy, const LayerChange &change)
{
  if (!busy.serial) return false;
  for (unsigned i = 0; i < kLayers; i++)
    if (change.released[i] &&
        (change.released[i] == busy.base || change.released[i] == busy.overlay || change.released[i] == busy.contentOverlay))
      return true;
  return false;
}
// native-gop-display-defer: when a swap completes.
enum DeferMode : uint32_t {
  kDeferNever = 0,    // at once (before 2026-11-12): the copy thread may still read a surface WindowServer is drawing again
  kDeferWhenRead = 1, // at once, unless the copy thread is reading a surface the swap takes off the screen: then once that read is done
  kDeferAlways = 2,   // (default) once the swap's own job is done (flip mode: the replaced surface is free once the new one latched)
};
struct Admission {
  bool hadJob = false;
  Offer offer = Offer::Taken;
  Job displaced;            // with Offer::Merged: its references to drop
  uint64_t waitSerial = 0;  // the swap completes once the job with this serial (and so every earlier one) is done; 0: now
  bool abortBusy = false;   // the job in the way is a refresh copy: it stops at its next row (it re-reads the frame on screen, and
                            // this swap's job draws a newer state), so the swap waits for one row, not a whole copy
};
// A swap's job into the slot and its completion rule in one step under the caller's lock, so the copy thread cannot take a waiting
// job (that may read a surface this swap releases) between the check and the offer: the offer merges it into this swap's job, whose
// snapshot holds only the surfaces on screen after the swap.
inline Admission admitSwap(Slot &slot, const Busy &busy, const Job &job, const LayerChange &change, uint32_t defer)
{
  Admission a;
  if (job.kind != Job::kNone) {
    a.hadJob = true;
    a.offer = offer(slot, job, &a.displaced);
  }
  if (defer == kDeferNever) return a;
  if (defer == kDeferAlways && a.hadJob) a.waitSerial = job.serial;
  if (readsReleased(busy, change) && busy.serial > a.waitSerial) a.waitSerial = busy.serial;
  a.abortBusy = busy.refresh && a.waitSerial && a.waitSerial >= busy.serial;
  return a;
}
// The swaps programmed into commits that have not latched, oldest first. The work loop keeps programming the swaps that become ready
// while one waits (the copy thread merges their jobs into the one it shows next), so a refresh shows every layer's newest state. They
// complete in the order they were programmed, each once the job with its serial (or a newer one) is done: the family takes a completed
// swap's layers as the ones on screen, so a swap completed before an older one would hand back a surface the panel still shows.
template <typename Swap, unsigned N>
struct InFlight {
  struct Entry {
    Swap *swap = nullptr;
    uint32_t id = 0;
    uint64_t serial = 0;
    uint64_t start = 0;
    bool cursor = false;   // a kCursor job that is not ordered (eligible for async cursor overtake completion)
  };
  Entry entry[N]{};
  unsigned first = 0, count = 0;
  // Screenshots reading the surface on the panel. WindowServer draws into a surface again once the swap that took it off the panel
  // completed, so none does meanwhile; frames keep being programmed and flipped.
  unsigned readers = 0;

  bool empty() const { return !count; }
  bool full() const { return count == N; }
  const Entry &front() const { return entry[first]; }
  uint64_t lastSerial() const { return count ? entry[(first + count - 1) % N].serial : 0; }
  // A swap programmed now waits: for the ones before it, for a reader, or for the job with this serial (0: none).
  bool mustWait(uint64_t serial, uint64_t done) const { return count || readers || (serial && done < serial); }
  bool push(const Entry &e)
  {
    if (count >= N) return false;
    entry[(first + count++) % N] = e;
    return true;
  }
  // done: the last job done; cursorShown: the newest swap whose cursor is on the panel (erhai PR #571).
  bool popDone(uint64_t done, uint64_t cursorShown, Entry *out)
  {
    if (!count || readers) return false;
    unsigned at = 0;
    if (entry[first].serial > done)
      while (at < count && !(entry[(first + at) % N].cursor && entry[(first + at) % N].serial <= cursorShown)) at++;
    if (at == count) return false;
    *out = entry[(first + at) % N];
    for (; at; at--) entry[(first + at) % N] = entry[(first + at - 1) % N];
    first = (first + 1) % N;
    --count;
    return true;
  }
  bool popDone(uint64_t done, Entry *out) { return popDone(done, 0, out); }
};
// The copy thread takes the waiting job (under the lock) and is busy with it until finishJob.
inline bool takeJob(Slot &slot, Busy &busy, Job *job)
{
  if (!slot.busy) return false;
  *job = slot.job;
  slot.busy = false;
  slot.job = Job();
  busy.serial = job->serial;
  busy.base = job->base;
  busy.overlay = job->overlay;
  busy.contentOverlay = job->contentOverlay;
  busy.refresh = job->refresh;
  busy.cursor = job->serial;
  return true;
}
// While the GPU draws the job's frame (under the lock): layer 1 of the waiting job goes into it, and the caller may show it over the
// frame on the panel. Mirrors Linux drm_atomic_helper_async_check / erhai PR #571: an update of layer 1 passes updates of layer 0 alone,
// never a swap that changes layer 1 together with layer 0 or shows/hides layer 1.
struct CursorTaken {
  bool show = false;       // the job has a cursor the panel does not show yet
  bool shared = false;     // the waiting job stays for its newer frame: the job needs a reference of its own to the overlay
  Job dropped;             // its references to drop
};
inline CursorTaken takeCursor(Slot &slot, Busy &busy, Job &job)
{
  CursorTaken t;
  if (job.ordered) return t;
  if (slot.busy && slot.job.overlayChanged && !slot.job.ordered) {
    t.dropped.overlay = job.overlay;
    job.overlay = busy.overlay = slot.job.overlay;
    job.cursor = slot.job.cursor;
    job.overlayChanged = true;
    busy.cursor = slot.job.serial;
    if (slot.job.kind == Job::kCursor) {   // nothing else in it: this job does it
      t.dropped.base = slot.job.base;
      t.dropped.contentOverlay = slot.job.contentOverlay;
      job.serial = busy.serial = slot.job.serial;
      job.cursorContent = slot.job.content;
      slot = Slot();
    } else {
      t.shared = true;
      slot.job.overlayChanged = false;
    }
  }
  t.show = job.overlayChanged;
  return t;
}
// The job is done (under the lock): *done is its serial; true when a swap waits for it (or for an earlier one).
// When holdSlot is true (e.g. a flipped surface could not be switched back to the boot framebuffer), do NOT advance
// *done or wake the waiting swap so IOMFB never reclaims a surface still scanned out by the DPU.
inline bool finishJob(Busy &busy, uint64_t *done, uint64_t waitSerial, bool holdSlot = false)
{
  const uint64_t serial = busy.serial;
  busy = Busy();
  if (holdSlot) return false;
  *done = serial;
  return waitSerial && *done >= waitSerial;
}

// --------------------------------------------------------------------------------------------------- 2-stage swap pipelining
// Decouples Stage 1 (GPU hold/fence wait on native-gop-fence) from Stage 2 (DPU flip/compose/VSync latch on
// native-gop-copy) so Frame N+1's ~7.4 ms GPU fence wait overlaps Frame N's ~4.4 ms synchronous VSync latch
// (throughput = max(fence, latch) instead of fence + latch), while keeping Stage 2 the SOLE owner of DPU/MMIO/panel state.
struct ReadyJob {
  Job job;
  bool answered = false;
  bool retired = true;
  bool covered = false;
  uint32_t tracedFence = 0;
  bool tracedFenced = false;
  bool abortedForPower = false;  // GPU fence wait short-circuited by display power-off; Stage 2 drains without presenting
};

struct ReadySlot {
  bool busy = false;
  ReadyJob item;
};

inline Busy readyAsBusy(const ReadySlot &ready)
{
  Busy b{};
  if (!ready.busy) return b;
  b.serial = ready.item.job.serial;
  b.base = ready.item.job.base;
  b.overlay = ready.item.job.overlay;
  b.contentOverlay = ready.item.job.contentOverlay;
  b.refresh = ready.item.job.refresh;
  b.cursor = ready.item.job.serial;
  return b;
}

// Atomic 2-stage admission (under fCopyLock): merges into slot as before, and checks surface release hazards
// across ALL active pipeline stages (Stage 1 fenceBusy, handoff readySlot, and Stage 2 presentBusy).
inline Admission admitSwap2(Slot &slot, const Busy &fenceBusy, const ReadySlot &readySlot, const Busy &presentBusy,
                            const Job &job, const LayerChange &change, uint32_t defer)
{
  Admission a;
  if (job.kind != Job::kNone) {
    a.hadJob = true;
    a.offer = offer(slot, job, &a.displaced);
  }
  if (defer == kDeferNever) return a;
  if (defer == kDeferAlways && a.hadJob) a.waitSerial = job.serial;
  if (readsReleased(presentBusy, change) && presentBusy.serial > a.waitSerial)
    a.waitSerial = presentBusy.serial;
  const Busy readyBusy = readyAsBusy(readySlot);
  if (readsReleased(readyBusy, change) && readyBusy.serial > a.waitSerial)
    a.waitSerial = readyBusy.serial;
  if (readsReleased(fenceBusy, change) && fenceBusy.serial > a.waitSerial)
    a.waitSerial = fenceBusy.serial;
  a.abortBusy = presentBusy.refresh && a.waitSerial && a.waitSerial >= presentBusy.serial;
  return a;
}

// Stage 1 (fenceLoop, under fCopyLock): take next waiting job only when Stage 2 handoff slot is free.
inline bool takeFenceJob(Slot &slot, const ReadySlot &readySlot, Busy &fenceBusy, Job *job)
{
  if (readySlot.busy || !slot.busy) return false;
  return takeJob(slot, fenceBusy, job);
}

// Stage 1 -> Stage 2 handoff (under fCopyLock): publish a fence-resolved job into empty readySlot and clear fenceBusy.
inline bool publishReadyJob(Busy &fenceBusy, ReadySlot &readySlot, const ReadyJob &item)
{
  if (readySlot.busy) return false;
  readySlot.busy = true;
  readySlot.item = item;
  fenceBusy = Busy();
  return true;
}

// Stage 2 (copyLoop, under fCopyLock): pop fence-resolved job into presentBusy so Stage 2 executes runJob/dpuFlip/latch.
inline bool takeReadyJob(ReadySlot &readySlot, Busy &presentBusy, ReadyJob *out)
{
  if (!readySlot.busy) return false;
  *out = readySlot.item;
  readySlot = ReadySlot{};
  presentBusy.serial = out->job.serial;
  presentBusy.base = out->job.base;
  presentBusy.overlay = out->job.overlay;
  presentBusy.contentOverlay = out->job.contentOverlay;
  presentBusy.refresh = out->job.refresh;
  presentBusy.cursor = out->job.serial;
  return true;
}

// Stage 2 may begin a physical panel power transition only once Stage 1 is idle and handoff queue is empty.
constexpr bool pipelineQuiescedForPower(const Busy &fenceBusy, const ReadySlot &readySlot)
{
  return fenceBusy.serial == 0 && !readySlot.busy;
}

// Stage 2 (copyLoop) may pop and run a standalone kCursor job directly ONLY when strictly no older
// frame is ahead of it in Stage 1 (fenceBusy) or handoff (readySlot). Popping serial N+1 past an
// in-flight job N would both revert the cursor backwards when job N later runs and risk releasing
// job N's cursor surface back to WindowServer before Stage 2 consumes job N.
inline bool canTakeStandaloneCursor2(const Slot &slot, const Busy &fenceBusy, const ReadySlot &readySlot)
{
  return fenceBusy.serial == 0 && !readySlot.busy && slot.busy &&
         slot.job.kind == Job::kCursor && !slot.job.refresh && !slot.job.ordered;
}

inline bool takeStandaloneCursor2(Slot &slot, const Busy &fenceBusy, const ReadySlot &readySlot,
                                  Busy &presentBusy, Job *job)
{
  if (!canTakeStandaloneCursor2(slot, fenceBusy, readySlot)) return false;
  return takeJob(slot, presentBusy, job);
}

struct StandaloneCursorOutcome {
  bool fallbackToRunJob = false;  // showCursor() returned early: caller MUST run job via resolveJobFences()+runJob()+finishJob()
  bool signal = false;            // wake jobDoneAction when waitSerial is satisfied
  uint64_t doneSerial = 0;        // updated monotonic fDoneSerial when !fallbackToRunJob
};

// Complete or hand off a standalone kCursor job taken via takeStandaloneCursor2() (under fCopyLock).
// When shown==false (any early-return path in showCursor()), presentBusy is preserved intact and
// fallbackToRunJob==true so the caller executes the job through the normal Stage 2 runJob()+finishJob()
// path instead of dropping serial N+1 and permanently deadlocking fInFlight.
inline StandaloneCursorOutcome finishStandaloneCursor2(Busy &presentBusy, bool shown,
                                                       uint64_t currentDoneSerial, uint64_t waitSerial)
{
  StandaloneCursorOutcome out{};
  out.doneSerial = currentDoneSerial;
  if (!shown) {
    out.fallbackToRunJob = true;
    return out;
  }
  uint64_t done = 0;
  const bool sig = finishJob(presentBusy, &done, waitSerial, false);
  out.doneSerial = done > currentDoneSerial ? done : currentDoneSerial;
  out.signal = sig || (waitSerial && out.doneSerial >= waitSerial);
  return out;
}

// --------------------------------------------------------------------------------------------------------------------- the panel
struct PanelState {   // the copy thread's
  bool flipped = false;   // the DPU scans a WindowServer surface, not the boot framebuffer
  bool current = false;   // the boot framebuffer holds the composition (false before the first and while a surface is flipped)
  Rect cursor;            // where the overlay is drawn in the boot framebuffer (empty: nowhere)
  Rect sinceFull;         // the bounding box of the frames' damage composed since the last whole composition (a refresh's area)
};
struct Plan {
  bool tryFlip = false;         // offer base (and/or hardware cursor) to the DPU first
  bool cursorOnlyFlip = false;  // flip mode: keep current flipped base and update/hide hardware cursor only
  unsigned count = 0;           // the rectangles to compose into the boot framebuffer (when not flipped)
  Rect rect[3];
  bool full = false;            // rect[0] is the whole panel (statistics and thumbnails come from those)
  bool damage = false;          // a frame (or its refresh) composed from its damage: frameRect and the cursor's rectangles
  Rect frameRect;               // with damage: the part of layer 0 recomposed (possibly empty)
  bool bootBack = false;        // then ask the DPU for the boot framebuffer back (flip mode)
  bool cursorForced = false;    // flip mode composes because a cursor is on the panel without hardware cursor support
};
// One more rectangle of a damage plan: every rectangle it overlaps is folded into it (again while it grows), then it is added. Composing
// a pixel twice would be harmless, but costs; a plan gets at most three (the frame's damage and the cursor's two).
inline void addRect(Plan &plan, const Rect &r)
{
  if (r.empty()) return;
  Rect merged = r;
  for (bool grew = true; grew;) {
    grew = false;
    for (unsigned i = 0; i < plan.count; i++)
      if (!intersect(plan.rect[i], merged).empty()) {
        merged = unite(merged, plan.rect[i]);
        plan.rect[i] = plan.rect[--plan.count];
        grew = true;
        break;
      }
  }
  if (plan.count < 3)
    plan.rect[plan.count++] = merged;
  else
    plan.rect[2] = unite(plan.rect[2], merged);
}
// cursor: the overlay's rectangle on the panel for this job (overlayOnPanel; empty when hidden). damageOk (the copy thread's verdict,
// 2026-11-12): a frame may be composed from its damage: damage copies are on for the boot, the frame's GPU work was fence-covered (a
// refresh: the frame on screen was), no whole composition is due. Then a frame whose job knows its damage, on a boot framebuffer that
// is on the panel and holds the composition, recomposes only that damage and the cursor's old and new rectangles; every other frame
// the whole panel, as before. flipRetry: in flip mode, a job was left undrawn; its retry (a refresh) is offered to the DPU as it was.
inline Plan planJob(const PanelState &panel, const Job &job, const Rect &cursor, const Rect &whole, bool damageOk = false,
                    bool hwCursor = false, bool flipRetry = false)
{
  Plan plan;
  if (job.kind == Job::kNone) return plan;
  if (panel.flipped && job.refresh && !flipRetry) return plan;   // the DPU reads the surface itself every frame
  const bool fullJob = job.kind == Job::kFull;
  if (fullJob || panel.flipped || (!panel.current && job.base)) {
    if (panel.flipped && !fullJob && !flipRetry) {
      if (!hwCursor) {
        if (cursor.empty()) return plan;           // still no cursor over the flipped surface
      } else {
        if (cursor.empty() && panel.cursor.empty()) return plan;
        if (!job.overlayChanged && panel.cursor == cursor) return plan;
        if (job.flip && !job.refresh) {
          plan.tryFlip = true;
          plan.cursorOnlyFlip = true;
        }
      }
    }
    if ((job.refresh ? flipRetry : job.flip) && fullJob && job.base && (cursor.empty() || hwCursor)) plan.tryFlip = true;
    plan.cursorForced = !hwCursor && (job.flip || flipRetry) && !cursor.empty();
    if (damageOk && fullJob && !job.frameAll && panel.current && !panel.flipped) {
      plan.damage = true;
      plan.frameRect = intersect(job.refresh ? panel.sinceFull : job.frameDamage, whole);
      addRect(plan, plan.frameRect);
      if (job.overlayChanged || !(panel.cursor == cursor)) {   // an unchanged cursor stays drawn where the frame did not change
        const Damage d = cursorDamage(panel.cursor, cursor);
        for (unsigned i = 0; i < d.count; i++) addRect(plan, d.rect[i]);
      }
      return plan;
    }
    plan.rect[0] = whole;
    plan.count = 1;
    plan.full = true;
    plan.bootBack = job.flip || panel.flipped || flipRetry;
    return plan;
  }
  const Damage damage = cursorDamage(panel.cursor, cursor);
  plan.count = damage.count;
  for (unsigned i = 0; i < damage.count; i++) plan.rect[i] = damage.rect[i];
  return plan;
}
// The pixels a plan composes (its rectangles may overlap only by a merge's bounding box, so this is what it costs).
inline int64_t planArea(const Plan &plan)
{
  int64_t area = 0;
  for (unsigned i = 0; i < plan.count; i++) area += plan.rect[i].area();
  return area;
}
// A refresh stopped part way (abortBusy): its rows were the same frame again, the cursor drawn where it was or where the job had it;
// the next damage covers both.
inline void abortedJob(PanelState &panel, const Plan &plan, const Rect &cursor)
{
  if (plan.count) panel.cursor = unite(panel.cursor, cursor);
}
inline void commitJob(PanelState &panel, const Plan &plan, bool flipped, const Rect &cursor)
{
  if (plan.tryFlip && flipped) {
    panel.flipped = true;
    panel.current = false;
    panel.cursor = cursor;
    panel.sinceFull = Rect();
    return;
  }
  if (!plan.count) return;
  if (plan.full) {
    panel.current = true;
    panel.sinceFull = Rect();
  }
  if (plan.damage) panel.sinceFull = unite(panel.sinceFull, plan.frameRect);
  panel.cursor = cursor;
  if (plan.bootBack) panel.flipped = false;
}
// The copy thread's damage verdict for one job (planJob's damageOk). enabled: native-gop-display-damage and no failed audit;
// covered: the job's frame (a refresh: the frame on screen) was fence-covered; fullDue: the periodic whole composition is due.
inline bool damageAllowed(bool enabled, bool covered, bool fullDue)
{
  return enabled && covered && !fullDue;
}

// ------------------------------------------------------------------------------------------------------------- refresh copies
// native-gop-display-refresh: which of a frame's refresh copies run.
enum RefreshPolicy : uint32_t {
  kRefreshOff = 0,        // none
  kRefreshUncovered = 1,  // all six after a frame no GPU fence covered (none known, or the wait gave up); only the last after one it did
  kRefreshAlways = 2,     // all six after every frame (before 2026-11-12)
};
// One VBL tick of a countdown (left > 0 after a frame): decrements it; true when this tick is one of 1, 2, 4, 8, 16, 30; *last for 30.
inline bool refreshTick(unsigned &left, bool *last)
{
  if (!left) return false;
  const unsigned elapsed = kRefreshTicks - --left;
  *last = !left;
  return !(elapsed & (elapsed - 1)) || !left;
}
// The work loop's VBL tick while the display is off (2026-11-12): none once nothing needs it. darkStop: native-gop-display-vbl not 0;
// dark: the display's power is known and off. A swap queued or waiting, a refresh countdown or an undrawn job's retry keep it.
inline bool vblStops(bool darkStop, bool dark, unsigned refreshLeft, bool unfinished, bool waiting, bool queued)
{
  return darkStop && dark && !refreshLeft && !unfinished && !waiting && !queued;
}
// The tick while the display is on and nothing moves (2026-11-12, native-gop-display-vbl=2, flip mode's rule since 2026-11-11): none
// once no refresh is counting down, no undrawn job waits for a retry, and the queue is empty or its head waits behind a swap whose
// completion (jobDoneAction) programs it. The family calls swap_begin_gated itself when a swap becomes ready
// (swap_queue_finalize_gated: on_swap_queued, then swap_begin_gated), so nothing waits for a tick.
inline bool vblIdleStops(bool idleStop, unsigned refreshLeft, bool unfinished, bool waiting, bool queued)
{
  return idleStop && !refreshLeft && !unfinished && (waiting || !queued);
}
// The family's queue as swap_begin_gated leaves it (a VBL tick, a submission, a deferred completion; the periodic line's counters).
// Behind: a swap queued behind the current one, which waits for its completion rule (native-gop-display-defer, flip mode):
// WindowServer swapping faster than the copies go, the back-pressure that rule exists for (expected in animations and while the GPU
// finishes slow first frames). Stalled: a swap queued while none is current, which nothing in progress will program (0 expected).
enum class QueueTick : uint8_t {Idle, Behind, Stalled};
inline QueueTick queueTick(bool queued, bool current)
{
  if (!queued) return QueueTick::Idle;
  return current ? QueueTick::Behind : QueueTick::Stalled;
}
// On the copy thread, when a refresh job runs: whether it copies (covered: the last frame's copy waited for its fence and saw it
// retired, so it read the finished frame).
inline bool refreshNeeded(uint32_t policy, bool covered, bool last)
{
  if (policy == kRefreshOff) return false;
  if (policy == kRefreshUncovered && covered && !last) return false;
  return true;
}

// What the copy thread does with a job (after the fence wait of a fenced one). retired: the job's fence passed (true without one, or
// when the GPU does not answer). panelFinished: the fence the panel's state needs (the newest drawn or refused swap job's) passed.
// A frame the GPU is still drawing is never read: the previous composition stays, and the work loop retries on the next ticks.
enum class Verdict : uint8_t {Draw, NotNeeded, Unfinished};
inline Verdict verdict(const Job &job, bool retired, uint32_t policy, bool covered, bool panelFinished)
{
  if (job.refresh) {
    if (!panelFinished) return Verdict::Unfinished;
    return refreshNeeded(policy, covered, job.last) ? Verdict::Draw : Verdict::NotNeeded;
  }
  if ((job.fenced || job.holdWatermark != 0) && !retired) return Verdict::Unfinished;
  return Verdict::Draw;
}

// Collect up to 3 unique non-null surface pointers (base, cursor, contentOverlay) for per-surface
// GPU fence queries (`querySurfaceFences` on NativeAdrenoMetalV2 fSurfaceSync).
inline unsigned collectUniqueSurfaces(const void *s0, const void *s1, const void *s2, const void *out[3])
{
  const void *const in[3] = {s0, s1, s2};
  unsigned count = 0;
  for (unsigned i = 0; i < 3u; ++i) {
    if (!in[i]) continue;
    bool dup = false;
    for (unsigned j = 0; j < count; ++j)
      if (out[j] == in[i]) dup = true;
    if (!dup) out[count++] = in[i];
  }
  return count;
}

// Whether a flip in runJob() is a pure cursor update over the already-latched base surface
// (kPianoDpuFlipFlagCursorOnlyReuse): snapshot() always populates job.base on an active desktop,
// so testing `!base` was dead code. Check `job.kind == Job::kCursor` instead.
inline bool shouldCursorOnlyReuse(bool modeChanged, const Job &job, const void *flipBase,
                                  const void *flippedSurface, const void *flippedOverlay = nullptr)
{
  return !modeChanged && job.kind == Job::kCursor && !job.refresh &&
         !job.contentOverlayChanged && job.contentOverlay == flippedOverlay &&
         flipBase != nullptr && flipBase == flippedSurface;
}

// Flip mode returning to the boot framebuffer on Verdict::Unfinished: pure flip mode never composes into the boot framebuffer, so
// switching the DPU directly back to it exposes the cleared black boot screen (or a stale copy) until the GPU finishes. Before
// releasing the currently scanned surface and flipping the DPU to nullptr, compose that last completed surface (whole panel, no
// cursor) into the boot framebuffer when available.
struct UnfinishedBootBack {
  bool bootBack = false;  // flip mode was scanning a WindowServer surface: switch DPU back to the boot framebuffer
  bool preserve = false;  // compose flippedSurface into the boot framebuffer before switching back
  Plan plan;              // whole-panel plan (no damage, no cursor) when preserve is true
  Job job;                // full-frame job carrying flippedSurface and its flippedGeometry when preserve is true
};
inline UnfinishedBootBack unfinishedBootBack(const PanelState &panel, bool refresh, const void *flippedSurface,
                                             const BaseGeometry &flippedGeometry, const Rect &whole,
                                             bool flippedUbwc = false)
{
  UnfinishedBootBack out;
  if (refresh || !panel.flipped) return out;
  out.bootBack = true;
  // An in-place or companion UBWC4 surface cannot be CPU-composed as linear BGRA into the boot framebuffer
  // (doing so writes raw compressed macrotiles/metadata onto the panel).
  if (!flippedSurface || flippedUbwc || whole.empty()) return out;
  out.preserve = true;
  out.plan.rect[0] = whole;
  out.plan.count = 1;
  out.plan.full = true;
  out.plan.bootBack = true;
  out.job.kind = Job::kFull;
  out.job.geometry = flippedGeometry;
  out.job.base = flippedSurface;
  return out;
}

// Advertise 0 (no Apple DCP hardware content protection) so QuartzCore/WindowServer do not allocate
// CPU-unmappable protected IOSurfaces. Adapted from GopFramebuffer PR #18 (53f49cd, BSD-2-Clause-Patent).
constexpr uint32_t kProtectionBits = 0u;

// Surface mapping cache policy (matches IOKit/IOMapTypes.h without including kernel headers).
constexpr uint32_t kMapCacheMask = 0x00000f00u;
constexpr uint32_t kMapDefaultCache = 0x00000000u;
constexpr uint32_t kMapInhibitCache = 0x00000100u;
constexpr uint32_t kMapWriteThruCache = 0x00000200u;
constexpr uint32_t kMapCopybackCache = 0x00000300u;
constexpr uint32_t kMapWriteCombineCache = 0x00000400u;
constexpr uint32_t kMapCopybackInnerCache = 0x00000500u;

struct SurfaceMapOptions {
  uint32_t primaryCache;     // cache option bits for first createMappingInTask attempt
  bool allowDefaultFallback; // true only when retrying with kIOMapDefaultCache cannot downgrade WC/UC
};

// Never request kIOMapCopybackCache on a write-combined (0x400 / VM_WIMG_WCOMB) or
// cache-inhibited (0x100) IOSurface: XNU's pmap_enter can downgrade pp_attr from
// VM_WIMG_WCOMB to VM_WIMG_COPYBACK, silently breaking DPU clean-skip coherency.
inline SurfaceMapOptions chooseSurfaceMapOptions(bool wantCachedRead, uint32_t surfaceCacheMode)
{
  const uint32_t mode = surfaceCacheMode & kMapCacheMask;
  if (mode == kMapWriteCombineCache || mode == kMapInhibitCache || mode == kMapWriteThruCache)
    return {mode, false};
  if (wantCachedRead && (mode == kMapCopybackCache || mode == kMapCopybackInnerCache))
    return {kMapCopybackCache, true};
  // For default-mode (0) surfaces, avoid forcing kIOMapCopybackCache because pages may already
  // carry VM_WIMG_WCOMB in pmap; let XNU preserve the page's natural/default attribute.
  return {mode ? mode : kMapDefaultCache, mode != kMapDefaultCache};
}

inline bool mapOptionsMayBeCached(uint32_t mapOptions)
{
  const uint32_t cache = mapOptions & kMapCacheMask;
  return cache != kMapInhibitCache && cache != kMapWriteCombineCache;
}

// Throttle IORegistry frame-counter setProperty() updates: publish immediately on the first
// frame, then at most once per intervalAbs (e.g. 1 s) instead of every 120 Hz frame.
inline bool shouldPublishFrameProperty(uint64_t count, uint64_t nowAbs, uint64_t lastAbs, uint64_t intervalAbs)
{
  if (count == 1) return true;
  if (!intervalAbs) return false;
  return nowAbs >= lastAbs && (nowAbs - lastAbs) >= intervalAbs;
}

// Always query MuyuGpu for a UBWC companion when the surface and query symbol exist, even if
// gOpd2404DpuUbwcScanout <= 0 (e.g. after DPU UBWC scanout is disabled or permanently tripped).
// Otherwise cpuComposeBaseSafe() could linear-copy compressed UBWC4 bytes into the boot framebuffer.
inline bool shouldQueryGpuUbwcCompanion(bool hasSurface, bool hasSymbol, int32_t ubwcScanoutEnabled)
{
  (void)ubwcScanoutEnabled;
  return hasSurface && hasSymbol;
}

// Fail-closed outcome for MuyuGpu "muyu-gpu-ubwc" companion query.
// Once UBWC scanout has ever been enabled during the boot, ANY query failure
// (GPU service missing, anchor PA unavailable, contradictory kIOReturnNotFound+found,
// or unexpected return codes e.g. kIOReturnNotReady 0xe00002d8 / kIOReturnUnsupported)
// MUST be treated as potentially UBWC-compressed so CPU composition never reads raw UBWC4 memory.
// MuyuGpu returns kIOReturnSuccess (0) when native_adreno_ubwc_lookup() finds a companion
// and kIOReturnNotFound (0xe00002f0) when no UBWC companion exists (confirmed linear surface).
constexpr int32_t kIOReturnSuccessCode = 0;
constexpr int32_t kIOReturnNotFoundCode = static_cast<int32_t>(0xe00002f0u);

enum class UbwcQueryOutcome : uint8_t {
  NotApplicable = 0,
  ConfirmedLinear = 1,
  ConfirmedUbwc = 2,
  QueryFailed = 3,
};
inline UbwcQueryOutcome classifyUbwcQueryReturn(int32_t callRc, bool found)
{
  if (callRc == kIOReturnSuccessCode)
    return found ? UbwcQueryOutcome::ConfirmedUbwc : UbwcQueryOutcome::ConfirmedLinear;
  if (callRc == kIOReturnNotFoundCode)
    return found ? UbwcQueryOutcome::QueryFailed : UbwcQueryOutcome::ConfirmedLinear;
  return UbwcQueryOutcome::QueryFailed;
}
inline bool ubwcCompanionFailClosed(UbwcQueryOutcome outcome, bool ubwcEverEnabled)
{
  if (outcome == UbwcQueryOutcome::ConfirmedUbwc) return true;
  if (outcome == UbwcQueryOutcome::QueryFailed && ubwcEverEnabled) return true;
  return false;
}
inline bool ubwcQueryShouldBlockCpu(int32_t callRc, bool found, bool ubwcEverEnabled,
                                    const char **whyOut = nullptr)
{
  const UbwcQueryOutcome outcome = classifyUbwcQueryReturn(callRc, found);
  if (outcome == UbwcQueryOutcome::ConfirmedUbwc)
    return true;
  if (outcome == UbwcQueryOutcome::QueryFailed) {
    if (callRc == kIOReturnNotFoundCode && found) {
      if (whyOut) *whyOut = "contradictory-notfound";
      return true;
    }
    if (whyOut) *whyOut = "call-failed";
  }
  return ubwcCompanionFailClosed(outcome, ubwcEverEnabled);
}

// CPU composition may read only a known linear layout. An UBWC IOSurface or its companion-backed alias
// contains compressed blocks and metadata, even when the exposed pixel format says BGRA.
inline bool cpuReadableBaseLayout(uint32_t format, uint32_t planes, bool ubwcCompanion)
{
  if (ubwcCompanion) return false;
  if (format == kFormatBGRALossless) return planes == 1;
  return baseFormat(plainFormat(format));
}
inline bool cpuComposeBaseSafe(bool hasBase, bool requestUbwc, bool flippedSurfaceUbwc, bool layoutReadable)
{
  return !hasBase || (!requestUbwc && !flippedSurfaceUbwc && layoutReadable);
}
inline bool cpuComposeBaseSafe(bool hasBase, bool requestUbwc, bool flippedSurfaceUbwc)
{
  return cpuComposeBaseSafe(hasBase, requestUbwc, flippedSurfaceUbwc, true);
}
// Action when CPU composition is skipped (e.g. UBWC4 base refused by DPU or unsafe layout):
//   - skipKeepState:   no flipped surface is being replaced (either already on boot framebuffer, or cursor-only/refresh
//                      on the currently scanned flipped surface, where kUnchanged returns no page per NativeScanReturn.h).
//   - bootBackAndSkip: a new primary swap is replacing an actively flipped surface; DPU must latch back to the boot
//                      framebuffer before the swap may complete and hand the old surface back to Core Animation.
enum class UnsafeComposeAction : uint8_t { skipKeepState, bootBackAndSkip };
inline UnsafeComposeAction unsafeComposeAction(bool panelFlipped, bool hasNewBase, bool hasFlippedSurface)
{
  return (panelFlipped && hasNewBase && hasFlippedSurface)
             ? UnsafeComposeAction::bootBackAndSkip
             : UnsafeComposeAction::skipKeepState;
}
inline UnsafeComposeAction unsafeComposeAction(bool panelFlipped, bool hasNewBase, bool hasFlippedSurface,
                                                 bool keptPrevSafeFrame)
{
  if (keptPrevSafeFrame && panelFlipped && hasFlippedSurface)
    return UnsafeComposeAction::skipKeepState;
  return unsafeComposeAction(panelFlipped, hasNewBase, hasFlippedSurface);
}
// Keep the previous safe flipped frame (skipKeepState instead of bootBackAndSkip -> dpuFlip(nullptr))
// on non-fatal transient UBWC or runtime overlay-off refusals so UBWC4 scanout never flashes the boot FB.
inline bool shouldKeepPrevSafeFrame(bool ubwcTransient, bool overlayOff, bool panelFlipped, bool hasFlippedSurface)
{
  return (ubwcTransient || overlayOff) && panelFlipped && hasFlippedSurface;
}
inline bool shouldHoldSwapSlot(bool panelFlipped, bool hasNewBase, bool hasFlippedSurface, bool bootBackOk)
{
  return panelFlipped && hasNewBase && hasFlippedSurface && !bootBackOk;
}
// Bounded retry state machine for when dpuFlip(nullptr) fails while replacing an actively flipped surface.
// Keeps fWaitingSwap/fDoneSerial held across VBL ticks while retrying boot-back so IOMFB never reclaims a
// live scanned-out UBWC4 surface, and guarantees forward progress (never permanent deadlock) after maxAttempts.
struct BootBackRetry {
  static constexpr uint32_t kDefaultMaxAttempts = 16;   // ~133 ms @ 120 Hz, ~267 ms @ 60 Hz
  bool active = false;
  uint32_t attempts = 0;
  uint64_t waitSerial = 0;

  void arm(uint64_t serial)
  {
    if (!serial) return;
    if (!active || waitSerial < serial) {
      active = true;
      waitSerial = serial;
      attempts = 0;
    }
  }
  void clear()
  {
    active = false;
    attempts = 0;
    waitSerial = 0;
  }
  bool onAttempt(bool bootBackOk, uint64_t *releaseSerial = nullptr, bool *exhausted = nullptr,
                 uint32_t maxAttempts = kDefaultMaxAttempts)
  {
    if (releaseSerial) *releaseSerial = 0;
    if (exhausted) *exhausted = false;
    if (!active) return false;
    if (bootBackOk) {
      if (releaseSerial) *releaseSerial = waitSerial;
      clear();
      return true;
    }
    if (++attempts >= maxAttempts) {
      if (releaseSerial) *releaseSerial = waitSerial;
      if (exhausted) *exhausted = true;
      clear();
      return true;
    }
    return false;
  }
};

// ------------------------------------------------------------------------------------------------------- the work loop's side
// Under the family's gate: the layers as the swaps left them, the jobs they need, the refresh countdown, the swap that waits.
struct Pipeline {
  LayerState layers;
  uint64_t serial = 0, content = 0;
  unsigned refreshLeft = 0;
  bool pending = false;     // the current swap waits for its completion rule
  uint64_t waitSerial = 0;  // ... the job it waits for (admitSwap)
  bool damage = false;      // native-gop-display-damage: a new frame's job takes its swap's dirty region
  bool afterOff = false;    // layer 0 was turned off since the last frame: the panel shows black, not the frame the region is about

  void snapshot(Job &job) const
  {
    job.geometry = layers.geometry;
    job.base = layers.surface[0];
    job.overlay = layers.surface[1];
    job.cursor = layers.cursor;
    job.contentOverlay = layers.contentOverlayActive ? layers.surface[2] : nullptr;
    job.contentOverlayGeom = layers.contentOverlayActive ? layers.contentOverlayGeom : BaseGeometry{};
    job.content = content;
  }
  // The job a swap needs (kind kNone: none; it then completes at once) and what it did to the layers. A new frame starts the refresh
  // countdown; layer 0 off ends it. A new frame with a dirty region (and damage on) names what of layer 0 changed; one without, the
  // first after layer 0 was off (the panel is black then, not the frame before), or layer 0 turned off, needs the whole panel; a cursor
  // change alone, nothing of layer 0.
  Job swapJob(const SwapLayers &swap, bool fenced, uint32_t fence, bool flip, LayerChange *change)
  {
    const bool cursorOn = layers.surface[1] != nullptr;
    *change = applySwap(layers, swap);
    Job job;
    job.ordered = (change->overlay && (change->base || change->baseOff || change->contentOverlay ||
                                       cursorOn != (layers.surface[1] != nullptr))) ||
                  change->contentOverlay;
    if (change->base || change->baseOff || change->contentOverlay) {
      job.kind = Job::kFull;
      job.frameAll = !(change->base && !change->contentOverlay && damage && swap.dirty.known && !afterOff);
      if (!job.frameAll) job.frameDamage = swap.dirty.rect;
      if (change->base || change->baseOff) afterOff = change->baseOff;
    } else if (change->overlay) {
      job.kind = Job::kCursor;
      job.frameAll = false;
    }
    if (change->base)
      refreshLeft = kRefreshTicks;
    else if (change->baseOff)
      refreshLeft = 0;
    if (job.kind == Job::kNone) return job;
    ++content;
    job.overlayChanged = change->overlay;
    job.contentOverlayChanged = change->contentOverlay;
    job.fenced = fenced;
    job.fence = fence;
    job.flip = flip;
    snapshot(job);
    job.serial = ++serial;
    if (job.kind == Job::kFull)
      job.baseSerial = job.serial;
    return job;
  }
  // A VBL tick that programmed no new frame: the refresh job due, if any (none while a swap waits, or with nothing on layer 0). It
  // names no area: the copy thread recomposes the whole panel, or after a fence-covered frame only what it drew since its last whole
  // composition (planJob).
  bool refreshJob(Job *job)
  {
    if (pending || !layers.surface[0] || !refreshLeft) return false;
    bool last = false;
    if (!refreshTick(refreshLeft, &last)) return false;
    *job = Job();
    job->kind = Job::kFull;
    job->refresh = true;
    job->last = last;
    job->frameAll = false;
    snapshot(*job);
    job->serial = ++serial;
    return true;
  }
  // A refresh asked for out of the countdown (a thumbnail that is due on a static screen): it always runs, over the whole panel.
  bool forcedRefreshJob(Job *job)
  {
    if (pending || !layers.surface[0]) return false;
    *job = Job();
    job->kind = Job::kFull;
    job->refresh = true;
    job->last = true;
    snapshot(*job);
    job->serial = ++serial;
    return true;
  }
  // A tick while the copy thread left a swap's job undrawn (its fence had not passed): the whole panel again from the current state,
  // drawn once the GPU is done.
  bool retryJob(bool unfinished, Job *job)
  {
    return unfinished && forcedRefreshJob(job);
  }
  // The swap that waited completes; a flipped frame needs no refresh copies.
  void swapDone(bool flipped)
  {
    pending = false;
    waitSerial = 0;
    if (flipped) refreshLeft = 0;
  }
};

// ------------------------------------------------------------------------------------------- the panel before the first frame
// What start() leaves on the boot framebuffer until WindowServer's first frame (2026-11-12). XNU's text console (a verbose boot)
// cleared the panel to its background, black, when it started (gc_enable) and from then on writes only what changes: a scroll
// repaints only the cells whose character changed (gc_scroll_up), and in those only the pixels where the new glyph differs from the
// old one (vc_paint_char_32); a new character is painted whole. A colour painted under the console therefore stays wherever no glyph
// pixel changed, and the strokes that scroll away leave black in it at the glyphs' common stem and bar positions: the bluish
// background with horizontal and vertical lines of 2026-11-12 (the fill 0xff203050 of before). So a text console's framebuffer is
// left as it is; a graphics boot's (nothing draws on it) is cleared to black. native-gop-display-fill=0xRRGGBB asks for a colour
// (0x203050, the old one, shows that the mapping reaches the panel; under a text console it leaves those lines), the bars win over it.
enum class StartFill : uint8_t {Keep, Black, Colour, Bars};
struct StartPlan {
  StartFill kind;
  uint32_t pixel;   // Black, Colour: the panel's 0xAARRGGBB
};
inline StartPlan startPlan(bool bars, bool fillGiven, uint32_t fillRgb, bool textConsole)
{
  if (bars) return {StartFill::Bars, 0};
  if (fillGiven) return {StartFill::Colour, kBlack | (fillRgb & 0xffffffu)};
  if (textConsole) return {StartFill::Keep, 0};
  return {StartFill::Black, kBlack};
}
// XNU's own choice (PE_create_console, pexpert/arm/pe_init.c of the k27 tree): the graphics console only when the boot framebuffer
// has a display mode (boot_args Video.v_display, DarwinBoot's) and neither -v nor vc-text is set; the text console otherwise.
inline bool textConsole(uint64_t display, bool verbose, uint32_t vcText)
{
  return !display || verbose || vcText;
}

}  // namespace gopcompose
