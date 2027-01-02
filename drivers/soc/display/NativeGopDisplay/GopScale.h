// SPDX-License-Identifier: BSD-2-Clause-Patent
// Source/destination validation, presentation policy and integer bilinear CPU fallback.
#pragma once
#include "GopCompose.h"

namespace gopscale {

using gopcompose::BaseGeometry;
using gopcompose::Plan;
using gopcompose::Rect;
using gopcompose::RowSource;
using gopcompose::Tables;

inline BaseGeometry resolve(BaseGeometry g, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  const Rect source = gopcompose::panelRect(sw, sh), dest = gopcompose::panelRect(dw, dh);
  if (g.source.empty() || g.source.x < 0 || g.source.y < 0 || g.source.right() > sw || g.source.bottom() > sh)
    g.source = source;
  if (g.destination.empty() || g.destination.x < -65536 || g.destination.y < -65536 ||
      g.destination.right() > 65536 || g.destination.bottom() > 65536)
    g.destination = dest;
  return g;
}

inline bool identity(const BaseGeometry &g, uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  // Allocation padding beyond an unshifted native ROI is not a scale operation.
  return sw >= dw && sh >= dh && g.source == gopcompose::panelRect(dw, dh) && g.destination == g.source;
}

inline Plan plan(const gopcompose::PanelState &panel, const gopcompose::Job &job,
                 const BaseGeometry &geometry, const Rect &cursor, const Rect &whole,
                 bool scaled, bool flipEnabled, bool retryPending, bool damageOk, bool hwCursor = false)
{
  if (!scaled)
    return gopcompose::planJob(panel, job, cursor, whole, damageOk, hwCursor, flipEnabled && retryPending);
  // A refresh of an already-presented hardware-scaled surface needs no copy or cache clean.
  // A newer frame delayed by a GPU fence timeout (retryPending) still retries hardware scanout.
  if (panel.flipped && job.refresh && !retryPending)
    return Plan{};
  Plan draw;
  if (job.kind == gopcompose::Job::kNone)
    return draw;
  const bool fullJob = job.kind == gopcompose::Job::kFull;
  if (fullJob || panel.flipped || (!panel.current && job.base) || retryPending) {
    if (panel.flipped && !fullJob && !retryPending) {
      if (!hwCursor) {
        if (cursor.empty()) return draw;
      } else {
        if (cursor.empty() && panel.cursor.empty()) return draw;
        if (!job.overlayChanged && panel.cursor == cursor) return draw;
        if (flipEnabled && job.flip && !job.refresh && geometry.destination == whole) {
          draw.tryFlip = true;
          draw.cursorOnlyFlip = true;
        }
      }
    }
    const bool canFlip = flipEnabled && job.base && (cursor.empty() || hwCursor) && geometry.destination == whole;
    // Try DPU scaling on swaps and post-fence-timeout retries, never on post-fallback VBL refreshes.
    if (canFlip && ((!job.refresh && job.flip && fullJob) || (job.refresh && retryPending)))
      draw.tryFlip = true;
    draw.cursorForced = (job.flip || (flipEnabled && retryPending)) && !cursor.empty() && !hwCursor;
    draw.rect[0] = whole;
    draw.count = 1;
    draw.full = true;
    draw.bootBack = job.flip || panel.flipped || (flipEnabled && retryPending);
    return draw;
  }
  const gopcompose::Damage damage = gopcompose::cursorDamage(panel.cursor, cursor);
  draw.count = damage.count;
  for (unsigned i = 0; i < damage.count; ++i)
    draw.rect[i] = damage.rect[i];
  return draw;
}

struct Axis {
  uint32_t lo = 0, hi = 0, weight = 0;
};

inline Axis axis(int32_t d, int32_t origin, int32_t length, int32_t start, int32_t count)
{
  const int64_t p = (int64_t(d - origin) * 2 + 1) * count * 256 / (int64_t(length) * 2) - 128;
  if (p <= 0)
    return {uint32_t(start), uint32_t(start), 0};
  if (p >= int64_t(count - 1) * 256)
    return {uint32_t(start + count - 1), uint32_t(start + count - 1), 0};
  const uint32_t lo = uint32_t(start + p / 256);
  return {lo, lo + 1, uint32_t(p & 255)};
}

inline uint32_t lerp(uint32_t a, uint32_t b, uint32_t w)
{
  const uint32_t rb = ((a & 0x00ff00ffu) * (256 - w) + (b & 0x00ff00ffu) * w + 0x00800080u) >> 8 & 0x00ff00ffu;
  const uint32_t ag = ((a >> 8 & 0x00ff00ffu) * (256 - w) + (b >> 8 & 0x00ff00ffu) * w + 0x00800080u) & 0xff00ff00u;
  return ag | rb;
}

// The two source rows an output row lies between, kept for the next one: a source row is read once.
struct Rows {
  uint32_t *a = nullptr, *b = nullptr;
  int32_t ya = -1, yb = -1;
  // a holds row y.lo; returns row y.hi. load(uint32_t *out, uint32_t y) reads one.
  template <typename Load> const uint32_t *fetch(const Axis &y, Load load)
  {
    if (ya != int32_t(y.lo)) {
      if (yb == int32_t(y.lo)) {
        uint32_t *const row = a;
        a = b;
        b = row;
        yb = ya;
      } else {
        load(a, y.lo);
      }
      ya = int32_t(y.lo);
    }
    if (y.hi == y.lo)
      return a;
    if (yb != int32_t(y.hi)) {
      load(b, y.hi);
      yb = int32_t(y.hi);
    }
    return b;
  }
};

inline void loadRow(uint32_t *out, void *raw, const RowSource &s, uint32_t y, const Tables &t)
{
  const size_t n = size_t(s.width) * gopcompose::bytesPerPixel(s.format);
  memcpy(raw, s.bytes + uint64_t(y) * s.rowBytes, n);
  gopcompose::convertSpan(s.format, raw, out, s.width, t);
}

// xmap is indexed by panel x and prepared once per worker; raw holds s.width * 8 bytes.
// Rows are retained across output rows so an upscaled source row is not re-read for each output row.
inline void row(uint32_t *out, void *raw, int32_t y, int32_t x0, int32_t x1, const RowSource &s,
                const BaseGeometry &g, const Axis *xmap, Rows &cache, const Tables &t)
{
  for (int32_t x = x0; x < x1; ++x)
    out[x] = gopcompose::kBlack;
  if (y < g.destination.y || y >= g.destination.bottom())
    return;
  const int32_t left = int32_t(gopcompose::max64(x0, g.destination.x));
  const int32_t right = int32_t(gopcompose::min64(x1, g.destination.right()));
  if (right <= left)
    return;
  const Axis yy = axis(y, g.destination.y, g.destination.h, g.source.y, g.source.h);
  const uint32_t *second = cache.fetch(yy, [&](uint32_t *line, uint32_t at) { loadRow(line, raw, s, at, t); });
  for (int32_t x = left; x < right; ++x) {
    const Axis xx = xmap[x];
    out[x] = lerp(lerp(cache.a[xx.lo], cache.a[xx.hi], xx.weight),
                  lerp(second[xx.lo], second[xx.hi], xx.weight), yy.weight);
  }
}

// Layer 1's rectangles, checked: the surface as it is, at the origin given, when they make no sense.
inline BaseGeometry cursorGeometry(BaseGeometry g, uint32_t w, uint32_t h)
{
  if (g.source.empty() || g.source.x < 0 || g.source.y < 0 || g.source.right() > w || g.source.bottom() > h)
    g.source = gopcompose::panelRect(w, h);
  if (g.destination.empty() || g.destination.w > 65536 || g.destination.h > 65536) {
    g.destination.w = g.source.w;
    g.destination.h = g.source.h;
  }
  return g;
}

inline bool sameSize(const BaseGeometry &g) { return g.source.w == g.destination.w && g.source.h == g.destination.h; }

// Where a glyph (surface coordinates) is in the scaled picture, whose (0, 0) is the destination's corner: with the pixel around it that
// blends its edge.
inline Rect scaledGlyph(const Rect &glyph, const BaseGeometry &g)
{
  const Rect in = gopcompose::intersect(glyph, g.source);
  if (in.empty())
    return {};
  const auto low = [](int64_t v, int32_t to, int32_t from) { return v * to / from - 1; };
  const auto high = [](int64_t v, int32_t to, int32_t from) { return (v * to + from - 1) / from + 1; };
  return gopcompose::intersect(gopcompose::makeRect(low(in.x - g.source.x, g.destination.w, g.source.w),
                                                    low(in.y - g.source.y, g.destination.h, g.source.h),
                                                    high(in.right() - g.source.x, g.destination.w, g.source.w),
                                                    high(in.bottom() - g.source.y, g.destination.h, g.source.h)),
                               gopcompose::panelRect(uint32_t(g.destination.w), uint32_t(g.destination.h)));
}

// That part of the scaled picture, out's (0, 0) being its corner. s: premultiplied 'BGRA'; rows: 2 * s.width words.
inline void scaleGlyph(uint32_t *out, uint32_t outWidth, const Rect &part, const Rect &glyph, const RowSource &s,
                       const BaseGeometry &g, uint32_t *rows)
{
  if (part.empty() || !s.bytes || !s.width || !s.height)
    return;
  const Rect in = gopcompose::intersect(gopcompose::intersect(glyph, g.source),
                                        gopcompose::panelRect(s.width, s.height));
  Rows cache;
  cache.a = rows;
  cache.b = rows + s.width;
  for (int32_t y = part.y; y < part.bottom(); ++y, out += outWidth) {
    const Axis yy = axis(y, 0, g.destination.h, g.source.y, g.source.h);
    const uint32_t *second = cache.fetch(yy, [&](uint32_t *line, uint32_t at) {
      // The filter reaches past the glyph. Only the glyph belongs to this cursor.
      if (in.empty() || int64_t(at) < in.y || int64_t(at) >= in.bottom()) {
        memset(line, 0, size_t(s.width) * 4);
        return;
      }
      memset(line, 0, size_t(in.x) * 4);
      memcpy(line + in.x, s.bytes + uint64_t(at) * s.rowBytes + size_t(in.x) * 4, size_t(in.w) * 4);
      memset(line + in.right(), 0, size_t(s.width - in.right()) * 4);
    });
    for (int32_t x = part.x; x < part.right(); ++x) {
      const Axis xx = axis(x, 0, g.destination.w, g.source.x, g.source.w);
      out[x - part.x] = lerp(lerp(cache.a[xx.lo], cache.a[xx.hi], xx.weight),
                             lerp(second[xx.lo], second[xx.hi], xx.weight), yy.weight);
    }
  }
}

// 64-bit FNV-1a hash of the premultiplied BGRA glyph rectangle inside `s` (for ScaledPointerCache).
inline uint64_t hashGlyphPixels(const RowSource &s, const Rect &glyph)
{
  const Rect in = gopcompose::intersect(glyph, gopcompose::panelRect(s.width, s.height));
  if (in.empty() || !s.bytes)
    return 0;
  uint64_t h = 14695981039346656037ull;
  for (int32_t y = in.y; y < in.bottom(); ++y) {
    const uint8_t *row = s.bytes + uint64_t(y) * s.rowBytes + uint64_t(in.x) * 4ull;
    for (int32_t x = 0; x < in.w; ++x) {
      uint32_t px = 0;
      memcpy(&px, row + size_t(x) * 4u, sizeof(px));
      h ^= px;
      h *= 1099511628211ull;
    }
  }
  return h ? h : 1ull;
}

// Cache metadata for HiDPI scaled cursor bitmaps (copy thread only).
// Keyed on (surface, glyph, source, dstW, dstH) + pixelHash so pure cursor moves skip CPU bilinear
// scaling and heap allocation while in-place cursor redraws (same surface/rect, new pixels) miss cleanly.
struct ScaledPointerCache {
  const void *surface = nullptr;
  Rect glyph{};
  Rect source{};
  int32_t dstW = 0;
  int32_t dstH = 0;
  Rect part{};
  uint64_t pixelHash = 0;
  uint32_t bufferIndex = 0;
  bool valid = false;

  void invalidate() { *this = ScaledPointerCache{}; }

  bool matchesMeta(const void *surf, const Rect &g, const BaseGeometry &geom) const
  {
    return valid && surface == surf && glyph == g && source == geom.source &&
           dstW == geom.destination.w && dstH == geom.destination.h;
  }

  bool matchesPixels(const void *surf, const Rect &g, const BaseGeometry &geom, uint64_t hash) const
  {
    return matchesMeta(surf, g, geom) && hash != 0 && pixelHash == hash;
  }

  void store(const void *surf, const Rect &g, const BaseGeometry &geom, const Rect &scaledPart,
             uint64_t hash, uint32_t bufIdx)
  {
    surface = surf;
    glyph = g;
    source = geom.source;
    dstW = geom.destination.w;
    dstH = geom.destination.h;
    part = scaledPart;
    pixelHash = hash;
    bufferIndex = bufIdx;
    valid = true;
  }
};

} // namespace gopscale
