// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of NativeGopDisplay's composition and swap pipeline (GopCompose.h):
//   - geometry: rectangles, clamping, clipping at the panel's four edges, the cursor's damage (one box or two rectangles);
//   - pixels: round(a * b / 255) exhaustively, premultiplied 'BGRA' over an opaque pixel against a reference, saturation, the half
//     float and extended-range conversions against references, every base format;
//   - the overlay: the glyph rectangle from IOSurface's origin-and-extents words, its place on the panel (off every edge, far away),
//     the row spans, and whole composed rows and damage rectangles against a per-pixel reference composition;
//   - the layers: mask bits, a null surface turning a layer off, unchanged layers, the surfaces taken and released, the cursor's origin;
//   - the jobs: the slot (refresh never over a swap's job, merges), the completion rule (admitSwap) in each mode, take and finish;
//   - the panel plan: copy mode (whole panel, the cursor's old and new rectangles) and flip mode (a cursor forces the copy and the boot
//     framebuffer back; flips resume once it hides; refreshes of a flipped surface do nothing);
//   - refresh copies: the ticks 1, 2, 4, 8, 16, 30, each policy, none while a swap waits;
//   - a simulation of WindowServer (three framebuffers in turn, drawn by a GPU that finishes after the swap, a moving and hiding
//     cursor at the panel's edges), the family (queue, current swap, completion handing the replaced surfaces back, which WindowServer
//     draws into at once), the VBL timer, the GPU's fences and the copy thread (20 ms full copies): with native-gop-display-defer=1 or
//     2 no copy ever reads a surface WindowServer is drawing, the panel equals the reference composition whenever everything is idle and
//     at the end; with defer=0 (before 2026-11-12) the same workload tears (the race of 2026-11-11, reproduced); a slow GPU (fence
//     waits that give up) still ends with the right frame; flip mode never shows a flipped surface while a cursor is on;
//   - the panel before the first frame (startPlan): the rule's table, XNU's console choice, and a model of the text console's painting
//     rules over twenty screens of log: the framebuffer kept under -v is exactly the console's text; the old fill (#203050) stays
//     behind the text with black stroke lines through it (the bluish background of 2026-11-12, reproduced).
//   - the copy's prepare of a surface PianoDpu's window also holds (pianoPrepareSurface against XNU's read-only rule): never refused,
//     whichever came first and however the other prepared it (the black copies after the first flips of 2026-11-15, reproduced).
//   - the fixed refresh contract (GopRefresh.h, native-gop-display-120=1): the 32.32 periods against the family's own constants (60 Hz
//     0x04444444, 24 Hz 0x0aaaaaaa), 120 Hz min = max = 0x02222222 and 8333333 ns, the accepted range, and the VBL tick's absolute
//     deadlines (phase kept across mid-period re-arms, missed ticks skipped without a burst, a fresh grid after a long stall).
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_host.cpp -o /tmp/gop_host && /tmp/gop_host
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <queue>
#include <random>
#include <thread>
#include <vector>
#include "../CopyRows.h"
#include "GopCompose.h"
#include "GopScale.h"
#include "GopLayerRoles.h"
#include "GopFence.h"
#include "GopFrameInfo.h"
#include "GopPanelPower.h"
#include "GopRefresh.h"
#include "GopPacing.h"
#include "GopRelatch.h"
#include "GopLatchSchedule.h"
#include "GopEarlyDone.h"
#include "GopShotDiagnostics.h"
#include "../SwapChainTimeline.h"
#include "../PianoDpu/PianoDpuFlipClient.h"           // pianoPrepareSurface: how the copy's kept maps prepare a surface
#include "../../PianoDpu/tests/prepare_model.h"       // XNU's read-only prepare rule, modelled
#include "../../../gpu/GpuFrame.h"                    // GpuFrame contract for TurnipMetal vs legacy fallback

using namespace gopcompose;
static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------------- geometry
static void testGeometry()
{
  CHECK(makeRect(0, 0, 0, 5).empty());
  CHECK(makeRect(5, 0, 4, 5).empty());
  CHECK((makeRect(-5, -5, 5, 5) == Rect{-5, -5, 10, 10}));
  const Rect panel = panelRect(3392, 2400);
  CHECK((panel == Rect{0, 0, 3392, 2400}));
  CHECK((intersect(makeRect(-10, -10, 20, 20), panel) == Rect{0, 0, 20, 20}));
  CHECK((intersect(makeRect(3382, 2394, 3492, 2464), panel) == Rect{3382, 2394, 10, 6}));
  CHECK(intersect(makeRect(4000, 0, 4100, 10), panel).empty());
  CHECK(intersect(makeRect(-200, 0, -72, 10), panel).empty());
  CHECK((intersect(makeRect(-(int64_t(1) << 40), 0, int64_t(1) << 40, 10), panel) == Rect{0, 0, 3392, 10}));   // clamped, no overflow
  CHECK((unite(Rect{}, Rect{1, 2, 3, 4}) == Rect{1, 2, 3, 4}));
  CHECK((unite(Rect{1, 2, 3, 4}, Rect{}) == Rect{1, 2, 3, 4}));
  CHECK((unite(Rect{0, 0, 2, 2}, Rect{10, 10, 2, 2}) == Rect{0, 0, 12, 12}));
  CHECK(Rect{}.area() == 0 && (Rect{0, 0, 3, 4}.area() == 12));
  Damage d = cursorDamage(Rect{}, Rect{});
  CHECK(d.count == 0);
  d = cursorDamage(Rect{}, Rect{10, 10, 64, 64});
  CHECK(d.count == 1 && (d.rect[0] == Rect{10, 10, 64, 64}));
  d = cursorDamage(Rect{10, 10, 64, 64}, Rect{});
  CHECK(d.count == 1 && (d.rect[0] == Rect{10, 10, 64, 64}));
  d = cursorDamage(Rect{10, 10, 64, 64}, Rect{20, 15, 64, 64});   // a small move: one box
  CHECK(d.count == 1 && (d.rect[0] == Rect{10, 10, 74, 69}));
  d = cursorDamage(Rect{10, 10, 64, 64}, Rect{80, 10, 64, 64});   // apart but close: still one box (134 x 64 <= 2 x 2 x 4096)
  CHECK(d.count == 1 && (d.rect[0] == Rect{10, 10, 134, 64}));
  d = cursorDamage(Rect{0, 0, 64, 64}, Rect{2000, 1500, 64, 64});  // a jump: the two rectangles, not the box between
  CHECK(d.count == 2 && (d.rect[0] == Rect{0, 0, 64, 64}) && (d.rect[1] == Rect{2000, 1500, 64, 64}));
}

// --------------------------------------------------------------------------------------------------------------------- pixels
static uint32_t referenceBlend(uint32_t dst, uint32_t src)
{
  const unsigned a = src >> 24;
  if (a == 255) return src;
  if (a == 0) return dst;
  uint32_t out = 0xff000000u;
  for (unsigned shift = 0; shift < 24; shift += 8) {
    const double v = (double(src >> shift & 255) * a + double(dst >> shift & 255) * (255 - a)) / 255.0;
    const long r = std::lround(std::floor(v + 0.5));
    out |= uint32_t(r > 255 ? 255 : r) << shift;
  }
  return out;
}
static double halfValue(uint16_t h)
{
  const int e = h >> 10 & 31, m = h & 1023;
  const double s = h & 0x8000 ? -1 : 1;
  if (e == 31) return m ? NAN : s * INFINITY;
  if (!e) return s * std::ldexp(m, -24);
  return s * std::ldexp(1024 + m, e - 25);
}
static void testPixels()
{
  bool exact = true;
  for (uint32_t a = 0; a < 256; a++)
    for (uint32_t b = 0; b < 256; b++)
      if (mul255(a, b) != (2 * a * b + 255) / 510) exact = false;
  CHECK(exact);
  CHECK(blendOver(0xff123456, 0xffabcdef) == 0xffabcdef);   // opaque source
  CHECK(blendOver(0xff123456, 0) == 0xff123456);            // transparent
  CHECK(blendOver(0xff123456, 0x00abcdef) == 0xff123456);   // zero alpha with non-zero RGB stays dst
  CHECK(blendOver(0xffffffff, 0x80000000) == 0xff7f7f7f);   // half black over white
  CHECK(blendOver(0xffffffff, 0x80ffffff) == 0xffffffff);   // half white over white
  CHECK(blendOver(0xff000000, 0x40404040) == 0xff101010);   // straight-alpha 0x40*0x40/255 = 16
  // Live macOS 27.3 WindowServer straight-alpha cursor pixels (RGB > alpha): no bright halo!
  CHECK(blendOver(0xff000000, 0x06555555) == referenceBlend(0xff000000, 0x06555555));
  CHECK(blendOver(0xff202020, 0x2ac8c8c8) == referenceBlend(0xff202020, 0x2ac8c8c8));
  std::mt19937 random(1);
  bool matches = true;
  for (int i = 0; i < 200000; i++) {
    const uint32_t dst = 0xff000000u | (random() & 0xffffff);
    const uint32_t src = random();
    if (blendOver(dst, src) != referenceBlend(dst, src)) matches = false;
  }
  CHECK(matches);
  uint32_t row[5] = {0xff000000, 0xffffffff, 0xff808080, 0xff102030, 0xff0000ff}, over[5] = {0, 0xff00ff00, 0x80000000, 0x01010101, 0x80800000};
  blendSpan(row, over, 5);
  CHECK(row[0] == 0xff000000 && row[1] == 0xff00ff00 && row[2] == 0xff404040);
  CHECK(row[3] == referenceBlend(0xff102030, 0x01010101) && row[4] == referenceBlend(0xff0000ff, 0x80800000));
  // half floats: every one of the 65536 against the decoded value
  bool halves = true;
  for (uint32_t h = 0; h < 65536; h++) {
    const double v = halfValue(uint16_t(h));
    const int want = std::isnan(v) || v <= 0 ? 0 : v >= 1 ? 255 : int(std::floor(v * 255 + 0.5));
    if (halfToByte(uint16_t(h)) != want) halves = false;
  }
  CHECK(halves);
  CHECK(halfToByte(0x3c00) == 255 && halfToByte(0x3800) == 128 && halfToByte(0) == 0 && halfToByte(0xbc00) == 0 && halfToByte(0x7e00) == 0);
  static Tables t;
  t.init();
  CHECK(t.xr10[384] == 0 && t.xr10[383] == 0 && t.xr10[894] == 255 && t.xr10[1023] == 255 && t.xr10[639] == 127);
  // the three base formats
  uint32_t bgra[4] = {0x80112233, 0xffaabbcc, 0, 0xff000000}, out[4];
  convertSpan(kFormatBGRA, bgra, out, 4, t);
  CHECK(!memcmp(out, bgra, sizeof(out)));
  uint32_t b3a8[3] = {894u << 20 | 384u << 10 | 639u, 0, 1023u << 20 | 1023u << 10 | 1023u};
  alignas(uint32_t) uint8_t unaligned[sizeof(b3a8) + 1];
  memcpy(unaligned + 1, b3a8, sizeof(b3a8));
  convertSpan(kFormatB3A8, unaligned + 1, out, 3, t);
  convertSpan(kFormatB3A8, b3a8, b3a8, 3, t);   // in place
  CHECK(b3a8[0] == 0xffff007f && b3a8[1] == 0xff000000 && b3a8[2] == 0xffffffff);
  CHECK(!memcmp(out, b3a8, sizeof(b3a8)));
  uint64_t rgha[2] = {0x3c00ull << 48 | 0x0000ull << 32 | 0x3800ull << 16 | 0x3c00ull, 0xbc00ull << 32 | 0x7bffull << 16 | 0x2e66ull};
  convertSpan(kFormatRGhA, rgha, out, 2, t);
  CHECK(out[0] == (0xff000000u | 255u << 16 | uint32_t(t.half[0x3800 >> 2]) << 8 | 0));
  CHECK(out[1] == (0xff000000u | uint32_t(t.half[0x2e66 >> 2]) << 16 | 255u << 8 | 0));
  CHECK(baseFormat(kFormatBGRA) && baseFormat(kFormatRGhA) && baseFormat(kFormatB3A8) && !baseFormat(fourcc('4', '2', '0', 'v')));
  CHECK(bytesPerPixel(kFormatRGhA) == 8 && bytesPerPixel(kFormatBGRA) == 4 && bytesPerPixel(kFormatB3A8) == 4);
}

// native-gop-display-flip-lossless: which layout a flip offers PianoDpu (flip4 2026-11-15: '&BGA' frames, top-level row 3392)
static void testFlipLayout()
{
  CHECK(cpuReadableBaseLayout(kFormatBGRA, 1, false));
  CHECK(cpuReadableBaseLayout(kFormatBGRALossless, 1, false));
  CHECK(!cpuReadableBaseLayout(kFormatBGRALossless, 2, false));
  CHECK(!cpuReadableBaseLayout(kFormatBGRA, 1, true));
  CHECK(!cpuReadableBaseLayout(kFormatBGRALossless, 2, true));
  CHECK(cpuComposeBaseSafe(false, true, true));
  CHECK(!cpuComposeBaseSafe(true, true, false));
  CHECK(!cpuComposeBaseSafe(true, false, true));
  CHECK(cpuComposeBaseSafe(true, false, false));
  // Cursor-forced CPU fallback: even when plan.tryFlip==false (requestUbwc==false) and base != fFlippedSurface
  // (flippedSurfaceUbwc==false), UBWC companion or 2-plane '&BGA' layout must be rejected by cpuComposeBaseSafe.
  CHECK(cpuComposeBaseSafe(true, false, false, cpuReadableBaseLayout(kFormatBGRA, 1, false)));
  CHECK(!cpuComposeBaseSafe(true, false, false, cpuReadableBaseLayout(kFormatBGRA, 1, true)));
  CHECK(!cpuComposeBaseSafe(true, false, false, cpuReadableBaseLayout(kFormatBGRALossless, 2, false)));
  CHECK(cpuComposeBaseSafe(true, false, false, cpuReadableBaseLayout(kFormatBGRALossless, 1, false)));
  CHECK(cpuComposeBaseSafe(false, false, false, false));
  // enabled, '&BGA' with one plane of 4-byte elements: plane 0's offset and rows, as 'BGRA'
  FlipLayout l = flipLayout(kFormatBGRALossless, 1, 0, 3392, 0, 13568, 4, true);
  CHECK(l.format == kFormatBGRA && l.offset == 0 && l.rowBytes == 13568);
  l = flipLayout(kFormatBGRALossless, 1, 64, 3392, 4096, 13632, 4, true);
  CHECK(l.format == kFormatBGRA && l.offset == 4096 && l.rowBytes == 13632);
  // disabled: the original layout and format (PianoDpu refuses it by format, the frame is copied)
  l = flipLayout(kFormatBGRALossless, 1, 0, 3392, 0, 13568, 4, false);
  CHECK(l.format == kFormatBGRALossless && l.offset == 0 && l.rowBytes == 3392);
  // no plane, two planes, other element sizes: unchanged
  l = flipLayout(kFormatBGRALossless, 0, 0, 3392, 0, 0, 0, true);
  CHECK(l.format == kFormatBGRALossless && l.rowBytes == 3392);
  l = flipLayout(kFormatBGRALossless, 2, 0, 3392, 0, 13568, 4, true);
  CHECK(l.format == kFormatBGRALossless && l.rowBytes == 3392);
  l = flipLayout(kFormatBGRALossless, 1, 0, 3392, 0, 27136, 8, true);
  CHECK(l.format == kFormatBGRALossless && l.rowBytes == 3392);
  // plain 'BGRA' keeps its top-level layout whatever the switch and the plane values
  l = flipLayout(kFormatBGRA, 1, 128, 13568, 4096, 99, 4, true);
  CHECK(l.format == kFormatBGRA && l.offset == 128 && l.rowBytes == 13568);
  l = flipLayout(kFormatBGRA, 0, 0, 13568, 0, 0, 0, false);
  CHECK(l.format == kFormatBGRA && l.offset == 0 && l.rowBytes == 13568);
  // other formats are never renamed
  l = flipLayout(kFormatRGhA, 1, 0, 27136, 0, 27136, 4, true);
  CHECK(l.format == kFormatRGhA && l.rowBytes == 27136);
}

// --------------------------------------------------------------------------------------------------------------------- overlay
static void testOverlay()
{
  CHECK((glyphRect(128, 128, nullptr) == Rect{0, 0, 128, 128}));
  const uint32_t inside[6] = {16, 8, 32, 48, 20, 10}, past[6] = {120, 100, 32, 64, 121, 101}, outside[6] = {200, 0, 8, 8, 0, 0},
                 none[6] = {0, 0, 0, 0, 0, 0}, flat[6] = {4, 4, 0, 8, 4, 4}, hotOut[6] = {16, 8, 32, 48, 60, 10},
                 hotPast[6] = {120, 100, 32, 64, 121, 130};
  CHECK((glyphRect(128, 128, inside) == Rect{16, 8, 32, 48}));
  CHECK((glyphRect(128, 128, past) == Rect{120, 100, 8, 28}));
  CHECK((glyphRect(128, 128, outside) == Rect{0, 0, 128, 128}));
  CHECK((glyphRect(128, 128, none) == Rect{0, 0, 128, 128}));
  CHECK((glyphRect(128, 128, flat) == Rect{0, 0, 128, 128}));
  CHECK((glyphRect(128, 128, hotOut) == Rect{0, 0, 128, 128}));    // a hot spot outside the glyph: the words are not trusted
  CHECK((glyphRect(128, 128, hotPast) == Rect{0, 0, 128, 128}));   // ... nor one outside the part of it inside the surface
  CHECK(glyphRect(0, 0, inside).empty());
  int32_t hx = -1, hy = -1;
  hotSpot(inside, &hx, &hy);
  CHECK(hx == 20 && hy == 10);
  Overlay o;
  o.visible = true;
  o.glyph = {0, 0, 128, 128};
  o.x = -10;
  o.y = -20;
  CHECK((overlayOnPanel(o, 3392, 2400) == Rect{0, 0, 118, 108}));   // the top left corner
  o.x = 3342;
  o.y = 2364;
  CHECK((overlayOnPanel(o, 3392, 2400) == Rect{3342, 2364, 50, 36}));   // the bottom right corner
  o.x = -128;
  o.y = 500;
  CHECK(overlayOnPanel(o, 3392, 2400).empty());   // just off the left edge
  o.x = 3392;
  CHECK(overlayOnPanel(o, 3392, 2400).empty());   // just off the right edge
  o.x = 100;
  o.y = -128;
  CHECK(overlayOnPanel(o, 3392, 2400).empty());   // off the top
  o.y = 2400;
  CHECK(overlayOnPanel(o, 3392, 2400).empty());   // off the bottom
  o.x = INT32_MIN;
  o.y = INT32_MAX;
  CHECK(overlayOnPanel(o, 3392, 2400).empty());   // nonsense words: nothing, no overflow
  o.x = 1000;
  o.y = 600;
  o.glyph = {16, 8, 32, 48};
  CHECK((overlayOnPanel(o, 3392, 2400) == Rect{1016, 608, 32, 48}));   // only the glyph
  o.visible = false;
  CHECK(overlayOnPanel(o, 3392, 2400).empty());
  o.visible = true;
  o.x = -20;
  o.y = 0;
  o.glyph = {0, 0, 64, 64};
  const Rect on = overlayOnPanel(o, 3392, 2400);
  Span s = overlaySpan(o, on, 10, 0, 3392);
  CHECK(s.from == 0 && s.to == 44 && s.sx == 20 && s.sy == 10);
  s = overlaySpan(o, on, 10, 30, 40);
  CHECK(s.from == 30 && s.to == 40 && s.sx == 50 && s.sy == 10);
  CHECK(overlaySpan(o, on, 64, 0, 3392).empty() && overlaySpan(o, on, 10, 44, 3392).empty() && overlaySpan(o, Rect{}, 10, 0, 50).empty());
}

// A test surface: pixels and its RowSource.
struct TestSurface {
  uint32_t width = 0, height = 0, format = kFormatBGRA;
  uint64_t rowBytes = 0;
  std::vector<uint8_t> bytes;
  RowSource source() const {return {bytes.data(), rowBytes, width, height, format};}
  void make(uint32_t w, uint32_t h, uint32_t f, uint64_t pad)
  {
    width = w;
    height = h;
    format = f;
    rowBytes = uint64_t(w) * bytesPerPixel(f) + pad;
    bytes.assign(size_t(rowBytes * h), 0xcd);
  }
  uint32_t *word(uint32_t x, uint32_t y) {return reinterpret_cast<uint32_t *>(bytes.data() + y * rowBytes + uint64_t(x) * 4);}
  uint64_t *dword(uint32_t x, uint32_t y) {return reinterpret_cast<uint64_t *>(bytes.data() + y * rowBytes + uint64_t(x) * 8);}
};


// ---------------------------------------------------------------------------------------------------------------- parallel copy rows
static void testParallelRows()
{
  CHECK(gopcopy::sliceCount(INT32_MIN, INT32_MAX, 3) == 3);
  const gopcopy::RowSlice wide = gopcopy::sliceAt(INT32_MIN, INT32_MAX, 1, 0);
  CHECK(wide.y0 == INT32_MIN && wide.y1 == INT32_MAX);
  const gopcopy::RowSlice middle = gopcopy::sliceAt(INT32_MIN, INT32_MAX, 3, 1);
  CHECK(middle.y0 == -715827883 && middle.y1 == 715827882);
  const gopcopy::RowSlice last = gopcopy::sliceAt(INT32_MIN, INT32_MAX, 3, 2);
  CHECK(last.y0 == middle.y1 && last.y1 == INT32_MAX);

  // The kernel compositor uses the same half-open slices.  Check every
  // worker count used by the boot A/B (including the invalid/zero setting),
  // that slices are balanced, contiguous and cover each requested rectangle.
  const int32_t y0 = 3, y1 = 40;
  for (unsigned workers : {0u, 1u, 2u, 4u, 6u, 64u}) {
    const unsigned n = gopcopy::sliceCount(y0, y1, workers);
    CHECK(n == (workers ? (workers < unsigned(y1 - y0) ? workers : unsigned(y1 - y0)) : 1u));
    int32_t cursor = y0;
    for (unsigned i = 0; i < n; i++) {
      const gopcopy::RowSlice slice = gopcopy::sliceAt(y0, y1, workers, i);
      CHECK(slice.y0 == cursor && slice.y1 > slice.y0 && slice.y1 <= y1);
      cursor = slice.y1;
    }
    CHECK(cursor == y1);
    const gopcopy::RowSlice invalid = gopcopy::sliceAt(y0, y1, workers, n);
    CHECK(invalid.y0 == y1 && invalid.y1 == y1);
  }
  CHECK(gopcopy::sliceCount(8, 8, 4) == 0 && gopcopy::sliceAt(8, 8, 4, 0).y0 == 8);

  // Compose one frame serially and by row slices.  Each slice has private
  // scratch/line storage, as the worker path does; the resulting panel must
  // be byte-for-byte identical, including conversion and cursor blending.
  constexpr uint32_t width = 53, height = 37;
  TestSurface base, cursorSurface;
  base.make(width, height, kFormatBGRA, 16);
  cursorSurface.make(13, 11, kFormatBGRA, 8);
  std::mt19937 rng(0x51ce);
  for (uint32_t y = 0; y < height; y++)
    for (uint32_t x = 0; x < width; x++)
      *base.word(x, y) = 0xff000000u | (rng() & 0xffffffu);
  for (uint32_t y = 0; y < cursorSurface.height; y++)
    for (uint32_t x = 0; x < cursorSurface.width; x++) {
      const uint32_t a = (x + 3 * y) % 5 == 0 ? 0 : (rng() % 256);
      *cursorSurface.word(x, y) = (a << 24) | ((a * 3 / 4) << 16) | ((a * 2 / 3) << 8) | (a / 2);
    }
  Overlay overlay;
  overlay.visible = true;
  overlay.x = -4;
  overlay.y = 15;
  overlay.glyph = {0, 0, int32_t(cursorSurface.width), int32_t(cursorSurface.height)};
  const Rect whole = panelRect(width, height), on = overlayOnPanel(overlay, width, height);
  const RowSource baseRows = base.source(), cursorRows = cursorSurface.source();
  static Tables tables;
  tables.init();
  std::vector<uint32_t> serial(size_t(width) * height), sliced(serial.size());
  std::vector<uint8_t> scratch(width * 8);
  for (uint32_t y = 0; y < height; y++)
    composeRow(serial.data() + size_t(y) * width, scratch.data(), int32_t(y), 0, int32_t(width), &baseRows, &cursorRows, overlay, on,
               tables);
  for (unsigned workers : {1u, 2u, 4u, 6u}) {
    std::fill(sliced.begin(), sliced.end(), 0xdeadbeefu);
    const unsigned n = gopcopy::sliceCount(whole.y, whole.bottom(), workers);
    for (unsigned i = 0; i < n; i++) {
      const gopcopy::RowSlice s = gopcopy::sliceAt(whole.y, whole.bottom(), workers, i);
      std::vector<uint32_t> line(width);
      std::vector<uint8_t> workerScratch(width * 8);
      for (int32_t y = s.y0; y < s.y1; y++) {
        composeRow(line.data(), workerScratch.data(), int32_t(y), 0, int32_t(width), &baseRows, &cursorRows, overlay, on, tables);
        memcpy(sliced.data() + size_t(y) * width, line.data(), width * sizeof(uint32_t));
      }
    }
    CHECK(sliced == serial);
  }

  // The production sampler runs after all row bands join and reads complete scanout rows.
  // Sampling a worker's private line across the full panel would inspect unfilled columns;
  // the joined scanout must retain the frame's lit-pixel statistic for six workers.
  uint64_t joinedSamples = 0, joinedLit = 0;
  for (uint32_t y = 0; y < height; y += 16)
    for (uint32_t x = 0; x < width; x += 16) {
      const uint32_t p = sliced[size_t(y) * width + x];
      ++joinedSamples;
      joinedLit += (p & 0x00ffffffu) != 0;
    }
  CHECK(joinedSamples != 0 && joinedLit * 2 >= joinedSamples);
}

// The reference: pixel by pixel from the definitions (base converted, black outside it, the glyph blended where it lies).
static uint32_t referencePixel(int32_t x, int32_t y, TestSurface *base, TestSurface *cursor, const Overlay &o, const Tables &t)
{
  uint32_t p = kBlack;
  if (base && x >= 0 && y >= 0 && uint32_t(x) < base->width && uint32_t(y) < base->height) {
    if (base->format == kFormatRGhA)
      convertSpan(kFormatRGhA, base->dword(x, y), &p, 1, t);
    else
      convertSpan(base->format, base->word(x, y), &p, 1, t);
  }
  if (cursor && o.visible) {
    const int64_t sx = int64_t(x) - o.x, sy = int64_t(y) - o.y;
    if (sx >= o.glyph.x && sx < o.glyph.right() && sy >= o.glyph.y && sy < o.glyph.bottom()) p = blendOver(p, *cursor->word(uint32_t(sx), uint32_t(sy)));
  }
  return p;
}
static void testCompose()
{
  const uint64_t visible = 3392 * 4, stride = visible + 64, height = 2400, offset = 4096;
  const uint64_t length = offset + (height - 1) * stride + visible;
  CHECK(surfaceRowsFit(length, offset, stride, visible, height));
  CHECK(!surfaceRowsFit(length - 1, offset, stride, visible, height));
  CHECK(!surfaceRowsFit(length, offset, visible - 1, visible, height));
  CHECK(surfaceRowsFit(visible, 0, UINT64_MAX, visible, 1));
  CHECK(!surfaceRowsFit(visible, 0, UINT64_MAX, visible, 2));
  CHECK(!surfaceRowsFit(visible, UINT64_MAX, visible, visible, 1));

  static Tables t;
  t.init();
  std::mt19937 random(7);
  const uint32_t pw = 64, ph = 40;
  const uint32_t formats[3] = {kFormatBGRA, kFormatRGhA, kFormatB3A8};
  bool same = true;
  unsigned scenes = 0, blended = 0;
  for (int scene = 0; scene < 600; scene++) {
    TestSurface base, cursor;
    const uint32_t format = formats[scene % 3];
    const bool narrow = scene % 5 == 1, noBase = scene % 11 == 3;
    base.make(narrow ? 50 : pw, narrow ? 30 : ph, format, (scene % 4) * 16);
    for (uint32_t y = 0; y < base.height; y++)
      for (uint32_t x = 0; x < base.width; x++) {
        if (format == kFormatRGhA)
          *base.dword(x, y) = uint64_t(random()) << 32 | random();
        else
          *base.word(x, y) = format == kFormatBGRA ? (0xff000000u | (random() & 0xffffff)) : random();
      }
    cursor.make(16, 16, kFormatBGRA, (scene % 3) * 8);
    for (uint32_t y = 0; y < 16; y++)
      for (uint32_t x = 0; x < 16; x++) {
        const uint32_t a = random() % 4 == 0 ? 0 : random() % 4 == 0 ? 255 : random() % 256;
        uint32_t px = a << 24;
        for (unsigned shift = 0; shift < 24; shift += 8) px |= (a ? random() % (a + 1) : 0) << shift;
        *cursor.word(x, y) = px;
      }
    Overlay o;
    o.visible = scene % 9 != 4;
    o.x = int32_t(random() % (pw + 40)) - 20;
    o.y = int32_t(random() % (ph + 40)) - 20;
    uint32_t words[6] = {uint32_t(uint32_t(random() % 6)), uint32_t(uint32_t(random() % 6)), uint32_t(uint32_t(4 + random() % 14)), uint32_t(uint32_t(4 + random() % 14)), 0, 0};
    words[4] = words[0] + 1;
    words[5] = words[1] + 1;
    o.glyph = glyphRect(16, 16, scene % 2 ? words : nullptr);
    const Rect on = overlayOnPanel(o, pw, ph);
    const RowSource bs = base.source(), cs = cursor.source();
    // a whole panel, then a few rectangles of it (the damage path)
    std::vector<uint32_t> line(pw, 0x12345678);
    std::vector<uint8_t> scratch(pw * 8);
    for (int pass = 0; pass < 4; pass++) {
      Rect r = pass == 0 ? panelRect(pw, ph) : intersect(makeRect(random() % pw, random() % ph, random() % (pw + 1) + 1, random() % (ph + 1) + 1), panelRect(pw, ph));
      if (pass == 3) r = on.empty() ? panelRect(pw, ph) : intersect(makeRect(on.x - 3, on.y - 3, on.right() + 3, on.bottom() + 3), panelRect(pw, ph));
      if (r.empty()) continue;
      for (int32_t y = r.y; y < r.bottom(); y++) {
        composeRow(line.data(), scratch.data(), y, r.x, int32_t(r.right()), noBase ? nullptr : &bs, &cs, o, on, t);
        for (int32_t x = r.x; x < r.right(); x++)
          if (line[x] != referencePixel(x, y, noBase ? nullptr : &base, &cursor, o, t)) same = false;
      }
    }
    scenes++;
    if (!on.empty()) blended++;
  }
  CHECK(same);
  CHECK(scenes == 600 && blended > 200);
  // an overlay that is not 'BGRA' is not drawn; one whose geometry runs outside the surface is refused rather than read past
  TestSurface yuv;
  yuv.make(16, 16, fourcc('4', '2', '0', 'v'), 0);
  Overlay o;
  o.visible = true;
  o.glyph = {0, 0, 16, 16};
  const RowSource ys = yuv.source();
  uint32_t line[64];
  uint8_t scratch[512];
  for (auto &p : line) p = 0xff00ff00;
  CHECK(blendOverlayRow(line, scratch, 0, 0, 64, &ys, o, overlayOnPanel(o, 64, 40)) == 0 && line[0] == 0xff00ff00);
  TestSurface small;
  small.make(8, 8, kFormatBGRA, 0);
  const RowSource ss = small.source();
  CHECK(blendOverlayRow(line, scratch, 0, 0, 64, &ss, o, overlayOnPanel(o, 64, 40)) == 0);   // the glyph says 16 wide, the surface is 8
}

// --------------------------------------------------------------------------------------------------------------------- layers
static void testLayers()
{
  int a, b, c, cur, cur2;
  const void *A = &a, *B = &b, *C = &c, *K = &cur, *K2 = &cur2;
  LayerState s;
  SwapLayers w;
  w.mask = 0x7;   // WindowServer's first swap: the frame, layers 1 and 2 off
  w.surface[0] = A;
  LayerChange ch = applySwap(s, w);
  CHECK(ch.base && !ch.baseOff && !ch.overlay && ch.other && ch.taken[0] == A && !ch.released[0] && s.surface[0] == A);
  w = {};
  w.mask = 0x2;   // the cursor shows up at (100, 50)
  w.surface[1] = K;
  w.cursor.destination.x = 100;
  w.cursor.destination.y = 50;
  ch = applySwap(s, w);
  CHECK(!ch.base && ch.overlay && ch.taken[1] == K && s.surface[0] == A && s.surface[1] == K && s.cursor.destination.x == 100 && s.cursor.destination.y == 50);
  w.cursor.destination.x = 110;   // it moves (same surface): a change, nothing taken or released
  ch = applySwap(s, w);
  CHECK(ch.overlay && !ch.taken[1] && !ch.released[1] && s.cursor.destination.x == 110);
  w = {};
  w.mask = 0x1;   // a new frame; the cursor stays where it is
  w.surface[0] = B;
  ch = applySwap(s, w);
  CHECK(ch.base && !ch.overlay && ch.released[0] == A && ch.taken[0] == B && s.surface[1] == K && s.cursor.destination.x == 110);
  w = {};
  w.mask = 0x3;   // a frame and the cursor hidden (typing): the position is not read
  w.surface[0] = C;
  w.cursor.destination.x = 9999;
  ch = applySwap(s, w);
  CHECK(ch.base && ch.overlay && ch.released[0] == B && ch.released[1] == K && !s.surface[1] && s.cursor.destination.x == 110);
  w = {};
  w.mask = 0x2;   // hidden again: nothing changes
  ch = applySwap(s, w);
  CHECK(!ch.overlay && !ch.base && !ch.released[1]);
  w.surface[1] = K2;   // another cursor image
  w.cursor.destination.x = -30;
  w.cursor.destination.y = -40;
  ch = applySwap(s, w);
  CHECK(ch.overlay && ch.taken[1] == K2 && s.cursor.destination.x == -30 && s.cursor.destination.y == -40);
  w = {};
  w.mask = 0x5;   // the display goes to sleep: layers 0 and 2 off
  ch = applySwap(s, w);
  CHECK(!ch.base && ch.baseOff && ch.other && ch.released[0] == C && !s.surface[0] && s.surface[1] == K2);
  ch = applySwap(s, w);   // off again: no change on layer 0
  CHECK(!ch.baseOff && !ch.released[0]);
  w = {};
  w.mask = 0x1;   // the same surface twice in a row is a new frame of it
  w.surface[0] = A;
  applySwap(s, w);
  ch = applySwap(s, w);
  CHECK(ch.base && !ch.taken[0] && !ch.released[0]);
}

// --------------------------------------------------------------------------------------------------------------------- jobs
static void testJobs()
{
  int a, b, k;
  const void *A = &a, *B = &b, *K = &k;
  Slot slot;
  Job displaced, j1, j2, r;
  j1.kind = Job::kFull;
  j1.base = A;
  j1.serial = 1;
  j1.fenced = true;
  j1.fence = 10;
  CHECK(offer(slot, j1, &displaced) == Offer::Taken && slot.busy);
  r.kind = Job::kFull;
  r.refresh = true;
  r.base = A;
  r.serial = 2;
  CHECK(offer(slot, r, &displaced) == Offer::Dropped && slot.job.serial == 1);   // a refresh never displaces a swap's job
  j2.kind = Job::kCursor;
  j2.base = A;
  j2.overlay = K;
  j2.serial = 3;
  CHECK(offer(slot, j2, &displaced) == Offer::Merged && displaced.serial == 1);
  CHECK(slot.job.kind == Job::kFull && slot.job.overlay == K && slot.job.serial == 3 && slot.job.fenced && slot.job.fence == 10 && !slot.job.refresh);
  Slot refreshSlot;
  offer(refreshSlot, r, &displaced);
  Job r2 = r;
  r2.serial = 4;
  r2.last = true;
  CHECK(offer(refreshSlot, r2, &displaced) == Offer::Merged && refreshSlot.job.refresh && refreshSlot.job.last);
  j2.serial = 5;
  CHECK(offer(refreshSlot, j2, &displaced) == Offer::Merged && !refreshSlot.job.refresh && !refreshSlot.job.last &&
        refreshSlot.job.kind == Job::kFull && refreshSlot.job.serial == 5);   // the swap's job takes the waiting refresh over
  // the completion rule
  Busy busy;
  LayerChange change;
  change.released[0] = A;
  Slot s2;
  Job next;
  next.kind = Job::kFull;
  next.base = B;
  next.serial = 7;
  Admission ad = admitSwap(s2, busy, next, change, kDeferWhenRead);
  CHECK(ad.hadJob && ad.offer == Offer::Taken && ad.waitSerial == 0);   // the copy thread idle: at once
  Job taken;
  CHECK(takeJob(s2, busy, &taken) && taken.serial == 7 && busy.serial == 7 && busy.base == B && !s2.busy);
  CHECK(!takeJob(s2, busy, &taken));
  LayerChange change2;
  change2.released[0] = B;   // the next swap takes B off the screen while the copy thread reads it
  Job third;
  third.kind = Job::kFull;
  third.base = A;
  third.serial = 8;
  ad = admitSwap(s2, busy, third, change2, kDeferWhenRead);
  CHECK(ad.waitSerial == 7);
  CHECK(admitSwap(s2, busy, third, change2, kDeferNever).waitSerial == 0);
  CHECK(admitSwap(s2, busy, third, change2, kDeferAlways).waitSerial == 8);
  LayerChange unrelated;
  unrelated.released[2] = K;
  CHECK(admitSwap(s2, busy, third, unrelated, kDeferWhenRead).waitSerial == 0);
  busy.overlay = K;   // the cursor surface it reads counts too
  CHECK(admitSwap(s2, busy, third, unrelated, kDeferWhenRead).waitSerial == 7);
  busy.overlay = nullptr;
  Job none;   // a swap with no job (layer 2 only) still waits when it releases what is read
  ad = admitSwap(s2, busy, none, change2, kDeferAlways);
  CHECK(!ad.hadJob && ad.waitSerial == 7);
  // a refresh in the way stops at its next row; a swap's job in the way is waited for
  Busy refreshing;
  refreshing.serial = 6;
  refreshing.base = B;
  refreshing.refresh = true;
  ad = admitSwap(s2, refreshing, third, change2, kDeferWhenRead);
  CHECK(ad.waitSerial == 6 && ad.abortBusy);
  ad = admitSwap(s2, refreshing, third, unrelated, kDeferWhenRead);
  CHECK(ad.waitSerial == 0 && !ad.abortBusy);   // nothing it reads is released: it finishes, the swap completes at once
  ad = admitSwap(s2, refreshing, third, unrelated, kDeferAlways);
  CHECK(ad.waitSerial == 8 && ad.abortBusy);    // the swap waits for its own job: the refresh before it stops
  CHECK(!admitSwap(s2, busy, third, change2, kDeferWhenRead).abortBusy);   // a frame's copy is never cut short
  Slot s3;
  Job r3;
  r3.kind = Job::kFull;
  r3.refresh = true;
  r3.serial = 11;
  offer(s3, r3, &displaced);
  Busy b3;
  CHECK(takeJob(s3, b3, &taken) && b3.refresh);
  uint64_t done = 0;
  CHECK(!finishJob(busy, &done, 0) && done == 7 && !busy.serial);
  Busy b2;
  b2.serial = 9;
  CHECK(finishJob(b2, &done, 9) && done == 9);
  b2.serial = 8;
  CHECK(!finishJob(b2, &done, 9) && done == 8);   // an earlier job: the swap waits on
}

// --------------------------------------------------------------------------------------------------------------------- panel
static void testPanel()
{
  int a, k;
  const void *A = &a, *K = &k;
  const Rect whole = panelRect(3392, 2400), cursorA{100, 100, 64, 64}, cursorB{110, 104, 64, 64};
  PanelState p;
  Job j;
  j.kind = Job::kCursor;   // a cursor before any frame: only its rectangle, never the whole panel over the boot console
  j.overlay = K;
  Plan plan = planJob(p, j, cursorA, whole);
  CHECK(plan.count == 1 && !plan.full && (plan.rect[0] == cursorA));
  commitJob(p, plan, false, cursorA);
  CHECK(!p.current && (p.cursor == cursorA));
  j.kind = Job::kFull;   // the first frame
  j.base = A;
  plan = planJob(p, j, cursorA, whole);
  CHECK(plan.count == 1 && plan.full && (plan.rect[0] == whole) && !plan.tryFlip && !plan.bootBack);
  commitJob(p, plan, false, cursorA);
  CHECK(p.current && (p.cursor == cursorA));
  j.kind = Job::kCursor;   // a move: the old and new rectangles only
  plan = planJob(p, j, cursorB, whole);
  CHECK(plan.count == 1 && !plan.full && (plan.rect[0] == unite(cursorA, cursorB)));
  commitJob(p, plan, false, cursorB);
  CHECK((p.cursor == cursorB));
  plan = planJob(p, j, Rect{}, whole);   // hidden: its old rectangle redrawn without it
  CHECK(plan.count == 1 && (plan.rect[0] == cursorB));
  commitJob(p, plan, false, Rect{});
  CHECK(p.cursor.empty());
  plan = planJob(p, j, Rect{}, whole);   // hidden -> hidden
  CHECK(plan.count == 0);
  Job none;
  CHECK(planJob(p, none, cursorA, whole).count == 0);
  // flip mode
  PanelState f;
  Job fj;
  fj.kind = Job::kFull;
  fj.base = A;
  fj.flip = true;
  plan = planJob(f, fj, Rect{}, whole);   // no cursor: offered to the DPU
  CHECK(plan.tryFlip && !plan.cursorForced && plan.bootBack && plan.full);
  commitJob(f, plan, true, Rect{});
  CHECK(f.flipped && !f.current && f.cursor.empty());
  Job refresh = fj;
  refresh.refresh = true;
  refresh.flip = false;
  CHECK(planJob(f, refresh, Rect{}, whole).count == 0);   // the DPU reads the flipped surface itself
  Job cj;
  cj.kind = Job::kCursor;
  cj.base = A;
  cj.overlay = K;
  cj.flip = true;
  plan = planJob(f, cj, cursorA, whole);   // the cursor appears over a flipped frame: the whole composition, the boot framebuffer back
  CHECK(!plan.tryFlip && plan.full && plan.bootBack && plan.cursorForced);
  commitJob(f, plan, false, cursorA);
  CHECK(!f.flipped && f.current && (f.cursor == cursorA));
  fj.overlay = K;
  plan = planJob(f, fj, cursorA, whole);   // a new frame with the cursor on: copied, not flipped
  CHECK(!plan.tryFlip && plan.cursorForced && plan.full);
  commitJob(f, plan, false, cursorA);
  plan = planJob(f, cj, cursorB, whole);   // the cursor moves over the copied frame: its rectangles only
  CHECK(!plan.full && plan.count == 1 && !plan.bootBack);
  commitJob(f, plan, false, cursorB);
  plan = planJob(f, cj, Rect{}, whole);   // it hides: erased in the boot framebuffer
  CHECK(plan.count == 1 && (plan.rect[0] == cursorB));
  commitJob(f, plan, false, Rect{});
  fj.overlay = nullptr;
  plan = planJob(f, fj, Rect{}, whole);   // the next frame flips again
  CHECK(plan.tryFlip);
  commitJob(f, plan, false, Rect{});   // refused (e.g. 'RGhA'): composed, the boot framebuffer back
  CHECK(!f.flipped && f.current);
  plan = planJob(f, fj, Rect{}, whole);
  commitJob(f, plan, true, Rect{});
  Job hidden = cj;
  hidden.overlay = nullptr;
  CHECK(planJob(f, hidden, Rect{}, whole).count == 0);   // still no cursor over the flipped frame
}

// --------------------------------------------------------------------------------------------------------------------- refresh
static void testRefresh()
{
  unsigned left = kRefreshTicks;
  std::vector<unsigned> due;
  bool last = false, sawLast = false;
  for (unsigned tick = 1; tick <= 40; tick++)
    if (refreshTick(left, &last)) {
      due.push_back(tick);
      if (last) sawLast = tick == 30;
    }
  CHECK((due == std::vector<unsigned>{1, 2, 4, 8, 16, 30}) && sawLast && left == 0);
  // The VBL tick while the display is off: it stops only dark, with nothing queued, waiting, refreshed or retried, and only with the
  // argument; every other combination keeps it.
  for (int stop = 0; stop < 2; stop++)
    for (int dark = 0; dark < 2; dark++)
      for (unsigned refresh : {0u, 1u, kRefreshTicks})
        for (int unfinished = 0; unfinished < 2; unfinished++)
          for (int waiting = 0; waiting < 2; waiting++)
            for (int queued = 0; queued < 2; queued++)
              CHECK(vblStops(stop, dark, refresh, unfinished, waiting, queued) ==
                    (stop && dark && !refresh && !unfinished && !waiting && !queued));
  // The queue at a tick: a swap behind one that waits for its copy is back-pressure, not a stall; only one with none current is.
  CHECK(queueTick(false, false) == QueueTick::Idle && queueTick(false, true) == QueueTick::Idle);
  CHECK(queueTick(true, true) == QueueTick::Behind && queueTick(true, false) == QueueTick::Stalled);
  CHECK(!refreshNeeded(kRefreshOff, false, true));
  CHECK(refreshNeeded(kRefreshUncovered, false, false) && !refreshNeeded(kRefreshUncovered, true, false) && refreshNeeded(kRefreshUncovered, true, true));
  CHECK(refreshNeeded(kRefreshAlways, true, false));
  // the fence rule: never a frame the GPU has not finished
  Job frame;
  frame.kind = Job::kFull;
  frame.fenced = true;
  CHECK(verdict(frame, true, kRefreshUncovered, true, true) == Verdict::Draw);
  CHECK(verdict(frame, false, kRefreshUncovered, false, false) == Verdict::Unfinished);
  frame.fenced = false;   // no GPU fences (no PianoA830): drawn at once, as before
  CHECK(verdict(frame, false, kRefreshUncovered, false, true) == Verdict::Draw);
  Job again;
  again.kind = Job::kFull;
  again.refresh = true;
  CHECK(verdict(again, true, kRefreshUncovered, true, true) == Verdict::NotNeeded);
  CHECK(verdict(again, true, kRefreshUncovered, false, true) == Verdict::Draw);
  CHECK(verdict(again, true, kRefreshUncovered, false, false) == Verdict::Unfinished);   // the frame on screen still drawn
  again.last = true;
  CHECK(verdict(again, true, kRefreshUncovered, true, true) == Verdict::Draw);
  int a, k;
  Pipeline pipe;
  SwapLayers w;
  w.mask = 1;
  w.surface[0] = &a;
  LayerChange ch;
  Job job = pipe.swapJob(w, true, 5, false, &ch);
  CHECK(job.kind == Job::kFull && job.serial == 1 && job.fenced && job.fence == 5 && job.base == &a && pipe.refreshLeft == kRefreshTicks);
  pipe.pending = true;
  Job r;
  CHECK(!pipe.refreshJob(&r) && pipe.refreshLeft == kRefreshTicks && !pipe.forcedRefreshJob(&r));   // nothing while a swap waits
  pipe.swapDone(false);
  CHECK(pipe.refreshJob(&r) && r.refresh && !r.last && r.kind == Job::kFull && r.serial == 2 && !r.fenced && !r.flip);
  w = {};
  w.mask = 2;
  w.surface[1] = &k;
  w.cursor.destination.x = 5;
  job = pipe.swapJob(w, false, 0, false, &ch);
  CHECK(job.kind == Job::kCursor && job.overlay == &k && job.base == &a && job.cursor.destination.x == 5 && pipe.refreshLeft == kRefreshTicks - 1);
  w = {};
  w.mask = 4;   // layer 2 only: no job
  job = pipe.swapJob(w, false, 0, false, &ch);
  CHECK(job.kind == Job::kNone && job.serial == 0 && ch.other);
  pipe.swapDone(true);   // a flipped frame: no refresh copies
  CHECK(pipe.refreshLeft == 0 && !pipe.refreshJob(&r) && pipe.forcedRefreshJob(&r) && r.last);
  CHECK(!pipe.retryJob(false, &r) && pipe.retryJob(true, &r) && r.refresh && r.last && r.base == &a);
  w = {};
  w.mask = 1;   // layer 0 off: a full job (black), the countdown ends
  pipe.refreshLeft = 7;
  job = pipe.swapJob(w, false, 0, false, &ch);
  CHECK(job.kind == Job::kFull && !job.base && pipe.refreshLeft == 0 && !pipe.refreshJob(&r) && !pipe.forcedRefreshJob(&r));
}

// --------------------------------------------------------------------------------------------------------------------- damage
static void testDamage()
{
  // the swap's dirty region: only with its bit, words that are panel pixels, clipped to the panel
  const uint32_t ok[4] = {100, 200, 300, 40}, past[4] = {3292, 2364, 300, 100}, empty[4] = {5, 5, 0, 9}, floaty[4] = {0x44480000, 0, 16, 16};
  CHECK(!dirtyRegion(false, ok, 3392, 2400).known);
  CHECK(!dirtyRegion(true, nullptr, 3392, 2400).known);
  DirtyRegion d = dirtyRegion(true, ok, 3392, 2400);
  CHECK(d.known && (d.rect == Rect{100, 200, 300, 40}));
  d = dirtyRegion(true, past, 3392, 2400);
  CHECK(d.known && (d.rect == Rect{3292, 2364, 100, 36}));
  d = dirtyRegion(true, empty, 3392, 2400);
  CHECK(d.known && d.rect.empty());                           // known: nothing of layer 0 changed
  CHECK(!dirtyRegion(true, floaty, 3392, 2400).known);         // a float or a flag word is no region
  const uint32_t big[4] = {0, 0, 65536, 65536}, bigger[4] = {0, 0, 65537, 10};
  CHECK(dirtyRegion(true, big, 3392, 2400).known && (dirtyRegion(true, big, 3392, 2400).rect == panelRect(3392, 2400)));
  CHECK(!dirtyRegion(true, bigger, 3392, 2400).known);
  // the audit points: never inside an excluded rectangle, on the panel, other points each time, none when all is excluded
  uint32_t state = 1;
  const Rect ex[3] = {{0, 0, 1696, 2400}, {2000, 100, 128, 128}, {}};
  bool outside = true, onPanel = true;
  unsigned total = 0;
  AuditPoints first = auditPoints(state, 3392, 2400, ex, 3);
  for (int round = 0; round < 200; round++) {
    const AuditPoints p = round ? auditPoints(state, 3392, 2400, ex, 3) : first;
    total += p.count;
    for (unsigned i = 0; i < p.count; i++) {
      if (inside(ex[0], p.x[i], p.y[i]) || inside(ex[1], p.x[i], p.y[i])) outside = false;
      if (p.x[i] < 0 || p.x[i] >= 3392 || p.y[i] < 0 || p.y[i] >= 2400) onPanel = false;
    }
  }
  CHECK(outside && onPanel && first.count == kAuditPoints && total > 199 * kAuditPoints);
  const AuditPoints second = auditPoints(state, 3392, 2400, ex, 3);
  CHECK(second.x[0] != first.x[0] || second.y[0] != first.y[0]);
  const Rect all = panelRect(64, 40);
  CHECK(auditPoints(state, 64, 40, &all, 1).count == 0 && auditPoints(state, 0, 40, nullptr, 0).count == 0);
  CHECK(auditPoints(state, 64, 40, nullptr, 0, 8).count == 8 && auditPoints(state, 64, 40, nullptr, 0, 99).count == kAuditPoints);
  // the jobs: a frame with a region names it (damage on), without one or with damage off the whole panel; layer 0 off, whole;
  // a cursor job nothing of layer 0; a countdown refresh no area; a forced one the whole panel
  int a, b, k;
  Pipeline pipe;
  pipe.damage = true;
  SwapLayers w;
  w.mask = 1;
  w.surface[0] = &a;
  w.dirty = dirtyRegion(true, ok, 3392, 2400);
  LayerChange ch;
  Job j = pipe.swapJob(w, true, 1, false, &ch);
  CHECK(j.kind == Job::kFull && !j.frameAll && (j.frameDamage == Rect{100, 200, 300, 40}));
  w.surface[0] = &b;
  w.dirty = DirtyRegion();
  j = pipe.swapJob(w, true, 2, false, &ch);
  CHECK(j.kind == Job::kFull && j.frameAll && j.frameDamage.empty());
  pipe.damage = false;
  w.surface[0] = &a;
  w.dirty = dirtyRegion(true, ok, 3392, 2400);
  CHECK(pipe.swapJob(w, true, 3, false, &ch).frameAll);
  pipe.damage = true;
  SwapLayers c;
  c.mask = 2;
  c.surface[1] = &k;
  j = pipe.swapJob(c, false, 0, false, &ch);
  CHECK(j.kind == Job::kCursor && !j.frameAll && j.frameDamage.empty());
  SwapLayers off;
  off.mask = 1;
  off.dirty = dirtyRegion(true, ok, 3392, 2400);
  CHECK(pipe.swapJob(off, false, 0, false, &ch).frameAll);   // layer 0 off: black everywhere
  w.surface[0] = &b;
  CHECK(pipe.swapJob(w, true, 4, false, &ch).frameAll);      // the first frame after it: the panel is black, not the frame before
  CHECK(!pipe.swapJob(w, true, 5, false, &ch).frameAll);     // the next one is from its region again
  Job r;
  CHECK(pipe.refreshJob(&r) && r.refresh && !r.frameAll && r.frameDamage.empty());
  CHECK(pipe.forcedRefreshJob(&r) && r.frameAll);
  // merges: the union of what both had to compose; a whole one makes the whole
  Job f1, f2;
  f1.kind = f2.kind = Job::kFull;
  f1.frameAll = f2.frameAll = false;
  f1.frameDamage = {10, 10, 20, 20};
  f2.frameDamage = {100, 50, 5, 5};
  Job m = mergeJobs(f1, f2);
  CHECK(!m.frameAll && (m.frameDamage == Rect{10, 10, 95, 45}));
  Job cur;
  cur.kind = Job::kCursor;
  cur.frameAll = false;
  m = mergeJobs(f1, cur);
  CHECK(m.kind == Job::kFull && !m.frameAll && (m.frameDamage == f1.frameDamage));
  m = mergeJobs(cur, f2);
  CHECK(!m.frameAll && (m.frameDamage == f2.frameDamage));
  Job whole;
  whole.kind = Job::kFull;
  CHECK(mergeJobs(f1, whole).frameAll && mergeJobs(whole, f2).frameAll && mergeJobs(whole, f2).frameDamage.empty());
  // the plan
  const Rect panel = panelRect(3392, 2400), cursorA{500, 500, 128, 128}, cursorB{520, 510, 128, 128};
  PanelState p;
  Job frame;
  frame.kind = Job::kFull;
  frame.base = &a;
  frame.frameAll = false;
  frame.frameDamage = {100, 200, 300, 40};
  Plan plan = planJob(p, frame, Rect{}, panel, true);
  CHECK(plan.full && !plan.damage);                          // the first frame: the boot framebuffer does not hold it yet
  commitJob(p, plan, false, cursorA);
  CHECK(p.current && p.sinceFull.empty());
  plan = planJob(p, frame, cursorA, panel, false);
  CHECK(plan.full && !plan.damage);                          // no damage verdict: whole, as before
  plan = planJob(p, frame, cursorA, panel, true);
  CHECK(plan.damage && !plan.full && plan.count == 1 && (plan.rect[0] == frame.frameDamage) && (plan.frameRect == frame.frameDamage));
  CHECK(planArea(plan) == 300 * 40);
  commitJob(p, plan, false, cursorA);
  CHECK(p.current && (p.sinceFull == frame.frameDamage) && (p.cursor == cursorA));
  plan = planJob(p, frame, cursorB, panel, true);           // the frame and a cursor move: the damage, the cursor's box
  CHECK(plan.damage && plan.count == 2 && (plan.rect[0] == frame.frameDamage) && (plan.rect[1] == unite(cursorA, cursorB)));
  commitJob(p, plan, false, cursorB);
  Job near = frame;
  near.frameDamage = {600, 560, 100, 100};                   // overlapping the cursor, whose image changed: one rectangle
  near.overlayChanged = true;
  plan = planJob(p, near, cursorB, panel, true);
  CHECK(plan.count == 1 && (plan.rect[0] == unite(near.frameDamage, cursorB)) && (plan.frameRect == near.frameDamage));
  commitJob(p, plan, false, cursorB);
  CHECK((p.sinceFull == unite(frame.frameDamage, near.frameDamage)));
  Job nearSame = near;                                       // the same, the cursor unchanged: only the frame (blended where they meet)
  nearSame.overlayChanged = false;
  plan = planJob(p, nearSame, cursorB, panel, true);
  CHECK(plan.count == 1 && (plan.rect[0] == nearSame.frameDamage));
  Job nothing = frame;
  nothing.frameDamage = Rect();
  plan = planJob(p, nothing, cursorB, panel, true);
  CHECK(plan.damage && plan.count == 0);                     // nothing changed: nothing drawn
  plan = planJob(p, nothing, Rect{}, panel, true);
  CHECK(plan.damage && plan.count == 1 && (plan.rect[0] == cursorB));   // the cursor hides: only its rectangle
  Job past2 = frame;
  past2.frameDamage = {3292, 2364, 500, 500};
  plan = planJob(p, past2, cursorB, panel, true);
  CHECK((plan.frameRect == Rect{3292, 2364, 100, 36}));      // clipped
  Job refresh;
  refresh.kind = Job::kFull;
  refresh.refresh = true;
  refresh.frameAll = false;
  refresh.base = &a;
  plan = planJob(p, refresh, cursorB, panel, true);         // a refresh of a covered frame: what was drawn since the last whole one
  CHECK(plan.damage && (plan.frameRect == p.sinceFull) && plan.count == 1);
  plan = planJob(p, refresh, cursorB, panel, false);
  CHECK(plan.full);                                          // not covered: the whole panel, as before
  Job everything = frame;
  everything.frameAll = true;
  CHECK(planJob(p, everything, cursorB, panel, true).full);
  plan = planJob(p, everything, cursorB, panel, true);
  commitJob(p, plan, false, cursorB);
  CHECK(p.sinceFull.empty());
  // flip mode: a frame without a cursor is offered to the DPU; flipped, the next frame with a cursor is whole (the boot framebuffer
  // is stale); back on it, frames are damage copies again
  Job fl = frame;
  fl.flip = true;
  plan = planJob(p, fl, Rect{}, panel, true);
  CHECK(plan.tryFlip && plan.damage && !plan.bootBack);
  commitJob(p, plan, true, Rect{});
  CHECK(p.flipped && !p.current && p.sinceFull.empty());
  plan = planJob(p, fl, cursorA, panel, true);
  CHECK(plan.full && plan.bootBack && plan.cursorForced && !plan.tryFlip);
  commitJob(p, plan, false, cursorA);
  plan = planJob(p, fl, cursorA, panel, true);
  CHECK(plan.damage && plan.cursorForced && !plan.bootBack && !plan.tryFlip);
  plan = planJob(p, fl, Rect{}, panel, true);
  CHECK(plan.tryFlip && plan.damage);
  commitJob(p, plan, false, Rect{});                         // refused: composed from its damage, still the boot framebuffer
  CHECK(!p.flipped && p.current);
  // addRect: overlaps folded, three at most
  Plan q;
  addRect(q, Rect{0, 0, 10, 10});
  addRect(q, Rect{100, 0, 10, 10});
  addRect(q, Rect{5, 5, 100, 2});                            // reaches both: one rectangle
  CHECK(q.count == 1 && (q.rect[0] == Rect{0, 0, 110, 10}));
  addRect(q, Rect{});
  addRect(q, Rect{0, 100, 1, 1});
  addRect(q, Rect{0, 200, 1, 1});
  addRect(q, Rect{0, 300, 1, 1});
  CHECK(q.count == 3);
  // the swap numbers: the first frame, a gap (even one a cursor swap hides), a number that goes back
  SwapSequence seq;
  seq.next(5);
  CHECK(seq.takeGap() && !seq.takeGap());
  seq.next(6);
  CHECK(!seq.takeGap());
  seq.next(8);   // 7 never came (a cursor swap or a frame: unknown)
  seq.next(9);
  CHECK(seq.takeGap() && !seq.takeGap());
  seq.next(9);   // back or repeated
  CHECK(seq.takeGap());
  seq.next(10);
  seq.next(0xffffffffu);
  seq.next(0);   // wraps
  CHECK(seq.takeGap());
  // the damage verdict and the idle tick
  CHECK(damageAllowed(true, true, false) && !damageAllowed(false, true, false) && !damageAllowed(true, false, false) &&
        !damageAllowed(true, true, true));
  for (int stop = 0; stop < 2; stop++)
    for (unsigned left : {0u, 1u, kRefreshTicks})
      for (int unfinished = 0; unfinished < 2; unfinished++)
        for (int waiting = 0; waiting < 2; waiting++)
          for (int queued = 0; queued < 2; queued++)
            CHECK(vblIdleStops(stop, left, unfinished, waiting, queued) == (stop && !left && !unfinished && (waiting || !queued)));
}

// ------------------------------------------------------------------------------------------------------------------ simulation
namespace sim {
static constexpr int64_t kVbl = 16667;   // us
static constexpr uint32_t kGarbage = 0x01ffffffu;   // what a surface holds while the GPU draws it (white, alpha 1: the bands)

struct Surface {
  int id = 0;
  TestSurface pixels;
  bool cursor = false;
  bool writing = false;
  bool claimed = false;   // WindowServer is drawing it for a swap not yet submitted
  int64_t readFrom = -1, readUntil = -1;
  int frame = 0;
};
struct Config {
  uint32_t defer = kDeferAlways;
  uint32_t policy = kRefreshUncovered;
  bool flipMode = false;
  int64_t gpuMin = 2000, gpuMax = 15000;   // GPU time of a frame
  int64_t frameMin = 10000, frameMax = 60000;
  unsigned buffers = 3;                    // WindowServer's framebuffers in turn (the least recently used free one is drawn)
  int64_t fenceTimeout = 50000;           // the hang guard of the fence wait
  int64_t fullCopy = 20000, cursorCopy = 500;
  int64_t duration = 3000000;
  unsigned seed = 3;
  bool flipRefusesSome = false;
  // Damage (2026-11-12): what WindowServer's swaps say of their dirty region (0: nothing, the valid bit clear; 1: the part of the scene
  // the frame changed; 2: only the top-left quarter of it, a region that leaves changes out), and the driver's side
  // (native-gop-display-damage, the periodic whole composition).
  int dirty = 0;
  bool damageMode = false;
  int64_t fullPeriod = 400000;
  unsigned dropOneIn = 0;    // the family drops a queued frame swap that a newer frame swap follows, one in N (0: never)
  bool gapGuard = true;      // the driver makes a frame whole after a swap-number gap (SwapSequence)
};
struct Result {
  unsigned torn = 0, garbage = 0, idleChecks = 0, idleMismatches = 0, timeouts = 0, frames = 0, swaps = 0, deferred = 0;
  unsigned copies = 0, cursorJobs = 0, skippedRefresh = 0, flips = 0, flippedWithCursor = 0;
  unsigned unfinished = 0, retries = 0, aborted = 0, earlyCompletions = 0;
  unsigned behind = 0, stalled = 0;   // swap_begin_gated left a swap queued behind a waiting one / with none current
  unsigned damageCopies = 0, auditTrips = 0, auditPoints = 0, periodic = 0, familyDrops = 0, gaps = 0;
  int64_t damageArea = 0, copiedArea = 0;   // pixels composed by damage copies / by every frame's composition
  bool finalMatches = false;
};

class World {
public:
  explicit World(const Config &c) : cfg(c), random(c.seed)
  {
    tables.init();
    for (int i = 0; i < int(cfg.buffers); i++) {
      Surface s;
      s.id = i;
      s.pixels.make(kW, kH, kFormatBGRA, 0);
      fill(s, 0);
      surfaces.push_back(s);
    }
    for (int i = 0; i < 2; i++) {
      Surface s;
      s.id = 10 + i;
      s.cursor = true;
      s.pixels.make(16, 16, kFormatBGRA, 0);
      drawCursor(s, i);
      surfaces.push_back(s);
    }
    panel.assign(kW * kH, 0xff203050);
    pipe.damage = cfg.damageMode;
  }
  Result run()
  {
    at(0, [this] {wsFrame();});
    at(1000, [this] {wsCursor();});
    armVbl();
    while (!events.empty()) {
      const Event e = events.top();
      events.pop();
      now = e.time;
      e.action();
      checkIdle();
      if (now > cfg.duration + 3000000) break;
    }
    result.finalMatches = idle() && panelMatches();
    return result;
  }

private:
  static constexpr uint32_t kW = 48, kH = 32;
  struct Event {
    int64_t time;
    uint64_t order;
    std::function<void()> action;
    bool operator<(const Event &o) const {return time != o.time ? time > o.time : order > o.order;}
  };
  struct FamilySwap {
    SwapLayers layers;
    uint32_t id = 0;   // the family's number (+980): one after the other
  };
  Config cfg;
  std::mt19937 random;
  Tables tables;
  std::vector<Surface> surfaces;
  std::vector<uint32_t> panel;
  std::priority_queue<Event> events;
  uint64_t order = 0;
  int64_t now = 0;
  Result result;
  // the family
  std::deque<FamilySwap> queue;
  uint32_t nextId = 0;
  SwapSequence sequence;
  bool hasCurrent = false;
  FamilySwap current;
  LayerState shown;   // what the family has on screen (completed swaps)
  // NativeGopDisplay
  Pipeline pipe;
  Slot slot;
  Busy busy;
  uint64_t doneSerial = 0;
  PanelState panelState;
  bool frameCovered = false;
  bool copyBusy = false;
  uint64_t vblGeneration = 0;
  unsigned framesThisCall = 0;
  const void *flippedSurface = nullptr;
  // the GPU
  uint32_t submitted = 0, retired = 0;
  int64_t gpuBusyUntil = 0;
  std::map<uint32_t, int64_t> retireTime;
  // WindowServer: the scene its frames show (each frame changes a part of it and draws all of it into its framebuffer)
  std::vector<uint32_t> scene = std::vector<uint32_t>(kW * kH, 0);
  bool sceneMade = false;
  // damage on the driver's side
  bool damageOff = false;
  uint32_t auditState = 12345;
  int64_t lastFull = 0;
  int frameNumber = 0;
  int cursorX = -20, cursorY = 3, cursorDx = 3, cursorDy = 2, cursorImage = 0;
  bool cursorVisible = true;
  std::vector<int64_t> lastUse = std::vector<int64_t>(8, 0);

  void at(int64_t t, std::function<void()> f) {events.push({t, order++, std::move(f)});}
  Surface &surf(const void *p) {return *static_cast<Surface *>(const_cast<void *>(p));}
  static uint32_t pattern(int id, int frame, uint32_t x, uint32_t y)
  {
    return 0xff000000u | ((uint32_t(frame) * 2654435761u + x * 40503u + y * 2246822519u + uint32_t(id) * 97u) & 0x00fefefe);
  }
  void fill(Surface &s, int frame)
  {
    s.frame = frame;
    for (uint32_t y = 0; y < s.pixels.height; y++)
      for (uint32_t x = 0; x < s.pixels.width; x++) *s.pixels.word(x, y) = pattern(s.id, frame, x, y);
  }
  void drawCursor(Surface &s, int image)
  {
    for (uint32_t y = 0; y < 16; y++)
      for (uint32_t x = 0; x < 16; x++) {
        const bool glyph = x >= 2 && x < 14 && y >= 1 && y < 15;
        const uint32_t a = glyph ? (x + y + image) % 3 == 0 ? 255 : (x * 16 + y * 5) % 200 : 0;
        *s.pixels.word(x, y) = glyph ? (a << 24 | (a / 2) << 16 | (a / 3) << 8 | a / 4) : 0xff00ff00;   // outside the glyph: opaque green
      }
  }
  void markWrite(Surface &s)
  {
    if (now >= s.readFrom && now < s.readUntil) result.torn++;   // the copy thread is reading it
    if (&s == flippedSurface) result.torn++;                      // the DPU scans it
  }
  // ---------------------------------------------------------------- WindowServer
  bool inUse(const Surface *s)
  {
    for (unsigned i = 0; i < kLayers; i++)
      if (shown.surface[i] == s) return true;
    if (hasCurrent)
      for (unsigned i = 0; i < kLayers; i++)
        if (current.layers.surface[i] == s) return true;
    for (const FamilySwap &q : queue)
      for (unsigned i = 0; i < kLayers; i++)
        if (q.layers.surface[i] == s) return true;
    return s->claimed || s->writing;
  }
  void wsFrame()
  {
    if (now > cfg.duration) return;
    Surface *pick = nullptr;
    for (int i = 0; i < int(cfg.buffers); i++)
      if (!inUse(&surfaces[i]) && (!pick || lastUse[i] < lastUse[pick->id])) pick = &surfaces[i];
    if (pick) {
      Surface &s = *pick;
      lastUse[s.id] = now;
      s.claimed = true;
      const int frame = ++frameNumber;
      const int64_t start = std::max(now, gpuBusyUntil), end = start + cfg.gpuMin + int64_t(random() % (cfg.gpuMax - cfg.gpuMin + 1));
      gpuBusyUntil = end;
      const uint32_t fence = ++submitted;
      retireTime[fence] = end;
      // what this frame changes of the scene: mostly a small part, sometimes all of it, sometimes nothing
      Rect changed;
      const unsigned roll = random() % 10;
      if (!sceneMade || roll == 0) {
        changed = panelRect(kW, kH);
        sceneMade = true;
      } else if (roll != 1) {
        const int32_t w = 1 + int32_t(random() % (cfg.dirty == 2 ? 30 : 16)), h = 1 + int32_t(random() % (cfg.dirty == 2 ? 20 : 10));
        changed = intersect(Rect{int32_t(random() % kW), int32_t(random() % kH), w, h}, panelRect(kW, kH));
      }
      for (int32_t y = changed.y; y < changed.bottom(); y++)
        for (int32_t x = changed.x; x < changed.right(); x++) scene[size_t(y) * kW + x] = pattern(99, frame, uint32_t(x), uint32_t(y));
      std::vector<uint32_t> picture = scene;
      DirtyRegion dirty;
      if (cfg.dirty) {
        Rect said = changed;
        if (cfg.dirty == 2 && !changed.empty()) said = Rect{changed.x, changed.y, (changed.w + 1) / 2, (changed.h + 1) / 2};
        const uint32_t words[4] = {uint32_t(said.x), uint32_t(said.y), uint32_t(said.w), uint32_t(said.h)};
        dirty = dirtyRegion(true, words, kW, kH);
      }
      at(start, [this, &s] {
        markWrite(s);
        s.writing = true;
        for (uint32_t y = 0; y < kH; y++)
          for (uint32_t x = 0; x < kW; x++) *s.pixels.word(x, y) = kGarbage;
      });
      at(end, [this, &s, frame, fence, picture] {
        s.frame = frame;
        for (uint32_t y = 0; y < kH; y++)
          for (uint32_t x = 0; x < kW; x++) *s.pixels.word(x, y) = picture[size_t(y) * kW + x];
        s.writing = false;
        retired = std::max(retired, fence);
        wakeFence();
      });
      // the swap goes when the command buffer is scheduled, before the GPU finished it
      at(now + 200, [this, &s, dirty] {
        s.claimed = false;
        SwapLayers l;
        l.mask = 1;
        l.surface[0] = &s;
        l.dirty = dirty;
        submit(l);
      });
      result.frames++;
    }
    at(now + cfg.frameMin + int64_t(random() % (cfg.frameMax - cfg.frameMin + 1)), [this] {wsFrame();});
  }
  void wsCursor()
  {
    if (now > cfg.duration) return;
    SwapLayers l;
    l.mask = 2;
    const unsigned roll = random() % 40;
    if (roll == 0) cursorVisible = !cursorVisible;
    if (roll == 1) {   // another image, drawn by the CPU into the cursor surface not in use
      Surface &next = surfaces[cfg.buffers + (cursorImage ^ 1)];
      if (!inUse(&next)) {
        markWrite(next);
        drawCursor(next, int(random() % 5));
        cursorImage ^= 1;
      }
    }
    cursorX += cursorDx;
    cursorY += cursorDy;
    if (cursorX < -20 || cursorX > int(kW) + 4) cursorDx = -cursorDx;
    if (cursorY < -20 || cursorY > int(kH) + 4) cursorDy = -cursorDy;
    l.surface[1] = cursorVisible ? &surfaces[cfg.buffers + cursorImage] : nullptr;
    l.cursor.destination.x = cursorX;
    l.cursor.destination.y = cursorY;
    submit(l);
    at(now + 8000, [this] {wsCursor();});
  }
  // ---------------------------------------------------------------- the family
  void submit(const SwapLayers &l)
  {
    queue.push_back({l, ++nextId});
    result.swaps++;
    swapBegin();
  }
  void complete()
  {
    // the rule of defer=2 (and flip mode): the swap's own job is done before the swap completes
    if ((cfg.defer == kDeferAlways || cfg.flipMode) && currentJob && doneSerial < currentJob) result.earlyCompletions++;
    for (unsigned i = 0; i < kLayers; i++)
      if (current.layers.mask >> i & 1) shown.surface[i] = current.layers.surface[i];
    if (current.layers.mask & 2 && current.layers.surface[1]) {
      shown.cursor.destination.x = current.layers.cursor.destination.x;
      shown.cursor.destination.y = current.layers.cursor.destination.y;
    }
    hasCurrent = false;
  }
  // ---------------------------------------------------------------- NativeGopDisplay (swap_begin_gated, program_hardware_gated)
  void swapBegin()
  {
    framesThisCall = 0;
    while (!hasCurrent && !queue.empty()) {
      // dropObsoleteSwaps_gated, as far as it matters here: a queued frame that a newer queued frame replaces may never be shown
      if (cfg.dropOneIn && queue.size() >= 2 && queue[0].layers.mask == 1 && queue[1].layers.mask == 1 && random() % cfg.dropOneIn == 0) {
        queue.pop_front();
        result.familyDrops++;
        continue;
      }
      current = queue.front();
      queue.pop_front();
      hasCurrent = true;
      program();
    }
    // the periodic line's counters, as swap_begin_gated keeps them
    const QueueTick q = queueTick(!queue.empty(), hasCurrent);
    if (q == QueueTick::Behind) result.behind++;
    if (q == QueueTick::Stalled) result.stalled++;
    Job r;
    Job displaced;
    if (!framesThisCall && pipe.refreshJob(&r)) {
      offer(slot, r, &displaced);
      kick();
    }
    if (pipe.retryJob(unfinished, &r)) {   // a swap's job was left undrawn: the whole panel again once the GPU is done
      offer(slot, r, &displaced);
      result.retries++;
      kick();
    }
    armVbl();
  }
  void armVbl()
  {
    const uint64_t generation = ++vblGeneration;
    at(now + kVbl, [this, generation] {
      if (generation == vblGeneration) swapBegin();
    });
  }
  void program()
  {
    sequence.next(current.id);   // program_hardware_gated: a frame after a gap in the numbers is whole
    if ((current.layers.mask & 1) && current.layers.surface[0] && sequence.takeGap() && current.layers.dirty.known && cfg.gapGuard) {
      current.layers.dirty.known = false;
      result.gaps++;
    }
    LayerChange change;
    const Job job = pipe.swapJob(current.layers, true, submitted, cfg.flipMode, &change);
    currentJob = job.kind != Job::kNone ? job.serial : 0;
    if (change.base) framesThisCall++;
    const Admission a = admitSwap(slot, busy, job, change, cfg.flipMode ? uint32_t(kDeferAlways) : cfg.defer);
    if (a.abortBusy) abortRefresh();
    if (a.waitSerial && doneSerial < a.waitSerial) {
      pipe.pending = true;
      pipe.waitSerial = a.waitSerial;
      result.deferred++;
    } else {
      complete();
    }
    kick();
  }
  void jobDone(bool flipped)
  {
    if (!pipe.pending || doneSerial < pipe.waitSerial) return;
    pipe.swapDone(flipped);
    complete();
    swapBegin();
  }
  // ---------------------------------------------------------------- the copy thread
  bool waitingFence = false;
  uint64_t fenceGeneration = 0, finishGeneration = 0, currentJob = 0;
  uint32_t fenceWanted = 0;
  Job job;
  bool unfinished = false;     // a swap's job was left undrawn (its fence had not passed): the ticks retry
  bool needFenced = false;     // the fence the panel's state needs: the newest swap job's
  uint32_t needFence = 0;
  bool refreshRunning = false, refreshAborted = false;   // a refresh being drawn: composed when it ends, as far as it got
  int64_t refreshStart = 0, refreshCost = 0;
  Plan refreshPlan;
  Overlay refreshOverlay;
  Rect refreshOn;
  Surface *refreshReads[2] = {};
  void kick()
  {
    if (copyBusy) return;
    if (!takeJob(slot, busy, &job)) return;
    copyBusy = true;
    if (job.fenced && retired < job.fence) {   // waitGpuFence: until retired, at most the hang guard
      waitingFence = true;
      fenceWanted = job.fence;
      const uint64_t generation = ++fenceGeneration;
      at(now + cfg.fenceTimeout, [this, generation] {
        if (waitingFence && generation == fenceGeneration) {
          waitingFence = false;
          result.timeouts++;
          draw(false);
        }
      });
      return;
    }
    draw(true);
  }
  void wakeFence()
  {
    if (waitingFence && retired >= fenceWanted) {
      waitingFence = false;
      ++fenceGeneration;
      draw(true);
    }
  }
  Overlay overlayFor(const Job &j, Surface **cursor)
  {
    Overlay o;
    *cursor = j.overlay ? &surf(j.overlay) : nullptr;
    if (*cursor) {
      o.visible = true;
      o.x = j.cursor.destination.x;
      o.y = j.cursor.destination.y;
      const uint32_t words[6] = {2, 1, 12, 14, 3, 2};
      o.glyph = glyphRect(16, 16, words);
    }
    return o;
  }
  // NativeGopDisplay's auditDamage and runJob's answer: points outside the plan and the cursor's rectangles must show the new frame;
  // one that does not turns damage off and the whole panel is composed at once (the plan given back is that one).
  void audit(Plan &plan, Surface &base, const Rect &on, const Job &j, const Overlay &o)
  {
    Rect exclude[5];
    unsigned n = 0;
    for (unsigned i = 0; i < plan.count; i++) exclude[n++] = plan.rect[i];
    exclude[n++] = panelState.cursor;
    exclude[n++] = on;
    const AuditPoints points = auditPoints(auditState, kW, kH, exclude, n, 8);
    result.auditPoints += points.count;
    bool bad = false;
    for (unsigned i = 0; i < points.count; i++)
      if (panel[size_t(points.y[i]) * kW + points.x[i]] != referencePixel(points.x[i], points.y[i], &base.pixels, nullptr, Overlay(), tables))
        bad = true;
    if (!bad) return;
    result.auditTrips++;
    damageOff = true;
    plan = planJob(panelState, j, on, panelRect(kW, kH), false);
    composeRows(plan, j, o, on, INT64_MAX);
  }
  // The plan's rows into the panel, the first rows of them only (a refresh stopped part way).
  void composeRows(const Plan &plan, const Job &j, const Overlay &o, const Rect &on, int64_t rows)
  {
    Surface *base = j.base ? &surf(j.base) : nullptr, *cursor = j.overlay ? &surf(j.overlay) : nullptr;
    const RowSource bs = base ? base->pixels.source() : RowSource(), cs = cursor ? cursor->pixels.source() : RowSource();
    std::vector<uint32_t> line(kW);
    std::vector<uint8_t> scratch(kW * 8);
    for (unsigned i = 0; i < plan.count; i++) {
      const Rect r = plan.rect[i];
      for (int32_t y = r.y; y < r.bottom() && rows > 0; y++, rows--) {
        composeRow(line.data(), scratch.data(), y, r.x, int32_t(r.right()), base ? &bs : nullptr, cursor ? &cs : nullptr, o, on, tables);
        memcpy(&panel[size_t(y) * kW + r.x], &line[r.x], size_t(r.w) * 4);
      }
    }
  }
  void draw(bool retiredNow)
  {
    const bool covered = job.fenced && retiredNow;
    if (job.kind == Job::kFull && !job.refresh) frameCovered = covered;
    if (!job.refresh) {
      needFenced = job.fenced;
      needFence = job.fence;
    }
    const Verdict v = verdict(job, retiredNow, cfg.policy, frameCovered, !needFenced || retired >= needFence);
    int64_t cost = 0;
    bool flipped = false;
    if (v == Verdict::NotNeeded) result.skippedRefresh++;
    if (v == Verdict::Unfinished) {   // never a frame the GPU is drawing: the previous composition stays, the ticks retry
      if (!job.refresh) {
        result.unfinished++;
        panelState.current = false;
      }
      unfinished = true;
    }
    if (v == Verdict::Draw) {
      Surface *cursor = nullptr;
      const Overlay o = overlayFor(job, &cursor);
      const Rect on = overlayOnPanel(o, kW, kH);
      const bool fullDue = cfg.fullPeriod && lastFull && now - lastFull >= cfg.fullPeriod;
      const bool damageOk = damageAllowed(cfg.damageMode && !damageOff, job.refresh ? frameCovered : covered, fullDue);
      Plan plan = planJob(panelState, job, on, panelRect(kW, kH), damageOk);
      if (plan.full && fullDue && !job.refresh && cfg.damageMode && !damageOff && !job.frameAll) result.periodic++;
      if (plan.tryFlip) {
        flipped = !(cfg.flipRefusesSome && random() % 4 == 0);
        if (flipped) {
          flippedSurface = job.base;
          result.flips++;
          cost = 300;
        }
      }
      if (!flipped && plan.count) {
        Surface *base = job.base ? &surf(job.base) : nullptr;
        cost = plan.full ? cfg.fullCopy : cfg.cursorCopy;
        if (plan.damage) cost = std::max(cfg.cursorCopy, cfg.fullCopy * planArea(plan) / int64_t(kW * kH));
        unsigned reads = 0;
        for (Surface *s : {base, cursor}) {
          if (!s) continue;
          if (s->writing) result.garbage++;   // read while the GPU draws it
          s->readFrom = now;
          s->readUntil = now + cost;
          refreshReads[reads++] = s;
        }
        if (job.refresh) {
          refreshRunning = true;
          refreshAborted = false;
          refreshStart = now;
          refreshCost = cost;
          refreshPlan = plan;
          refreshOverlay = o;
          refreshOn = on;
          if (reads < 2) refreshReads[reads] = nullptr;
        } else {
          composeRows(plan, job, o, on, INT64_MAX);
          if (plan.damage && base) audit(plan, *base, on, job, o);
          commitJob(panelState, plan, false, on);
          if (plan.full) unfinished = false;
        }
        if (plan.full) lastFull = now;
        if (!job.refresh && (plan.full || plan.damage)) result.copiedArea += planArea(plan);
        if (plan.damage && !job.refresh) {
          result.damageCopies++;
          result.damageArea += planArea(plan);
        }
        if (plan.full) result.copies++; else if (!plan.damage) result.cursorJobs++;
        if (plan.bootBack) flippedSurface = nullptr;
      } else {
        commitJob(panelState, plan, flipped, on);
        if (flipped) unfinished = false;
      }
    }
    finishAt(now + cost, flipped);
  }
  void finishAt(int64_t t, bool flipped)
  {
    const uint64_t generation = ++finishGeneration;
    at(t, [this, generation, flipped] {
      if (generation != finishGeneration) return;
      if (refreshRunning) {
        int64_t total = 0;
        for (unsigned i = 0; i < refreshPlan.count; i++) total += refreshPlan.rect[i].h;
        const int64_t elapsed = now - refreshStart, rows = elapsed >= refreshCost ? total : total * elapsed / refreshCost;
        composeRows(refreshPlan, job, refreshOverlay, refreshOn, rows);
        if (refreshAborted) {
          abortedJob(panelState, refreshPlan, refreshOn);
        } else {
          commitJob(panelState, refreshPlan, false, refreshOn);
          if (refreshPlan.full) unfinished = false;
        }
        refreshRunning = false;
      }
      const bool signal = finishJob(busy, &doneSerial, pipe.pending ? pipe.waitSerial : 0);
      copyBusy = false;
      job = Job();
      if (signal) jobDone(flipped);
      kick();
    });
  }
  // admitSwap's abortBusy: the refresh in the way stops at its next row (here: 20 us from now)
  void abortRefresh()
  {
    if (!refreshRunning || refreshAborted) return;
    refreshAborted = true;
    result.aborted++;
    for (Surface *s : refreshReads)
      if (s && s->readUntil > now + 20) s->readUntil = now + 20;
    finishAt(now + 20, false);
  }
  // ---------------------------------------------------------------- checks
  bool idle() const
  {
    if (copyBusy || slot.busy || hasCurrent || !queue.empty() || pipe.pending || gpuBusyUntil > now || waitingFence || unfinished)
      return false;
    for (const Surface &s : surfaces)
      if (s.writing || s.claimed) return false;
    return true;
  }
  bool panelMatches()
  {
    // what the screen must show: the family's layers (ours equal them when nothing is pending)
    Surface *base = shown.surface[0] ? &surf(shown.surface[0]) : nullptr, *cursor = shown.surface[1] ? &surf(shown.surface[1]) : nullptr;
    Overlay o;
    if (cursor) {
      o.visible = true;
      o.x = shown.cursor.destination.x;
      o.y = shown.cursor.destination.y;
      const uint32_t words[6] = {2, 1, 12, 14, 3, 2};
      o.glyph = glyphRect(16, 16, words);
    }
    if (panelState.flipped) {   // the DPU shows the base itself: only while no cursor is on the panel (one entirely off it is not)
      const bool cursorOn = !overlayOnPanel(o, kW, kH).empty();
      if (cursorOn) result.flippedWithCursor++;
      return flippedSurface == shown.surface[0] && !cursorOn;
    }
    if (!base && !panelState.current) return true;   // nothing drawn yet
    for (uint32_t y = 0; y < kH; y++)
      for (uint32_t x = 0; x < kW; x++)
        if (panel[y * kW + x] != referencePixel(int32_t(x), int32_t(y), base ? &base->pixels : nullptr, cursor ? &cursor->pixels : nullptr, o, tables))
          return false;
    return true;
  }
  void checkIdle()
  {
    if (!idle() || pipe.refreshLeft) return;
    result.idleChecks++;
    if (!panelMatches()) result.idleMismatches++;
  }
};
}  // namespace sim

static void testSimulation()
{
  using sim::Config;
  using sim::Result;
  using sim::World;
  unsigned aborted = 0;
  for (unsigned seed = 1; seed <= 6; seed++) {
    for (unsigned buffers : {2u, 3u}) {
      for (uint32_t mode = 0; mode < 4; mode++) {
        const uint32_t defer = mode & 1 ? kDeferAlways : kDeferWhenRead;
        Config c;
        c.defer = defer;
        c.policy = mode & 2 ? kRefreshAlways : kRefreshUncovered;   // with every refresh copy, many are in a swap's way
        c.seed = seed;
        c.buffers = buffers;
        const Result r = World(c).run();
        CHECK(r.torn == 0);
        CHECK(r.garbage == 0);
        CHECK(r.timeouts == 0 && r.unfinished == 0);
        CHECK(r.earlyCompletions == 0);
        CHECK(r.idleChecks > 3 && r.idleMismatches == 0);
        CHECK(r.finalMatches);
        CHECK(r.frames > 30 && r.cursorJobs > 5 && r.deferred > 0);
        // queue6 (2026-11-12): swaps faster than the copies queue behind the one that waits ("behind"), the queue never stalls
        CHECK(r.stalled == 0);
        if (defer == kDeferAlways) CHECK(r.behind > 0);
        aborted += r.aborted;
        if (seed == 1)
          std::printf("sim %u buffers, defer=%u refresh=%u: %u frames, %u swaps, %u deferred, %u full copies, %u cursor updates, %u "
                      "refreshes skipped, %u cut short, %u idle checks, %u behind, %u stalled\n", buffers, defer, c.policy, r.frames, r.swaps,
                      r.deferred, r.copies, r.cursorJobs, r.skippedRefresh, r.aborted, r.idleChecks, r.behind, r.stalled);
      }
      // the race of 2026-11-11: completing every swap at once lets WindowServer draw into a surface the copy thread is reading
      Config old;
      old.defer = kDeferNever;
      old.policy = kRefreshAlways;
      old.seed = seed;
      old.buffers = buffers;
      const Result r = World(old).run();
      if (buffers == 2) CHECK(r.torn > 0);   // with two framebuffers the one handed back is drawn next, at once
      CHECK(r.deferred == 0);
      CHECK(r.behind == 0 && r.stalled == 0);   // every swap completes at once: nothing ever waits behind one
      CHECK(r.garbage == 0);    // the fence rule holds in every mode
      CHECK(r.finalMatches);    // the refresh copies hide it once everything stops
      if (seed == 1)
        std::printf("sim %u buffers, defer=0 (before 2026-11-12): %u torn reads in %u frames\n", buffers, r.torn, r.frames);
    }
  }
  CHECK(aborted > 0);   // refresh copies in the way of a swap were cut short
  // Damage (2026-11-12): WindowServer's frames change a part of the scene and say so in their dirty region. With damage copies the
  // panel still equals the reference whenever everything is idle and at the end, no copy reads a frame in progress or a surface being
  // drawn, and the frames cost their region, not the panel; a region that leaves changes out trips the audit once (damage off, the
  // whole panel at once) and the run still ends right; swaps without a region, or damage off, compose every frame whole.
  for (unsigned seed = 1; seed <= 6; seed++)
    for (unsigned buffers : {2u, 3u})
      for (int flip = 0; flip < 2; flip++) {
        Config c;
        c.seed = seed;
        c.buffers = buffers;
        c.flipMode = flip;
        c.flipRefusesSome = flip && seed % 2;
        c.dirty = 1;
        c.damageMode = true;
        const Result r = World(c).run();
        CHECK(r.torn == 0 && r.garbage == 0 && r.earlyCompletions == 0 && r.stalled == 0);
        CHECK(r.idleChecks > 3 && r.idleMismatches == 0 && r.finalMatches);
        CHECK(r.auditTrips == 0 && r.auditPoints > 0);
        CHECK(r.damageCopies > (flip ? 0u : 20u) && r.damageArea < int64_t(r.damageCopies) * 48 * 32 / 2);   // the cursor is 16x16 of 48x32
        CHECK(r.flippedWithCursor == 0);
        if (seed == 1 && buffers == 3)
          std::printf("sim damage%s: %u frames, %u from their region (mean %lld of %u pixels), %u whole (%u periodic), %u flips, %u audit "
                      "points\n", flip ? " + flip mode" : "", r.frames, r.damageCopies,
                      (long long)(r.damageArea / (r.damageCopies ? r.damageCopies : 1)), 48u * 32u, r.copies, r.periodic, r.flips, r.auditPoints);
        // the same frames whole (damage off, or no region in the swaps): the area every frame cost
        Config wholeRun = c;
        wholeRun.damageMode = seed % 2;
        wholeRun.dirty = seed % 2 ? 0 : 1;
        const Result w = World(wholeRun).run();
        CHECK(w.damageCopies == 0 && w.idleMismatches == 0 && w.finalMatches && w.torn == 0 && w.garbage == 0);
        if (!flip) CHECK(r.copiedArea * 3 < w.copiedArea);
        if (seed == 1 && buffers == 3 && !flip)
          std::printf("sim damage: %lld pixels composed for the frames, %lld whole (%s)\n", (long long)r.copiedArea,
                      (long long)w.copiedArea, wholeRun.damageMode ? "no region in the swaps" : "damage off");
      }
  for (unsigned seed = 1; seed <= 6; seed++) {   // a region that leaves part of the change out
    Config c;
    c.seed = seed;
    c.dirty = 2;
    c.damageMode = true;
    const Result r = World(c).run();
    CHECK(r.auditTrips == 1);
    CHECK(r.finalMatches && r.torn == 0 && r.garbage == 0);
    if (seed == 1)
      std::printf("sim damage, a region that leaves changes out: the audit tripped after %u damage copies; %u idle mismatches before\n",
                  r.damageCopies, r.idleMismatches);
  }
  // The family drops queued frames (dropObsoleteSwaps_gated): the next frame's region does not name the dropped one's change. With
  // the swap numbers' gap rule the frame after a drop is whole and nothing is missed; without it the audit has to catch it.
  for (unsigned seed = 1; seed <= 6; seed++) {
    Config c;
    c.seed = seed;
    c.dirty = 1;
    c.damageMode = true;
    c.dropOneIn = 2;
    c.frameMin = 2000;   // frames faster than the copies: they queue behind one another, so the family has some to drop
    c.frameMax = 12000;
    const Result r = World(c).run();
    CHECK(r.familyDrops > 0 && r.gaps > 0);
    CHECK(r.auditTrips == 0 && r.idleMismatches == 0 && r.finalMatches && r.torn == 0 && r.garbage == 0);
    CHECK(r.damageCopies > 0);
    Config unguarded = c;
    unguarded.gapGuard = false;
    const Result u = World(unguarded).run();
    CHECK(u.familyDrops > 0 && u.finalMatches);   // the audit or the whole compositions mend it, but only after the fact
    if (seed == 1)
      std::printf("sim damage, the family drops frames: %u dropped, %u frames whole after a gap, %u audit trips (without the gap rule: "
                  "%u trips, %u idle mismatches)\n", r.familyDrops, r.gaps, r.auditTrips, u.auditTrips, u.idleMismatches);
  }
  {   // a slow GPU: frames whose fence wait gave up are never composed from their damage (whole, once finished), and it ends right
    Config c;
    c.dirty = 1;
    c.damageMode = true;
    c.gpuMin = 30000;
    c.gpuMax = 90000;
    c.frameMin = 20000;
    c.frameMax = 80000;
    const Result r = World(c).run();
    CHECK(r.timeouts > 0 && r.unfinished > 0 && r.garbage == 0 && r.torn == 0 && r.finalMatches && r.idleMismatches == 0 && r.auditTrips == 0);
  }
  // a slow GPU (frames of 30-90 ms, the fence wait's hang guard at 50 ms): a frame is never read before the GPU finished it (the
  // previous one stays), the swap completes all the same, the ticks retry, and the finished frame ends on the panel
  for (unsigned seed = 1; seed <= 3; seed++) {
    for (uint32_t defer : {uint32_t(kDeferWhenRead), uint32_t(kDeferAlways)}) {
      Config c;
      c.seed = seed;
      c.defer = defer;
      c.gpuMin = 30000;
      c.gpuMax = 90000;
      c.frameMin = 20000;
      c.frameMax = 80000;
      const Result r = World(c).run();
      CHECK(r.timeouts > 0 && r.unfinished > 0 && r.retries > 0);
      CHECK(r.garbage == 0);
      CHECK(r.torn == 0);
      CHECK(r.stalled == 0);   // a slow GPU holds swaps behind the waiting one (defer=2), it never stalls the queue
      if (defer == kDeferAlways) CHECK(r.behind > 0);
      CHECK(r.finalMatches);
      CHECK(r.idleMismatches == 0);
      if (seed == 1)
        std::printf("sim slow GPU, defer=%u: %u fence waits hit the guard, %u frames kept back, %u tick retries, %u reads of a frame "
                    "in progress\n", defer, r.timeouts, r.unfinished, r.retries, r.garbage);
    }
  }
  // flip mode: swaps wait for their own job; a cursor on the panel forces the copy; never a flipped surface under a visible cursor
  for (unsigned seed = 1; seed <= 4; seed++) {
    Config c;
    c.flipMode = true;
    c.seed = seed;
    c.flipRefusesSome = seed % 2 == 0;
    const Result r = World(c).run();
    CHECK(r.torn == 0 && r.garbage == 0);
    CHECK(r.flippedWithCursor == 0);
    CHECK(r.earlyCompletions == 0);
    CHECK(r.idleMismatches == 0 && r.finalMatches);
    CHECK(r.flips > 0 && r.copies > 0);
    CHECK(r.stalled == 0 && r.behind > 0);   // flip mode always waits for the swap's own job
    if (seed == 1) std::printf("sim flip mode: %u flips, %u copies (cursor on or refused), %u cursor updates\n", r.flips, r.copies, r.cursorJobs);
  }
}

// ------------------------------------------------------------------------------------------- the panel before the first frame
// A model of XNU's text console as it paints the boot framebuffer (the rules, from osfmk/console/video_console.c's behaviour; a
// synthetic font): the panel cleared to the background when it starts; a new character painted whole (all 8x16 pixels); a line feed
// on the last row scrolls, repainting only the cells whose character changed and in them only the pixels where the new glyph differs
// from the old one; the freed last row clears only the old glyphs' pixels. start() paints by startPlan at some point in the boot.
struct ConsoleModel {
  static constexpr int kCols = 60, kRows = 20, kCw = 8, kCh = 16;
  static constexpr uint32_t kFore = 0xffffffffu, kBack = 0;   // the console's white and black (vc_color_fore, vc_color_back)
  std::vector<uint8_t> glyph = std::vector<uint8_t>(256 * kCw * kCh);   // [ch][y][x], 1: a stroke
  std::vector<uint32_t> panel = std::vector<uint32_t>(kCols * kCw * kRows * kCh, kBack);
  std::vector<uint8_t> cells = std::vector<uint8_t>(kCols * kRows, ' ');
  int x = 0, y = 0;
  explicit ConsoleModel(uint32_t seed)
  {
    std::mt19937 rng(seed);
    for (int ch = 33; ch < 127; ch++)   // ' ' has no stroke; glyphs in a 5x9 box share stems and bars, as a font's do
      for (int py = 3; py < 12; py++)
        for (int px = 1; px < 6; px++)
          glyph[(ch * kCh + py) * kCw + px] = (px == 1 || px == 5 || py == 3 || py == 7 || py == 11) ? rng() % 3 != 0 : rng() % 8 == 0;
  }
  uint32_t &pixel(int col, int row, int px, int py) {return panel[(row * kCh + py) * kCols * kCw + col * kCw + px];}
  bool on(uint8_t ch, int px, int py) const {return glyph[(ch * kCh + py) * kCw + px] != 0;}
  void paint(int col, int row, uint8_t ch, int previous)   // previous < 0: the whole cell
  {
    for (int py = 0; py < kCh; py++)
      for (int px = 0; px < kCw; px++)
        if (previous < 0 || on(ch, px, py) != on(uint8_t(previous), px, py))
          pixel(col, row, px, py) = on(ch, px, py) ? kFore : kBack;
  }
  void scroll()
  {
    for (int row = 0; row + 1 < kRows; row++)
      for (int col = 0; col < kCols; col++) {
        uint8_t &cell = cells[row * kCols + col];
        const uint8_t below = cells[(row + 1) * kCols + col];
        if (cell != below) {
          paint(col, row, below, cell);
          cell = below;
        }
      }
    for (int col = 0; col < kCols; col++) {
      uint8_t &cell = cells[(kRows - 1) * kCols + col];
      if (cell != ' ') {
        paint(col, kRows - 1, ' ', cell);
        cell = ' ';
      }
    }
  }
  void newline()
  {
    if (y == kRows - 1) scroll();
    else y++;
    x = 0;
  }
  void put(uint8_t ch)
  {
    if (ch == '\n') return newline();
    if (x >= kCols) newline();
    cells[y * kCols + x] = ch;
    paint(x, y, ch, -1);
    x++;
  }
  void line(std::mt19937 &rng)   // a log line: words of 1-12 characters, sometimes longer than a row (it wraps)
  {
    const unsigned length = rng() % 4 == 0 ? rng() % (2 * kCols) : rng() % kCols;
    for (unsigned i = 0; i < length; i++)
      put(rng() % 7 == 0 ? ' ' : uint8_t(33 + rng() % 94));
    put('\n');
  }
  void start(const StartPlan &plan)   // NativeGopDisplay::start, as the kernel does it (bars: not modelled)
  {
    if (plan.kind == StartFill::Black || plan.kind == StartFill::Colour)
      for (uint32_t &p : panel) p = plan.pixel;
  }
  uint64_t differences() const   // pixels not as the console means them (its cells drawn whole); the scan-out ignores the alpha byte
  {
    uint64_t n = 0;
    for (int row = 0; row < kRows; row++)
      for (int col = 0; col < kCols; col++)
        for (int py = 0; py < kCh; py++)
          for (int px = 0; px < kCw; px++)
            n += ((panel[(row * kCh + py) * kCols * kCw + col * kCw + px] ^ (on(cells[row * kCols + col], px, py) ? kFore : kBack)) &
                  0xffffffu) != 0;
    return n;
  }
};

static void testStartFill()
{
  // the rule: bars, then an asked-for colour, then a text console kept, else black
  for (int bars = 0; bars < 2; bars++)
    for (int given = 0; given < 2; given++)
      for (int text = 0; text < 2; text++) {
        const StartPlan p = startPlan(bars, given, 0x123456, text);
        if (bars) CHECK(p.kind == StartFill::Bars);
        else if (given) CHECK(p.kind == StartFill::Colour && p.pixel == 0xff123456);
        else if (text) CHECK(p.kind == StartFill::Keep);
        else CHECK(p.kind == StartFill::Black && p.pixel == kBlack);
      }
  CHECK(startPlan(false, true, 0xff203050, false).pixel == 0xff203050);   // the alpha byte is the driver's, whatever was given
  CHECK(startPlan(false, true, 0, true).kind == StartFill::Colour && startPlan(false, true, 0, true).pixel == kBlack);
  // XNU's choice of console (PE_create_console): graphics only with a display mode and neither -v nor vc-text
  CHECK(!textConsole(1, false, 0));
  CHECK(!textConsole(2, false, 0));
  CHECK(textConsole(1, true, 0) && textConsole(1, false, 1) && textConsole(0, false, 0) && textConsole(0, true, 7));

  // A verbose boot: the console ran a while (the screen full of text), then the driver started, then the log went on.
  for (uint32_t seed = 1; seed <= 3; seed++) {
    struct Case { bool given; uint32_t rgb; } cases[] = {{false, 0}, {true, 0x203050}, {true, 0}};
    for (const Case &k : cases) {
      ConsoleModel console(seed);
      std::mt19937 rng(seed * 7919);
      for (int i = 0; i < 40; i++) console.line(rng);
      CHECK(console.differences() == 0);   // before the driver, the console's picture is its cells
      const StartPlan plan = startPlan(false, k.given, k.rgb, textConsole(1, true, 0));
      console.start(plan);
      for (int i = 0; i < 3; i++) console.line(rng);
      const uint64_t early = console.differences();
      for (int i = 3; i < 400; i++) console.line(rng);   // twenty screens of log
      uint64_t fill = 0, black = 0, other = 0;
      for (uint32_t p : console.panel) {
        fill += k.given && p == plan.pixel;
        black += p == ConsoleModel::kBack;
        other += p != ConsoleModel::kBack && p != ConsoleModel::kFore && !(k.given && p == plan.pixel);
      }
      const uint64_t total = console.panel.size();
      CHECK(other == 0);
      if (!k.given) {
        // the default under -v: the framebuffer kept, so the panel is exactly the console's text on black, all along
        CHECK(plan.kind == StartFill::Keep);
        CHECK(early == 0 && console.differences() == 0);
      } else if (k.rgb == 0x203050) {
        // the driver before 2026-11-12: the colour stays behind the text (most of the panel) and the strokes that went away left
        // black in it, the "bluish background with lines": reproduced
        CHECK(fill * 2 > total);
        CHECK(black > 0);
        CHECK(console.differences() > total / 2);
        if (seed == 1)
          std::printf("console model, fill #203050 under -v: %.1f%% of the panel keeps the fill, %.1f%% black after 20 screens of log\n",
                      100.0 * double(fill) / double(total), 100.0 * double(black) / double(total));
      } else {
        // a black fill under -v: no colour, but it erases the text on the screen, and the console redraws only what changes: strokes
        // are missing until their cells change (why the framebuffer is kept instead)
        CHECK(plan.pixel == kBlack);
        CHECK(early > 0);
        if (seed == 1)
          std::printf("console model, black fill under -v: %llu of %llu pixels not as the console means them 3 lines later, %llu after "
                      "20 screens\n", static_cast<unsigned long long>(early), static_cast<unsigned long long>(total),
                      static_cast<unsigned long long>(console.differences()));
      }
    }
  }
}

// 2026-11-15 (zcflip1, zcflip-nc1): after the first flips every copied frame was black, with one "IOMemoryDescriptor ... prepared read
// only" report per frame from this driver and "cannot map a 3392x2400 surface": PianoDpu's windows had prepared WindowServer's three
// frames read-only first and kept them; the copy's prepare (the memory's own direction) was refused for as long. The copy now prepares
// by pianoPrepareSurface: its own direction first, read-only when that is refused.
static void testSharedPrepare()
{
  // the tablet's sequence with the old window (read-only first): the old copy's prepare was refused, the rule reads read-only
  for (int frame = 0; frame < 3; ++frame) {
    PrepareModel md;
    CHECK(md.prepare(true));                                   // the window (old PianoDpu)
    CHECK(!md.prepare(false) && md.refusals == 1);             // the old copy: refused, black
    CHECK(md.prepareShared() == pianoPrepareReadOnly);         // the copy now: read through a read-only prepare
    md.complete();                                             // the copy's map dropped (evicted from its 8 slots)
    CHECK(md.wired == 1 && md.readOnly);                       // the window still holds it read-only
    CHECK(md.prepareShared() == pianoPrepareReadOnly && md.refusals == 3);   // mapped again: read (one refused try per map)
    md.complete();
    md.complete();                                             // the window let go
    CHECK(md.wired == 0 && !md.readOnly);
  }
  // the fixed window (shared) and the copy, in either order: never refused, never read-only
  PrepareModel flippedFirst, copiedFirst;
  CHECK(flippedFirst.prepareShared() == pianoPrepareShared && copiedFirst.prepareShared() == pianoPrepareShared);
  CHECK(flippedFirst.prepareShared() == pianoPrepareShared && copiedFirst.prepareShared() == pianoPrepareShared);
  CHECK(!flippedFirst.readOnly && !copiedFirst.readOnly && flippedFirst.refusals + copiedFirst.refusals == 0);
  // a copy first, then (with the old window) the read-only prepare: allowed and no mark (the copy held it): why copies were right on
  // boots whose first frames were copied (zcflip-off1, zcflip-key1)
  PrepareModel offBoot;
  CHECK(offBoot.prepareShared() == pianoPrepareShared && offBoot.prepare(true) && !offBoot.readOnly);
  CHECK(offBoot.prepareShared() == pianoPrepareShared && offBoot.refusals == 0);
  // memory that cannot be prepared at all: none (the copy draws black, counted as a map failure)
  PrepareModel broken;
  broken.broken = true;
  CHECK(broken.prepareShared() == pianoPrepareNone && broken.wired == 0);
}

static void testRefreshContract()
{
    using namespace goprefresh;
    // the family's constants (27.3 get_timing_attributes_gated: movk 0x0444,0x4444 / 0x0aaa,0xaaaa; 1/60 s as 0xfe502a ns)
    CHECK(periodFixed(60) == 0x04444444ull && periodFixed(24) == 0x0aaaaaaaull && periodNs(60) == 0xfe502aull);
    CHECK(periodFixed(120) == 0x02222222ull && periodNs(120) == 8333333ull);
    // 24 MHz timebase (the tablet's): ns * 24 / 1000
    auto toAbs = [](uint64_t ns) { return ns * 24 / 1000; };
    uint64_t w[kWords];
    for (auto &x : w) x = 0xdeadbeef;
    CHECK(fixedAttributes(120, toAbs, w));
    CHECK(w[kMinFixed] == 0x02222222ull && w[kMaxFixed] == w[kMinFixed] && w[kMinAbs] == 199999 && w[kMaxAbs] == w[kMinAbs] &&
          w[kStepFixed] == 0 && w[kStepAbs] == 0);
    // QuartzCore's heartbeat from displayMinRefreshInterval: value * 2^-32 seconds
    CHECK(std::fabs(double(w[kMinFixed]) / 4294967296.0 - 1.0 / 120) < 1e-9);
    CHECK(fixedAttributes(60, toAbs, w) && w[kMinFixed] == 0x04444444ull);
    for (const unsigned hz : {24u, 25u, 90u, 144u}) {
        CHECK(fixedAttributes(hz, toAbs, w));
        CHECK(std::fabs(double(w[kMinFixed]) / 4294967296.0 - 1.0 / hz) < 1e-9);
        CHECK(w[kMaxFixed] == w[kMinFixed] && w[kMaxAbs] == w[kMinAbs] && !w[kStepFixed] && !w[kStepAbs]);
        CHECK(nextDeadline(0, 1000, w[kMinAbs]) == 1000 + toAbs(periodNs(hz)));
    }
    CHECK(!fixedAttributes(0, toAbs, w));
    // opt-in VRR range: min = period(maxHz), max = period(minHz), step = period(maxHz)
    CHECK(vrrAttributes(60, 120, toAbs, w));
    CHECK(w[kMinFixed] == 0x02222222ull && w[kMinAbs] == toAbs(periodNs(120)) &&
          w[kMaxFixed] == 0x04444444ull && w[kMaxAbs] == toAbs(periodNs(60)) &&
          w[kStepFixed] == w[kMinFixed] && w[kStepAbs] == w[kMinAbs]);
    CHECK(vrrAttributes(24, 120, toAbs, w));
    CHECK(w[kMinFixed] == 0x02222222ull && w[kMinAbs] == toAbs(periodNs(120)) &&
          w[kMaxFixed] == 0x0aaaaaaaull && w[kMaxAbs] == toAbs(periodNs(24)) &&
          w[kStepFixed] == w[kMinFixed] && w[kStepAbs] == w[kMinAbs]);
    for (auto &x : w) x = 0xdeadbeef;
    CHECK(!vrrAttributes(0, 120, toAbs, w) && !vrrAttributes(120, 120, toAbs, w) &&
          !vrrAttributes(200, 120, toAbs, w) && !vrrAttributes(10, 120, toAbs, w) &&
          !vrrAttributes(24, 29, toAbs, w) && !vrrAttributes(24, 241, toAbs, w));
    CHECK(w[kMinFixed] == 0xdeadbeef && w[kMaxFixed] == 0xdeadbeef && w[kStepFixed] == 0xdeadbeef);
    // the VBL tick: P = 200000 ticks (120 Hz at 24 MHz)
    const uint64_t P = 200000;
    CHECK(nextDeadline(0, 1000, P) == 1000 + P);                       // none armed
    CHECK(nextDeadline(5000 + P, 5000 + P / 2, P) == 5000 + P);        // a submission mid-period keeps the phase
    CHECK(nextDeadline(5000, 5000, P) == 5000 + P);                    // fired on time
    CHECK(nextDeadline(5000, 5000 + 3000, P) == 5000 + P);             // fired late, same grid
    CHECK(nextDeadline(5000, 5000 + 3 * P + 7, P) == 5000 + 4 * P);    // three missed: skipped, no burst
    CHECK(nextDeadline(5000, 5000 + 9 * P, P) == 5000 + 10 * P);       // more than 8 behind: a fresh grid from now (now + P)
    CHECK(nextDeadline(5000, 5000 + 8 * P, P) == 5000 + 9 * P);        // exactly 8 behind: still the grid
    CHECK(nextDeadline(7, 7, 0) == 7);
    // a 10 s run of ticks with a random work-loop latency 0..3 ms: no drift (the 1200th tick at its grid time), never two in a period
    std::mt19937 rng(120);
    uint64_t due = nextDeadline(0, 0, P), prev = 0;
    for (int i = 0; i < 1200; ++i) {
        const uint64_t fired = due + rng() % 72000;
        const uint64_t next = nextDeadline(due, fired, P);
        CHECK(next - due == P && next > fired);
        prev = due;
        due = next;
    }
    CHECK(prev == P * 1200 && due == P * 1201);
}

static void testFencePoll()
{
    using namespace gopfence;
    CHECK(deadlineControlAvailable(120, 120, true, true));
    CHECK(deadlineControlAvailable(144, 144, true, true));
    CHECK(deadlineControlAvailable(60, 120, true, true));    // publishedHz >= 120 enables deadline control
    CHECK(deadlineControlAvailable(0, 120, true, true));     // standalone refresh advertisement >= 120
    CHECK(deadlineControlAvailable(0, 144, true, true));
    CHECK(!deadlineControlAvailable(120, 60, true, true));   // mode switch rolled back below 120 Hz
    CHECK(!deadlineControlAvailable(120, 119, true, true));
    CHECK(!deadlineControlAvailable(120, 120, false, true));
    CHECK(!deadlineControlAvailable(120, 120, true, false));

    for (bool deadline : {false, true}) {
        uint64_t now = 0;
        std::vector<uint32_t> sleeps;
        auto elapsed = [&] { return now; };
        auto sleep = [&](uint32_t ns) {
            sleeps.push_back(ns);
            now += ns;
        };
        auto read = [&](uint32_t *retired) {
            *retired = now >= 2 * kPollNs ? 0 : UINT32_MAX;
            return true;
        };
        auto r = wait(0, 3 * kPollNs, deadline, read, elapsed, sleep);
        CHECK(r.answered && r.retired && !r.timedOut);
        CHECK(sleeps == (std::vector<uint32_t>{kPollNs, kPollNs})); // UINT32_MAX precedes 0
        sleeps.clear();
        r = wait(UINT32_MAX, 3 * kPollNs, deadline, read, elapsed, sleep);
        CHECK(r.answered && r.retired && !r.timedOut && sleeps.empty()); // 0 follows UINT32_MAX

        now = 0;
        r = wait(1, kPollNs + kPollNs / 2, deadline, read, elapsed, sleep);
        CHECK(r.answered && !r.retired && r.timedOut);
        CHECK(sleeps == (std::vector<uint32_t>{kPollNs, deadline ? kPollNs / 2 : kPollNs}));

        now = 0;
        sleeps.clear();
        auto lost = [](uint32_t *) { return false; };
        r = wait(1, 3 * kPollNs, deadline, lost, elapsed, sleep);
        CHECK(!r.answered && !r.retired && !r.timedOut && sleeps.empty());
        auto stopsAnswering = [&](uint32_t *retired) {
            *retired = 0;
            return now == 0;
        };
        r = wait(1, 3 * kPollNs, deadline, stopsAnswering, elapsed, sleep);
        CHECK(r.answered && !r.retired && !r.timedOut && sleeps.size() == 1);
    }

    {
        uint64_t now = 0;
        std::vector<uint32_t> sleeps;
        auto elapsed = [&] { return now; };
        auto readIrqEarly = [&](uint32_t *retired) {
            *retired = now >= 3000000ull ? 1 : 0;
            return true;
        };
        auto sleepIrqEarly = [&](uint32_t ns) {
            sleeps.push_back(ns);
            now += 3000000ull; // simulated early IRQ wakeup before the 10 ms guard
        };
        auto r = wait(1, 50000000ull, false, readIrqEarly, elapsed, sleepIrqEarly, kIrqGuardNs);
        CHECK(r.answered && r.retired && !r.timedOut);
        CHECK(sleeps == (std::vector<uint32_t>{kIrqGuardNs}));

        now = 0;
        sleeps.clear();
        auto readNever = [](uint32_t *retired) {
            *retired = 0;
            return true;
        };
        auto sleepFull = [&](uint32_t ns) {
            sleeps.push_back(ns);
            now += ns;
        };
        r = wait(1, kIrqGuardNs + kIrqGuardNs / 2, false, readNever, elapsed, sleepFull, kIrqGuardNs);
        CHECK(r.answered && !r.retired && r.timedOut);
        CHECK(sleeps == (std::vector<uint32_t>{kIrqGuardNs, kIrqGuardNs / 2}));
    }
}

// The Night Shift observer's helpers (GopColorLog.h): two's-complement S31.32 as QuartzCore sends set_matrix's words, 16.16 corrections.
#include "../GopColorLog.h"
static void testColorLog()
{
    using namespace gopcolor;
    CHECK(!nightShiftEnabled(0, false) && !nightShiftEnabled(1, true) && !nightShiftEnabled(2, false));
    CHECK(nightShiftEnabled(1, false) && kNightShiftLocation == 9);
    CHECK(s3132ToMilli(0x0000000100000000ull) == 1000);          // 1.0
    CHECK(s3132ToMilli(0xffffffff00000000ull) == -1000);         // -1.0 (two's complement, not sign-magnitude)
    CHECK(s3132ToMilli(0x0000000080000000ull) == 500);           // 0.5
    CHECK(s3132ToMilli(0xffffffffc0000000ull) == -250);          // -0.25
    CHECK(s3132ToMilli(0) == 0);
    CHECK(s3132ToMilli(0x00000000d1eb851full) == 820);           // 0.82, rounded
    CHECK(s3132ToMilli(0x8000000000000000ull) == -2147483648000ll);   // no overflow at the extreme
    CHECK(u1616ToMilli(0x10000) == 1000 && u1616ToMilli(0x8000) == 500 && u1616ToMilli(0) == 0);
    const uint64_t I[9] = {1ull << 32, 0, 0, 0, 1ull << 32, 0, 0, 0, 1ull << 32};
    const uint64_t blank[9] = {};
    const uint64_t warm[9] = {1ull << 32, 0, 0, 0, 0x00000000d1eb851full, 0, 0, 0, 0x0000000099999999ull};
    uint64_t gen[9];
    for (unsigned k = 0; k < 9; ++k) gen[k] = warm[k];
    gen[1] = 0xfffffffff0000000ull;   // a small negative off-diagonal term (a chromatic-adaptation matrix may have them)
    CHECK(shape(blank) == Shape::zero && shape(I) == Shape::identity && shape(warm) == Shape::diagonal && shape(gen) == Shape::general);
    CHECK(matrixHash(9, I) == matrixHash(9, I) && matrixHash(9, I) != matrixHash(8, I) && matrixHash(9, I) != matrixHash(9, warm));
    CHECK(logged(1) && logged(16) && !logged(17) && logged(100) && !logged(101));

    // Display P3 wide-gamut primaries (16.16 fixed-point, matching erhai 1fa90567) and D65 white point.
    CHECK(kDisplayP3Red.x == 44564u && kDisplayP3Red.y == 20972u);
    CHECK(kDisplayP3Green.x == 17367u && kDisplayP3Green.y == 45220u);
    CHECK(kDisplayP3Blue.x == 9830u && kDisplayP3Blue.y == 3932u);
    CHECK(kDisplayP3WhiteD65.x == 20493u && kDisplayP3WhiteD65.y == 21561u);
    const auto near = [](uint32_t q16, double want) {
        return std::fabs(double(q16) / 65536.0 - want) <= 1.0 / 65536.0;
    };
    CHECK(near(kDisplayP3Red.x, 0.680) && near(kDisplayP3Red.y, 0.320));
    CHECK(near(kDisplayP3Green.x, 0.265) && near(kDisplayP3Green.y, 0.690));
    CHECK(near(kDisplayP3Blue.x, 0.150) && near(kDisplayP3Blue.y, 0.060));
    CHECK(near(kDisplayP3WhiteD65.x, 0.3127) && near(kDisplayP3WhiteD65.y, 0.3290));
    // Display P3 covers a strictly wider gamut than sRGB (higher red x and green y).
    CHECK(kDisplayP3Red.x > 41943u && kDisplayP3Green.y > 39322u);
}

static void testShotBusyDiagnostics()
{
    using namespace gopshot;
    CHECK(dpuBusyReason(PianoDpuScanoutBusy::initialLock) == BusyReason::initialLock);
    CHECK(dpuBusyReason(PianoDpuScanoutBusy::finalLock) == BusyReason::finalLock);
    CHECK(dpuBusyReason(PianoDpuScanoutBusy::changed) == BusyReason::scanoutChanged);
    CHECK(dpuBusyReason(PianoDpuScanoutBusy::none) == BusyReason::dpuBusy);
    CHECK(!std::strcmp(busyReasonName(BusyReason::oddEpoch), "odd-epoch"));
    CHECK(!std::strcmp(busyReasonName(BusyReason::finalEpoch), "final-epoch"));

    BusyCounts counts;
    for (unsigned i = 0; i < unsigned(BusyReason::count); ++i) CHECK(counts.record(BusyReason(i)) == 1);
    CHECK(counts.record(BusyReason::scanoutChanged) == 2);
    CHECK(counts.record(BusyReason::initialLock) == 2);
    CHECK(counts.record(BusyReason::scanoutChanged) == 3);
    CHECK(counts.byReason[unsigned(BusyReason::finalEpoch)] == 1);
}

static void testPresentationContent()
{
    using namespace gopcompose;
    Pipeline p;
    SwapLayers s{};
    s.mask=1;s.surface[0]=reinterpret_cast<const void *>(0x1000);
    LayerChange c;
    const Job first=p.swapJob(s,true,1,true,&c);
    CHECK(first.content==1);
    Job refresh;
    CHECK(p.forcedRefreshJob(&refresh) && refresh.content==first.content);
    CHECK(p.retryJob(true,&refresh) && refresh.content==first.content);
    s.surface[0]=reinterpret_cast<const void *>(0x2000);
    const Job second=p.swapJob(s,true,2,true,&c);
    CHECK(second.content==2);
    CHECK(p.forcedRefreshJob(&refresh) && refresh.content==second.content);
}

static void testVsyncPacing()
{
    using namespace goprefresh;
    // Hardware vsync suppresses software timer when hwIrqLive is active and work or vsync clients are present.
    auto d = chooseVblSource(true, false, false, true, true, true, 0, false, false, false, true, false, false);
    CHECK(d.source == VblSource::HardwareVsync && !d.armSoftTimer && d.keepHwVsync && !d.idleStopped);

    // Active VSync clients or timed-held swap keep hardware vsync alive even without queued/waiting swap.
    d = chooseVblSource(true, false, false, true, true, true, 0, false, false, false, false, true, false);
    CHECK(d.source == VblSource::HardwareVsync && !d.armSoftTimer && d.keepHwVsync && !d.idleStopped);
    d = chooseVblSource(true, false, false, true, true, true, 0, false, false, false, false, false, true);
    CHECK(d.source == VblSource::HardwareVsync && !d.armSoftTimer && d.keepHwVsync && !d.idleStopped);

    // Idle with no activity, no vsync clients, and no timed hold stops hardware vsync cleanly without arming software timer.
    d = chooseVblSource(true, false, false, true, true, true, 0, false, false, false, false, false, false);
    CHECK(d.source == VblSource::Stopped && !d.armSoftTimer && !d.keepHwVsync && d.idleStopped);

    // Fallback to software timer when hardware IRQ is unavailable (keeps running for queued swap, vsync clients, or timed hold).
    d = chooseVblSource(false, false, false, true, true, true, 0, false, false, true, true, false, false);
    CHECK(d.source == VblSource::SoftwareTimer && d.armSoftTimer);
    d = chooseVblSource(false, false, false, true, true, true, 0, false, false, false, false, true, false);
    CHECK(d.source == VblSource::SoftwareTimer && d.armSoftTimer);
    d = chooseVblSource(false, false, false, true, true, true, 0, false, false, false, false, false, true);
    CHECK(d.source == VblSource::SoftwareTimer && d.armSoftTimer);

    // Panel off with nothing pending stops both.
    d = chooseVblSource(true, true, false, true, true, true, 0, false, false, false, false, true, false);
    CHECK(d.source == VblSource::Stopped && !d.armSoftTimer && d.darkStopped);

    // External D6 display keeps software timer (fVblIdleStop is false on external).
    d = chooseVblSource(true, false, true, true, false, true, 0, false, false, false, false, false, false);
    CHECK(d.source == VblSource::SoftwareTimer && d.armSoftTimer);

    // GPU fence deadline projection onto hardware vsync grid (24 MHz ticks: 200000 = 8.333 ms, margin 12000 = 500 us).
    const uint64_t P = 200000, M = 12000;
    CHECK(fenceDeadlineAbs(1000000 + 50000, 1000000, P, M) == 1000000 + P - M);
    CHECK(fenceDeadlineAbs(1000000 + 2 * P + 10, 1000000, P, M) == 1000000 + 3 * P - M);
    // Stale (>120 periods) or zero lastVsyncAbs falls back to now + P - M.
    CHECK(fenceDeadlineAbs(500000, 0, P, M) == 500000 + P - M);
    CHECK(fenceDeadlineAbs(1000000 + 125 * P, 1000000, P, M) == 1000000 + 126 * P - M);
    CHECK(fenceDeadlineAbs(100, 0, P, P + 5000) == 0);  // no underflow

    // One display sets the GPU's clock: the fastest lit one, and never two or none while one is lit.
    const struct {uint32_t hz[2]; int one;} lit[] = {{{120, 0}, 0}, {{0, 60}, 1}, {{120, 60}, 0}, {{90, 120}, 1}, {{120, 120}, 0}, {{0, 0}, -1}};
    for (const auto &l : lit)
        CHECK(setsGpuClock(l.hz, 0) == (l.one == 0) && setsGpuClock(l.hz, 1) == (l.one == 1));

    // swap_wait packing preserves 16-bit IOReturns, 24-bit swapID, options bits [6:0] and bit 31.
    const uint32_t b = packSwapWaitB(static_cast<int32_t>(0xe00002d1u), 0);
    CHECK((b & 0xffffu) == 0x02d1u && (b >> 16) == 0u);
    const uint32_t c = packSwapWaitC(12345u, 0x80000003u);
    CHECK((c & 0x00ffffffu) == 12345u && ((c >> 24) & 0x7fu) == 3u && (c & 0x80000000u) != 0);

    // vblSourceName formatting for telemetry sysctl.
    CHECK(std::string(vblSourceName(VblSource::Stopped)) == "stopped");
    CHECK(std::string(vblSourceName(VblSource::HardwareVsync)) == "hw");
    CHECK(std::string(vblSourceName(VblSource::SoftwareTimer)) == "sw");

    // resolveIdleStop preserves defaults when unset (-1) and honors explicit runtime overrides (0/1).
    CHECK(resolveIdleStop(true, false, -1) == true);
    CHECK(resolveIdleStop(false, true, -1) == true);
    CHECK(resolveIdleStop(false, false, -1) == false);
    CHECK(resolveIdleStop(true, true, 0) == false);
    CHECK(resolveIdleStop(false, false, 1) == true);

    // VblZeroClientGate disabled (default 0) passes rawVsyncClients straight through unchanged.
    VblZeroClientGate gate;
    for (int i = 0; i < 20; ++i) {
        CHECK(gate.evaluate(false, true, false) == true);
        CHECK(gate.graceLeft == 0);
    }
    CHECK(gate.evaluate(false, false, false) == false);

    // vsyncClients == 0 stops immediately on idle without waiting for grace (both HW and SW paths).
    gate.reset();
    bool eff = gate.evaluate(true, false, false);
    CHECK(!eff && gate.graceLeft == 0);
    d = chooseVblSource(true, false, false, true, true, true, 0, false, false, false, eff, eff, false);
    CHECK(d.source == VblSource::Stopped && d.idleStopped && !d.armSoftTimer && !d.keepHwVsync);
    d = chooseVblSource(false, false, false, true, true, true, 0, false, false, false, eff, eff, false);
    CHECK(d.source == VblSource::Stopped && d.idleStopped && !d.armSoftTimer);

    // Persistent kVsyncClients with zeroClient=1 keeps running through grace frames, then stops cleanly.
    gate.reset();
    CHECK(gate.evaluate(true, true, true) == true);
    CHECK(gate.graceLeft == kVblZeroClientGraceFrames);
    for (uint32_t i = 0; i < kVblZeroClientGraceFrames; ++i) {
        eff = gate.evaluate(true, true, false);
        CHECK(eff == true);
        d = chooseVblSource(true, false, false, true, true, true, 0, false, false, false, eff, eff, false);
        CHECK(d.source == VblSource::HardwareVsync && d.keepHwVsync && !d.idleStopped);
    }
    eff = gate.evaluate(true, true, false);
    CHECK(eff == false && gate.graceLeft == 0);
    d = chooseVblSource(true, false, false, true, true, true, 0, false, false, false, eff, eff, false);
    CHECK(d.source == VblSource::Stopped && d.idleStopped && !d.armSoftTimer && !d.keepHwVsync);

    // Wake-on-swap immediately restores VBL (no stale idle stop).
    eff = gate.evaluate(true, true, true);
    CHECK(eff == true && gate.graceLeft == kVblZeroClientGraceFrames);
    d = chooseVblSource(true, false, false, true, true, true, 0, false, false, true, true, eff, false);
    CHECK(d.source == VblSource::HardwareVsync && !d.idleStopped);

    // Continuous 120/60/30/24 Hz streams (gaps of 1/2/4/5 ticks at 120 Hz) never hit idle stop.
    for (const uint32_t gapTicks : {1u, 2u, 4u, 5u}) {
        gate.reset();
        for (int frame = 0; frame < 60; ++frame) {
            CHECK(gate.evaluate(true, true, true) == true);
            for (uint32_t idle = 1; idle < gapTicks; ++idle) {
                eff = gate.evaluate(true, true, false);
                CHECK(eff == true);
                d = chooseVblSource(true, false, false, true, true, true, 0, false, false, false, eff, eff, false);
                CHECK(d.source == VblSource::HardwareVsync && !d.idleStopped);
            }
        }
    }

    // HW vsync fallback: dropping hwIrqLive switches cleanly to SoftwareTimer while active, and stops when idle.
    d = chooseVblSource(false, false, false, true, true, true, 0, false, false, false, true, true, false);
    CHECK(d.source == VblSource::SoftwareTimer && d.armSoftTimer && !d.idleStopped);
    d = chooseVblSource(false, false, false, true, true, true, 0, false, false, false, false, false, false);
    CHECK(d.source == VblSource::Stopped && !d.armSoftTimer && d.idleStopped);

    // 120 Hz stream after idle: wake-on-swap + evaluatePresent never locks to 60 Hz (EscapeLatchup guard).
    uint64_t due = 0;
    const uint64_t grid = P;
    for (uint64_t f = 0; f < 120; ++f) {
        const uint64_t now = 10000000ull + f * grid + 2000ull;
        due = nextDeadline(due, now, grid);
        CHECK(due > now && due - now <= grid);
    }
    const PresentQuery pq{10000000ull, 10000000ull, 10000000ull - P / 2, P, 120 * P, 10000000ull - P, true};
    const uint64_t latchedLate = 10000000ull + P / 2 + (P * 7) / 8;
    CHECK(presentReady(evaluatePresent(latchedLate, pq)));
}

static void testPeriodTracker()
{
    using namespace goprefresh;
    constexpr uint64_t nominal = 200000;
    constexpr uint64_t actual = 200128;

    // 64-frame telescoping window cancels +/- intermediate IRQ jitter.
    VblankPeriodTracker tracker;
    uint64_t t = 1000000;
    CHECK(!tracker.record(t, nominal));
    bool updated = false;
    for (uint32_t i = 1; i <= VblankPeriodTracker::kCalibrationWindow; ++i) {
        const int64_t jitter = (i == VblankPeriodTracker::kCalibrationWindow) ? 0 : ((i & 1) ? 4000 : -4000);
        const uint64_t edge = t + i * actual + static_cast<uint64_t>(jitter);
        if (tracker.record(edge, nominal))
            updated = true;
    }
    CHECK(updated && tracker.calibrated() && tracker.periodAbs == actual);

    // Out-of-band gap (e.g. idle off) resets run without erasing calibrated periodAbs.
    const uint64_t afterIdle = t + VblankPeriodTracker::kCalibrationWindow * actual + 5 * nominal;
    CHECK(!tracker.record(afterIdle, nominal));
    CHECK(tracker.periodAbs == actual && tracker.steps == 0);

    // Second 64-frame span applies 3:1 EMA smoothing.
    constexpr uint64_t shifted = 200208;
    updated = false;
    for (uint32_t i = 1; i <= VblankPeriodTracker::kCalibrationWindow; ++i) {
        if (tracker.record(afterIdle + i * shifted, nominal))
            updated = true;
    }
    CHECK(updated && tracker.periodAbs == (actual * 3 + shifted + 2) / 4);

    tracker.reset();
    CHECK(!tracker.calibrated() && tracker.effective(nominal) == nominal);
}

static void testTimedPresent()
{
    using namespace goprefresh;
    constexpr uint64_t P = 200000;
    constexpr uint64_t H = 24000000;
    const uint64_t now = 100000000;

    // Immediate Due cases: 0 requested, past/near deadline, or beyond 1 s horizon.
    const PresentQuery base{now, now, now - P / 4, P, H, now - 1000, true};
    CHECK(evaluatePresent(0, base) == PresentVerdict::Due && presentReady(PresentVerdict::Due));
    CHECK(evaluatePresent(now + P / 2, base) == PresentVerdict::Due);
    CHECK(evaluatePresent(now + H + 100, base) == PresentVerdict::Due);

    // Sleep offset invariance: nowCont = nowAbs + asleep.
    const uint64_t asleep = 500000000ULL;
    const PresentQuery slept{now, now + asleep, now - P / 4, P, H, now + asleep - 1000, true};
    const uint64_t nextEdge = (now - P / 4) + P;
    CHECK(evaluatePresent(nextEdge + asleep + P, slept) == PresentVerdict::HoldUntilEdge);
    CHECK(!presentReady(PresentVerdict::HoldUntilEdge));

    // Anchor expiration & single-frame unphased pass vs explicit future hold.
    PresentQuery staleCal = base;
    staleCal.anchorAbs = now - 120 * P;
    CHECK(evaluatePresent(now + P + P / 32, staleCal) == PresentVerdict::DueUnphased);
    CHECK(evaluatePresent(now + 2 * P, staleCal) == PresentVerdict::HoldForPhase);

    PresentQuery staleRaw = base;
    staleRaw.calibrated = false;
    staleRaw.anchorAbs = now - 16 * P;
    CHECK(evaluatePresent(now + 2 * P, staleRaw) == PresentVerdict::HoldForPhase);

    // Explicit 60 fps target (>= nextEdge + P) holds; macOS 27.3 2-frame latch-up stamp (nextEdge + 0.875*P) escapes.
    CHECK(evaluatePresent(nextEdge + P, base) == PresentVerdict::HoldUntilEdge);
    CHECK(evaluatePresent(nextEdge + (P * 7) / 8, base) == PresentVerdict::EscapeLatchup);
    CHECK(presentReady(PresentVerdict::EscapeLatchup));

    // Drift uncertainty band: calibrated age=50 gives drift = 50*(200000/4096)=2400; gap<=drift triggers phase hold/unphased.
    PresentQuery nearBoundary = base;
    nearBoundary.anchorAbs = now - 50 * P - 1000;
    CHECK(evaluatePresent(now + P + P / 32, nearBoundary) == PresentVerdict::DueUnphased);
    CHECK(evaluatePresent(now + 2 * P, nearBoundary) == PresentVerdict::HoldForPhase);

    // Stale >2 periods anchor does not trigger latch-up escape for 0.875*P.
    PresentQuery aged = base;
    aged.anchorAbs = now - 3 * P - P / 4;
    CHECK(evaluatePresent(nextEdge + (P * 7) / 8, aged) == PresentVerdict::HoldUntilEdge);

    // Boot-arg escape hatch (native-gop-display-anti-latchup=0): disables 2-frame latch-up escape.
    PresentQuery noAntiLatchup = base;
    noAntiLatchup.antiLatchup = false;
    CHECK(evaluatePresent(nextEdge + (P * 7) / 8, noAntiLatchup) == PresentVerdict::HoldUntilEdge);

    // phasedOrdinary=true disables latch-up escape and marks single-frame targets Due.
    PresentQuery phased = base;
    phased.phasedOrdinary = true;
    CHECK(evaluatePresent(nextEdge + (P * 7) / 8, phased) == PresentVerdict::HoldUntilEdge);
    CHECK(evaluatePresent(nextEdge + P + P / 4, phased) == PresentVerdict::HoldUntilEdge);
    phased.acceptedCont = now + P / 4;
    CHECK(evaluatePresent(now + P + P / 4, phased) == PresentVerdict::Due);

    // Overflow-safe underflow when requestedCont <= sleepDelta.
    PresentQuery underflowSlept = base;
    underflowSlept.nowCont = underflowSlept.nowAbs + 5000000;
    CHECK(evaluatePresent(4000000, underflowSlept) == PresentVerdict::Due);
    CHECK(evaluatePresent(5000000, underflowSlept) == PresentVerdict::Due);

    // 64-frame elastic PeriodEstimator::observe() with jitter cancellation, 3:1 EMA, and idle-gap elasticity.
    PeriodEstimator est{};
    const uint64_t nom = 200000;     // 120.00 Hz @ 24 MHz
    const uint64_t actual = 200512;  // 119.69 Hz crystal
    CHECK(!est.calibrated() && est.effective(nom) == nom);
    uint64_t last = 1000000;
    bool fired = false;
    for (unsigned i = 1; i <= kPeriodSpanFrames; ++i) {
        const int64_t jitter = (i == kPeriodSpanFrames) ? 0 : ((i & 1u) ? 4000 : -4000);
        const uint64_t edge = 1000000 + uint64_t(i) * actual + jitter;
        const bool updated = est.observe(edge, last, nom);
        if (i < kPeriodSpanFrames) CHECK(!updated);
        else fired = updated;
        last = edge;
    }
    CHECK(fired && est.calibrated());
    CHECK(est.periodAbs >= actual - 1 && est.periodAbs <= actual + 1);

    // Idle gap (> 9/8 P) resets the active span without clobbering calibrated periodAbs.
    const uint64_t savedPeriod = est.periodAbs;
    const uint64_t afterIdle = last + 10 * nom;
    CHECK(!est.observe(afterIdle, last, nom));
    CHECK(est.calibrated() && est.periodAbs == savedPeriod && est.steps == 0);
    // Subsequent 64-frame span at slightly different rate blends with 3:1 EMA.
    const uint64_t actual2 = 200112;
    last = afterIdle;
    fired = false;
    for (unsigned i = 1; i <= kPeriodSpanFrames; ++i) {
        const uint64_t edge = afterIdle + uint64_t(i) * actual2;
        if (est.observe(edge, last, nom)) fired = true;
        last = edge;
    }
    CHECK(fired && est.periodAbs == (savedPeriod * 3 + actual2 + 2) / 4);
    est.reset();
    CHECK(!est.calibrated() && est.effective(nom) == nom);

    // lagBin(): all 7 bins [-2..+4] plus kLagUnknownBin and saturation without overflow.
    CHECK(lagBin(0, 1000000, P) == kLagUnknownBin);
    CHECK(lagBin(1000000, 1000000, 0) == kLagUnknownBin);
    CHECK(lagBin(1000000, 1000000 - 2 * P, P) == 0);
    CHECK(lagBin(1000000, 1000000 - P, P) == 1);
    CHECK(lagBin(1000000, 1000000, P) == 2);
    CHECK(lagBin(1000000, 1000000 + P, P) == 3);
    CHECK(lagBin(1000000, 1000000 + 2 * P, P) == 4);
    CHECK(lagBin(1000000, 1000000 + 3 * P, P) == 5);
    CHECK(lagBin(1000000, 1000000 + 4 * P, P) == 6);
    CHECK(lagBin(1000000, 1000000 + 50 * P, P) == 6);
    CHECK(lagBin(100000000, 1000000, P) == 0);
}

static void testPreRow0Relatch()
{
    using namespace goprelatch;
    const uint64_t kMs = 24000;        // 1 ms @ 24 MHz
    const uint64_t kPoll = 4800;       // 200 us
    const uint64_t kGuard = 24000;     // 1.0 ms
    const uint64_t kMaxGuard = 96000;  // 4.0 ms
    const uint64_t kPeriod = 200000;   // 8.333 ms (120 Hz)
    const void *swapA = reinterpret_cast<const void *>(0x111100);
    const void *swapB = reinterpret_cast<const void *>(0x222200);

    // 1. Mode::Off never arms.
    Relatch off{};
    off.init(Mode::Off, kPoll, kGuard, kMaxGuard, kMs);
    CHECK(!off.canArm(1000000, 1000000 + kPeriod));

    // 2. Mode::Active: arm before deadline, Wait while busy, clamp nextPollAbs at deadline, Go on early release.
    Relatch r{};
    r.init(Mode::Active, kPoll, kGuard, kMaxGuard, kMs);
    const uint64_t t0 = 1000000;
    const uint64_t row0 = t0 + kPeriod;
    CHECK(r.canArm(t0, row0));
    CHECK(!r.canArm(row0 - kGuard, row0));       // at deadline: too late
    CHECK(!r.canArm(row0 + 1000, row0));         // past row0: never arm
    r.arm(swapA, 10, row0, t0);
    CHECK(r.pending && r.open && r.armed == 1 && r.totalArmed == 1);
    CHECK(r.check(swapA, 10, true, t0 + kPoll) == Outcome::Wait);
    CHECK(r.nextPollAbs(r.deadlineAbs - 1000) == r.deadlineAbs);
    // Released at +1.5 ms (< 2 ms -> bin 1), well before deadline: returns Go!
    CHECK(r.check(swapA, 10, false, t0 + kMs + kMs / 2) == Outcome::Go);
    CHECK(r.hist[1] == 1);
    // gatedOut() increments gated while keeping relatch armed for retry.
    r.gatedOut();
    CHECK(r.gated == 1 && r.pending);
    r.copied(true, t0 + kMs + kMs / 2, false);
    CHECK(!r.pending && r.go == 1 && r.totalGo == 1 && r.leadCount == 1 && r.leadMin == row0 - (t0 + kMs + kMs / 2));

    // 3. Deadline expiry flips open=false, increments late, and subsequent release returns Done (not Go).
    r.arm(swapA, 11, row0 + kPeriod, row0);
    CHECK(r.check(swapA, 11, true, r.deadlineAbs) == Outcome::Wait);
    CHECK(!r.open && r.late == 1 && r.totalLate == 1);
    CHECK(r.check(swapA, 11, false, r.deadlineAbs + 2000) == Outcome::Done);
    CHECK(!r.pending);

    // 4. Head change (pointer or swapID mismatch) returns Gone.
    r.arm(swapA, 12, row0 + 2 * kPeriod, row0 + kPeriod);
    CHECK(r.check(swapB, 12, true, row0 + kPeriod + kPoll) == Outcome::Gone);
    CHECK(!r.pending && r.gone == 1 && r.totalGone == 1);
    r.arm(swapA, 13, row0 + 2 * kPeriod, row0 + kPeriod);
    CHECK(r.check(swapA, 14, true, row0 + kPeriod + kPoll) == Outcome::Gone);
    CHECK(!r.pending && r.gone == 2 && r.totalGone == 2);

    // 5. onTick() bins unreleased pending head into hist[kBins-1] and clears pending.
    r.arm(swapA, 15, row0 + 3 * kPeriod, row0 + 2 * kPeriod);
    r.onTick();
    CHECK(!r.pending && r.hist[kBins - 1] == 1 && r.late == 2 && r.totalLate == 2);

    // 6. Adaptive guard slack: overtake widens guard, 16 clean Gos halve slack, nextWindow preserves totals & slack.
    const uint64_t g0 = r.effectiveGuard();
    r.arm(swapA, 16, row0 + 4 * kPeriod, row0 + 3 * kPeriod);
    CHECK(r.check(swapA, 16, false, row0 + 3 * kPeriod + kPoll) == Outcome::Go);
    r.copied(true, row0 + 3 * kPeriod + kPoll, true /* overtook */);
    CHECK(r.ovt == 1 && r.totalOvt == 1 && r.slackAbs > 0 && r.effectiveGuard() > g0);
    const uint64_t slackAfterOvt = r.slackAbs;
    r.nextWindow();
    CHECK(r.armed == 0 && r.go == 0 && r.ovt == 0 && r.totalOvt == 1 && r.slackAbs == slackAfterOvt);
    for (uint32_t i = 0; i < kCleanDecayStreak; ++i) {
        const uint64_t s = row0 + (5 + i) * kPeriod;
        r.arm(swapA, 20 + i, s + kPeriod, s);
        CHECK(r.check(swapA, 20 + i, false, s + kPoll) == Outcome::Go);
        r.copied(true, s + kPoll, false);
    }
    CHECK(r.slackAbs == slackAfterOvt / 2);

    // 7. Mode::MeasureOnly never returns Go; bins release time and returns Done.
    Relatch meas{};
    meas.init(Mode::MeasureOnly, kPoll, kGuard, kMaxGuard, kMs);
    CHECK(meas.canArm(t0, row0));
    meas.arm(swapA, 99, row0, t0);
    CHECK(meas.check(swapA, 99, true, t0 + kPoll) == Outcome::Wait);
    CHECK(meas.check(swapA, 99, false, t0 + 2 * kPoll) == Outcome::Done);
    CHECK(!meas.pending && meas.go == 0 && meas.hist[0] == 1);
}

static void testHwCursorAndUbwcLayout()
{
  // UBWC4 2-plane '&BGA' normalized only when ubwcEnabled=true and alignments match.
  FlipLayout ul = flipLayout(kFormatBGRALossless, 2, 0, 3200, 0x24000, 12800, 4, true, true, 0, 256, 1);
  CHECK(ul.ubwc && ul.format == kFormatBGRA && ul.offset == 0x24000 && ul.rowBytes == 12800 &&
        ul.metaOffset == 0 && ul.metaRowBytes == 256);
  FlipLayout ulOff = flipLayout(kFormatBGRALossless, 2, 0, 3200, 0x24000, 12800, 4, true, false, 0, 256, 1);
  CHECK(!ulOff.ubwc && ulOff.format == kFormatBGRALossless);

  // HW cursor allows flips with visible cursor and cursor-only flips over flipped frame.
  PanelState p{};
  const Rect whole = panelRect(3200, 2136);
  const Rect cursorA = makeRect(100, 100, 164, 164);
  const Rect cursorB = makeRect(1580, 100, 1644, 164);
  int baseSurf = 1;
  Job fullWithCursor{};
  fullWithCursor.kind = Job::kFull;
  fullWithCursor.base = &baseSurf;
  fullWithCursor.flip = true;

  Plan pl = planJob(p, fullWithCursor, cursorA, whole, false, true);
  CHECK(pl.tryFlip && !pl.cursorForced);
  commitJob(p, pl, true, cursorA);
  CHECK(p.flipped && p.cursor == cursorA);

  Job cursorOnly{};
  cursorOnly.kind = Job::kCursor;
  cursorOnly.flip = true;
  cursorOnly.overlayChanged = true;
  pl = planJob(p, cursorOnly, cursorB, whole, false, true);
  CHECK(pl.tryFlip);
  commitJob(p, pl, true, cursorB);
  CHECK(p.flipped && p.cursor == cursorB);

  // Unchanged cursor over flipped frame needs no work.
  cursorOnly.overlayChanged = false;
  pl = planJob(p, cursorOnly, cursorB, whole, false, true);
  CHECK(!pl.tryFlip && pl.count == 0);

  // cursorLayout handles 0-plane 'BGRA', 1-plane 'BGRA', 1-plane '&BGA', and rejects >1 plane.
  const CursorLayout cl0 = cursorLayout(kFormatBGRA, 0, 0, 256, 0, 0, 0);
  CHECK(cl0.ok && cl0.offset == 0 && cl0.rowBytes == 256 && cl0.format == kFormatBGRA);
  const CursorLayout cl1 = cursorLayout(kFormatBGRALossless, 1, 0, 64, 4096, 256, 4);
  CHECK(cl1.ok && cl1.offset == 4096 && cl1.rowBytes == 256 && cl1.format == kFormatBGRA);
  const CursorLayout clBad = cursorLayout(kFormatBGRALossless, 2, 0, 64, 4096, 256, 4);
  CHECK(!clBad.ok);

  CHECK(taggedPitchMatches(kFormatBGRALossless, 3200, 3200, 12800));
  CHECK(taggedPitchMatches(kFormatBGRALossless, 3200, 12800, 12800));
  CHECK(!taggedPitchMatches(kFormatBGRA, 3200, 3200, 12800));
  CHECK(!taggedPitchMatches(kFormatBGRALossless, 3200, 3200, 3200));
  // ubwcPackedFlipLayout requires explicit producerTag=true and exact flag+pixel size (0x22000 + 0x1a2c000 for 3200x2136).
  const FlipLayout pkUntagged = ubwcPackedFlipLayout(kFormatBGRALossless, 3200, 2136, 30000000ull, true, false);
  CHECK(!pkUntagged.ubwc);
  const FlipLayout pkTooSmall = ubwcPackedFlipLayout(kFormatBGRALossless, 3200, 2136, 27340800ull, true, true);
  CHECK(!pkTooSmall.ubwc);
  const FlipLayout pkOk = ubwcPackedFlipLayout(kFormatBGRALossless, 3200, 2136, 0x22000ull + 0x1a2c000ull, true, true);
  CHECK(pkOk.ubwc && pkOk.metaOffset == 0 && pkOk.metaRowBytes == 256 && pkOk.offset == 0x22000ull &&
        pkOk.rowBytes == 12800 && pkOk.format == kFormatBGRA);
}

static void testPresentFeedbackTracker()
{
  using gopswap::PresentFeedbackTracker;
  using gopswap::PresentSource;
  using gopswap::PresentTimestampResult;
  PresentFeedbackTracker tr{};
  const uint64_t period120 = 200000ull;  // 8.333 ms @ 24 MHz
  const uint64_t period144 = 166667ull;  // 6.944 ms @ 24 MHz

  // Fresh HW latch timestamp preferred.
  PresentTimestampResult r = tr.resolve(1000000, 990000, 1005000, 1020000, period120, true);
  CHECK(r.timestampAbs == 1000000 && r.source == PresentSource::HardwareLatch && !r.clamped);
  CHECK(tr.hwLatchCount == 1);

  // Stale HW latch (> 2 periods old OR older than fresh VSync by > 1 period) falls back to fresh HW VSync.
  r = tr.resolve(1000000, 1450000, 1440000, 1500000, period120, true);
  CHECK(r.timestampAbs == 1450000 && r.source == PresentSource::HardwareVsync && !r.clamped);
  CHECK(tr.hwVsyncCount == 1);

  // Stale HW latch (> 4 periods old) also falls back to fresh HW VSync.
  r = tr.resolve(1000000, 1900000, 1890000, 1950000, period120, true);
  CHECK(r.timestampAbs == 1900000 && r.source == PresentSource::HardwareVsync && !r.clamped);
  CHECK(tr.hwVsyncCount == 2);

  // Future timestamp (> nowAbs) rejected; stale VSync (> 2 periods) falls back to familyTime.
  r = tr.resolve(2600000, 1900000, 2400000, 2500000, period144, true);
  CHECK(r.timestampAbs == 2400000 && r.source == PresentSource::FamilyTime && !r.clamped);
  CHECK(tr.softFallbackCount == 1);

  // Non-monotonic timestamp is clamped to lastPresentedAbs.
  r = tr.resolve(2350000, 2340000, 2345000, 2510000, period120, true);
  CHECK(r.timestampAbs == 2400000 && r.clamped && tr.clampedCount == 1);

  // No HW VSync live -> ignores HW timestamps, uses nowAbs when familyTime missing.
  r = tr.resolve(2600000, 2610000, 0, 2620000, period120, false);
  CHECK(r.timestampAbs == 2620000 && r.source == PresentSource::NowFallback && !r.clamped);
}

static void testHdrFormats()
{
  CHECK(baseFormat(kFormatW30R) && baseFormat(kFormatL10R) && baseFormat(kFormatR10K));
  CHECK(bytesPerPixel(kFormatW30R) == 4 && bytesPerPixel(kFormatL10R) == 4 && bytesPerPixel(kFormatR10K) == 4);
  // halfToByteHdr: monotonic on positive values, SDR preserved <= 0.85, highlights compressed smoothly into [217..255]
  CHECK(halfToByteHdr(0x0000) == 0 && halfToByteHdr(0xbc00) == 0 && halfToByteHdr(0x7e00) == 0);
  CHECK(halfToByteHdr(0x3800) == 128); // 0.5 unchanged
  CHECK(halfToByteHdr(0x3c00) >= 217 && halfToByteHdr(0x3c00) < 255); // 1.0 leaves headroom for >1.0 HDR
  CHECK(halfToByteHdr(0x4000) > halfToByteHdr(0x3c00)); // 2.0 > 1.0
  CHECK(halfToByteHdr(0x4400) > halfToByteHdr(0x4000)); // 4.0 > 2.0
  CHECK(halfToByteHdr(0x7c00) == 255); // +Inf
  // pq10ToByte: monotonic, 0 -> 0, 1023 -> 255
  CHECK(pq10ToByte(0) == 0 && pq10ToByte(1023) == 255);
  bool pqMono = true;
  for (uint32_t c = 1; c < 1024; ++c)
    if (pq10ToByte(c) < pq10ToByte(c - 1)) pqMono = false;
  CHECK(pqMono);
  // Tables with HDR PQ enabled: verify w30r, l10r, R10k conversions
  Tables *th = new Tables();
  th->init(true, true);
  uint32_t out[2] = {};
  uint32_t w30r[1] = {894u << 20 | 384u << 10 | 1023u};
  convertSpan(kFormatW30R, w30r, out, 1, *th);
  CHECK((out[0] >> 24) == 0xff && ((out[0] >> 8) & 0xff) == 0 && (out[0] & 0xff) > ((out[0] >> 16) & 0xff));
  uint32_t l10r[1] = {1023u << 20 | 512u << 10 | 0u};
  convertSpan(kFormatL10R, l10r, out, 1, *th);
  CHECK(out[0] == (0xff000000u | 255u << 16 | uint32_t(pq10ToByte(512)) << 8 | 0u));
  uint8_t r10k[4] = {uint8_t(1023u >> 2), uint8_t(((1023u & 3u) << 6) | (512u >> 4)), uint8_t((512u & 0xfu) << 4), 0};
  convertSpan(kFormatR10K, r10k, out, 1, *th);
  CHECK(out[0] == (0xff000000u | 255u << 16 | uint32_t(pq10ToByte(512)) << 8 | 0u));
  delete th;
}

static void testLayerRoles()
{
  const uint64_t W = 3200, H = 2136;
  LayerRoles roles{};
  LayerState retained{};
  const void *surfA = reinterpret_cast<const void *>(0x1001);
  const void *surfB = reinterpret_cast<const void *>(0x1002);
  const void *curA = reinterpret_cast<const void *>(0x2001);
  const void *vidA = reinterpret_cast<const void *>(0x3001);

  // 1. Standard 2-layer: slot 0 desktop ('&BGA'), slot 1 cursor ('BGRA').
  SwapLayers s0{};
  s0.mask = 0x3u;
  s0.surface[0] = surfA;
  s0.surface[1] = curA;
  s0.cursor.destination.x = 120;
  s0.cursor.destination.y = 340;
  SlotKind k0[kLayers] = {
      slotKind(0, kFormatBGRALossless, W, H, W, H),
      slotKind(1, kFormatBGRA, 64, 64, W, H),
  };
  SwapLayers out0 = roles.resolve(s0, k0, &retained);
  CHECK((out0.mask & 3u) == 3u && out0.surface[0] == surfA && out0.surface[1] == curA);
  CHECK(out0.cursor.destination.x == 120 && out0.cursor.destination.y == 340);
  (void)applySwap(retained, out0);

  // 1b. Scaled HiDPI desktop (2844x1898 -> 3200x2136): must classify as base, never cleared as other.
  CHECK(slotKind(0, kFormatBGRALossless, 2844, 1898, W, H) == SlotKind::base);
  CHECK(slotKind(0, kFormatBGRA, 2560, 1708, W, H) == SlotKind::base);
  CHECK(slotKind(0, kFormatBGRA, 640, 480, W, H) == SlotKind::base);
  CHECK(slotKind(1, kFormatBGRA, 512, 512, W, H) == SlotKind::cursor);
  CHECK(slotKind(2, fourcc('4', '2', '0', 'v'), 2844, 1898, W, H) == SlotKind::other);

  // 2. Detached swap: slot 0 cleared, slot 1 promoted '&BGA' desktop, slot 2 '420v' video.
  SwapLayers s1{};
  s1.mask = 0x7u;
  s1.surface[0] = nullptr;
  s1.surface[1] = surfB;
  s1.surface[2] = vidA;
  SlotKind k1[kLayers] = {
      SlotKind::none,
      slotKind(1, kFormatBGRALossless, W, H, W, H),
      slotKind(2, fourcc('4', '2', '0', 'v'), 1920, 1080, W, H),
  };
  SwapLayers out1 = roles.resolve(s1, k1, &retained);
  CHECK((out1.mask & 1u) && out1.surface[0] == surfB);
  CHECK((out1.mask & 2u) && out1.surface[1] == nullptr);
  CHECK(roles.baseSlot == 1);
  (void)applySwap(retained, out1);

  // 3. Reversed slot order: slot 0 cursor with destination coords, slot 1 holds desktop.
  SwapLayers s2{};
  s2.mask = 0x1u;
  s2.surface[0] = curA;
  s2.geometryMask = 0x1u;
  s2.source[0] = {4, 2, 56, 56};
  s2.destination[0] = {500, 600, 84, 84};
  SlotKind k2[kLayers] = {slotKind(0, kFormatBGRA, 64, 64, W, H)};
  SwapLayers out2 = roles.resolve(s2, k2, &retained);
  CHECK((out2.mask & 2u) && out2.surface[1] == curA && out2.cursor.destination.x == 500 && out2.cursor.destination.y == 600);
  CHECK((out2.cursor.source == Rect{4, 2, 56, 56}) && out2.cursor.destination.w == 84 && out2.cursor.destination.h == 84);
  (void)applySwap(retained, out2);

  // 4. Retained low-slot desktop promotion when active base slot clears without re-sending slot 0.
  LayerRoles roles2{};
  LayerState ret2{};
  SwapLayers sa{};
  sa.mask = 0x3u;
  sa.surface[0] = surfA;
  sa.surface[1] = surfB;
  SlotKind ka[kLayers] = {
      slotKind(0, kFormatBGRALossless, W, H, W, H),
      slotKind(1, kFormatBGRALossless, W, H, W, H),
  };
  SwapLayers oa = roles2.resolve(sa, ka, &ret2);
  (void)applySwap(ret2, oa);
  CHECK(roles2.baseSlot == 0 && ret2.surface[0] == surfA && ret2.surface[2] == surfB);

  SwapLayers sb{};
  sb.mask = 0x1u;
  sb.surface[0] = nullptr;
  SlotKind kb[kLayers] = {SlotKind::none};
  SwapLayers ob = roles2.resolve(sb, kb, &ret2);
  CHECK((ob.mask & 1u) && ob.surface[0] == surfB && roles2.baseSlot == 1);

  // 5. DMA4 cursor refusal fallback to CPU composition preserves cursor overlay in BootFB.
  PanelState p{};
  p.flipped = true;
  Job j{};
  j.kind = Job::kFull;
  j.flip = true;
  j.base = surfB;
  j.overlay = curA;
  const Rect curRect = {500, 600, 64, 64};
  const Rect whole = panelRect(W, H);
  const Plan plFlip = planJob(p, j, curRect, whole, false, true);
  CHECK(plFlip.tryFlip);
  commitJob(p, plFlip, false, curRect);
  CHECK(!p.flipped && p.current && p.cursor == curRect);
}

static void testUnfinishedBootBack()
{
  PanelState p{};
  p.flipped = true;
  const int dummySurface = 1;
  const BaseGeometry geom{};
  const Rect whole = panelRect(3200, 2136);

  const UnfinishedBootBack lin = unfinishedBootBack(p, false, &dummySurface, geom, whole, false);
  CHECK(lin.bootBack && lin.preserve);

  const UnfinishedBootBack ubwc = unfinishedBootBack(p, false, &dummySurface, geom, whole, true);
  CHECK(ubwc.bootBack && !ubwc.preserve);
}

static void testDisplayPowerPublish()
{
  DisplayPowerPublishState s{};
  std::vector<bool> published;
  std::vector<bool> notified;
  unsigned logs = 0;
  auto step = [&](uint32_t system, uint32_t api) {
    const bool on = system && api;
    bool shouldLog = false;
    if (s.allowPublish(on, system, api, &shouldLog)) {
      published.push_back(on);
      if (s.recordPublish(on))
        notified.push_back(on);
    } else if (shouldLog) {
      ++logs;
    }
  };

  // (a) Early off before first on: suppressed, no publish, logged once per distinct raw state.
  CHECK(!s.published && !s.publishedOn && !s.seenOn && !s.isPublishedOff());
  step(1, 0);
  CHECK(published.empty() && notified.empty() && logs == 1 && !s.isPublishedOff());
  step(1, 0);
  CHECK(published.empty() && notified.empty() && logs == 1);
  step(0, 0);
  CHECK(published.empty() && notified.empty() && logs == 2 && !s.published && !s.isPublishedOff());

  // (b) First on: publishes true and notifies clients; duplicate on does not re-notify.
  step(1, 1);
  CHECK(published.size() == 1 && published.back() == true);
  CHECK(notified.size() == 1 && notified.back() == true);
  CHECK(s.published && s.publishedOn && s.seenOn && !s.isPublishedOff());
  step(1, 1);
  CHECK(published.size() == 2 && notified.size() == 1);

  // (c) Off after first on: publishes false and notifies clients.
  step(1, 0);
  CHECK(published.size() == 3 && published.back() == false);
  CHECK(notified.size() == 2 && notified.back() == false);
  CHECK(s.published && !s.publishedOn && s.isPublishedOff());
  step(0, 0);
  CHECK(published.size() == 4 && notified.size() == 2);

  // (d) On again: publishes true and notifies clients.
  step(1, 1);
  CHECK(published.size() == 5 && published.back() == true);
  CHECK(notified.size() == 3 && notified.back() == true);
  CHECK(s.published && s.publishedOn && !s.isPublishedOff());

  // fDpuPanel edge case: entering on while wake is pending marks seenOn so a later off publishes.
  DisplayPowerPublishState pending{};
  bool shouldLog = false;
  CHECK(!pending.allowPublish(false, 1, 0, &shouldLog) && shouldLog);
  pending.noteOn();
  CHECK(pending.allowPublish(false, 1, 0, &shouldLog) && !shouldLog);
  CHECK(pending.recordPublish(false) && pending.isPublishedOff());

  // Direct publish(true) (as jobDoneAction does) also enables subsequent off publication.
  DisplayPowerPublishState direct{};
  CHECK(direct.recordPublish(true) && direct.publishedOn && !direct.isPublishedOff());
  CHECK(direct.allowPublish(false, 1, 0, &shouldLog) && !shouldLog);
  CHECK(direct.recordPublish(false) && direct.isPublishedOff());
}

static void testFlipResultFatalContract()
{
  CHECK(std::strcmp(pianoDpuFlipResultName(kPianoDpuFlipOff), "off") == 0);
  CHECK(std::strcmp(pianoDpuFlipResultName(kPianoDpuFlipCursorOff), "cursor-off") == 0);
  CHECK(std::strcmp(pianoDpuFlipResultName(kPianoDpuFlipCursorTransient), "cursor-transient") == 0);
  CHECK(std::strcmp(pianoDpuFlipResultName(kPianoDpuFlipUbwcTransient), "ubwc-transient") == 0);

  // Non-fatal cursor & transient UBWC refusals must never trigger fatalDpu or clear UBWC scanout.
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipCursorOff, false));
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipCursorOff, true));
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipCursorTransient, false));
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipCursorTransient, true));
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipUbwcTransient, false));
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipUbwcTransient, true));

  // Service-level off stays fatal for UBWC requests (and non-fatal for linear boot-time races).
  CHECK(pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipOff, true));
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipOff, false));

  // Hardware/DPU revert results remain fatal regardless of UBWC flag.
  for (uint32_t fatal : {uint32_t(kPianoDpuFlipUbwc), uint32_t(kPianoDpuFlipFault),
                         uint32_t(kPianoDpuFlipUnderrun)}) {
    CHECK(pianoDpuFlipIsFatalForUbwc(fatal, false));
    CHECK(pianoDpuFlipIsFatalForUbwc(fatal, true));
  }

  // Per-frame latch timeout recovers via settle() and must stay non-fatal for UBWC scanout.
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipLatch, false));
  CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipLatch, true));

  // Ordinary request validation refusals stay non-fatal.
  for (uint32_t nonFatal : {uint32_t(kPianoDpuFlipFormat), uint32_t(kPianoDpuFlipPlanes),
                            uint32_t(kPianoDpuFlipSize), uint32_t(kPianoDpuFlipStride),
                            uint32_t(kPianoDpuFlipAlign), uint32_t(kPianoDpuFlipMemory),
                            uint32_t(kPianoDpuFlipSlots), uint32_t(kPianoDpuFlipClean),
                            uint32_t(kPianoDpuFlipPaused)}) {
    CHECK(!pianoDpuFlipIsFatalForUbwc(nonFatal, true));
  }
}

static void testSwapSyncAndHoldFenceCover()
{
  // 1. Admission-time SwapSyncTable capture isolates Frame N from Frame N+1's newer DisplayHold ticket
  //    when program_hardware_gated() runs after Frame N+1 has already opened a new hold.
  {
    SwapSyncTable table;
    const uint64_t tN = 1001;
    const uint64_t tN1 = 1002;
    table.record(1304104, tN, false, 0);
    table.record(1304106, tN1, false, 0);

    SwapSync syncN{};
    CHECK(table.take(1304104, &syncN));
    CHECK(syncN.holdWatermark == tN && !syncN.fenced);

    // Single-use consumption: a second take for the same swapID fails cleanly.
    SwapSync again{};
    CHECK(!table.take(1304104, &again));

    // Frame N+1 still consumes its own ticket tN1 intact.
    SwapSync syncN1{};
    CHECK(table.take(1304106, &syncN1));
    CHECK(syncN1.holdWatermark == tN1 && !syncN1.fenced);
  }

  // 2. Admission-time fence capture isolates a non-hold Frame N when Frame N+1 later opens a hold.
  {
    SwapSyncTable table;
    table.record(200, 0, true, 100);
    table.record(201, 55, false, 0);

    SwapSync syncN{};
    CHECK(table.take(200, &syncN));
    CHECK(syncN.holdWatermark == 0 && syncN.fenced && syncN.fence == 100);
  }

  // 3. Failed swap_submit cancels its recorded entry without disturbing a colliding newer swapID.
  {
    SwapSyncTable table;
    table.record(17, 50, false, 0);
    table.cancel(17);
    SwapSync out{};
    CHECK(!table.take(17, &out));

    // Slot collision: swap 17 + 16 overwrote slot (17 & 15); cancel(17) must leave swap 33 intact.
    table.record(17, 50, false, 0);
    table.record(33, 60, false, 0);
    table.cancel(17);
    CHECK(!table.take(17, &out));
    CHECK(table.take(33, &out) && out.holdWatermark == 60);

    // swapID == 0 is ignored and reset() clears all entries.
    table.record(0, 99, true, 77);
    CHECK(!table.take(0, &out));
    table.record(40, 0, true, 12);
    table.reset();
    CHECK(!table.take(40, &out));
  }

  // 4. Empty sync record (holdWatermark == 0 && !fenced) is ignored and never clobbers a colliding slot.
  {
    SwapSyncTable table;
    table.record(416, 77, false, 0);
    table.record(400, 0, false, 0);   // collides on (400 & 15) == (416 & 15) == 0
    SwapSync out{};
    CHECK(!table.take(400, &out));
    CHECK(table.take(416, &out) && out.holdWatermark == 77);
  }

  // 5. HoldFenceCover handles merged older-held + newer-fenced jobs, ring-0 coverage, non-ring-0 isolation,
  //    and timeout suppression.
  {
    Job older{};
    older.kind = Job::kFull;
    older.holdWatermark = 10;
    older.fenced = false;
    older.content = 1;

    Job newer{};
    newer.kind = Job::kFull;
    newer.holdWatermark = 0;
    newer.fenced = true;
    newer.fence = 505;
    newer.content = 2;

    Slot slot;
    Job displaced;
    CHECK(offer(slot, older, &displaced) == Offer::Taken);
    CHECK(offer(slot, newer, &displaced) == Offer::Merged);
    CHECK(slot.job.holdWatermark == 10 && slot.job.fenced && slot.job.fence == 505);

    // Ring-0 fence 500 < 505 -> still needs job.fence 505 when hold retired cleanly.
    HoldFenceCover cover{};
    cover.noteWaited(0, 500);
    CHECK(cover.needsFence(slot.job, true));
    CHECK(!cover.needsFence(slot.job, false));  // hold timeout suppresses waiting on job.fence

    // Non-ring-0 fence (ring 1) >= 505 must NOT mark ring-0 job.fence 505 as covered.
    HoldFenceCover otherRing{};
    otherRing.noteWaited(1, 600);
    CHECK(otherRing.needsFence(slot.job, true));

    // Ring-0 fence >= 505 (including wraparound) covers job.fence 505.
    HoldFenceCover covered{};
    covered.noteWaited(0, 505);
    CHECK(!covered.needsFence(slot.job, true));

    // Abandoned hold (0 fences collected) still needs newer.fence 505.
    HoldFenceCover abandoned{};
    CHECK(abandoned.needsFence(slot.job, true));

    // Older fenced (500) + newer held (ring-0 505): ring-0 505 covers 500.
    Job oldFenced{};
    oldFenced.kind = Job::kFull;
    oldFenced.fenced = true;
    oldFenced.fence = 500;
    Job newHeld{};
    newHeld.kind = Job::kFull;
    newHeld.holdWatermark = 11;
    const Job mergedOldFenced = mergeJobs(oldFenced, newHeld);
    CHECK(mergedOldFenced.holdWatermark == 11 && mergedOldFenced.fenced && mergedOldFenced.fence == 500);
    HoldFenceCover coverOld{};
    coverOld.noteWaited(0, 505);
    CHECK(!coverOld.needsFence(mergedOldFenced, true));
  }
}

static void testSwapChainTimeline()
{
  using namespace gopswap;
  constexpr uint64_t kVblank120HzNs = 8333333ULL;
  const uint32_t skyLightOptions[] = {
      kSwapWaitBufferReleased,
      kSwapWaitCompleted,
      kSwapWaitAllCompleted,
      kSwapWaitForVblank,
      kSwapWaitCompleted | kSwapWaitForVblank,
      kSwapWaitAllCompleted | kSwapWaitForVblank,
      kSwapWaitNonBlocking | kSwapWaitBufferReleased,
      kSwapWaitNonBlocking | kSwapWaitCompleted,
      kSwapWaitNonBlocking | kSwapWaitAllCompleted,
      kSwapWaitNonBlocking | kSwapWaitForVblank,
      kSwapWaitNonBlocking | kSwapWaitCompleted | kSwapWaitForVblank,
  };

  // 1. Triple-buffered 120 Hz ring: finished swaps never report Busy; active swap blocks (0 = no deadline) or returns Busy.
  {
    SwapChainTimeline tl;
    uint64_t nowNs = 1000000000ULL;
    for (uint32_t frame = 1; frame <= 1200; ++frame) {
      tl.noteSubmit(frame);
      for (uint32_t opt : skyLightOptions) {
        const auto d = tl.evaluate(frame, opt, 0, tl.vblankCount, /*queueActive=*/true);
        if (opt & kSwapWaitNonBlocking)
          CHECK(d.verdict == WaitVerdict::NonBlockingBusy);
        else {
          CHECK(d.verdict == WaitVerdict::BlockForRetirement);
          CHECK(d.waitBudgetNs == 0ULL);
        }
      }
      if (frame >= 2) {
        for (uint32_t opt : skyLightOptions) {
          const auto prevDone = tl.evaluate(frame - 1, opt, 0, tl.vblankCount, /*queueActive=*/true);
          CHECK(prevDone.verdict == WaitVerdict::CompleteNow);
        }
      }
      nowNs += kVblank120HzNs;
      tl.noteVblank(frame, nowNs);
      tl.noteFinished(frame, nowNs);
      CHECK(tl.lastVblankTimestampNs == nowNs);
      CHECK(tl.vblankCount == frame);
      CHECK(tl.outstandingCount == 0u);
    }
    for (uint32_t opt : skyLightOptions)
      CHECK(tl.evaluate(1200, opt, 0, tl.vblankCount - 1, /*queueActive=*/false).verdict == WaitVerdict::CompleteNow);
  }

  // 2. Out-of-order completion: finishing a later priority swap NEVER prematurely retires earlier in-flight swaps.
  {
    SwapChainTimeline tl;
    tl.noteSubmit(10u);
    tl.noteSubmit(11u);
    tl.noteSubmit(12u);
    tl.noteSubmit(13u);
    CHECK(tl.outstandingCount == 4u);

    // Swap 12 finishes before 10 and 11 (e.g. unfenced priority/cursor swap).
    tl.noteFinished(12u, 20000ULL);
    CHECK(tl.outstandingCount == 3u);
    CHECK(tl.retired(12u));
    CHECK(!tl.retired(10u) && !tl.retired(11u) && !tl.retired(13u));
    CHECK(tl.evaluate(12u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(10u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(11u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(13u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);

    // Even if queueActive is temporarily false, outstanding[64] still blocks WaitAllCompleted until reconciled or finished.
    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, false).verdict == WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(10u, kSwapWaitCompleted, 100, 0, false).verdict == WaitVerdict::BlockForRetirement);

    // Swap 13 finishes out of order too; 10 and 11 remain busy.
    tl.noteFinished(13u, 30000ULL);
    CHECK(tl.evaluate(13u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(10u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(11u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict == WaitVerdict::NonBlockingBusy);

    // Idle reconciliation clears unseen finishes strictly on work loop and counts them in `reconciled`.
    tl.reconcileIdleQueue();
    CHECK(tl.outstandingCount == 0u && tl.reconciled == 2u);
    CHECK(tl.evaluate(10u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, false).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(11u, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, false).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(0u, kSwapWaitNonBlocking | kSwapWaitAllCompleted, 0, 0, false).verdict == WaitVerdict::CompleteNow);
  }

  // 3. Wraparound UINT32_MAX -> 1, failed swap_submit rollback, and 64-entry overflow eviction of oldest.
  {
    SwapChainTimeline tl;
    const uint32_t seq[] = {0xfffffffdu, 0xfffffffeu, 0xffffffffu, 1u, 2u, 3u};
    uint64_t ts = 1000ULL;
    for (size_t i = 0; i < 6; ++i) {
      const uint32_t prev = tl.submittedSwapID;
      const bool prevHas = tl.hasSubmitted;
      tl.noteSubmit(seq[i]);
      if (seq[i] == 2u) {
        tl.rollbackSubmit(2u, prev, prevHas);
        CHECK(tl.submittedSwapID == 1u);
        CHECK(!tl.isOutstanding(2u));
        continue;
      }
      ts += kVblank120HzNs;
      tl.noteFinished(seq[i], ts);
      CHECK(tl.evaluate(seq[i], kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    }
    CHECK(tl.evaluate(1u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, true).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(3u, kSwapWaitNonBlocking | kSwapWaitForVblank, 0, 0, false).verdict == WaitVerdict::CompleteNow);

    // Fill all 64 slots across wraparound; submitting 65th evicts the oldest (0xffffffe0u).
    SwapChainTimeline full;
    const uint32_t base = 0xffffffe0u;
    for (unsigned i = 0; i < SwapChainTimeline::kOutstanding; ++i) {
      uint32_t id = base + i;
      if (!id) id = 1u;
      full.noteSubmit(base + i == 0 ? 1u : base + i);
    }
    // Use clean monotonic IDs 1..66 for exact oldest-eviction assertion.
    full.reset();
    for (uint32_t i = 1; i <= 64u; ++i) full.noteSubmit(i);
    CHECK(full.outstandingCount == 64u && full.evicted == 0u);
    CHECK(full.isOutstanding(1u) && full.isOutstanding(64u));
    full.noteSubmit(65u);
    CHECK(full.outstandingCount == 64u && full.evicted == 1u);
    CHECK(!full.isOutstanding(1u) && full.retired(1u));
    CHECK(full.isOutstanding(2u) && full.isOutstanding(65u));
  }

  // 4. Power-state delegation, exact caller timeout ms (no 25 ms premature Success!), and WaitVerdict::TimedOut.
  {
    SwapChainTimeline tl;
    tl.noteSubmit(9u);
    tl.noteFinished(9u, 50000ULL);
    tl.noteSubmit(10u);

    for (uint32_t opt : {kSwapWaitPowerOn, kSwapWaitPowerOff,
                         kSwapWaitNonBlocking | kSwapWaitPowerOn,
                         kSwapWaitNonBlocking | kSwapWaitPowerOff}) {
      CHECK(tl.evaluate(0u, opt, 5000, 0, true).verdict == WaitVerdict::DelegatePowerState);
    }

    // Exact caller timeout in ms (e.g. 5000 ms -> 5,000,000,000 ns; 0 -> 0 = no deadline).
    const auto d5000 = tl.evaluate(10u, kSwapWaitCompleted, 5000, 0, true, /*deadlinePassed=*/false);
    CHECK(d5000.verdict == WaitVerdict::BlockForRetirement && d5000.waitBudgetNs == 5000000000ULL);
    const auto d7 = tl.evaluate(10u, kSwapWaitCompleted, 7, 0, true, /*deadlinePassed=*/false);
    CHECK(d7.verdict == WaitVerdict::BlockForRetirement && d7.waitBudgetNs == 7000000ULL);
    const auto d0 = tl.evaluate(10u, kSwapWaitCompleted, 0, 0, true, /*deadlinePassed=*/false);
    CHECK(d0.verdict == WaitVerdict::BlockForRetirement && d0.waitBudgetNs == 0ULL);

    // When deadlinePassed=true while swap 10 is still in flight, verdict MUST be TimedOut (kIOReturnTimeout), NEVER CompleteNow!
    const auto dTimeout = tl.evaluate(10u, kSwapWaitCompleted, 100, 0, true, /*deadlinePassed=*/true);
    CHECK(dTimeout.verdict == WaitVerdict::TimedOut);

    // Completed swap ignores deadlinePassed=true and returns CompleteNow immediately.
    const auto dDoneLate = tl.evaluate(9u, kSwapWaitCompleted, 100, 0, true, /*deadlinePassed=*/true);
    CHECK(dDoneLate.verdict == WaitVerdict::CompleteNow);

    // VBlank wait respects deadlinePassed=true -> TimedOut, and completes once vblank advances.
    const uint64_t entryVbl = tl.vblankCount;
    CHECK(tl.evaluate(0u, kSwapWaitForVblank, 50, entryVbl, true, false).verdict == WaitVerdict::BlockForRetirement);
    CHECK(tl.evaluate(0u, kSwapWaitForVblank, 50, entryVbl, true, true).verdict == WaitVerdict::TimedOut);
    tl.noteVblank(1, 58333333ULL);
    CHECK(tl.evaluate(0u, kSwapWaitForVblank, 50, entryVbl, false, true).verdict == WaitVerdict::CompleteNow);
  }

  // 5. Concurrent in-flight wakeup across threads (out-of-order finish of 42 does not wake waiter for 41).
  {
    SwapChainTimeline tl;
    std::mutex lock;
    std::condition_variable cv;
    bool queueActive = true;

    tl.noteVblank(100, 800000000ULL);
    tl.noteSubmit(40u);
    tl.noteFinished(40u, 800000000ULL);
    tl.noteSubmit(41u);
    tl.noteSubmit(42u);

    bool wait41Done = false;
    bool waitAllDone = false;
    std::thread waiter1([&]() {
      std::unique_lock<std::mutex> lk(lock);
      const uint64_t entryVbl = tl.vblankCount;
      while (tl.evaluate(41u, kSwapWaitCompleted | kSwapWaitForVblank, 0, entryVbl, queueActive).verdict ==
             WaitVerdict::BlockForRetirement) {
        cv.wait(lk);
      }
      wait41Done = true;
    });
    std::thread waiter2([&]() {
      std::unique_lock<std::mutex> lk(lock);
      const uint64_t entryVbl = tl.vblankCount;
      while (tl.evaluate(0u, kSwapWaitAllCompleted, 0, entryVbl, queueActive).verdict ==
             WaitVerdict::BlockForRetirement) {
        cv.wait(lk);
      }
      waitAllDone = true;
    });

    {
      std::lock_guard<std::mutex> g(lock);
      tl.noteVblank(101, 808333333ULL);
      tl.noteFinished(42u, 808333333ULL);
    }
    cv.notify_all();
    {
      std::lock_guard<std::mutex> g(lock);
      CHECK(!wait41Done && !waitAllDone);
      tl.noteVblank(102, 816666666ULL);
      tl.noteFinished(41u, 816666666ULL);
      queueActive = false;
    }
    cv.notify_all();
    waiter1.join();
    waiter2.join();
    CHECK(wait41Done && waitAllDone);
  }
}

static void testGpuFrameSurfacePixelsAndFlipRelatch()
{
  // 1. GpuFrame contract & active vs legacy fallback classification.
  CHECK(std::strcmp(kGpuFrameFunction, "muyu-gpu-frame") == 0);
  CHECK(std::strcmp(kGpuFrameFunctionAlias, "sm8750-gpu-frame") == 0);
  {
    GpuFrame f{};
    f.surfaces[0] = reinterpret_cast<const void *>(0x1000);
    f.surfaces[1] = reinterpret_cast<const void *>(0x2000);
    f.deadline = UINT64_MAX;
    f.wanted = 12345678ULL;
    f.period = 200000ULL;
    CHECK(f.surfaces[0] != nullptr && f.surfaces[1] != nullptr && f.deadline == UINT64_MAX);
  }
  {
    // Legacy MuyuGpu (muyu-gpu-turnip=0) returns kIOReturnUnsupported -> active=false, falls back cleanly.
    const auto legacy = classifyGpuFrameStatus(kIOReturnUnsupportedCode);
    CHECK(!legacy.active && legacy.retired && !legacy.covered && !legacy.answered);

    // Active TurnipMetal (muyu-gpu-turnip=1): Success, Timeout, NotReady, NotResponding.
    const auto ok = classifyGpuFrameStatus(kIOReturnSuccessCode);
    CHECK(ok.active && ok.retired && ok.covered && ok.answered);

    const auto timedOut = classifyGpuFrameStatus(kIOReturnTimeoutCode);
    CHECK(timedOut.active && !timedOut.retired && !timedOut.covered && timedOut.answered);

    constexpr int32_t kNotReady = static_cast<int32_t>(0xe00002d8u);
    const auto notReady = classifyGpuFrameStatus(kNotReady);
    CHECK(notReady.active && notReady.retired && !notReady.covered && !notReady.answered);

    constexpr int32_t kNotResponding = static_cast<int32_t>(0xe00002edu);
    const auto lost = classifyGpuFrameStatus(kNotResponding);
    CHECK(lost.active && lost.retired && !lost.covered && !lost.answered);
  }

  // 2. Deterministic SurfacePixels.h UBWC 4.0 plane-0 layout (3200x2136 CSOT O81 panel).
  {
    SurfacePlane p{};
    p.offset = 0;
    p.width = 3200;
    p.height = 2136;
    p.bytesPerRow = 12800;
    p.bytesPerElement = 4;
    p.elementPixels = 1;
    p.compressionType = SurfaceCompressionAgx;
    p.planes = 1;
    p.surfaceBytes = 32ull * 1024ull * 1024ull;

    const SurfacePixels px = surfacePixels(p);
    CHECK(px.bytesPerPixel == 4u);
    CHECK(px.flagsBytesPerRow == 256u);           // align(align(3200,16)/16, 64) = align(200,64) = 256
    CHECK(px.flagsBytes == 139264ull);            // align(256 * align(align(2136,4)/4, 16), 4096) = 256 * 544 = 139264
    CHECK(px.offset == 139264ull);                // pixels follow flags at 4 KiB-aligned boundary
    CHECK(px.bytesPerRow == 12800u);              // align(3200*4, 256) = 12800

    // surfacePixelsFlipLayout produces exact UBWC4 PianoDpuFlipRequest parameters.
    const FlipLayout fl = surfacePixelsFlipLayout(kFormatBGRALossless, p, 0, 3200, true, true);
    CHECK(fl.ubwc && fl.format == kFormatBGRA);
    CHECK(fl.offset == 139264ull && (fl.offset % 4096u) == 0u);
    CHECK(fl.metaOffset == 0ull && (fl.metaOffset % 4096u) == 0u);
    CHECK(fl.rowBytes == 12800ull && (fl.rowBytes % 256u) == 0u);
    CHECK(fl.metaRowBytes == 256u && (fl.metaRowBytes % 64u) == 0u);

    // When ubwcEnabled=false, compressed surface is NOT mislabelled as linear BGRA.
    const FlipLayout flNoUbwc = surfacePixelsFlipLayout(kFormatBGRALossless, p, 0, 3200, true, false);
    CHECK(!flNoUbwc.ubwc && flNoUbwc.format == kFormatBGRALossless);

    // Non-zero 4 KiB-aligned plane offset keeps flags at plane.offset and pixels at plane.offset + flagsBytes.
    SurfacePlane pOff = p;
    pOff.offset = 0x10000ull;
    const FlipLayout flOff = surfacePixelsFlipLayout(kFormatBGRALossless, pOff, 0, 3200, true, true);
    CHECK(flOff.ubwc && flOff.metaOffset == 0x10000ull && flOff.offset == 0x10000ull + 139264ull);

    // Uncompressed '&BGA' (compressionType == 0) resolves cleanly to linear plane-0 BGRA.
    SurfacePlane pLin = p;
    pLin.compressionType = 0;
    const FlipLayout flLin = surfacePixelsFlipLayout(kFormatBGRALossless, pLin, 0, 3200, true, true);
    CHECK(!flLin.ubwc && flLin.format == kFormatBGRA && flLin.offset == 0ull && flLin.rowBytes == 12800ull);

    // Undersized allocation falls back to plain rows (flagsBytesPerRow == 0).
    SurfacePlane pSmall = p;
    pSmall.surfaceBytes = 1024ull * 1024ull;
    CHECK(surfacePixels(pSmall).flagsBytesPerRow == 0u);
  }

  // 3. Flip-mode GopRelatch bypass (default Off in flip mode for both TurnipMetal and legacy B1b).
  {
    using namespace goprelatch;
    // CPU-copy mode: 0->Off, 1 (default)->Active, 2->MeasureOnly.
    CHECK(resolveMode(0u, /*flipMode=*/false, false, true, false) == Mode::Off);
    CHECK(resolveMode(1u, /*flipMode=*/false, false, true, false) == Mode::Active);
    CHECK(resolveMode(2u, /*flipMode=*/false, false, true, false) == Mode::MeasureOnly);

    // Flip mode (legacy B1b): default 1 -> Off! Explicit opt-in native-gop-relatch=2 -> Active.
    CHECK(resolveMode(0u, /*flipMode=*/true, false, true, false) == Mode::Off);
    CHECK(resolveMode(1u, /*flipMode=*/true, false, true, false) == Mode::Off);
    CHECK(resolveMode(2u, /*flipMode=*/true, false, true, false) == Mode::Active);

    // Flip mode + TurnipMetal GpuFrame active: ALWAYS Off (even with arg=2).
    CHECK(resolveMode(1u, /*flipMode=*/true, false, true, /*gpuFrameActive=*/true) == Mode::Off);
    CHECK(resolveMode(2u, /*flipMode=*/true, false, true, /*gpuFrameActive=*/true) == Mode::Off);

    // External display or surfaceSync=false: ALWAYS Off.
    CHECK(resolveMode(1u, false, /*external=*/true, true, false) == Mode::Off);
    CHECK(resolveMode(1u, false, false, /*surfaceSync=*/false, false) == Mode::Off);
  }

  // 4. VSync keep-alive off-delay raised to 5000 ms (600 frames @ 120 Hz).
  CHECK(kPianoDpuVsyncOffDelayMs == 5000u);
  CHECK(kPianoDpuVsyncDefaultIdleFrames == 600u);
}

static void testFrameInfo()
{
    static const char *const expected[] = {
        "Presentation_time",
        "Presentation_delta",
        "Requested_presentation",
        "Flags",
        "CA_mode",
    };
    for (unsigned i = 0; i < 5; ++i) {
        unsigned count = 0, mask = ~0u;
        char key[64];
        std::memset(key, 'x', sizeof key);
        CHECK(gopframeinfo::supported(i, &count, &key, &mask));
        CHECK(count == 5 && mask == 0);
        CHECK(!std::strcmp(key, expected[i]));
        for (unsigned j = unsigned(std::strlen(expected[i])) + 1; j < sizeof key; ++j)
            CHECK(key[j] == 0);
    }
    unsigned count = 0, mask = ~0u;
    char key[64];
    std::memset(key, 'x', sizeof key);
    CHECK(!gopframeinfo::supported(5, &count, &key, &mask));
    CHECK(count == 5 && mask == 0);
    for (unsigned j = 0; j < sizeof key; ++j)
        CHECK(key[j] == 0);
    CHECK(!gopframeinfo::supported(~0u, &count, &key, &mask));
    CHECK(count == 5 && mask == 0);
}

static void testWimgMapPolicyAndPr18AndThrottle()
{
  // WC (0x400), inhibited (0x100), and write-thru (0x200) must never downgrade to copyback or default.
  for (uint32_t mode : {kMapWriteCombineCache, kMapInhibitCache, kMapWriteThruCache}) {
    for (bool wantCached : {false, true}) {
      const SurfaceMapOptions opts = chooseSurfaceMapOptions(wantCached, mode);
      CHECK(opts.primaryCache == mode);
      CHECK(opts.primaryCache != kMapCopybackCache);
      CHECK(!opts.allowDefaultFallback);
    }
  }
  // Default-mode (0) surfaces must not force kIOMapCopybackCache (pages may carry VM_WIMG_WCOMB).
  {
    const SurfaceMapOptions opts = chooseSurfaceMapOptions(true, kMapDefaultCache);
    CHECK(opts.primaryCache == kMapDefaultCache);
    CHECK(!opts.allowDefaultFallback);
  }
  // Copyback surfaces honor kCopyCachedRead explicitly.
  {
    const SurfaceMapOptions opts = chooseSurfaceMapOptions(true, kMapCopybackCache);
    CHECK(opts.primaryCache == kMapCopybackCache);
    CHECK(opts.allowDefaultFallback);
    const SurfaceMapOptions inner = chooseSurfaceMapOptions(true, kMapCopybackInnerCache);
    CHECK(inner.primaryCache == kMapCopybackCache);
    CHECK(inner.allowDefaultFallback);
    const SurfaceMapOptions uncached = chooseSurfaceMapOptions(false, kMapCopybackCache);
    CHECK(uncached.primaryCache == kMapCopybackCache);
  }
  // mapOptionsMayBeCached (shared by surfaceBytes and shotRead).
  CHECK(mapOptionsMayBeCached(kMapDefaultCache));
  CHECK(mapOptionsMayBeCached(kMapWriteThruCache));
  CHECK(mapOptionsMayBeCached(kMapCopybackCache));
  CHECK(mapOptionsMayBeCached(kMapCopybackInnerCache));
  CHECK(!mapOptionsMayBeCached(kMapInhibitCache));
  CHECK(!mapOptionsMayBeCached(kMapWriteCombineCache));
  // With extra non-cache option bits set (e.g. kIOMapAnywhere | kIOMapReadOnly = 0x1001).
  CHECK(mapOptionsMayBeCached(0x1001u | kMapDefaultCache));
  CHECK(mapOptionsMayBeCached(0x1001u | kMapCopybackCache));
  CHECK(!mapOptionsMayBeCached(0x1001u | kMapWriteCombineCache));
  CHECK(!mapOptionsMayBeCached(0x1001u | kMapInhibitCache));

  // GopFramebuffer PR #18 (53f49cd, BSD-2-Clause-Patent): protection_bits() advertises 0.
  CHECK(kProtectionBits == 0u);

  // Hot-path setProperty() throttle: first frame immediate, then once per interval.
  constexpr uint64_t kOneSec = 24000000ull;
  CHECK(shouldPublishFrameProperty(1, 100, 0, kOneSec));
  CHECK(!shouldPublishFrameProperty(2, 100 + kOneSec / 120, 100, kOneSec));
  CHECK(!shouldPublishFrameProperty(120, 100 + kOneSec - 1, 100, kOneSec));
  CHECK(shouldPublishFrameProperty(121, 100 + kOneSec, 100, kOneSec));
  CHECK(!shouldPublishFrameProperty(122, 50, 100, kOneSec));  // clock guard
  CHECK(!shouldPublishFrameProperty(2, 100 + kOneSec, 0, 0)); // disabled interval
}

static void testEarlyDone()
{
  constexpr uint64_t kMs = 1000000ull;
  constexpr uint64_t kPeriod = 8333333ull;   // 120 Hz
  constexpr uint64_t kHold = 500ull * kMs;

  // Mode 0 (default): off, never active, still records read-only arrival & late histograms.
  gopearly::State s;
  s.init(gopearly::kModeOff, kPeriod, kHold, kMs);
  CHECK(s.mode == gopearly::kModeOff && !s.active(0));
  s.onTick(100 * kMs, true, false);   // missed tick
  CHECK(s.onArrival(103 * kMs, true)); // 3 ms late -> bin arr[1], lat[1]
  CHECK(s.late == 1 && s.arrivals == 1 && s.engages == 0 && !s.active(103 * kMs));
  CHECK(s.arr[1] == 1 && s.lat[1] == 1);
  // Second arrival before next tick must NOT double-count late frame.
  CHECK(!s.onArrival(105 * kMs, true));
  CHECK(s.late == 1 && s.arrivals == 2 && s.arr[2] == 1);
  // Non-alone arrival increments ahead only.
  CHECK(!s.onArrival(106 * kMs, false));
  CHECK(s.ahead == 1 && s.arrivals == 2);

  // Mode 1 (always): always active.
  s.setMode(gopearly::kModeAlways);
  CHECK(s.active(0) && s.active(10000 * kMs));
  s.completed();
  CHECK(s.early == 1 && s.totalEarly == 1);

  // Mode 2 (adaptive): inactive until late frame, engages for hold duration, then expires.
  s.init(gopearly::kModeAdaptive, kPeriod, kHold, kMs);
  CHECK(!s.active(10 * kMs));
  s.onTick(20 * kMs, true, false);
  CHECK(s.onArrival(21 * kMs, true));   // 1 ms late -> bin arr[0], lat[0]
  CHECK(s.engages == 1 && s.active(21 * kMs) && s.active(520 * kMs));
  CHECK(!s.active(521 * kMs));
  // Window rollover preserves totals while clearing current window.
  s.nextWindow();
  CHECK(s.arrivals == 0 && s.late == 0 && s.totalArrivals == 1 && s.totalLate == 1);
  // resetTiming clears engagement without touching cumulative totals.
  s.resetTiming();
  CHECK(!s.active(21 * kMs) && s.totalEngages == 1);
  // Summary formatting fits safely inside 256-byte sysctl buffer.
  char buf[256];
  const int n = s.formatSummary(buf, sizeof buf, 100 * kMs, true);
  CHECK(n > 0 && size_t(n) < sizeof buf);
  CHECK(std::strstr(buf, "mode=2 on=0") != nullptr);
  CHECK(std::strstr(buf, "late=1 eng=1 arrivals=1") != nullptr);
}

static void testDisplaySyncZ31()
{
  // 1. CPU composition skipped: slot guard + holdSlot + bounded BootBackRetry with pending==true state machine.
  {
    using namespace gopcompose;
    CHECK(unsafeComposeAction(false, true, false) == UnsafeComposeAction::skipKeepState);
    CHECK(unsafeComposeAction(false, true, true) == UnsafeComposeAction::skipKeepState);
    CHECK(unsafeComposeAction(true, false, true) == UnsafeComposeAction::skipKeepState);
    CHECK(unsafeComposeAction(true, true, false) == UnsafeComposeAction::skipKeepState);
    CHECK(unsafeComposeAction(true, true, true) == UnsafeComposeAction::bootBackAndSkip);

    CHECK(!shouldHoldSwapSlot(true, true, true, true));
    CHECK(shouldHoldSwapSlot(true, true, true, false));
    CHECK(!shouldHoldSwapSlot(true, false, true, false));
    CHECK(!shouldHoldSwapSlot(false, true, true, false));

    // Simulate full pending==true lifecycle: swap admitted -> boot-back fails -> held across VBL ticks -> recovers.
    Pipeline pipe{};
    Slot slot{};
    Busy busy{};
    BootBackRetry retry{};
    LayerChange change{};
    const void *surfA = reinterpret_cast<const void *>(0x1000);
    const void *surfB = reinterpret_cast<const void *>(0x2000);
    SwapLayers swapA{};
    swapA.mask = 1u;
    swapA.surface[0] = surfA;
    Job jobA = pipe.swapJob(swapA, false, 0, true, &change);
    Admission admA = admitSwap(slot, busy, jobA, change, kDeferAlways);
    CHECK(admA.waitSerial == jobA.serial);
    Job taken{};
    CHECK(takeJob(slot, busy, &taken));
    uint64_t done = 0;
    CHECK(finishJob(busy, &done, admA.waitSerial, false));
    pipe.swapDone(true);

    // Swap B replaces live flipped surfA; boot-back fails -> holdSlot=true keeps pipe.pending==true and done unchanged.
    SwapLayers swapB{};
    swapB.mask = 1u;
    swapB.surface[0] = surfB;
    Job jobB = pipe.swapJob(swapB, false, 0, true, &change);
    Admission admB = admitSwap(slot, busy, jobB, change, kDeferAlways);
    pipe.pending = true;
    pipe.waitSerial = admB.waitSerial;
    CHECK(takeJob(slot, busy, &taken));
    const uint64_t prevDone = done;
    CHECK(!finishJob(busy, &done, pipe.waitSerial, true));
    CHECK(busy.serial == 0);
    CHECK(done == prevDone);
    retry.arm(taken.serial);
    CHECK(retry.active && pipe.pending);
    // While held, pipe.refreshJob() / retryJob() stay blocked so nothing corrupts surfA.
    Job dummy{};
    CHECK(!pipe.refreshJob(&dummy));
    CHECK(!pipe.retryJob(true, &dummy));

    // Two failed VBL retry ticks keep slot pinned.
    uint64_t relSerial = 0;
    bool exhausted = false;
    CHECK(!retry.onAttempt(false, &relSerial, &exhausted, 4));
    CHECK(retry.active && !exhausted && relSerial == 0);
    CHECK(!retry.onAttempt(false, &relSerial, &exhausted, 4));
    CHECK(retry.active && !exhausted && relSerial == 0);
    // Third retry succeeds -> releases held serial and clears pending.
    CHECK(retry.onAttempt(true, &relSerial, &exhausted, 4));
    CHECK(!retry.active && !exhausted && relSerial == jobB.serial);
    done = relSerial;
    CHECK(done >= pipe.waitSerial);
    pipe.swapDone(false);
    CHECK(!pipe.pending);

    // Bounded exhaustion: if boot-back fails maxAttempts times, retry releases slot to prevent permanent deadlock.
    retry.arm(99);
    for (uint32_t i = 0; i < 3; ++i) {
      CHECK(!retry.onAttempt(false, &relSerial, &exhausted, 4));
      CHECK(retry.active && !exhausted);
    }
    CHECK(retry.onAttempt(false, &relSerial, &exhausted, 4));
    CHECK(!retry.active && exhausted && relSerial == 99);
  }

  // 2. Honest 8-bit ColorModes: HDR advertisement defaults OFF (0), explicit boot-arg =1|=2 opts in,
  //    and transient PCC error classification never caches NotReady/Busy/Offline.
  {
    CHECK(gopcolor::kDefaultHdrEnabled == 0);
    CHECK(!gopcolor::hdrEnabled(0));
    CHECK(gopcolor::hdrEnabled(1));
    CHECK(gopcolor::hdrEnabled(2));
    CHECK(gopcolor::isTransientPccError(static_cast<int32_t>(0xe00002d8u)));   // kIOReturnNotReady
    CHECK(gopcolor::isTransientPccError(static_cast<int32_t>(0xe00002d5u)));   // kIOReturnBusy
    CHECK(gopcolor::isTransientPccError(static_cast<int32_t>(0xe00002d7u)));   // kIOReturnOffline
    CHECK(!gopcolor::isTransientPccError(0));
    CHECK(!gopcolor::isTransientPccError(static_cast<int32_t>(0xe00002c7u)));  // kIOReturnUnsupported
    CHECK(!gopcolor::isTransientPccError(static_cast<int32_t>(0xe00002c2u)));  // kIOReturnBadArgument
  }

  // 3. timedHeld two-phase wait aligned to next hw VSync edge (bounded, overflow-safe, full-period fallback).
  {
    const uint64_t period = 8333;   // ~120 Hz in us-scaled units
    const uint64_t minW = 500;
    const uint64_t maxW = 16000;
    // Phase 1: anchor fresh (2000 into frame) -> waits until exact next edge (anchor + period).
    const uint64_t anchor = 100000;
    CHECK(goprefresh::timedHeldDeadlineAbs(anchor + 2000, anchor, period, minW, maxW) == anchor + period);
    // Anchor 3 periods ago -> aligns to anchor + 4*period.
    CHECK(goprefresh::timedHeldDeadlineAbs(anchor + 3 * period + 1500, anchor, period, minW, maxW) == anchor + 4 * period);
    // Exact 16-period boundary stays aligned; 16*period + 1 falls back to full period.
    CHECK(goprefresh::timedHeldDeadlineAbs(anchor + 16 * period, anchor, period, minW, maxW) == anchor + 17 * period);
    CHECK(goprefresh::timedHeldDeadlineAbs(anchor + 16 * period + 1, anchor, period, minW, maxW) == anchor + 16 * period + 1 + period);
    // Tiny remainder (< minW) clamps up to minW to prevent busy spinning.
    CHECK(goprefresh::timedHeldDeadlineAbs(anchor + period - 100, anchor, period, minW, maxW) == anchor + period - 100 + minW);
    // Phase 2: no hw VSync anchor -> waits one full period (NOT period/2).
    CHECK(goprefresh::timedHeldDeadlineAbs(anchor + 2000, 0, period, minW, maxW) == anchor + 2000 + period);
    // Stale anchor (> 16 periods old) -> falls back to one full period.
    CHECK(goprefresh::timedHeldDeadlineAbs(anchor + 20 * period, anchor, period, minW, maxW) == anchor + 20 * period + period);
    // Huge period clamps to maxW without overflowing 16 * periodAbs.
    const uint64_t hugePeriod = UINT64_MAX / 2;
    CHECK(goprefresh::timedHeldDeadlineAbs(anchor + hugePeriod, anchor, hugePeriod, minW, maxW) == anchor + hugePeriod + maxW);
  }

  // 4. planSwapColorMatrix(): 27.3 ABI-2 offset checks + identity noop when PCC inactive + forward when active.
  {
    using gopcolor::SwapColorMatrixAction;
    uint64_t raw[9]{};
    // Null defaults to identity -> noopIdentity without PCC, forwardToPcc with PCC.
    CHECK(gopcolor::planSwapColorMatrix(nullptr, true, false, 0, 0, raw) == SwapColorMatrixAction::noopIdentity);
    CHECK(gopcolor::shape(raw) == gopcolor::Shape::identity);
    CHECK(gopcolor::planSwapColorMatrix(nullptr, true, true, 0, 0, raw) == SwapColorMatrixAction::forwardToPcc);
    // Invalid function or non-zero arg rejected without PCC.
    CHECK(gopcolor::planSwapColorMatrix(nullptr, true, false, gopcolor::kSwapColorFunctions, 0, raw) == SwapColorMatrixAction::unsupported);
    CHECK(gopcolor::planSwapColorMatrix(nullptr, true, false, 0, 1, raw) == SwapColorMatrixAction::unsupported);
    // 120-byte ABI-2 matrix with zero offsets + identity 3x3 at +24.
    uint8_t abi2[120]{};
    const uint64_t id[9] = {1ull << 32, 0, 0, 0, 1ull << 32, 0, 0, 0, 1ull << 32};
    std::memcpy(abi2 + 24, id, sizeof(id));
    CHECK(gopcolor::planSwapColorMatrix(abi2, true, false, 0, 0, raw) == SwapColorMatrixAction::noopIdentity);
    // Non-zero pre_offset rejected even with PCC active.
    uint64_t one = 1;
    std::memcpy(abi2, &one, sizeof(one));
    CHECK(gopcolor::planSwapColorMatrix(abi2, true, true, 0, 0, raw) == SwapColorMatrixAction::unsupported);
    // Non-zero post_offset rejected even with PCC active.
    std::memset(abi2, 0, 24);
    std::memcpy(abi2 + 96, &one, sizeof(one));
    CHECK(gopcolor::planSwapColorMatrix(abi2, true, true, 0, 0, raw) == SwapColorMatrixAction::unsupported);
    // Non-identity matrix rejected without PCC, forwarded with PCC.
    std::memset(abi2 + 96, 0, 24);
    const uint64_t half = 1ull << 31;
    std::memcpy(abi2 + 24, &half, sizeof(half));
    CHECK(gopcolor::planSwapColorMatrix(abi2, true, false, 0, 0, raw) == SwapColorMatrixAction::unsupported);
    CHECK(gopcolor::planSwapColorMatrix(abi2, true, true, 0, 0, raw) == SwapColorMatrixAction::forwardToPcc);
    CHECK(raw[0] == half && raw[4] == (1ull << 32) && raw[8] == (1ull << 32));
  }
}

static void testZ33UbwcGuardInFlightAndVblHysteresis()
{
  // 1. hasGpuUbwcCompanion gate must never short-circuit when gOpd2404DpuUbwcScanout == 0.
  CHECK(shouldQueryGpuUbwcCompanion(true, true, 0));
  CHECK(shouldQueryGpuUbwcCompanion(true, true, -1));
  CHECK(shouldQueryGpuUbwcCompanion(true, true, 1));
  CHECK(!shouldQueryGpuUbwcCompanion(false, true, 1));
  CHECK(!shouldQueryGpuUbwcCompanion(true, false, 1));
  // Registered UBWC surface must still refuse CPU linear copy even when scanout sysctl is 0.
  const bool companionFound = shouldQueryGpuUbwcCompanion(true, true, 0) && true;
  CHECK(!cpuComposeBaseSafe(true, false, false, cpuReadableBaseLayout(kFormatBGRA, 1, companionFound)));
  // Transient UBWC rejection that kept previous safe flipped surface skips bootBack.
  CHECK(unsafeComposeAction(true, true, true, true) == UnsafeComposeAction::skipKeepState);
  CHECK(unsafeComposeAction(true, true, true, false) == UnsafeComposeAction::bootBackAndSkip);

  // 2. 16-entry InFlight queue: FIFO order, wrap-around, full guard, lastSerial.
  struct FakeSwap { uint32_t tag; };
  FakeSwap swaps[20];
  for (uint32_t i = 0; i < 20; ++i) swaps[i].tag = i + 1;
  InFlight<FakeSwap, 16> q;
  CHECK(q.empty() && !q.full() && q.lastSerial() == 0);
  for (uint32_t i = 0; i < 16; ++i)
    CHECK(q.push({&swaps[i], swaps[i].tag, uint64_t(i + 1) * 10, uint64_t(i)}));
  CHECK(q.full() && !q.empty() && q.lastSerial() == 160);
  CHECK(!q.push({&swaps[16], 17, 170, 16}));
  InFlight<FakeSwap, 16>::Entry out{};
  CHECK(!q.popDone(9, &out));
  CHECK(q.popDone(25, &out) && out.id == 1 && out.serial == 10 && out.swap == &swaps[0]);
  CHECK(q.popDone(25, &out) && out.id == 2 && out.serial == 20 && out.swap == &swaps[1]);
  CHECK(!q.popDone(25, &out));
  // Push 2 more to exercise ring wrap-around.
  CHECK(q.push({&swaps[16], 17, 170, 16}));
  CHECK(q.push({&swaps[17], 18, 180, 17}));
  CHECK(q.full() && q.lastSerial() == 180);
  uint32_t popped = 2;
  while (q.popDone(180, &out)) {
    ++popped;
    CHECK(out.id == popped);
  }
  CHECK(popped == 18 && q.empty() && q.lastSerial() == 0);

  // 3. VblIdleHysteresis: suppress idleStopped flapping across 1-3 frame empty-queue gaps.
  goprefresh::VblIdleHysteresis h;
  CHECK(!h.idle && h.idleGraceLeft == goprefresh::kVblIdleGraceFrames);
  // 3 consecutive idle gaps interrupted by active work must never fire an idle edge.
  for (int burst = 0; burst < 10; ++burst) {
    CHECK(!h.update(true, false));
    CHECK(!h.update(true, false));
    CHECK(!h.update(true, false));
    CHECK(!h.idle);
    CHECK(!h.update(false, true));  // next scroll frame arrives
    CHECK(!h.idle && h.idleGraceLeft == goprefresh::kVblIdleGraceFrames);
  }
  // True idle: 3 grace ticks stay awake, 4th fires exactly one edge, subsequent stay debounced.
  CHECK(!h.update(true, false) && !h.idle);
  CHECK(!h.update(true, false) && !h.idle);
  CHECK(!h.update(true, false) && !h.idle);
  CHECK(h.update(true, false) && h.idle);
  CHECK(!h.update(true, false) && h.idle);
  CHECK(!h.update(false, true) && !h.idle);
  h.reset();
  CHECK(!h.idle && h.idleGraceLeft == goprefresh::kVblIdleGraceFrames);
}

static void testZ53DefaultsAndAsyncCursorOvertake()
{
  // 1. fVrrMinHz=0 default when piano-dpu-idle-refresh=0 (B6) & fStatusLog=0 default (C4) & ModeBlock (B18).
  CHECK(goprefresh::defaultVrrMinHz(false, 0u) == 0u);
  CHECK(goprefresh::defaultVrrMinHz(false, 1u) == 60u);
  CHECK(goprefresh::defaultVrrMinHz(false, 2u) == 30u);
  CHECK(goprefresh::defaultVrrMinHz(true, 1u) == 0u);
  CHECK(goprefresh::kDefaultStatusLog == 0u);
  CHECK(goprefresh::kModeBlock == 0x41u && sizeof(goprefresh::ModeBlock) == 44u);

  uint64_t words[goprefresh::kWords] = {};
  const uint32_t defMin = goprefresh::defaultVrrMinHz(false, 0u);
  CHECK(!(defMin >= 24u && defMin < 120u));
  CHECK(goprefresh::fixedAttributes(120u, [](uint64_t ns) { return ns; }, words));
  CHECK(words[goprefresh::kMinFixed] == words[goprefresh::kMaxFixed] && words[goprefresh::kStepFixed] == 0u);

  // 2. erhai PR #571 async cursor overtake: pure Layer-1 moves overtake slow Layer-0 GPU frames,
  //    while ordered (Layer 0 + Layer 1, or show/hide Layer 1) swaps stay strictly ordered.
  int sBase0 = 1, sBase1 = 2, sCur0 = 10, sCur1 = 11;
  gopcompose::Pipeline pipe;
  gopcompose::Slot slot;
  gopcompose::Busy busy;
  gopcompose::InFlight<int, 16> flight;
  gopcompose::LayerChange ch{};

  // Initial swap shows base0 + cur0 together -> ordered = true.
  gopcompose::SwapLayers sw1{};
  sw1.mask = 3u;
  sw1.surface[0] = &sBase0;
  sw1.surface[1] = &sCur0;
  sw1.cursor.destination.x = 100; sw1.cursor.destination.y = 100;
  gopcompose::Job j1 = pipe.swapJob(sw1, false, 0, true, &ch);
  CHECK(j1.ordered && j1.kind == gopcompose::Job::kFull);

  // Frame 2 updates base1 alone (slow GPU frame) -> ordered = false.
  gopcompose::SwapLayers sw2{};
  sw2.mask = 1u;
  sw2.surface[0] = &sBase1;
  gopcompose::Job j2 = pipe.swapJob(sw2, true, 10, true, &ch);
  CHECK(!j2.ordered && j2.kind == gopcompose::Job::kFull);
  gopcompose::Job disp{};
  CHECK(gopcompose::offer(slot, j2, &disp) == gopcompose::Offer::Taken);
  int req2 = 2, req3 = 3, req4 = 4;
  CHECK(flight.push({&req2, 2, j2.serial, 100, false}));
  gopcompose::Job active{};
  CHECK(gopcompose::takeJob(slot, busy, &active));

  // Cursor move while j2 waits on GPU: layer 1 only, stays visible -> ordered = false, cursor overtake eligible!
  gopcompose::SwapLayers sw3{};
  sw3.mask = 2u;
  sw3.surface[1] = &sCur1;
  sw3.cursor.destination.x = 1590; sw3.cursor.destination.y = 400;
  gopcompose::Job j3 = pipe.swapJob(sw3, false, 0, true, &ch);
  CHECK(!j3.ordered && j3.kind == gopcompose::Job::kCursor);
  CHECK(gopcompose::offer(slot, j3, &disp) == gopcompose::Offer::Taken);
  CHECK(flight.push({&req3, 3, j3.serial, 110, true}));

  const gopcompose::CursorTaken taken = gopcompose::takeCursor(slot, busy, active);
  CHECK(taken.show && !taken.shared && taken.dropped.overlay == &sCur0);
  CHECK(active.overlay == &sCur1 && active.cursor.destination.x == 1590 && active.cursor.destination.y == 400);
  CHECK(active.cursorContent == j3.content && active.newestContent() == j3.content);
  CHECK(!slot.busy && busy.cursor == j3.serial);

  // Async cursor swap completes BEFORE slower j2!
  gopcompose::InFlight<int, 16>::Entry popped{};
  CHECK(flight.popDone(/*done=*/j1.serial, /*cursorShown=*/busy.cursor, &popped));
  CHECK(popped.id == 3u && popped.cursor);
  // j2 still waits until done >= j2.serial.
  CHECK(!flight.popDone(j1.serial, busy.cursor, &popped));

  // Hiding cursor is ordered (must wait for frame) and takeCursor refuses to overtake!
  gopcompose::SwapLayers sw4{};
  sw4.mask = 2u;
  sw4.surface[1] = nullptr;
  gopcompose::Job j4 = pipe.swapJob(sw4, false, 0, true, &ch);
  CHECK(j4.ordered && j4.kind == gopcompose::Job::kCursor);
  CHECK(gopcompose::offer(slot, j4, &disp) == gopcompose::Offer::Taken);
  CHECK(flight.push({&req4, 4, j4.serial, 120, false}));
  active.overlayChanged = false;
  const gopcompose::CursorTaken blocked = gopcompose::takeCursor(slot, busy, active);
  CHECK(!blocked.show && slot.busy);
}

static void testWaveS1DisplayGopFixes()
{
  // P0-1: SwapInfo::words[0] Presentation_time abs -> continuous conversion across sleep/wake.
  {
    using gopswap::absToContinuous;
    CHECK(absToContinuous(0ULL, 1000ULL, 5000ULL) == 0ULL);
    // Pre-sleep (nowCont == nowAbs): identity.
    CHECK(absToContinuous(1000000ULL, 1000200ULL, 1000200ULL) == 1000000ULL);
    // Defensive nowCont < nowAbs: unchanged.
    CHECK(absToContinuous(1000000ULL, 1000200ULL, 1000100ULL) == 1000000ULL);
    // Post-sleep (1 hour sleep @ 24 MHz = 86,400,000,000 ticks): presentation - requested stays invariant.
    constexpr uint64_t kSleepTicks = 3600ULL * 24000000ULL;
    const uint64_t nowAbs = 500000000ULL;
    const uint64_t nowCont = nowAbs + kSleepTicks;
    const uint64_t reportAbs = nowAbs - 2000ULL;
    const uint64_t requestedCont = reportAbs + kSleepTicks + 500ULL;
    const uint64_t reportCont = absToContinuous(reportAbs, nowAbs, nowCont);
    CHECK(reportCont == reportAbs + kSleepTicks);
    CHECK(requestedCont - reportCont == 500ULL);
    // Overflow saturation.
    CHECK(absToContinuous(UINT64_MAX - 10ULL, 100ULL, 200ULL) == UINT64_MAX);
  }

  // P0-2: shouldCursorOnlyReuse fixes dead `!base` check in runJob() on active desktop cursor swaps.
  {
    int sBase = 1, sBase2 = 2, sCur = 3;
    Pipeline pipe{};
    LayerChange ch{};
    SwapLayers swFull{};
    swFull.mask = 1u;
    swFull.surface[0] = &sBase;
    const Job jFull = pipe.swapJob(swFull, false, 0, true, &ch);
    CHECK(jFull.kind == Job::kFull && jFull.base == &sBase && jFull.baseSerial == jFull.serial);
    CHECK(!shouldCursorOnlyReuse(false, jFull, &sBase, &sBase));

    SwapLayers swCur{};
    swCur.mask = 2u;
    swCur.surface[1] = &sCur;
    swCur.cursor.destination = {200, 300, 64, 64};
    const Job jCur = pipe.swapJob(swCur, false, 0, true, &ch);
    // snapshot() populates jCur.base == &sBase (non-null), so the old `!base` predicate was always false.
    CHECK(jCur.kind == Job::kCursor && jCur.base == &sBase && jCur.baseSerial == 0);
    CHECK(shouldCursorOnlyReuse(false, jCur, &sBase, &sBase));
    CHECK(!shouldCursorOnlyReuse(/*modeChanged=*/true, jCur, &sBase, &sBase));
    CHECK(!shouldCursorOnlyReuse(false, jCur, &sBase, &sBase2));
    CHECK(!shouldCursorOnlyReuse(false, jCur, nullptr, nullptr));
    Job jCurRefresh = jCur;
    jCurRefresh.refresh = true;
    CHECK(!shouldCursorOnlyReuse(false, jCurRefresh, &sBase, &sBase));

    // Merging kCursor on top of kFull preserves kFull's baseSerial; merging kFull advances it.
    const Job mergedCur = mergeJobs(jFull, jCur);
    CHECK(mergedCur.kind == Job::kFull && mergedCur.baseSerial == jFull.serial);
    SwapLayers swFull2{};
    swFull2.mask = 1u;
    swFull2.surface[0] = &sBase2;
    const Job jFull2 = pipe.swapJob(swFull2, false, 0, true, &ch);
    const Job mergedFull = mergeJobs(jFull, jFull2);
    CHECK(mergedFull.baseSerial == jFull2.serial);
  }

  // P0-3: Verdict::Unfinished on GPU timeout for both TurnipMetal GpuFrame and DisplayHold paths.
  {
    int sBase = 1;
    Pipeline pipe{};
    LayerChange ch{};
    SwapLayers sw{};
    sw.mask = 1u;
    sw.surface[0] = &sBase;

    // GpuFrame path: swapJob creates job with fenced=false, fence=0.
    // Timeout with fence==0 STILL marks tracedFenced=true -> syncJobFence sets job.fenced=true -> Verdict::Unfinished!
    Job jGpu0 = pipe.swapJob(sw, false, 0, true, &ch);
    CHECK(!jGpu0.fenced && jGpu0.fence == 0);
    const auto to = classifyGpuFrameStatus(kIOReturnTimeoutCode);
    const bool tracedFenced0 = !to.retired || (0u != 0u);
    HoldFenceCover::syncJobFence(jGpu0, tracedFenced0, 0u);
    CHECK(jGpu0.fenced && jGpu0.fence == 0u);
    CHECK(verdict(jGpu0, to.retired, kRefreshUncovered, to.covered, false) == Verdict::Unfinished);
    CHECK(verdict(jGpu0, /*retired=*/true, kRefreshUncovered, true, true) == Verdict::Draw);

    // GpuFrame timeout with non-zero fence=77 records both fenced=true and fence=77.
    Job jGpu77 = pipe.swapJob(sw, false, 0, true, &ch);
    HoldFenceCover::syncJobFence(jGpu77, true, 77u);
    CHECK(jGpu77.fenced && jGpu77.fence == 77u);
    CHECK(verdict(jGpu77, false, kRefreshUncovered, false, false) == Verdict::Unfinished);
    // syncJobFence does not regress an existing newer fence.
    HoldFenceCover::syncJobFence(jGpu77, true, 70u);
    CHECK(jGpu77.fence == 77u);
    HoldFenceCover::syncJobFence(jGpu77, true, 80u);
    CHECK(jGpu77.fence == 80u);

    // Legacy DisplayHold path: job.fenced == false, job.holdWatermark != 0 -> Verdict::Unfinished on timeout!
    Job jHold = pipe.swapJob(sw, false, 0, true, &ch);
    jHold.holdWatermark = 123u;
    CHECK(!jHold.fenced);
    CHECK(verdict(jHold, /*retired=*/false, kRefreshUncovered, false, false) == Verdict::Unfinished);
    CHECK(verdict(jHold, /*retired=*/true, kRefreshUncovered, true, true) == Verdict::Draw);
  }

  // P0-4: waitGpuFrame() bounded fGpuFenceWaitMs loop + firstWait VSync-steal fix.
  {
    using goprefresh::GpuFrameWaitStep;
    using goprefresh::planGpuFrameWaitStep;
    constexpr uint64_t kPeriod = 200000ULL;      // 8.333 ms @ 24 MHz
    constexpr uint64_t kFlush = 24000ULL;        // 1.000 ms @ 24 MHz
    constexpr uint64_t kGuard = 48000000ULL;     // 2000 ms @ 24 MHz
    const uint64_t v0 = 10000000ULL;
    const uint64_t start = v0 + 24000ULL;        // 1 ms into frame
    const uint64_t hardDeadline = start + kGuard;

    // firstWait waits to the full V1 edge (no 500 us early steal) and does NOT allow showCursor on timeout.
    const GpuFrameWaitStep s1 = planGpuFrameWaitStep(start, v0, kPeriod, kFlush, hardDeadline, /*firstWait=*/true);
    CHECK(!s1.expired && s1.deadlineAbs == v0 + kPeriod && !s1.allowCursorAfterTimeout);

    // After firstWait misses V1, subsequent wait wakes at V2 - flushAbs with allowCursorAfterTimeout=true.
    const uint64_t atV1 = v0 + kPeriod;
    const GpuFrameWaitStep s2 = planGpuFrameWaitStep(atV1, v0, kPeriod, kFlush, hardDeadline, /*firstWait=*/false);
    CHECK(!s2.expired && s2.deadlineAbs == v0 + 2 * kPeriod - kFlush && s2.allowCursorAfterTimeout);

    // Simulate a permanently wedged GPU returning kIOReturnTimeout on every step: MUST terminate at hardDeadline.
    uint64_t simNow = start;
    bool firstWait = true;
    unsigned iters = 0, cursorPushes = 0;
    while (iters < 1000u) {
      const GpuFrameWaitStep st = planGpuFrameWaitStep(simNow, v0, kPeriod, kFlush, hardDeadline, firstWait);
      if (st.expired)
        break;
      ++iters;
      simNow = st.deadlineAbs;   // simulated timeout at step deadline
      if (simNow >= hardDeadline)
        break;
      if (firstWait) {
        firstWait = false;
        continue;
      }
      if (st.allowCursorAfterTimeout) {
        ++cursorPushes;
        simNow += kFlush;        // simulated cursor waitLatch() completing at VSync
      }
    }
    CHECK(simNow >= hardDeadline);
    CHECK(iters > 10u && iters < 300u);   // ~240 frames @ 120 Hz, strictly bounded (never infinite!)
    CHECK(cursorPushes > 0u);

    // Final step clamped to hardDeadline disables cursor push and expired triggers once waitNow >= hardDeadline.
    const GpuFrameWaitStep last = planGpuFrameWaitStep(hardDeadline - 5000ULL, v0, kPeriod, kFlush, hardDeadline, false);
    CHECK(!last.expired && last.deadlineAbs == hardDeadline && !last.allowCursorAfterTimeout);
    const GpuFrameWaitStep over = planGpuFrameWaitStep(hardDeadline, v0, kPeriod, kFlush, hardDeadline, false);
    CHECK(over.expired && !over.allowCursorAfterTimeout);
  }

  // P0-5: SwapChainTimeline deferRelbuf + planRelbufDispatch preserving outstanding[64] and TimedOut.
  {
    using namespace gopswap;
    SwapChainTimeline tl;
    tl.setDeferRelbuf(true);
    tl.noteSubmit(10u);
    tl.noteFinished(10u, 100000ULL);
    tl.setActiveScanout(10u);

    // Active scanout swap 10 blocks buffer-release (mode 0) but allows completion query (mode 1).
    CHECK(tl.evaluate(10u, kSwapWaitBufferReleased, 50, 0, false).verdict == WaitVerdict::BlockForRetirement);
    CHECK(tl.evaluate(10u, kSwapWaitNonBlocking | kSwapWaitBufferReleased, 0, 0, false).verdict == WaitVerdict::NonBlockingBusy);
    CHECK(tl.evaluate(10u, kSwapWaitBufferReleased, 50, 0, false, /*deadlinePassed=*/true).verdict == WaitVerdict::TimedOut);
    CHECK(tl.evaluate(10u, kSwapWaitCompleted, 50, 0, false).verdict == WaitVerdict::CompleteNow);

    // Next flip (11) latches -> 10 becomes CompleteNow for mode 0, 11 becomes held on scanout.
    tl.noteSubmit(11u);
    tl.noteFinished(11u, 108333ULL);
    tl.setActiveScanout(11u);
    CHECK(tl.evaluate(10u, kSwapWaitBufferReleased, 50, 0, false).verdict == WaitVerdict::CompleteNow);
    CHECK(tl.evaluate(11u, kSwapWaitBufferReleased, 50, 0, false).verdict == WaitVerdict::BlockForRetirement);

    // Disabling deferRelbuf immediately releases active scanout swap 11.
    tl.setDeferRelbuf(false);
    CHECK(tl.evaluate(11u, kSwapWaitBufferReleased, 50, 0, false).verdict == WaitVerdict::CompleteNow);

    // planRelbufDispatch state machine: flip #10 -> flip #11 -> cursor #12 -> boot-back #13 -> disable.
    uint32_t scanout = 0;
    auto a10 = planRelbufDispatch(/*defer=*/true, /*flipLatched=*/true, /*bootBacked=*/false, /*dropped=*/false, 10u, scanout);
    CHECK(scanout == 10u && a10.releasePrevSwapID == 0u && !a10.releaseCurrentSwap);
    auto a11 = planRelbufDispatch(true, true, false, false, 11u, scanout);
    CHECK(scanout == 11u && a11.releasePrevSwapID == 10u && !a11.releaseCurrentSwap);
    // Pure cursor move #12 keeps #11 protected on scanout and releases #12 immediately.
    auto a12 = planRelbufDispatch(true, false, false, false, 12u, scanout);
    CHECK(scanout == 11u && a12.releasePrevSwapID == 0u && a12.releaseCurrentSwap);
    // Boot-back #13 releases #11 and #13 and clears scanout.
    auto a13 = planRelbufDispatch(true, false, true, false, 13u, scanout);
    CHECK(scanout == 0u && a13.releasePrevSwapID == 11u && a13.releaseCurrentSwap);
    // Flip #14 then runtime deferRelbuf=false flushes #14.
    (void)planRelbufDispatch(true, true, false, false, 14u, scanout);
    CHECK(scanout == 14u);
    auto a15 = planRelbufDispatch(false, false, false, false, 15u, scanout);
    CHECK(scanout == 0u && a15.releasePrevSwapID == 14u && a15.releaseCurrentSwap);
  }

  // P1-1: O(1) cursorCoalesceWakeAbs (no unbounded while spin after idle VSync stop).
  {
    using goprefresh::cursorCoalesceWakeAbs;
    constexpr uint64_t kPeriod = 200000ULL;    // 8.333 ms
    constexpr uint64_t kLead = 60000ULL;       // 2.5 ms
    const uint64_t vsync = 1000000ULL;
    // Early in frame (1 ms after VSync): wakes at nextVsync - lead.
    CHECK(cursorCoalesceWakeAbs(vsync + 24000ULL, vsync, kPeriod, kLead) == vsync + kPeriod - kLead);
    // Late in frame (within 2.5 ms of nextVsync): returns 0 (dispatch immediately).
    CHECK(cursorCoalesceWakeAbs(vsync + kPeriod - kLead + 1ULL, vsync, kPeriod, kLead) == 0ULL);
    // 10 minutes after idle VSync stop (> 120 periods stale): returns 0 in O(1), no spin!
    CHECK(cursorCoalesceWakeAbs(vsync + 72000ULL * kPeriod, vsync, kPeriod, kLead) == 0ULL);
    CHECK(cursorCoalesceWakeAbs(vsync + 1000ULL, 0ULL, kPeriod, kLead) == 0ULL);
    CHECK(cursorCoalesceWakeAbs(vsync + 1000ULL, vsync, 0ULL, kLead) == 0ULL);
  }

  // P1-2: GopLayerRoles slot-2 retention bug & cursor promotion fallback.
  {
    const uint64_t W = 3200, H = 2136;
    LayerRoles roles{};
    LayerState retained{};
    const void *surfA = reinterpret_cast<const void *>(0x11001);
    const void *surfA2 = reinterpret_cast<const void *>(0x11002);
    const void *curA = reinterpret_cast<const void *>(0x22001);
    const void *curB = reinterpret_cast<const void *>(0x22002);

    // Desktop-only swap on slot 0 must NOT mirror surfA into slot 2!
    SwapLayers sw0{};
    sw0.mask = 0x1u;
    sw0.surface[0] = surfA;
    SlotKind k0[kLayers] = {slotKind(0, kFormatBGRALossless, W, H, W, H)};
    SwapLayers o0 = roles.resolve(sw0, k0, &retained);
    CHECK((o0.mask & 0x4u) == 0u);
    LayerChange c0 = applySwap(retained, o0);
    CHECK(retained.surface[0] == surfA && retained.surface[2] == nullptr && !c0.other);

    // Cursor-only swap on slot 1 while copyLoop is busy reading surfA must NOT release slot 2 or trip readsReleased()!
    Busy busy{};
    busy.serial = 1;
    busy.base = surfA;
    SwapLayers sw1{};
    sw1.mask = 0x2u;
    sw1.surface[1] = curA;
    SlotKind k1[kLayers] = {SlotKind::none, slotKind(1, kFormatBGRA, 64, 64, W, H)};
    SwapLayers o1 = roles.resolve(sw1, k1, &retained);
    CHECK((o1.mask & 0x4u) == 0u);
    LayerChange c1 = applySwap(retained, o1);
    CHECK(!c1.other && c1.released[2] == nullptr && !readsReleased(busy, c1));

    // Combined desktop+cursor swap (mask=0x3) also keeps slot 2 untouched.
    SwapLayers sw2{};
    sw2.mask = 0x3u;
    sw2.surface[0] = surfA2;
    sw2.surface[1] = curA;
    SlotKind k2[kLayers] = {
        slotKind(0, kFormatBGRALossless, W, H, W, H),
        slotKind(1, kFormatBGRA, 64, 64, W, H),
    };
    SwapLayers o2 = roles.resolve(sw2, k2, &retained);
    CHECK((o2.mask & 0x4u) == 0u);
    (void)applySwap(retained, o2);
    CHECK(retained.surface[0] == surfA2 && retained.surface[1] == curA && retained.surface[2] == nullptr);

    // Cursor fallback promotion: cursor on slot 2 + upper cursor on slot 3 -> clearing slot 3 promotes slot 2's curA.
    LayerRoles rolesCur{};
    LayerState retCur{};
    SwapLayers sc0{};
    sc0.mask = 0xcu;
    sc0.surface[2] = curA;
    sc0.surface[3] = curB;
    SlotKind kc0[kLayers] = {SlotKind::none, SlotKind::none,
                             slotKind(2, kFormatBGRA, 64, 64, W, H),
                             slotKind(3, kFormatBGRA, 64, 64, W, H)};
    SwapLayers oc0 = rolesCur.resolve(sc0, kc0, &retCur);
    (void)applySwap(retCur, oc0);
    CHECK(retCur.surface[1] == curB && retCur.surface[2] == curA);

    SwapLayers sc1{};
    sc1.mask = 0x8u;
    sc1.surface[3] = nullptr;
    SlotKind kc1[kLayers] = {};
    SwapLayers oc1 = rolesCur.resolve(sc1, kc1, &retCur);
    CHECK((oc1.mask & 2u) && oc1.surface[1] == curA);
  }

  // P2-1: ScaledPointerCache + hashGlyphPixels eliminate redundant HiDPI cursor rescaling while catching in-place redraws.
  {
    using gopscale::ScaledPointerCache;
    using gopscale::hashGlyphPixels;
    TestSurface cur;
    cur.make(64, 64, kFormatBGRA, 0);
    std::memset(cur.bytes.data(), 0, cur.bytes.size());
    *cur.word(10, 10) = 0xffffffffu;
    *cur.word(11, 10) = 0x80808080u;

    const void *surfA = reinterpret_cast<const void *>(0x30001);
    const void *surfB = reinterpret_cast<const void *>(0x30002);
    const Rect glyph{8, 8, 32, 32};
    const BaseGeometry gMove1{{0, 0, 64, 64}, {100, 200, 96, 96}};
    const BaseGeometry gMove2{{0, 0, 64, 64}, {450, 620, 96, 96}};
    const BaseGeometry gScale2{{0, 0, 64, 64}, {450, 620, 128, 128}};
    const Rect part = gopscale::scaledGlyph(glyph, gMove1);

    ScaledPointerCache cache{};
    CHECK(!cache.matchesMeta(surfA, glyph, gMove1));
    const uint64_t h1 = hashGlyphPixels(cur.source(), glyph);
    CHECK(h1 != 0ULL);
    cache.store(surfA, glyph, gMove1, part, h1, /*bufIdx=*/1u);

    // Pure cursor move (x, y changed, same surface/glyph/scale/pixels): BOTH meta & pixel hash HIT!
    CHECK(cache.matchesMeta(surfA, glyph, gMove2));
    CHECK(cache.matchesPixels(surfA, glyph, gMove2, hashGlyphPixels(cur.source(), glyph)));
    CHECK(cache.bufferIndex == 1u);

    // Scale change or different surface: MISS!
    CHECK(!cache.matchesMeta(surfA, glyph, gScale2));
    CHECK(!cache.matchesMeta(surfB, glyph, gMove2));

    // In-place pixel redraw in the SAME surface at the SAME (x, y) and glyph: hash changes -> MISS!
    *cur.word(12, 10) = 0xffff0000u;
    const uint64_t h2 = hashGlyphPixels(cur.source(), glyph);
    CHECK(h2 != h1);
    CHECK(!cache.matchesPixels(surfA, glyph, gMove1, h2));

    cache.invalidate();
    CHECK(!cache.valid && !cache.matchesMeta(surfA, glyph, gMove1));
  }

  // P1-4: Night Shift brightness-correction gate defaults OFF to prevent PCC double-dimming.
  {
    CHECK(!gopcolor::nightShiftCorrEnabled(0u, false));
    CHECK(!gopcolor::nightShiftCorrEnabled(0u, true));
    CHECK(!gopcolor::nightShiftCorrEnabled(1u, false));
    CHECK(gopcolor::nightShiftCorrEnabled(1u, true));
  }
}

int main()
{
    testWaveS1DisplayGopFixes();
    testZ33UbwcGuardInFlightAndVblHysteresis();
    testDisplaySyncZ31();
    testPresentationContent();
    testFrameInfo();
    testEarlyDone();
    testFlipResultFatalContract();
    testShotBusyDiagnostics();
    testRefreshContract();
    testVsyncPacing();
    testPeriodTracker();
    testTimedPresent();
    testPreRow0Relatch();
    testFencePoll();
    testColorLog();
  testGeometry();
  testParallelRows();
  testPixels();
  testHdrFormats();
    testFlipLayout();
    testWimgMapPolicyAndPr18AndThrottle();
    testHwCursorAndUbwcLayout();
    testPresentFeedbackTracker();
    testZ53DefaultsAndAsyncCursorOvertake();
    testSwapSyncAndHoldFenceCover();
    testSwapChainTimeline();
    testGpuFrameSurfacePixelsAndFlipRelatch();
  testLayerRoles();
  testOverlay();
  testCompose();
  testLayers();
  testJobs();
  testPanel();
  testRefresh();
  testDamage();
  testSimulation();
  testStartFill();
  testSharedPrepare();
  testUnfinishedBootBack();
  testDisplayPowerPublish();
  CHECK(!dpuPanelEnabled(0u, false));
  CHECK(dpuPanelEnabled(1u, false));
  CHECK(dpuPanelEnabled(2u, false));
  CHECK(!dpuPanelEnabled(3u, false));
  CHECK(!dpuPanelEnabled(1u, true));
  CHECK(!dpuPanelEnabled(2u, true));
  // Repeated requests, delayed retries and superseded completions.
  for (unsigned cycle = 0; cycle < 4096; ++cycle) {
    PanelRetry retry{};
    PanelPower panel;
    bool on = false;
    CHECK(panel.request(false) && panel.begin(on) && !on);
    panel.finish(false);
    CHECK(panel.request(true) && panel.begin(on) && on);
    for (unsigned n = 0; n < 5; ++n) {
      CHECK(retry.schedule(n * 200, 200));
      CHECK(retry.due == (n + 1) * 200 && !retry.exhausted);
      CHECK(!panel.request(true, retry.exhausted) && !panel.canPresent());
      CHECK(panel.requeueWake() && panel.begin(on) && on);
    }
    CHECK(!retry.schedule(1000, 200) && !retry.due && retry.exhausted);
    CHECK(panel.request(true, retry.exhausted) && panel.begin(on) && on);
    if (cycle & 1) {
      CHECK(panel.request(false));
      panel.finish(true);
      CHECK(!panel.wakeComplete && !panel.canPresent());
      CHECK(panel.begin(on) && !on);
      panel.finish(false);
      CHECK(panel.request(true) && panel.begin(on) && on);
    }
    panel.finish(true);
    CHECK(panel.canPresent() && panel.wakeComplete);
  }
  // W35-A: ubwcCompanionFailClosed rejects query failures once UBWC scanout was ever enabled.
  // Z38-D: kIOReturnNotFound (0xe00002f0) with found=false is MuyuGpu's confirmed-linear contract.
  {
    CHECK(!ubwcCompanionFailClosed(UbwcQueryOutcome::NotApplicable, false));
    CHECK(!ubwcCompanionFailClosed(UbwcQueryOutcome::NotApplicable, true));
    CHECK(!ubwcCompanionFailClosed(UbwcQueryOutcome::ConfirmedLinear, false));
    CHECK(!ubwcCompanionFailClosed(UbwcQueryOutcome::ConfirmedLinear, true));
    CHECK(ubwcCompanionFailClosed(UbwcQueryOutcome::ConfirmedUbwc, false));
    CHECK(ubwcCompanionFailClosed(UbwcQueryOutcome::ConfirmedUbwc, true));
    CHECK(!ubwcCompanionFailClosed(UbwcQueryOutcome::QueryFailed, false));
    CHECK(ubwcCompanionFailClosed(UbwcQueryOutcome::QueryFailed, true));
    CHECK(!cpuComposeBaseSafe(true, false, false,
                              cpuReadableBaseLayout(kFormatBGRA, 1,
                                                    ubwcCompanionFailClosed(UbwcQueryOutcome::QueryFailed, true))));

    constexpr int32_t kRcSuccess = 0;
    constexpr int32_t kRcNotFound = static_cast<int32_t>(0xe00002f0u);
    constexpr int32_t kRcNotReady = static_cast<int32_t>(0xe00002d8u);
    constexpr int32_t kRcUnsupported = static_cast<int32_t>(0xe00002c7u);

    CHECK(classifyUbwcQueryReturn(kRcNotFound, false) == UbwcQueryOutcome::ConfirmedLinear);
    CHECK(classifyUbwcQueryReturn(kRcNotFound, true) == UbwcQueryOutcome::QueryFailed);
    CHECK(classifyUbwcQueryReturn(kRcNotReady, false) == UbwcQueryOutcome::QueryFailed);
    CHECK(classifyUbwcQueryReturn(kRcNotReady, true) == UbwcQueryOutcome::QueryFailed);
    CHECK(classifyUbwcQueryReturn(kRcUnsupported, false) == UbwcQueryOutcome::QueryFailed);
    CHECK(classifyUbwcQueryReturn(kRcSuccess, true) == UbwcQueryOutcome::ConfirmedUbwc);
    CHECK(classifyUbwcQueryReturn(kRcSuccess, false) == UbwcQueryOutcome::ConfirmedLinear);

    const char *why = nullptr;
    // Confirmed linear via kIOReturnNotFound + found=false: allowed even when ubwcEver=true.
    CHECK(!ubwcQueryShouldBlockCpu(kRcNotFound, false, false, &why) && why == nullptr);
    CHECK(!ubwcQueryShouldBlockCpu(kRcNotFound, false, true, &why) && why == nullptr);
    CHECK(cpuComposeBaseSafe(true, false, false,
                             cpuReadableBaseLayout(kFormatBGRALossless, 1,
                                                   ubwcQueryShouldBlockCpu(kRcNotFound, false, true))));

    // Contradictory kIOReturnNotFound + found=true: defensive fail-closed regardless of ubwcEver.
    why = nullptr;
    CHECK(ubwcQueryShouldBlockCpu(kRcNotFound, true, false, &why) &&
          why != nullptr && strcmp(why, "contradictory-notfound") == 0);
    why = nullptr;
    CHECK(ubwcQueryShouldBlockCpu(kRcNotFound, true, true, &why) &&
          why != nullptr && strcmp(why, "contradictory-notfound") == 0);

    // Unexpected error codes: fail-closed once ubwcEver=true.
    why = nullptr;
    CHECK(ubwcQueryShouldBlockCpu(kRcNotReady, false, true, &why) &&
          why != nullptr && strcmp(why, "call-failed") == 0);
    why = nullptr;
    CHECK(!ubwcQueryShouldBlockCpu(kRcNotReady, false, false, &why) &&
          why != nullptr && strcmp(why, "call-failed") == 0);
    why = nullptr;
    CHECK(ubwcQueryShouldBlockCpu(kRcUnsupported, false, true, &why) &&
          why != nullptr && strcmp(why, "call-failed") == 0);
    why = nullptr;
    CHECK(!ubwcQueryShouldBlockCpu(kRcUnsupported, false, false, &why) &&
          why != nullptr && strcmp(why, "call-failed") == 0);

    // kIOReturnSuccess: found=true blocked (even when b1b turned off / old UBWC swapchain still registered),
    // found=false allowed.
    why = nullptr;
    CHECK(ubwcQueryShouldBlockCpu(kRcSuccess, true, false, &why) && why == nullptr);
    CHECK(ubwcQueryShouldBlockCpu(kRcSuccess, true, true, &why) && why == nullptr);
    CHECK(!cpuComposeBaseSafe(true, false, false,
                              cpuReadableBaseLayout(kFormatBGRALossless, 1,
                                                    ubwcQueryShouldBlockCpu(kRcSuccess, true, true))));
    CHECK(!ubwcQueryShouldBlockCpu(kRcSuccess, false, false, &why) && why == nullptr);
    CHECK(!ubwcQueryShouldBlockCpu(kRcSuccess, false, true, &why) && why == nullptr);
  }
  // W35-A: shouldFinishPanelWake + PanelPower::requeueWake keep backlight OFF until confirmed awake.
  {
    CHECK(shouldFinishPanelWake(false, false, true));
    CHECK(!shouldFinishPanelWake(true, false, true));
    CHECK(!shouldFinishPanelWake(true, true, true));
    CHECK(!shouldFinishPanelWake(true, false, false));
    CHECK(shouldFinishPanelWake(true, true, false));
    PanelPower pp;
    bool on = false;
    CHECK(pp.request(false));
    CHECK(pp.begin(on) && !on);
    pp.finish(false);
    CHECK(pp.request(true));
    CHECK(pp.begin(on) && on);
    CHECK(!pp.canPresent() && !pp.wakeComplete);
    // An in-flight request cannot be duplicated. After retries are
    // exhausted a fresh ON must work without requiring another OFF.
    CHECK(!pp.request(true));
    CHECK(pp.request(true, true));
    CHECK(!pp.request(true, true));
    CHECK(pp.begin(on) && on);
    // Simulate failed/busy wake: do NOT call finish(true), requeue retry.
    CHECK(pp.requeueWake());
    CHECK(!pp.canPresent() && !pp.wakeComplete && pp.pending);
    CHECK(pp.begin(on) && on);
    pp.finish(true);
    CHECK(pp.canPresent() && pp.wakeComplete);
    CHECK(!pp.requeueWake());
  }
  // Z60: Post-wake first-latched-flip backlight gate state machine.
  {
    WakeBacklightGate gate;
    CHECK(WakeBacklightGate::kDefaultTimeoutNs == 200000000ull);
    const uint64_t t0 = 1000000ull;
    const uint64_t timeout = 200u * 19200u; // 200 ms at 19.2 MHz
    WakeBacklightGate::Reason reason = WakeBacklightGate::Reason::None;
    uint64_t armedAt = 0;

    // 1. Wake -> arm -> unlatched reshow / partial copy stay gated -> first latched flip lights backlight.
    CHECK(!gate.shouldDeferBacklight());
    CHECK(!gate.onFrameReady(true, false));
    CHECK(gate.arm(t0, timeout));
    CHECK(gate.shouldDeferBacklight() && gate.deadlineAbs == t0 + timeout);
    // Repeated arm keeps the earlier deadline so wake notifications cannot postpone light.
    CHECK(!gate.arm(t0 + 50000u, timeout) && gate.deadlineAbs == t0 + timeout);
    CHECK(!gate.onFrameReady(false, false)); // unlatched reshow or partial damage copy
    CHECK(gate.shouldDeferBacklight());
    CHECK(!gate.pollTimeout(t0 + timeout - 1u));
    CHECK(gate.onFrameReady(true, false));
    CHECK(!gate.armed && gate.lightPending && gate.shouldDeferBacklight());
    CHECK(gate.takePendingLight(true, &reason, &armedAt));
    CHECK(reason == WakeBacklightGate::Reason::LatchedFlip && armedAt == t0);
    CHECK(!gate.shouldDeferBacklight());
    CHECK(!gate.takePendingLight(true)); // fires exactly once

    // 2. Non-flip mode: full compose releases backlight gate.
    CHECK(gate.arm(t0 + 100u, timeout));
    CHECK(gate.onFrameReady(false, true));
    CHECK(gate.takePendingLight(true, &reason, &armedAt));
    CHECK(reason == WakeBacklightGate::Reason::FullCompose && armedAt == t0 + 100u);

    // 3. Static lock screen (no swap after wake): 200 ms timeout fallback lights backlight.
    CHECK(gate.arm(t0, timeout));
    CHECK(!gate.pollTimeout(t0 + timeout - 1u));
    CHECK(gate.pollTimeout(t0 + timeout));
    CHECK(!gate.pollTimeout(t0 + timeout + 1000u));
    CHECK(gate.takePendingLight(true, &reason, &armedAt));
    CHECK(reason == WakeBacklightGate::Reason::Timeout && armedAt == t0);

    // 4. Power-off cancels gate safely (both while armed and when racing with pending light).
    CHECK(gate.arm(t0, timeout));
    gate.cancel();
    CHECK(!gate.armed && !gate.lightPending && !gate.shouldDeferBacklight());
    CHECK(!gate.onFrameReady(true, false));
    CHECK(!gate.pollTimeout(t0 + timeout + 1000u));
    CHECK(gate.arm(t0, timeout));
    CHECK(gate.onFrameReady(true, false));
    // Simulated racing power-off: canLight=false clears pending without lighting.
    CHECK(!gate.takePendingLight(false, &reason, &armedAt));
    CHECK(!gate.lightPending && !gate.shouldDeferBacklight());

    // 5. Shutdown while still armed marks Shutdown pending (lights only if still wantedOn & awake).
    CHECK(gate.arm(t0, timeout));
    CHECK(gate.onShutdown());
    CHECK(gate.takePendingLight(true, &reason, &armedAt));
    CHECK(reason == WakeBacklightGate::Reason::Shutdown);
    CHECK(!gate.onShutdown());

    // 6. Overflow-safe deadline calculation.
    CHECK(gate.arm(UINT64_MAX - 10u, 100u));
    CHECK(gate.deadlineAbs == UINT64_MAX);
    gate.cancel();
  }
  // Z53b: HW cursor defaults ON (piano-dpu-cursor=1) with emergency override (=0) preserved.
  {
    CHECK(kDefaultHwCursorEnabled == 1u);
    CHECK(resolveHwCursorMode(true, 1u, kDefaultHwCursorEnabled));
    CHECK(resolveHwCursorMode(true, 2u, 1u));
    CHECK(!resolveHwCursorMode(true, 1u, 0u));   // piano-dpu-cursor=0 / native-gop-display-hw-cursor=0 override
    CHECK(!resolveHwCursorMode(false, 1u, 1u));  // requires flip mode
    CHECK(!resolveHwCursorMode(true, 0u, 1u));   // respects native-gop-display-cursor=0
  }
  // Z59 (P1-4): Scaled HiDPI cursor geometry, premultiplied alpha scaling, hotspot alignment, and edge clipping.
  {
    const uint32_t kWhite = 0xffffffffu, kHalf = 0x80808080u;
    std::vector<uint32_t> image(64 * 48, 0u), previous(image.size(), kBlack);
    const Rect box{12, 8, 21, 30};
    for (int32_t y = box.y; y < box.bottom(); ++y)
      for (int32_t x = box.x; x < box.right(); ++x)
        previous[size_t(y) * 64 + size_t(x)] = image[size_t(y) * 64 + size_t(x)] = (y == box.y) ? kHalf : kWhite;
    const RowSource source{reinterpret_cast<const uint8_t *>(image.data()), 64 * 4, 64, 48, kFormatBGRA};
    // The same glyph on a reused surface whose pixels outside the glyph were not cleared.
    const RowSource reused{reinterpret_cast<const uint8_t *>(previous.data()), 64 * 4, 64, 48, kFormatBGRA};

    // Fallback when destination size is empty: preserves origin and uses unscaled source size.
    const BaseGeometry place = gopscale::cursorGeometry({{}, {300, -20, 0, 0}}, 64, 48);
    CHECK(gopscale::sameSize(place) && place.source == panelRect(64, 48) &&
          place.destination.x == 300 && place.destination.y == -20);
    CHECK(gopscale::scaledGlyph({}, place).empty());

    // Invalid source rect falls back to whole surface; oversized destination falls back to source size.
    const BaseGeometry badSrc = gopscale::cursorGeometry({{-1, 0, 70, 48}, {10, 20, 96, 72}}, 64, 48);
    CHECK(badSrc.source == panelRect(64, 48) && (badSrc.destination == Rect{10, 20, 96, 72}));
    const BaseGeometry badDst = gopscale::cursorGeometry({{0, 0, 32, 24}, {10, 20, 70000, 24}}, 64, 48);
    CHECK(gopscale::sameSize(badDst) && (badDst.destination == Rect{10, 20, 32, 24}));

    // Scaled cursor across non-default HiDPI sizes (upscale/downscale/2x): premultiplied alpha preserved,
    // cropped glyph matches full-surface scale without border bleed from pixels outside the glyph,
    // and hotspot lands at exact scaled panel coordinates.
    const uint32_t extWords[6] = {12, 8, 21, 30, 15, 10};
    int32_t hotX = 0, hotY = 0;
    hotSpot(extWords, &hotX, &hotY);
    CHECK(hotX == 15 && hotY == 10);
    for (const Rect size : {Rect{0, 0, 85, 64}, Rect{0, 0, 57, 43}, Rect{0, 0, 128, 96}}) {
      const BaseGeometry g = gopscale::cursorGeometry({panelRect(64, 48), size}, 64, 48);
      CHECK(!gopscale::sameSize(g));
      const Rect part = gopscale::scaledGlyph(box, g);
      std::vector<uint32_t> rows(64 * 2), out(size_t(size.w) * size_t(size.h), 0u), whole(out.size(), 0u);
      gopscale::scaleGlyph(out.data(), uint32_t(size.w), part, box, reused, g, rows.data());
      gopscale::scaleGlyph(whole.data(), uint32_t(size.w), size, g.source, source, g, rows.data());
      double sum = 0.0;
      for (int32_t y = 0; y < size.h; ++y)
        for (int32_t x = 0; x < size.w; ++x) {
          const uint32_t p = whole[size_t(y) * size_t(size.w) + size_t(x)], a = p >> 24;
          const bool inside = x >= part.x && x < part.right() && y >= part.y && y < part.bottom();
          CHECK(p == a * 0x01010101u);  // premultiplied alpha kept intact (never forced to 0xff)
          CHECK(inside ? out[size_t(y - part.y) * size_t(size.w) + size_t(x - part.x)] == p : p == 0u);
          sum += a / 255.0;
        }
      const double rx = size.w / 64.0, ry = size.h / 48.0;
      const double area = (box.w * (box.h - 1) + box.w * 128.0 / 255.0) * rx * ry;
      CHECK(sum > area * 0.98 && sum < area * 1.02);
      CHECK(whole[size_t((box.y + box.h / 2) * ry) * size_t(size.w) + size_t((box.x + box.w / 2) * rx)] == kWhite);

      // Verify panel-space clipped HW cursor coordinates remain within buffer & panel bounds.
      Overlay scaledO;
      scaledO.visible = true;
      scaledO.x = -10 + part.x;
      scaledO.y = -5 + part.y;
      scaledO.glyph = {0, 0, part.w, part.h};
      const Rect onP = overlayOnPanel(scaledO, 3200, 2136);
      CHECK(!onP.empty());
      const int32_t srcX = onP.x - scaledO.x, srcY = onP.y - scaledO.y;
      CHECK(srcX >= 0 && srcY >= 0 && srcX + onP.w <= part.w && srcY + onP.h <= part.h);
      CHECK(onP.x >= 0 && onP.y >= 0 && onP.right() <= 3200 && onP.bottom() <= 2136);

      // Verify hotspot position relative to destination origin scales proportionally.
      const double wantHotX = -10 + (hotX - g.source.x) * rx;
      const double wantHotY = -5 + (hotY - g.source.y) * ry;
      const double glyphLeft = scaledO.x;
      const double glyphTop = scaledO.y;
      CHECK(wantHotX >= glyphLeft && wantHotX <= glyphLeft + part.w);
      CHECK(wantHotY >= glyphTop && wantHotY <= glyphTop + part.h);
    }

    // Verify 2-pixel source lerp keeps alpha for opaque frames (0xff) and blends translucent edges cleanly.
    CHECK(gopscale::lerp(0xff102030u, 0xff506070u, 128) >> 24 == 0xffu);
    CHECK((gopscale::lerp(0x00000000u, 0x80808080u, 128) >> 24) == 0x40u);
  }
  // Z62b: System Settings 60 / 90 / 120 Hz refresh-rate picker (120 Hz default, 144 Hz gated, PianoDpuMode dispatch).
  {
    using namespace goprefresh;
    constexpr int32_t kOk = 0;
    constexpr int32_t kUnsupported = static_cast<int32_t>(0xe00002c7u);
    constexpr int32_t kIoErr = static_cast<int32_t>(0xe00002cau);
    constexpr int32_t kBusy = static_cast<int32_t>(0xe00002d5u);
    constexpr int32_t kOffline = static_cast<int32_t>(0xe00002d7u);
    constexpr int32_t kNotReady = static_cast<int32_t>(0xe00002d8u);
    constexpr int32_t kAborted = static_cast<int32_t>(0xe00002ebu);

    // 1. Default table: exactly 2 TimingElements (120 / 60 Hz), 120 Hz highest score & default, 90 Hz removed, 144 Hz gated.
    const PanelModeTable def = buildPanelModeTable(true, 120u, false);
    CHECK(def.count == 2u && def.defaultIndex == 0u);
    CHECK(def.hz[0] == 120u && def.hz[1] == 60u);
    CHECK(def.timingId(0) == 1000u && def.timingId(1) == 1001u);
    CHECK(def.score(0) > def.score(1) && def.score(1) > 0u);
    CHECK(def.findHz(120u) == 0 && def.findHz(60u) == 1 && def.findHz(90u) == -1 && def.findHz(144u) == -1);
    CHECK(def.findTimingId(1002u) == -1 && def.findTimingId(999u) == -1);

    // 2. Opt-in 144 Hz table: 3 TimingElements (120 / 60 / 144), 120 Hz still highest score, 144 Hz selectable as ID 1002.
    const PanelModeTable opt144 = buildPanelModeTable(true, 120u, true);
    CHECK(opt144.count == 3u && opt144.defaultIndex == 0u);
    CHECK(opt144.hz[2] == 144u && opt144.timingId(2) == 1002u);
    CHECK(opt144.score(0) > opt144.score(1) && opt144.score(1) > opt144.score(2));
    const PanelModeTable boot144 = buildPanelModeTable(true, 144u, true);
    CHECK(boot144.count == 3u && boot144.defaultIndex == 2u && boot144.timingId(boot144.defaultIndex) == 1002u);
    const PanelModeTable boot60 = buildPanelModeTable(true, 60u, false);
    CHECK(boot60.count == 2u && boot60.defaultIndex == 1u && boot60.timingId(boot60.defaultIndex) == 1001u);

    // 3. Single-mode fallback (external display / legacy contract / native-gop-display-modes=0).
    const PanelModeTable single = buildPanelModeTable(false, 60u, true);
    CHECK(single.count == 1u && single.defaultIndex == 0u && single.hz[0] == 60u && single.findHz(144u) == -1);
    CHECK(planModeSwitch(single, 1000u, 1001u) == ModeSwitchAction::Invalid);

    // 4. Switch planning & PianoDpuMode dispatch contract.
    uint32_t targetHz = 0;
    CHECK(planModeSwitch(def, 1000u, 1000u, &targetHz) == ModeSwitchAction::NoOp && targetHz == 120u);
    CHECK(planModeSwitch(def, 1000u, 1002u, &targetHz) == ModeSwitchAction::Invalid);
    CHECK(planModeSwitch(def, 1000u, 1001u, &targetHz) == ModeSwitchAction::CallDpu && targetHz == 60u);
    CHECK(planModeSwitch(opt144, 1000u, 1002u, &targetHz) == ModeSwitchAction::CallDpu && targetHz == 144u);

    // Simulated "PianoDpuMode" dispatch across 120 -> 60 -> 120 Hz.
    auto toAbs = [](uint64_t ns) { return ns * 24 / 1000; };
    uint32_t curHz = 120u, curId = 1000u;
    std::vector<uint32_t> dispatched;
    auto doSwitch = [&](const PanelModeTable &tbl, uint32_t reqId, int32_t dpuRc, uint32_t verifiedHz) {
      uint32_t wantHz = 0;
      const ModeSwitchAction act = planModeSwitch(tbl, curId, reqId, &wantHz);
      if (act == ModeSwitchAction::NoOp) return kOk;
      if (act == ModeSwitchAction::Invalid) return static_cast<int32_t>(0xe00002c2u);
      dispatched.push_back(wantHz);
      const ModeSwitchOutcome out = classifyModeSwitchReply(tbl, curHz, curId, wantHz, reqId, dpuRc, verifiedHz);
      if (out.commit || out.syncActual) {
        curHz = out.finalHz;
        curId = out.finalTimingId;
      }
      return out.returnCode;
    };

    CHECK(doSwitch(def, 1000u, kOk, 120u) == kOk && dispatched.empty());
    CHECK(doSwitch(def, 1002u, kOk, 144u) == static_cast<int32_t>(0xe00002c2u) && curHz == 120u && dispatched.empty());
    CHECK(doSwitch(def, 1001u, kOk, 60u) == kOk && curHz == 60u && curId == 1001u);
    CHECK(doSwitch(def, 1000u, kOk, 120u) == kOk && curHz == 120u && curId == 1000u);
    CHECK(dispatched == (std::vector<uint32_t>{60u, 120u}));

    // Verify failure/revert replies never lock or desync NativeGopDisplay's active rate.
    CHECK(doSwitch(def, 1001u, kUnsupported, 0u) == kUnsupported && curHz == 120u && curId == 1000u);
    CHECK(doSwitch(def, 1001u, kBusy, 120u) == kBusy && curHz == 120u && curId == 1000u);
    CHECK(doSwitch(def, 1001u, kNotReady, 0u) == kNotReady && curHz == 120u && curId == 1000u);
    CHECK(doSwitch(def, 1001u, kOffline, 0u) == kOffline && curHz == 120u && curId == 1000u);
    CHECK(doSwitch(def, 1001u, kOk, 0u) == kIoErr && curHz == 120u && curId == 1000u);
    CHECK(doSwitch(def, 1001u, kOk, 60u) == kOk && curHz == 60u && curId == 1001u);
    CHECK(doSwitch(def, 1000u, kAborted, 60u) == kAborted && curHz == 60u && curId == 1001u);
    CHECK(doSwitch(opt144, 1002u, kOk, 144u) == kOk && curHz == 144u && curId == 1002u);
    CHECK(doSwitch(opt144, 1000u, kOk, 120u) == kOk && curHz == 120u && curId == 1000u);
    CHECK(doSwitch(def, 1001u, kOk, 90u) == kUnsupported && curHz == 120u && curId == 1000u);

    // Verify vrrAttributes(60, 120) / fixedAttributes() and PeriodEstimator reset follow transitions cleanly.
    uint64_t words[kWords] = {};
    CHECK(vrrAttributes(60u, 120u, toAbs, words));
    CHECK(words[kMinFixed] == periodFixed(120u) && words[kMaxFixed] == periodFixed(60u) && words[kStepFixed] == periodFixed(120u));
    for (const uint32_t hz : {120u, 60u, 120u}) {
      CHECK(fixedAttributes(hz, toAbs, words));
      CHECK(words[kMinFixed] == periodFixed(hz) && words[kMaxFixed] == periodFixed(hz) && words[kStepFixed] == 0u);
      PeriodEstimator est{};
      est.periodAbs = toAbs(periodNs(120u));
      est.reset();
      CHECK(!est.calibrated() && est.effective(toAbs(periodNs(hz))) == toAbs(periodNs(hz)));
    }
    const ModeBlock mb = {0u, 100u, 1001u, {}};
    CHECK(mb.timingID == 1001u && sizeof(mb) == 44u);
  }
  // Wave z83 P0/P1: flipRetry on 1:1 GPU-timeout retries, plainFormat (&RhA/&b38), and InFlight::readers gop-shot hold.
  {
    const Rect whole = panelRect(3200, 2136);
    const Rect cur{100, 100, 64, 64};
    int dummyBase = 1;
    PanelState flippedPanel{};
    flippedPanel.flipped = true;
    Job retry{};
    retry.kind = Job::kFull;
    retry.refresh = true;
    retry.flip = false;
    retry.base = &dummyBase;
    // Without flipRetry, refresh on flipped panel is a no-op (DPU keeps scanning).
    const Plan idleRefresh = planJob(flippedPanel, retry, Rect(), whole, false, true, false);
    CHECK(!idleRefresh.tryFlip && idleRefresh.count == 0);
    // With flipRetry=true (1:1 GPU fence timeout retry), planJob and gopscale::plan offer DPU flip!
    const Plan retryNoCur = planJob(flippedPanel, retry, Rect(), whole, false, false, true);
    CHECK(retryNoCur.tryFlip && retryNoCur.bootBack && retryNoCur.full && !retryNoCur.cursorForced);
    const Plan retryHwCur = planJob(flippedPanel, retry, cur, whole, false, true, true);
    CHECK(retryHwCur.tryFlip && retryHwCur.bootBack && !retryHwCur.cursorForced);
    const Plan retrySwCur = planJob(flippedPanel, retry, cur, whole, false, false, true);
    CHECK(!retrySwCur.tryFlip && retrySwCur.cursorForced && retrySwCur.bootBack);
    const BaseGeometry idGeo{whole, whole};
    const Plan scalePassthrough = gopscale::plan(flippedPanel, retry, idGeo, cur, whole, false, true, true, false, true);
    CHECK(scalePassthrough.tryFlip && scalePassthrough.bootBack);
    const Plan scaleNoRetry = gopscale::plan(flippedPanel, retry, idGeo, cur, whole, false, true, false, false, true);
    CHECK(!scaleNoRetry.tryFlip && scaleNoRetry.count == 0);
    // cursorOnlyFlip on flipped panel with hwCursor.
    Job curJob{};
    curJob.kind = Job::kCursor;
    curJob.flip = true;
    curJob.overlayChanged = true;
    const Plan curFlip = planJob(flippedPanel, curJob, cur, whole, false, true, false);
    CHECK(curFlip.tryFlip && curFlip.cursorOnlyFlip);

    // plainFormat for '&BGA', '&RhA', '&b38'.
    CHECK(plainFormat(fourcc('&', 'B', 'G', 'A')) == kFormatBGRA);
    CHECK(plainFormat(fourcc('&', 'R', 'h', 'A')) == kFormatRGhA);
    CHECK(plainFormat(fourcc('&', 'b', '3', '8')) == kFormatB3A8);
    CHECK(plainFormat(kFormatBGRA) == kFormatBGRA);
    CHECK(cpuReadableBaseLayout(fourcc('&', 'R', 'h', 'A'), 1, false));
    CHECK(cpuReadableBaseLayout(fourcc('&', 'b', '3', '8'), 2, false));
    CHECK(!cpuReadableBaseLayout(fourcc('&', 'R', 'h', 'A'), 1, true));
    CHECK(!cpuReadableBaseLayout(fourcc('&', 'B', 'G', 'A'), 2, false));

    // InFlight::readers blocks swap completion while gop-shot reads scanout, then releases cleanly.
    InFlight<int, 4> q{};
    int s1 = 1;
    CHECK(!q.mustWait(0, 10));
    q.readers = 1;
    CHECK(q.mustWait(0, 10));
    CHECK(q.push({&s1, 1, 5, 0, false}));
    InFlight<int, 4>::Entry out{};
    CHECK(!q.popDone(100, 100, &out));
    q.readers = 0;
    CHECK(q.mustWait(5, 10));   // count == 1 still in queue
    CHECK(q.popDone(100, 100, &out) && out.id == 1);
    CHECK(!q.mustWait(5, 10));  // queue drained and readers == 0
  }
  // Wave z84: note_vbl_ISR period clamp + standby guard, staleVblPending, HwScaleMode, isDynamicVfpHz({60,120,144}), AsyncRefreshState.
  {
    using namespace goppacing;
    using namespace goprefresh;

    // clampedVblPeriodNs: nominal fallback, +/-2% acceptance, out-of-range clamp, Hz range clamp.
    const uint32_t nom120 = (1000000000u + 60u) / 120u;   // 8333333 ns
    const uint32_t nom60 = (1000000000u + 30u) / 60u;     // 16666667 ns
    const uint32_t nom144 = (1000000000u + 72u) / 144u;   // 6944444 ns
    const uint32_t tol120 = nom120 / 50u;                 // 166666 ns
    CHECK(clampedVblPeriodNs(0, 120u) == nom120);
    CHECK(clampedVblPeriodNs(0, 60u) == nom60);
    CHECK(clampedVblPeriodNs(0, 144u) == nom144);
    CHECK(clampedVblPeriodNs(0, 0u) == nom60);            // invalid Hz -> 60 Hz nominal
    CHECK(clampedVblPeriodNs(0, 29u) == nom60);
    CHECK(clampedVblPeriodNs(0, 241u) == nom60);
    CHECK(clampedVblPeriodNs(nom120, 120u) == nom120);
    CHECK(clampedVblPeriodNs(nom120 - tol120, 120u) == nom120 - tol120);
    CHECK(clampedVblPeriodNs(nom120 + tol120, 120u) == nom120 + tol120);
    CHECK(clampedVblPeriodNs(nom120 - tol120 - 1u, 120u) == nom120);
    CHECK(clampedVblPeriodNs(nom120 + tol120 + 1u, 120u) == nom120);
    CHECK(clampedVblPeriodNs(1000000ull, 120u) == nom120);
    CHECK(clampedVblPeriodNs(50000000ull, 120u) == nom120);
    CHECK(clampedVblPeriodNs(nom144 + 10000u, 144u) == nom144 + 10000u);

    // absToContinuous & computeMilliHz sanity.
    CHECK(absToContinuous(0, 100, 200) == 0);
    CHECK(absToContinuous(50, 100, 100) == 50);
    CHECK(absToContinuous(50, 100, 180) == 130);
    CHECK(absToContinuous(UINT64_MAX - 10u, 100, 200) == UINT64_MAX);
    CHECK(computeMilliHz(0, 1000000000ull) == 0u);
    CHECK(computeMilliHz(120u, 0) == 0u);
    CHECK(computeMilliHz(120u, 1000000000ull) == 120000u);

    // shouldEmitNoteVbl: emits ONLY when enabled, displayOn, !powerPublishedOff, !vblStopped, !vblIdle, !stopping.
    CHECK(shouldEmitNoteVbl(true, true, false, false, false, false));
    CHECK(!shouldEmitNoteVbl(false, true, false, false, false, false));
    CHECK(!shouldEmitNoteVbl(true, false, false, false, false, false));
    CHECK(!shouldEmitNoteVbl(true, true, true, false, false, false));
    CHECK(!shouldEmitNoteVbl(true, true, false, true, false, false));
    CHECK(!shouldEmitNoteVbl(true, true, false, false, true, false));
    CHECK(!shouldEmitNoteVbl(true, true, false, false, false, true));

    // staleVblPending: guards stale timer firing immediately after set_digital_out_mode re-arms fVBLDue.
    CHECK(!staleVblPending(0, 5000));
    CHECK(staleVblPending(9000, 5000));
    CHECK(!staleVblPending(5000, 5000));
    CHECK(!staleVblPending(4000, 5000));

    // HwScaleMode: 0=omit, 1=4x (default), 2=1x GPU scale (HiDPI Metal), unknown -> 4x.
    CHECK(parseHwScaleMode(0u) == HwScaleMode::kOmit && scalingLimitValue(HwScaleMode::kOmit) == 0u);
    CHECK(parseHwScaleMode(1u) == HwScaleMode::kScale4x && scalingLimitValue(HwScaleMode::kScale4x) == 4u);
    CHECK(parseHwScaleMode(2u) == HwScaleMode::kGpu1x && scalingLimitValue(HwScaleMode::kGpu1x) == 1u);
    CHECK(parseHwScaleMode(99u) == HwScaleMode::kScale4x && scalingLimitValue(parseHwScaleMode(99u)) == 4u);

    // isDynamicVfpHz: {60, 120} default; +144 only when opt-in allow144=true; all others rejected.
    CHECK(isDynamicVfpHz(60u));
    CHECK(isDynamicVfpHz(120u));
    CHECK(!isDynamicVfpHz(144u));
    CHECK(isDynamicVfpHz(144u, true));
    CHECK(isDynamicVfpHz(60u, true));
    CHECK(isDynamicVfpHz(120u, true));
    CHECK(!isDynamicVfpHz(90u) && !isDynamicVfpHz(90u, true));
    CHECK(!isDynamicVfpHz(30u) && !isDynamicVfpHz(30u, true));
    CHECK(!isDynamicVfpHz(0u) && !isDynamicVfpHz(240u, true));

    // AsyncRefreshState: enqueue, coalesce, opt-in 144 Hz, lock on failure, stopping.
    AsyncRefreshState st{};
    st.init(120u, true, false, false);
    bool kick = false;
    CHECK(st.request(120u, kick) == AsyncRefreshState::EnqueueResult::AlreadyActive && !kick);
    CHECK(st.request(144u, kick) == AsyncRefreshState::EnqueueResult::InvalidRate && !kick);
    CHECK(st.request(60u, kick) == AsyncRefreshState::EnqueueResult::Queued && kick);
    uint32_t nextHz = 0;
    CHECK(st.beginNext(nextHz) && nextHz == 60u && st.inFlight);
    // Coalesce back to 120 while 60 is in flight, then to 60 again.
    CHECK(st.request(120u, kick) == AsyncRefreshState::EnqueueResult::Coalesced && !kick);
    CHECK(st.request(60u, kick) == AsyncRefreshState::EnqueueResult::Coalesced && !kick && st.coalesced == 1u);
    bool more = false;
    CHECK(!st.finishStep(60u, true, false, more) && !more && st.activeHz == 60u && st.completed == 1u);
    // Opt-in 144 Hz allowed when allow144=true.
    AsyncRefreshState st144{};
    st144.init(120u, true, false, true);
    CHECK(st144.request(144u, kick) == AsyncRefreshState::EnqueueResult::Queued && kick);
    CHECK(st144.beginNext(nextHz) && nextHz == 144u);
    CHECK(!st144.finishStep(144u, true, false, more) && !more && st144.activeHz == 144u);
    // Failure with lockedOut locks subsequent requests.
    CHECK(st144.request(60u, kick) == AsyncRefreshState::EnqueueResult::Queued && kick);
    CHECK(st144.beginNext(nextHz) && nextHz == 60u);
    CHECK(!st144.finishStep(120u, false, true, more) && !more && st144.locked && st144.activeHz == 120u);
    CHECK(st144.request(60u, kick) == AsyncRefreshState::EnqueueResult::Locked && !kick);
    // beginStop rejects further requests.
    st.beginStop();
    CHECK(st.request(120u, kick) == AsyncRefreshState::EnqueueResult::Stopping && !kick);
  }
  // Wave z84b: 3-layer hardware composition (LayerRoles::resolveMultiLayer, validateOverlayLayer, Pipeline/Busy/cursorOnlyReuse).
  {
    using namespace gopcompose;
    constexpr uint32_t W = 3200u, H = 2136u;

    // 1. validateOverlayLayer: accepts clean linear unscaled BGRA, rejects every unsupported attribute fail-closed.
    OverlaySwapCheck ok{};
    ok.format = kFormatBGRA;
    ok.planes = 1u;
    ok.width = 1920u;
    ok.height = 1080u;
    ok.offset = 0u;
    ok.rowBytes = 1920u * 4u;
    ok.allocBytes = 1920u * 1080u * 4u;
    ok.src = {0, 0, 1920, 1080};
    ok.dst = {640, 500, 1920, 1080};
    CHECK(validateOverlayLayer(ok, W, H) == MultiLayerReject::none);

    auto bad = ok; bad.rotation = 1u;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::unsupportedTransform);
    bad = ok; bad.uiEdgeMode = 2u;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::unsupportedBlendOrEdr);
    bad = ok; bad.uiSoftEdgeBits = 0x3f000000u;  // 0.5f
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::unsupportedBlendOrEdr);
    bad = ok; bad.uiSoftEdgeBits = 0x80000000u;  // -0.0f is allowed (zero magnitude)
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::none);
    bad = ok; bad.edrCompEnable = 1u;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::unsupportedBlendOrEdr);
    bad = ok; bad.ubwcCompressed = true;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::ubwcOverlayUnsupported);
    bad = ok; bad.format = kFormatRGhA;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::unsupportedFormat);
    bad = ok; bad.planes = 2u;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::unsupportedFormat);
    bad = ok; bad.dst.w = 1280;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::scaledNotAllowed);
    bad = ok; bad.dst.x = 2000;  // 2000 + 1920 > 3200
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::geometryOutOfBounds);
    bad = ok; bad.rowBytes = 1920u * 4u + 32u;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::strideOrAlignInvalid);
    bad = ok; bad.offset = 32u;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::strideOrAlignInvalid);
    bad = ok; bad.allocBytes = 1024u;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::slotOverflow);
    bad = ok; bad.dst.x = 1598; bad.dst.w = bad.src.w = 1602; bad.width = 1602; bad.rowBytes = 6464;
    bad.allocBytes = 6464ull * 1080ull;
    CHECK(validateOverlayLayer(bad, W, H) == MultiLayerReject::seamSliverTooNarrow);

    // 2. LayerRoles::resolveMultiLayer + Pipeline + Busy::readsReleased + shouldCursorOnlyReuse.
    LayerRoles roles{};
    Pipeline pipe{};
    int sBase = 1, sOvA = 2, sOvB = 3, sCur = 4;

    // Frame 1: 3-layer swap (slot 0 = desktop base, slot 1 = 1920x1080 overlay, slot 2 = 64x64 cursor).
    SwapLayers in1{};
    in1.mask = 0x7u;
    in1.geometryMask = 0x7u;
    in1.surface[0] = &sBase;
    in1.surface[1] = &sOvA;
    in1.surface[2] = &sCur;
    in1.source[0] = in1.destination[0] = {0, 0, int32_t(W), int32_t(H)};
    in1.source[1] = {0, 0, 1920, 1080};
    in1.destination[1] = {640, 500, 1920, 1080};
    in1.source[2] = {0, 0, 64, 64};
    in1.destination[2] = {800, 600, 64, 64};
    SlotKind k1[kLayers] = {
        slotKind(0, kFormatBGRA, W, H, W, H),
        slotKind(1, kFormatBGRA, 1920, 1080, W, H),
        slotKind(2, kFormatBGRA, 64, 64, W, H),
        SlotKind::none,
    };
    const SwapLayers r1 = roles.resolveMultiLayer(in1, k1, &pipe.layers);
    CHECK(r1.contentOverlayValid);
    CHECK(r1.surface[0] == &sBase && r1.surface[1] == &sCur && r1.surface[2] == &sOvA);
    CHECK(r1.contentOverlayGeom.destination.x == 640 && r1.contentOverlayGeom.destination.w == 1920);
    LayerChange ch1{};
    const Job j1 = pipe.swapJob(r1, false, 0, true, &ch1);
    CHECK(j1.kind == Job::kFull && j1.ordered && j1.contentOverlayChanged);
    CHECK(j1.base == &sBase && j1.overlay == &sCur && j1.contentOverlay == &sOvA);

    // Copy thread holds j1 in Busy: replacing sOvA with sOvB triggers readsReleased(busy, ch2)!
    Slot slot{};
    Busy busy{};
    Job disp{};
    CHECK(offer(slot, j1, &disp) == Offer::Taken);
    Job active{};
    CHECK(takeJob(slot, busy, &active) && busy.contentOverlay == &sOvA);

    SwapLayers in2{};
    in2.mask = 0x2u;  // overlay-only update on slot 1
    in2.geometryMask = 0x2u;
    in2.surface[1] = &sOvB;
    in2.source[1] = {0, 0, 1920, 1080};
    in2.destination[1] = {640, 500, 1920, 1080};
    SlotKind k2[kLayers] = {SlotKind::none, slotKind(1, kFormatBGRA, 1920, 1080, W, H), SlotKind::none, SlotKind::none};
    const SwapLayers r2 = roles.resolveMultiLayer(in2, k2, &pipe.layers);
    CHECK((r2.mask & 4u) != 0u && (r2.mask & 3u) == 0u && r2.surface[2] == &sOvB);
    LayerChange ch2{};
    const Job j2 = pipe.swapJob(r2, false, 0, true, &ch2);
    CHECK(ch2.contentOverlay && ch2.released[2] == &sOvA && ch2.taken[2] == &sOvB);
    CHECK(readsReleased(busy, ch2));
    CHECK(j2.kind == Job::kFull && j2.contentOverlay == &sOvB && j2.base == &sBase && j2.overlay == &sCur);
    CHECK(!shouldCursorOnlyReuse(false, j2, &sBase, &sBase, &sOvA));

    // Pure cursor move while base (&sBase) and overlay (&sOvB) are unchanged -> eligible for cursorOnlyReuse!
    SwapLayers in3{};
    in3.mask = 0x4u;  // slot 2 cursor only
    in3.geometryMask = 0x4u;
    in3.surface[2] = &sCur;
    in3.source[2] = {0, 0, 64, 64};
    in3.destination[2] = {900, 620, 64, 64};
    SlotKind k3[kLayers] = {SlotKind::none, SlotKind::none, slotKind(2, kFormatBGRA, 64, 64, W, H), SlotKind::none};
    const SwapLayers r3 = roles.resolveMultiLayer(in3, k3, &pipe.layers);
    LayerChange ch3{};
    const Job j3 = pipe.swapJob(r3, false, 0, true, &ch3);
    CHECK(j3.kind == Job::kCursor && !j3.ordered && !j3.contentOverlayChanged);
    CHECK(shouldCursorOnlyReuse(false, j3, &sBase, &sBase, &sOvB));
    CHECK(!shouldCursorOnlyReuse(false, j3, &sBase, &sBase, &sOvA));

    // Overlay hide (slot 1 cleared) -> logical layer 2 turns off cleanly while base & cursor remain!
    SwapLayers in4{};
    in4.mask = 0x2u;
    in4.surface[1] = nullptr;
    SlotKind k4[kLayers] = {};
    const SwapLayers r4 = roles.resolveMultiLayer(in4, k4, &pipe.layers);
    LayerChange ch4{};
    const Job j4 = pipe.swapJob(r4, false, 0, true, &ch4);
    CHECK(ch4.contentOverlay && ch4.contentOverlayOff && ch4.released[2] == &sOvB);
    CHECK(j4.kind == Job::kFull && j4.contentOverlay == nullptr && j4.base == &sBase && j4.overlay == &sCur);

    // kPianoDpuFlipOverlayOff is non-fatal for base UBWC4 scanout.
    CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipOverlayOff, true));
    CHECK(!pianoDpuFlipIsFatalForUbwc(kPianoDpuFlipOverlayOff, false));

    // 3 (#431 P0-3): Default 2-layer mode (LayerRoles::resolve) retaining a pending second low-slot desktop
    //   in layers.surface[2] MUST NOT leak into job.contentOverlay or break shouldCursorOnlyReuse()!
    {
      LayerRoles roles2{};
      Pipeline pipe2{};
      int desk0 = 10, desk1 = 11, cur = 12;
      SwapLayers s0{};
      s0.mask = 0x1u;
      s0.surface[0] = &desk0;
      SlotKind k0[kLayers] = {slotKind(0, kFormatBGRA, W, H, W, H), SlotKind::none, SlotKind::none, SlotKind::none};
      LayerChange ch{};
      const Job j0 = pipe2.swapJob(roles2.resolve(s0, k0, &pipe2.layers), false, 0, true, &ch);
      CHECK(!pipe2.layers.contentOverlayActive && j0.contentOverlay == nullptr);

      // Second desktop arrives on slot 1 while slot 0 is still active -> retained in layers.surface[2], NOT MPO!
      SwapLayers s1{};
      s1.mask = 0x2u;
      s1.surface[1] = &desk1;
      SlotKind k1b[kLayers] = {SlotKind::none, slotKind(1, kFormatBGRA, W, H, W, H), SlotKind::none, SlotKind::none};
      const SwapLayers res1 = roles2.resolve(s1, k1b, &pipe2.layers);
      CHECK(!res1.contentOverlayValid && res1.surface[2] == &desk1);
      (void)pipe2.swapJob(res1, false, 0, true, &ch);
      CHECK(pipe2.layers.surface[2] == &desk1 && !pipe2.layers.contentOverlayActive);

      // Pure cursor swap in 2-layer mode: job.contentOverlay MUST stay nullptr and cursorOnlyReuse MUST succeed!
      SwapLayers sCurMove{};
      sCurMove.mask = 0x4u;
      sCurMove.geometryMask = 0x4u;
      sCurMove.surface[2] = &cur;
      sCurMove.source[2] = {0, 0, 64, 64};
      sCurMove.destination[2] = {400, 300, 64, 64};
      SlotKind kCur[kLayers] = {SlotKind::none, SlotKind::none, slotKind(2, kFormatBGRA, 64, 64, W, H), SlotKind::none};
      const SwapLayers resCur = roles2.resolve(sCurMove, kCur, &pipe2.layers);
      CHECK(!resCur.contentOverlayValid);
      const Job jCur = pipe2.swapJob(resCur, false, 0, true, &ch);
      CHECK(jCur.kind == Job::kCursor && jCur.contentOverlay == nullptr && !jCur.contentOverlayChanged);
      CHECK(shouldCursorOnlyReuse(false, jCur, &desk0, &desk0, nullptr));
    }

    // 4 (#431 P0-4): verify_swap() base-layer format/attribute validation & runtime rollback no-boot-FB-flash policy.
    {
      // Base layer format checks: accept linear 'BGRA' / '&BGA' and UBWC4 '&BGA' (when enabled); reject HDR/10-bit!
      CHECK(validateMultiLayerBase(kFormatBGRA, 0, false, true, true) == MultiLayerReject::none);
      CHECK(validateMultiLayerBase(kFormatBGRA, 1, false, false, true) == MultiLayerReject::none);
      CHECK(validateMultiLayerBase(kFormatBGRALossless, 1, false, false, true) == MultiLayerReject::none);
      CHECK(validateMultiLayerBase(kFormatBGRALossless, 2, true, true, false) == MultiLayerReject::none);
      CHECK(validateMultiLayerBase(kFormatBGRALossless, 2, true, false, false) == MultiLayerReject::unsupportedFormat);
      CHECK(validateMultiLayerBase(kFormatRGhA, 1, false, true, true) == MultiLayerReject::unsupportedFormat);
      CHECK(validateMultiLayerBase(kFormatB3A8, 2, false, true, true) == MultiLayerReject::unsupportedFormat);
      CHECK(validateMultiLayerBase(kFormatW30R, 1, false, true, true) == MultiLayerReject::unsupportedFormat);
      CHECK(validateMultiLayerBase(kFormatL10R, 1, false, true, true) == MultiLayerReject::unsupportedFormat);
      CHECK(validateMultiLayerBase(kFormatR10K, 1, false, true, true) == MultiLayerReject::unsupportedFormat);

      // Base/cursor per-layer attribute checks (rotation, uiEdgeMode, uiSoftEdge, EDRComp).
      CHECK(validateLayerAttributes(0u, 0u, 0u, 0u) == MultiLayerReject::none);
      CHECK(validateLayerAttributes(0u, 1u, 0x80000000u, 0u) == MultiLayerReject::none);
      CHECK(validateLayerAttributes(1u, 0u, 0u, 0u) == MultiLayerReject::unsupportedTransform);
      CHECK(validateLayerAttributes(0u, 2u, 0u, 0u) == MultiLayerReject::unsupportedBlendOrEdr);
      CHECK(validateLayerAttributes(0u, 0u, 0x3f800000u, 0u) == MultiLayerReject::unsupportedBlendOrEdr);
      CHECK(validateLayerAttributes(0u, 0u, 0u, 1u) == MultiLayerReject::unsupportedBlendOrEdr);

      // Runtime rollback (kPianoDpuFlipOverlayOff) with active UBWC4 flipped base must keep previous safe frame
      // (skipKeepState), never hitting bootBackAndSkip -> dpuFlip(nullptr) boot-framebuffer flash!
      const bool keepOnOvOff = shouldKeepPrevSafeFrame(false, true, true, true);
      CHECK(keepOnOvOff);
      CHECK(unsafeComposeAction(true, true, true, keepOnOvOff) == UnsafeComposeAction::skipKeepState);
      CHECK(unsafeComposeAction(true, true, true, shouldKeepPrevSafeFrame(false, false, true, true)) ==
            UnsafeComposeAction::bootBackAndSkip);
    }

    // 5 (#431 P1-6): Strict Z-order (pickBase < pickOverlay < cursorSlot) & <=512x512 non-cursor PiP/banner rejection.
    {
      // hasValidCursorExtents + slotKindMultiLayer distinguish genuine cursor from <=512x512 PiP/banner!
      const uint32_t validExt[6] = {0u, 0u, 32u, 32u, 4u, 4u};
      const uint32_t zeroExt[6] = {};
      CHECK(hasValidCursorExtents(64u, 64u, validExt));
      CHECK(!hasValidCursorExtents(400u, 225u, zeroExt));
      CHECK(slotKindMultiLayer(2u, kFormatBGRA, 64u, 64u, W, H, true) == SlotKind::cursor);
      CHECK(slotKindMultiLayer(1u, kFormatBGRA, 400u, 225u, W, H, false) == SlotKind::other);
      CHECK(slotKindMultiLayer(1u, kFormatBGRALossless, 320u, 80u, W, H, false) == SlotKind::other);
      CHECK(slotKindMultiLayer(1u, kFormatBGRA, 1280u, 720u, W, H, false) == SlotKind::base);

      // Topology Z-order checks: cursor MUST be above base & overlay; slotKind::other fails closed.
      const SlotKind good3[kLayers] = {SlotKind::base, SlotKind::base, SlotKind::cursor, SlotKind::none};
      const MultiLayerSlots tGood = pickMultiLayerSlots(good3);
      CHECK(tGood.zOrderValid && tGood.baseSlot == 0u && tGood.overlaySlot == 1u && tGood.cursorSlot == 2u);

      const SlotKind badCurBelowOv[kLayers] = {SlotKind::base, SlotKind::cursor, SlotKind::base, SlotKind::none};
      const MultiLayerSlots tBadCur = pickMultiLayerSlots(badCurBelowOv);
      CHECK(!tBadCur.zOrderValid);  // cursor@1 below overlay@2 -> rejected!

      const SlotKind badSmallPip[kLayers] = {SlotKind::base, SlotKind::other, SlotKind::none, SlotKind::none};
      CHECK(!pickMultiLayerSlots(badSmallPip).zOrderValid);

      // Z-order inversion regression: slot 0 briefly clears (baseSlot becomes 1 holding sB), then slot 0 returns
      // with sA while slot 1 is unchanged -> pickBase MUST become 0 (sA) and pickOverlay MUST become 1 (sB),
      // preserving slot 1's surface & geometry without inverting Z-order!
      LayerRoles zr{};
      Pipeline zp{};
      int sA = 20, sB = 21;
      LayerChange zch{};

      // Frame 1: only slot 1 active (slot 0 cleared) -> baseSlot = 1.
      SwapLayers z1{};
      z1.mask = 0x2u;
      z1.geometryMask = 0x2u;
      z1.surface[1] = &sB;
      z1.source[1] = {0, 0, 1280, 720};
      z1.destination[1] = {400, 300, 1280, 720};
      SlotKind zk1[kLayers] = {SlotKind::none, SlotKind::base, SlotKind::none, SlotKind::none};
      const SwapLayers zr1 = zr.resolveMultiLayer(z1, zk1, &zp.layers);
      (void)zp.swapJob(zr1, false, 0, true, &zch);
      CHECK(zr.baseSlot == 1u && zp.layers.surface[0] == &sB && !zp.layers.contentOverlayActive);

      // Frame 2: slot 0 returns with sA (slot 1 unchanged in mask) -> slot 0 MUST be base, slot 1 MUST be overlay!
      SwapLayers z2{};
      z2.mask = 0x1u;
      z2.geometryMask = 0x1u;
      z2.surface[0] = &sA;
      z2.source[0] = z2.destination[0] = {0, 0, int32_t(W), int32_t(H)};
      SlotKind zk2[kLayers] = {SlotKind::base, SlotKind::none, SlotKind::none, SlotKind::none};
      const SwapLayers zr2 = zr.resolveMultiLayer(z2, zk2, &zp.layers);
      CHECK(zr.baseSlot == 0u);
      CHECK((zr2.mask & 1u) != 0u && zr2.surface[0] == &sA);
      CHECK((zr2.mask & 4u) != 0u && zr2.surface[2] == &sB);
      CHECK(zr2.contentOverlayGeom.destination.x == 400 && zr2.contentOverlayGeom.destination.w == 1280);
      const Job zj2 = zp.swapJob(zr2, false, 0, true, &zch);
      CHECK(zj2.base == &sA && zj2.contentOverlay == &sB && zp.layers.contentOverlayActive);
      CHECK(zj2.contentOverlayGeom.destination.x == 400 && zj2.contentOverlayGeom.destination.w == 1280);
    }

    // 6 (#431 P1-5): NativeAdrenoMetalV2 fSurfaceSync 3-surface fence collection includes contentOverlay & deduplicates.
    {
      int a = 1, b = 2, c = 3;
      const void *u[3] = {};
      CHECK(collectUniqueSurfaces(&a, &b, &c, u) == 3u && u[0] == &a && u[1] == &b && u[2] == &c);
      CHECK(collectUniqueSurfaces(nullptr, nullptr, &c, u) == 1u && u[0] == &c);
      CHECK(collectUniqueSurfaces(&a, &a, &c, u) == 2u && u[0] == &a && u[1] == &c);
      CHECK(collectUniqueSurfaces(&a, &b, &a, u) == 2u && u[0] == &a && u[1] == &b);
      CHECK(collectUniqueSurfaces(nullptr, nullptr, nullptr, u) == 0u);
    }

    // 7 (PR #30 94af491449): HW VBlank CoarseOvershoot fix & arm VBlank before frameCounter().
    {
      constexpr uint64_t kTicksPerUs = 24ull;  // 24 MHz ARM arch timer
      constexpr uint64_t kPeriod120 = 8333ull * kTicksPerUs;
      goplatch::Config cfg{};
      cfg.pllEnabled = true;
      cfg.twoStageEnabled = true;
      cfg.vsyncInterval = kPeriod120;
      cfg.leadAbs = 300ull * kTicksPerUs;
      cfg.pollAbs = 150ull * kTicksPerUs;

      // 7a: 20 steady 120 Hz frames where Stage-1 coarse sleep is armed and real HW VBlank arrives first:
      // clearing latchCoarseWake BEFORE latchTick() locks vsyncPllAnchor cleanly with 0 CoarseOvershoots.
      {
        goplatch::LatchTracker lt{};
        lt.vsyncPllAnchor = 10000000ull;
        for (unsigned f = 0; f < 20u; ++f) {
          const uint64_t frameBase = 10000000ull + uint64_t(f) * kPeriod120;
          const uint64_t now = frameBase + 2000ull * kTicksPerUs;
          const goplatch::Plan p = lt.arm(cfg, now, /*initial=*/true);
          CHECK(p.mode == goplatch::Mode::CoarseWakeAt && lt.latchCoarseWake);

          bool timerCancelled = false;
          goplatch::LatchOutcome outcome = goplatch::LatchOutcome::NoChange;
          const uint64_t vblankAbs = frameBase + kPeriod120;
          lt.onHwVblankTick(
              /*pllEnabled=*/true, vblankAbs, /*hasLatchRequest=*/true,
              [&]() { timerCancelled = true; },
              [&]() {
                CHECK(!lt.latchCoarseWake);  // MUST be cleared BEFORE latchTick()!
                outcome = lt.complete(true, /*pending=*/false, /*late=*/false, vblankAbs + 20ull * kTicksPerUs);
              });
          CHECK(timerCancelled);
          CHECK(outcome == goplatch::LatchOutcome::AnchorLocked);
          CHECK(!lt.latchCoarseWake);
          CHECK(lt.vsyncPllAnchor == vblankAbs + 20ull * kTicksPerUs);
        }
        CHECK(lt.coarseSleeps == 20u);
        CHECK(lt.finePolls == 0u);
        CHECK(lt.coarseOvershoots == 0u);
        CHECK(lt.hwVblankLatches == 20u);
      }

      // 7b: Chained next flip kicked synchronously inside onHwVblankTick() -> latchTick():
      // clearing latchCoarseWake BEFORE latchTick() MUST preserve the chained flip's newly armed latchCoarseWake==true!
      {
        goplatch::LatchTracker lt{};
        lt.vsyncPllAnchor = 30000000ull;
        const uint64_t submitNow = 30000000ull + 2000ull * kTicksPerUs;
        (void)lt.arm(cfg, submitNow, /*initial=*/true);
        CHECK(lt.latchCoarseWake);
        const uint64_t vblankAbs = 30000000ull + kPeriod120;
        lt.onHwVblankTick(
            true, vblankAbs, true, []() {},
            [&]() {
              CHECK(!lt.latchCoarseWake);
              const auto o = lt.complete(true, false, false, vblankAbs + 20ull * kTicksPerUs);
              CHECK(o == goplatch::LatchOutcome::AnchorLocked);
              // Synchronously kick next flip 1500 us later: must use Stage-1 coarse sleep and keep latchCoarseWake==true!
              const goplatch::Plan chained = lt.arm(cfg, vblankAbs + 1500ull * kTicksPerUs, /*initial=*/true);
              CHECK(chained.mode == goplatch::Mode::CoarseWakeAt && lt.latchCoarseWake);
            });
        CHECK(lt.latchCoarseWake);  // preserved across return from onHwVblankTick()!
        CHECK(lt.coarseOvershoots == 0u);
      }

      // 7c: Without HW VBlank, a genuine late coarse latchTimer firing STILL classifies as CoarseOvershoot and self-heals.
      {
        goplatch::LatchTracker lt{};
        lt.vsyncPllAnchor = 40000000ull;
        (void)lt.arm(cfg, 40000000ull + 2000ull * kTicksPerUs, /*initial=*/true);
        CHECK(lt.latchCoarseWake);
        const auto o = lt.complete(true, /*pending=*/false, /*late=*/false, 40000000ull + kPeriod120 + 900ull * kTicksPerUs);
        CHECK(o == goplatch::LatchOutcome::CoarseOvershoot);
        CHECK(lt.vsyncPllAnchor == 0ull && !lt.latchCoarseWake && lt.coarseOvershoots == 1u);
        // Very next frame re-acquires anchor via Stage-2 fine poll.
        const goplatch::Plan heal = lt.arm(cfg, 40000000ull + kPeriod120 + 2000ull * kTicksPerUs, /*initial=*/true);
        CHECK(heal.mode == goplatch::Mode::FineWakeAt && !lt.latchCoarseWake);
      }

      // 7d: PR #30 Bug #2: arm HW VBlank BEFORE sampling frameCounter(), and disarm on flip failure when idle.
      {
        bool vblankArmed = false;
        unsigned armCalls = 0, disarmCalls = 0;
        auto armFn = [&](bool on) {
          vblankArmed = on;
          if (on) ++armCalls;
          else ++disarmCalls;
        };
        auto readCounterFn = [&]() -> uint32_t {
          // Real QcomDpu/PianoDpu returns 0 if VBlank was still disarmed when sampled!
          return vblankArmed ? 42u : 0u;
        };
        goplatch::FrameCounterSample s = goplatch::sampleFrameCounterArmed(true, armFn, readCounterFn);
        CHECK(s.armedVblank && s.hasCounter && s.startCounter == 42u && armCalls == 1u && disarmCalls == 0u);

        // Flip failed while vsyncWanted==false and no latchRequest: must clear counter and disarm VBlank!
        goplatch::cleanupFailedFlipVblank(s, /*vsyncWanted=*/false, /*hasLatchRequest=*/false, armFn);
        CHECK(!s.hasCounter && s.startCounter == 0u && !s.armedVblank && !vblankArmed && disarmCalls == 1u);

        // Flip failed while vsyncWanted==true: clears counter but keeps VBlank armed!
        goplatch::FrameCounterSample s2 = goplatch::sampleFrameCounterArmed(true, armFn, readCounterFn);
        CHECK(s2.hasCounter && vblankArmed);
        goplatch::cleanupFailedFlipVblank(s2, /*vsyncWanted=*/true, /*hasLatchRequest=*/false, armFn);
        CHECK(!s2.hasCounter && vblankArmed && disarmCalls == 1u);
      }
    }

    // 8: 2-Stage Swap/Latch Pipelining (GopCompose.h admitSwap2 / takeFenceJob / publishReadyJob / takeReadyJob).
    {
      // 8a: Release hazard safety across ALL 3 active pipeline stages (presentBusy, readySlot, fenceBusy).
      {
        int s1 = 1, s2 = 2, s3 = 3, s4 = 4;
        Slot slot{};
        Busy fenceBusy{};
        ReadySlot readySlot{};
        Busy presentBusy{};
        presentBusy.serial = 10; presentBusy.base = &s1;
        readySlot.busy = true; readySlot.item.job.serial = 11; readySlot.item.job.base = &s2;
        fenceBusy.serial = 12; fenceBusy.base = &s3;

        Job j4{};
        j4.kind = Job::kFull; j4.serial = 13; j4.base = &s4;

        // Releasing s1 (in Stage 2 presentBusy) -> waitSerial >= 10
        LayerChange ch1{}; ch1.released[0] = &s1;
        const Admission a1 = admitSwap2(slot, fenceBusy, readySlot, presentBusy, j4, ch1, kDeferWhenRead);
        CHECK(a1.hadJob && a1.waitSerial == 10u);

        // Releasing s2 (in handoff readySlot) -> waitSerial >= 11
        slot = Slot{};
        LayerChange ch2{}; ch2.released[0] = &s2;
        const Admission a2 = admitSwap2(slot, fenceBusy, readySlot, presentBusy, j4, ch2, kDeferWhenRead);
        CHECK(a2.hadJob && a2.waitSerial == 11u);

        // Releasing s3 (in Stage 1 fenceBusy) -> waitSerial >= 12
        slot = Slot{};
        LayerChange ch3{}; ch3.released[0] = &s3;
        const Admission a3 = admitSwap2(slot, fenceBusy, readySlot, presentBusy, j4, ch3, kDeferWhenRead);
        CHECK(a3.hadJob && a3.waitSerial == 12u);

        // kDeferAlways -> waitSerial == j4.serial (13)
        slot = Slot{};
        const Admission a4 = admitSwap2(slot, fenceBusy, readySlot, presentBusy, j4, ch1, kDeferAlways);
        CHECK(a4.hadJob && a4.waitSerial == 13u);

        // Panel power quiescence requires BOTH fenceBusy idle AND readySlot empty!
        CHECK(!pipelineQuiescedForPower(fenceBusy, readySlot));
        fenceBusy = Busy{};
        CHECK(!pipelineQuiescedForPower(fenceBusy, readySlot));
        readySlot = ReadySlot{};
        CHECK(pipelineQuiescedForPower(fenceBusy, readySlot));
      }

      // 8b: 120 Hz throughput model proving 2-stage pipelining breaks 7.4ms fence + 4.4ms latch serialization!
      // Single-stage: each frame serializes 7400 us GPU fence + 4400 us VSync latch = 11800 us/frame (~84.7 FPS).
      // Two-stage: Stage 1 (7400 us GPU fence) overlaps Stage 2 (VSync latch on 8333 us grid) -> 120.0 FPS!
      {
        constexpr uint64_t kPeriodUs = 8333ull;
        constexpr uint64_t kFenceUs = 7400ull;
        constexpr uint64_t kDpuProgUs = 200ull;
        constexpr uint64_t kLatchAvgUs = 4400ull;  // trace_z84c2 flip_latch_ms p50 = 4.355 ms
        constexpr unsigned kFrames = 24u;

        // Single-stage reference (serializes fence wait + synchronous VSync latch per frame):
        uint64_t tSingle = 0;
        for (unsigned i = 0; i < kFrames; ++i) {
          tSingle += kFenceUs + kDpuProgUs + kLatchAvgUs;
        }

        // Two-stage (Stage 1 fenceLoop + Stage 2 copyLoop) using actual GopCompose.h primitives:
        Slot slot{};
        Busy fenceBusy{}, presentBusy{};
        ReadySlot readySlot{};
        uint64_t doneSerial = 0;
        uint64_t stage1FreeUs = 0;
        uint64_t stage2FreeUs = 0;
        uint64_t lastLatchedUs = 0;
        int bufs[3] = {1, 2, 3};

        for (unsigned i = 0; i < kFrames; ++i) {
          const uint64_t submitUs = uint64_t(i) * kPeriodUs + 1500ull;
          Job j{};
          j.kind = Job::kFull;
          j.serial = i + 1u;
          j.baseSerial = j.serial;
          j.base = &bufs[i % 3u];
          j.flip = true;
          LayerChange ch{};
          const Admission adm = admitSwap2(slot, fenceBusy, readySlot, presentBusy, j, ch, kDeferAlways);
          CHECK(adm.hadJob && adm.offer == Offer::Taken);

          // Stage 1 starts as soon as submit arrived and Stage 1 is free (in parallel with Stage 2 latch!).
          Job fJob{};
          CHECK(takeFenceJob(slot, readySlot, fenceBusy, &fJob));
          const uint64_t fenceStart = submitUs > stage1FreeUs ? submitUs : stage1FreeUs;
          const uint64_t fenceEnd = fenceStart + kFenceUs;
          stage1FreeUs = fenceEnd;

          ReadyJob rj{};
          rj.job = fJob;
          rj.answered = rj.retired = rj.covered = true;
          CHECK(publishReadyJob(fenceBusy, readySlot, rj));

          // Stage 2 starts once Stage 2 finished previous VSync latch AND Stage 1 published ReadyJob.
          ReadyJob pItem{};
          CHECK(takeReadyJob(readySlot, presentBusy, &pItem));
          const uint64_t progStart = fenceEnd > stage2FreeUs ? fenceEnd : stage2FreeUs;
          const uint64_t progEnd = progStart + kDpuProgUs;
          const uint64_t latchUs = ((progEnd / kPeriodUs) + 1ull) * kPeriodUs;
          stage2FreeUs = latchUs;
          lastLatchedUs = latchUs;

          const bool sig = finishJob(presentBusy, &doneSerial, adm.waitSerial, false);
          CHECK(sig && doneSerial == j.serial);
        }
        // Single-stage takes 24 * 12.0ms = 288ms (~83 FPS); 2-stage hits 25 periods = 208.3ms (locked 120 FPS!).
        CHECK(tSingle >= uint64_t(kFrames) * (kFenceUs + kLatchAvgUs));
        CHECK(lastLatchedUs <= uint64_t(kFrames + 2u) * kPeriodUs);
        CHECK(lastLatchedUs * 120ull < tSingle * 100ull);  // >20% throughput gain
      }

      // 8c (#492 Blocker 1): 2-stage standalone cursor overtake MUST be blocked while Stage 1
      // (fenceBusy) or handoff (readySlot) holds an older frame N, AND showCursor() early-return
      // paths MUST NOT drop serial N+1 or deadlock InFlight!
      {
        int base1 = 100, curOld = 200, curNew = 201;
        Slot slot{};
        Busy fenceBusy{}, presentBusy{};
        ReadySlot readySlot{};
        InFlight<int, 8> inflight{};
        int swapN = 1, swapN1 = 2;
        uint64_t doneSerial = 0, cursorSerial = 0;

        // Frame N (kFull, serial 10) is in Stage 1 (fenceBusy) carrying curOld.
        Job jN{};
        jN.kind = Job::kFull;
        jN.serial = 10;
        jN.base = &base1;
        jN.overlay = &curOld;
        jN.cursor.destination = {10, 10, 64, 64};
        LayerChange chN{};
        (void)admitSwap2(slot, fenceBusy, readySlot, presentBusy, jN, chN, kDeferAlways);
        CHECK(inflight.push({&swapN, 1u, 10u, 0u, false}));
        Job stage1Job{};
        CHECK(takeFenceJob(slot, readySlot, fenceBusy, &stage1Job));
        CHECK(fenceBusy.serial == 10u && !readySlot.busy);

        // Standalone kCursor N+1 (serial 11, curNew replacing curOld) arrives in slot while Stage 1 holds N.
        Job jCur{};
        jCur.kind = Job::kCursor;
        jCur.serial = 11;
        jCur.base = &base1;
        jCur.overlay = &curNew;
        jCur.overlayChanged = true;
        jCur.cursor.destination = {80, 90, 64, 64};
        LayerChange chCur{};
        chCur.released[1] = &curOld;
        chCur.taken[1] = &curNew;
        const Admission admCur = admitSwap2(slot, fenceBusy, readySlot, presentBusy, jCur, chCur, kDeferAlways);
        CHECK(admCur.hadJob && admCur.waitSerial == 11u);
        CHECK(inflight.push({&swapN1, 2u, 11u, 0u, true}));

        // Stage 2 MUST NOT overtake Stage 1 (fenceBusy.serial == 10) with standalone cursor N+1!
        Job stolen{};
        CHECK(!canTakeStandaloneCursor2(slot, fenceBusy, readySlot));
        CHECK(!takeStandaloneCursor2(slot, fenceBusy, readySlot, presentBusy, &stolen));
        CHECK(slot.busy && slot.job.serial == 11u && presentBusy.serial == 0u);

        // Stage 1 publishes N to readySlot (fenceBusy becomes 0, readySlot.busy becomes true):
        // Stage 2 MUST STILL block standalone cursor overtake until readySlot is drained!
        ReadyJob rN{};
        rN.job = stage1Job;
        rN.answered = rN.retired = rN.covered = true;
        CHECK(publishReadyJob(fenceBusy, readySlot, rN));
        CHECK(fenceBusy.serial == 0u && readySlot.busy);
        CHECK(!canTakeStandaloneCursor2(slot, fenceBusy, readySlot));
        CHECK(!takeStandaloneCursor2(slot, fenceBusy, readySlot, presentBusy, &stolen));
        CHECK(slot.busy && slot.job.serial == 11u);

        // Drain N strictly in order from readySlot -> Stage 2 completes serial 10 first!
        ReadyJob pN{};
        CHECK(takeReadyJob(readySlot, presentBusy, &pN));
        CHECK(pN.job.serial == 10u && pN.job.overlay == &curOld);
        CHECK(finishJob(presentBusy, &doneSerial, inflight.front().serial, false));
        CHECK(doneSerial == 10u);
        InFlight<int, 8>::Entry doneE{};
        CHECK(inflight.popDone(doneSerial, cursorSerial, &doneE) && doneE.serial == 10u && doneE.swap == &swapN);
        CHECK(inflight.count == 1u && inflight.front().serial == 11u);

        // Now BOTH fenceBusy==0 AND !readySlot.busy: standalone cursor N+1 IS allowed!
        CHECK(canTakeStandaloneCursor2(slot, fenceBusy, readySlot));
        Job curJob{};
        CHECK(takeStandaloneCursor2(slot, fenceBusy, readySlot, presentBusy, &curJob));
        CHECK(curJob.serial == 11u && !slot.busy && presentBusy.serial == 11u);

        // Case A: showCursor() returns EARLY (false: e.g. !fPanel.flipped, mode-switch, !taken.show,
        // GpuFrame timeout, or dpuFlip failed). finishStandaloneCursor2 MUST keep presentBusy intact
        // and request fallbackToRunJob so Stage 2 executes runJob()+finishJob() and never deadlocks InFlight!
        const StandaloneCursorOutcome earlyOut =
            finishStandaloneCursor2(presentBusy, /*shown=*/false, doneSerial, inflight.front().serial);
        CHECK(earlyOut.fallbackToRunJob);
        CHECK(!earlyOut.signal);
        CHECK(earlyOut.doneSerial == 10u);
        CHECK(presentBusy.serial == 11u);  // preserved for runJob() + finishJob()!

        // Fallback runJob() + finishJob() completes serial 11 and drains InFlight cleanly!
        const bool sigFallback = finishJob(presentBusy, &doneSerial, inflight.front().serial, false);
        CHECK(sigFallback && doneSerial == 11u && presentBusy.serial == 0u);
        CHECK(inflight.popDone(doneSerial, cursorSerial, &doneE) && doneE.serial == 11u && doneE.swap == &swapN1);
        CHECK(inflight.empty());

        // Case B: showCursor() succeeds (true), including coalescing a newer standalone kCursor N+3 via takeCursor().
        Job jCur2{}, jCur3{};
        jCur2.kind = Job::kCursor; jCur2.serial = 12; jCur2.overlay = &curOld; jCur2.overlayChanged = true;
        jCur3.kind = Job::kCursor; jCur3.serial = 13; jCur3.overlay = &curNew; jCur3.overlayChanged = true;
        int swapN2 = 3, swapN3 = 4;
        Job disp{};
        CHECK(offer(slot, jCur2, &disp) == Offer::Taken);
        CHECK(inflight.push({&swapN2, 3u, 12u, 0u, true}));
        Job cur2{};
        CHECK(takeStandaloneCursor2(slot, fenceBusy, readySlot, presentBusy, &cur2));
        // Newer standalone cursor 13 arrives while showCursor(cur2) runs and is coalesced by takeCursor().
        CHECK(offer(slot, jCur3, &disp) == Offer::Taken);
        CHECK(inflight.push({&swapN3, 4u, 13u, 0u, true}));
        const CursorTaken ct = takeCursor(slot, presentBusy, cur2);
        CHECK(ct.show && !slot.busy && cur2.serial == 13u && presentBusy.serial == 13u && presentBusy.cursor == 13u);
        cursorSerial = presentBusy.cursor;
        const StandaloneCursorOutcome okOut =
            finishStandaloneCursor2(presentBusy, /*shown=*/true, doneSerial, inflight.front().serial);
        CHECK(!okOut.fallbackToRunJob && okOut.signal && okOut.doneSerial == 13u && presentBusy.serial == 0u);
        doneSerial = okOut.doneSerial;
        CHECK(inflight.popDone(doneSerial, cursorSerial, &doneE) && doneE.serial == 12u);
        CHECK(inflight.popDone(doneSerial, cursorSerial, &doneE) && doneE.serial == 13u);
        CHECK(inflight.empty());
      }
    }

    // 9: verify_swap() per-reason refusal counters & classifyOverlayReject().
    {
      CHECK(classifyOverlayReject(MultiLayerReject::unsupportedTransform) == VerifySwapRefusal::OverlayAttrsOrTransform);
      CHECK(classifyOverlayReject(MultiLayerReject::unsupportedBlendOrEdr) == VerifySwapRefusal::OverlayAttrsOrTransform);
      CHECK(classifyOverlayReject(MultiLayerReject::ubwcOverlayUnsupported) == VerifySwapRefusal::OverlayUbwc);
      CHECK(classifyOverlayReject(MultiLayerReject::unsupportedFormat) == VerifySwapRefusal::OverlayFormat);
      CHECK(classifyOverlayReject(MultiLayerReject::scaledNotAllowed) == VerifySwapRefusal::OverlayScaled);
      CHECK(classifyOverlayReject(MultiLayerReject::tooManyLayers) == VerifySwapRefusal::TopologyZOrder);
      CHECK(classifyOverlayReject(MultiLayerReject::geometryOutOfBounds) == VerifySwapRefusal::OverlayGeometry);
      CHECK(classifyOverlayReject(MultiLayerReject::seamSliverTooNarrow) == VerifySwapRefusal::OverlayGeometry);

      VerifySwapStats vs{};
      vs.noteAccept();
      vs.noteAccept();
      // Exhaust burst for OverlayUbwc (first 4 log, 5..10 do not):
      for (unsigned i = 1; i <= 10u; ++i) {
        const bool log = vs.noteReject(VerifySwapRefusal::OverlayUbwc, 100u + i, 0x101u);
        CHECK(log == (i <= VerifySwapStats::kPerReasonLogBurst));
      }
      // A DIFFERENT reason (OverlayScaled) STILL gets its own independent log burst (never silenced by OverlayUbwc!).
      CHECK(vs.noteReject(VerifySwapRefusal::OverlayScaled, 200u, 0x202u));
      CHECK(vs.totalCalls == 13u && vs.accepted == 2u && vs.rejected == 11u);
      CHECK(vs.countOf(VerifySwapRefusal::OverlayUbwc) == 10u);
      CHECK(vs.countOf(VerifySwapRefusal::OverlayScaled) == 1u);
      CHECK(vs.countOf(VerifySwapRefusal::BaseFormatLayout) == 0u);
      CHECK(vs.lastReason == static_cast<uint32_t>(VerifySwapRefusal::OverlayScaled));
      CHECK(vs.lastRejectSwapID == 200u && vs.lastRejectDetail == 0x202u);
      CHECK(std::strcmp(verifySwapRefusalName(VerifySwapRefusal::OverlayUbwc), "ov_ubwc") == 0);
    }

    // 10: deferRelbuf=1 default safety + live toggle 1->0 flush verification.
    {
      gopswap::SwapChainTimeline tl{};
      tl.setDeferRelbuf(true);
      tl.noteSubmit(1u);
      tl.noteFinished(1u, 8333000ull);
      tl.setActiveScanout(1u);
      // Mode 0 (buffer released) MUST block while Frame 1 is actively scanned on DPU VIG0+VIG1!
      CHECK(tl.evaluate(1u, gopswap::kSwapWaitBufferReleased, 100u, 0u, false).verdict ==
            gopswap::WaitVerdict::BlockForRetirement);
      // Mode 1 (swap completed) succeeds immediately!
      CHECK(tl.evaluate(1u, gopswap::kSwapWaitCompleted, 100u, 0u, false).verdict ==
            gopswap::WaitVerdict::CompleteNow);
      // Live sysctl toggle 1 -> 0 clears activeScanoutSwapID and unblocks Mode 0 immediately!
      tl.setDeferRelbuf(false);
      tl.setActiveScanout(0u);
      CHECK(tl.evaluate(1u, gopswap::kSwapWaitBufferReleased, 100u, 0u, false).verdict ==
            gopswap::WaitVerdict::CompleteNow);
      uint32_t scanout = 1u;
      const auto act = gopswap::planRelbufDispatch(/*deferRelbuf=*/false, /*flipLatched=*/false,
                                                   /*bootBacked=*/false, /*dropped=*/false, 2u, scanout);
      CHECK(act.releasePrevSwapID == 1u && act.releaseCurrentSwap && scanout == 0u);
    }

    // 11: Bug #2 (#522) — fPanelPower.request(false) aborts in-flight GPU fence/hold wait immediately
    //     so pipelineQuiescedForPower() never stalls panelSleep() for 2000 ms behind GPU suspend.
    {
      using namespace gopfence;

      // 11a: waitWithAbort() short-circuits before first read when abort is already set,
      //      and aborts immediately mid-wait without stalling for the 2000 ms budget.
      {
        uint64_t nowNs = 0;
        unsigned readCalls = 0, sleepCalls = 0;
        bool abortFlag = true;
        auto readNever = [&](uint32_t *retired) {
          ++readCalls;
          *retired = 0;
          return true;
        };
        auto elapsed = [&] { return nowNs; };
        auto sleepStep = [&](uint32_t ns) {
          ++sleepCalls;
          nowNs += ns;
        };
        const Result preAbort = waitWithAbort(10u, 2000000000ull, false, readNever, elapsed, sleepStep,
                                              [&] { return abortFlag; }, kIrqGuardNs);
        CHECK(preAbort.aborted && !preAbort.retired && !preAbort.timedOut);
        CHECK(readCalls == 0u && sleepCalls == 0u && nowNs == 0ull);

        // Mid-wait power-off wakeup: GPU never retires fence (suspended), abort trips after 1 wakeup (< 10 ms),
        // MUST exit immediately with aborted=true, !timedOut, and waited << 2000 ms!
        abortFlag = false;
        nowNs = 0;
        readCalls = sleepCalls = 0;
        auto sleepWokenByPowerOff = [&](uint32_t ns) {
          ++sleepCalls;
          nowNs += ns / 5u;  // woken early by signalFenceAbortForPower() -> thread_wakeup()
          abortFlag = true;
        };
        const Result midAbort = waitWithAbort(10u, 2000000000ull, false, readNever, elapsed, sleepWokenByPowerOff,
                                              [&] { return abortFlag; }, kIrqGuardNs);
        CHECK(midAbort.aborted && midAbort.answered && !midAbort.retired && !midAbort.timedOut);
        CHECK(sleepCalls == 1u && nowNs < 50000000ull);  // << 2000 ms!

        // Normal retire without abort still succeeds with aborted=false.
        abortFlag = false;
        nowNs = 0;
        auto readRetires = [&](uint32_t *retired) {
          *retired = nowNs >= kPollNs ? 10u : 9u;
          return true;
        };
        const Result okRes = waitWithAbort(10u, 2000000000ull, false, readRetires, elapsed, sleepStep,
                                           [&] { return abortFlag; }, kPollNs);
        CHECK(!okRes.aborted && okRes.answered && okRes.retired && !okRes.timedOut);
      }

      // 11b: waitHoldChunked() + nextWaitSliceMs(): 20 ms bounded slices so NativeAdrenoMetalV2
      //      waitGpuHold() never blocks 2000 ms during GPU suspend when power-off is requested.
      {
        CHECK(nextWaitSliceMs(0u, 2000u) == kPowerAbortSliceMs);
        CHECK(nextWaitSliceMs(1990u, 2000u) == 10u);
        CHECK(nextWaitSliceMs(2000u, 2000u) == 0u);
        CHECK(nextWaitSliceMs(0u, 10u) == 10u);

        // Fast path: drains on 1st slice (zero overhead).
        uint64_t nowMs = 0;
        unsigned calls = 0;
        bool abortFlag = false;
        const HoldWaitOutcome fast = waitHoldChunked(
            2000u,
            [&](uint32_t sliceMs) {
              ++calls;
              CHECK(sliceMs == kPowerAbortSliceMs);
              nowMs += 4u;
              return HoldWaitOutcome::Drained;
            },
            [&] { return nowMs; },
            [&] { return abortFlag; });
        CHECK(fast == HoldWaitOutcome::Drained && calls == 1u && nowMs == 4u);

        // Pre-aborted: 0 GPU calls, 0 ms.
        abortFlag = true;
        calls = 0;
        nowMs = 0;
        const HoldWaitOutcome pre = waitHoldChunked(
            2000u,
            [&](uint32_t) {
              ++calls;
              return HoldWaitOutcome::TimedOut;
            },
            [&] { return nowMs; },
            [&] { return abortFlag; });
        CHECK(pre == HoldWaitOutcome::Aborted && calls == 0u && nowMs == 0u);

        // GPU suspended mid-hold, fPanelPower.request(false) arrives during 1st slice ->
        // aborts in <= 20 ms (NOT 2000 ms!).
        abortFlag = false;
        calls = 0;
        nowMs = 0;
        const HoldWaitOutcome mid = waitHoldChunked(
            2000u,
            [&](uint32_t sliceMs) {
              ++calls;
              nowMs += sliceMs;
              abortFlag = true;  // power-off arrived while GPU hold slice was sleeping
              return HoldWaitOutcome::TimedOut;
            },
            [&] { return nowMs; },
            [&] { return abortFlag; });
        CHECK(mid == HoldWaitOutcome::Aborted && calls == 1u && nowMs <= kPowerAbortSliceMs);

        // GPU lost -> immediate NotReady on 1st slice.
        abortFlag = false;
        calls = 0;
        nowMs = 0;
        const HoldWaitOutcome lost = waitHoldChunked(
            2000u,
            [&](uint32_t) {
              ++calls;
              return HoldWaitOutcome::NotReady;
            },
            [&] { return nowMs; },
            [&] { return abortFlag; });
        CHECK(lost == HoldWaitOutcome::NotReady && calls == 1u);

        // Genuine GPU hang without power-off -> loops full 2000 ms budget and returns TimedOut.
        abortFlag = false;
        calls = 0;
        nowMs = 0;
        const HoldWaitOutcome hang = waitHoldChunked(
            2000u,
            [&](uint32_t sliceMs) {
              ++calls;
              nowMs += sliceMs;
              return HoldWaitOutcome::TimedOut;
            },
            [&] { return nowMs; },
            [&] { return abortFlag; });
        CHECK(hang == HoldWaitOutcome::TimedOut && nowMs == 2000u && calls == 2000u / kPowerAbortSliceMs);
      }

      // 11c: End-to-end 2-stage pipeline power-off quiesce:
      //      Stage 1 (fenceLoop) is blocked waiting on GPU for serial 50 while fPanelPower.request(false) arrives.
      //      Abort wakes Stage 1 -> publishes ReadyJob{abortedForPower=true} -> Stage 2 drains serial 50
      //      WITHOUT running runJob() (0 DPU flips, 0 GPU fault reports) -> advances doneSerial ->
      //      pipelineQuiescedForPower() becomes true immediately -> PanelPower::begin(false) runs panelSleep()!
      {
        PanelPower pp{};
        Slot slot{};
        Busy fenceBusy{}, presentBusy{};
        ReadySlot readySlot{};
        uint64_t doneSerial = 49u;
        const uint64_t waitSerial = 50u;
        int surf = 50;

        Job j50{};
        j50.kind = Job::kFull;
        j50.serial = 50u;
        j50.base = &surf;
        j50.fenced = true;
        j50.fence = 500u;
        j50.holdWatermark = 77u;

        LayerChange ch{};
        const Admission adm = admitSwap2(slot, fenceBusy, readySlot, presentBusy, j50, ch, kDeferAlways);
        CHECK(adm.hadJob && adm.waitSerial == 50u);

        Job fJob{};
        CHECK(takeFenceJob(slot, readySlot, fenceBusy, &fJob));
        CHECK(fenceBusy.serial == 50u && !pipelineQuiescedForPower(fenceBusy, readySlot));

        // Display power-off requested while Stage 1 is mid-hold!
        CHECK(pp.request(false));
        const bool fenceAbortForPower = !pp.wantedOn;
        CHECK(fenceAbortForPower && !pp.canPresent());

        uint64_t holdMs = 0;
        const HoldWaitOutcome hRes = waitHoldChunked(
            2000u,
            [&](uint32_t sliceMs) {
              holdMs += sliceMs;
              return HoldWaitOutcome::TimedOut;
            },
            [&] { return holdMs; },
            [&] { return fenceAbortForPower; });
        CHECK(hRes == HoldWaitOutcome::Aborted && holdMs == 0u);

        ReadyJob rj{};
        rj.job = fJob;
        rj.answered = false;
        rj.retired = false;
        rj.covered = false;
        rj.abortedForPower = (hRes == HoldWaitOutcome::Aborted) || !pp.wantedOn;
        CHECK(rj.abortedForPower);
        CHECK(publishReadyJob(fenceBusy, readySlot, rj));
        CHECK(fenceBusy.serial == 0u && readySlot.busy && !pipelineQuiescedForPower(fenceBusy, readySlot));

        // Stage 2 drains readySlot cleanly without runJob(), advancing doneSerial monotonically.
        ReadyJob drained{};
        CHECK(takeReadyJob(readySlot, presentBusy, &drained));
        CHECK(drained.abortedForPower && drained.job.serial == 50u);
        unsigned runJobCalls = 0;
        if (!drained.abortedForPower) ++runJobCalls;
        CHECK(runJobCalls == 0u);
        const bool sig = finishJob(presentBusy, &doneSerial, waitSerial, false);
        CHECK(sig && doneSerial == 50u && presentBusy.serial == 0u);

        // Pipeline is now fully quiesced: Stage 2 immediately begins panelSleep()!
        CHECK(pipelineQuiescedForPower(fenceBusy, readySlot));
        bool targetOn = true;
        CHECK(pp.begin(targetOn) && !targetOn);
        pp.finish(false);
        CHECK(!pp.ready && !pp.canPresent());

        // Rapid off->on bounce: an aborted job still drains with abortedForPower=true even if
        // request(true) cleared fenceAbortForPower before Stage 2 popped readySlot.
        CHECK(pp.request(true));
        CHECK(pp.begin(targetOn) && targetOn);
        pp.finish(true);
        CHECK(pp.canPresent());
        Job j51{};
        j51.kind = Job::kFull;
        j51.serial = 51u;
        j51.base = &surf;
        CHECK(admitSwap2(slot, fenceBusy, readySlot, presentBusy, j51, ch, kDeferAlways).hadJob);
        CHECK(takeFenceJob(slot, readySlot, fenceBusy, &fJob));
        CHECK(pp.request(false));  // off aborts Stage 1
        const bool powerAborted51 = true;
        CHECK(pp.request(true));   // immediate on before Stage 1 publishes
        ReadyJob rj51{};
        rj51.job = fJob;
        rj51.abortedForPower = powerAborted51 || !pp.wantedOn;
        CHECK(rj51.abortedForPower);  // stays true despite pp.wantedOn flipping back to true!
        CHECK(publishReadyJob(fenceBusy, readySlot, rj51));
        CHECK(takeReadyJob(readySlot, presentBusy, &drained) && drained.abortedForPower);
        CHECK(finishJob(presentBusy, &doneSerial, 51u, false) && doneSerial == 51u);
        CHECK(pipelineQuiescedForPower(fenceBusy, readySlot));
        CHECK(pp.begin(targetOn) && targetOn);
        pp.finish(true);
        CHECK(pp.canPresent());
      }
    }
  }
  std::printf("%s: %d checks, %d failures\n", failures ? "FAIL" : "ok", checks, failures);
  return failures ? 1 : 0;
}
