// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic O81 reports. No input logs, hardware or platform gestures.
#include "TouchpadFilter.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

namespace {
using namespace muyukb;
using Motion = TouchpadFilter::Motion;

TouchpadFinger point(uint8_t id, uint16_t x, uint16_t y) {
  return {true, true, true, id, x, y};
}

TouchpadReport scan(TouchpadFilter &filter, uint32_t t, TouchpadFinger a = {},
                    TouchpadFinger b = {}, TouchpadFinger c = {}, uint8_t buttons = 0) {
  TouchpadReport r{};
  r.count = c.tip ? 3 : b.tip ? 2 : a.tip ? 1 : 0;
  r.fingers[0] = a;
  r.fingers[1] = b;
  r.fingers[2] = c;
  r.buttons = buttons;
  assert(filter.process(r, t));
  assert(r.buttons == buttons && r.count <= 3);
  for (unsigned i = 0; i < 3; ++i) assert(r.fingers[i].tip == (i < r.count));
  return r;
}

void edges() {
  TouchpadFilter filter{};
  const TouchpadFinger outside[] = {point(0,320,600), point(1,2879,500),
                                   point(2,1600,427), point(255,900,1708)};
  const TouchpadFinger inside[] = {point(0,321,600), point(1,2878,500),
                                  point(2,1600,428), point(255,900,1707)};
  for (unsigned i = 0; i < 4; ++i) {
    filter.reset();
    assert(!scan(filter, 1, outside[i]).count && filter.pending() == 1);
    assert(scan(filter, 2, inside[i]).count == 1 && !filter.pending());
    assert(scan(filter, 3, outside[i]).count == 1); // no reclassification until lift
    assert(!scan(filter, 4).count && filter.candidate() == Motion::None);
    assert(!scan(filter, 5, outside[i]).count);
  }

  filter.reset();
  assert(!scan(filter, 6, point(42,100,700)).count);
  assert(!scan(filter, 7, point(42,300,700)).count); // 200^2 == threshold
  const auto admitted = scan(filter, 8, point(42,300,701));
  assert(admitted.count == 1 && admitted.fingers[0].x == 300 && admitted.fingers[0].y == 701);
  assert(filter.candidate() == Motion::OneSwipe);
  // A large displacement is neither a missing frame nor a reason to
  // swallow the new sample. The output tracker owns jump retirement.
  assert(scan(filter, 9, point(42,3000,2000)).count == 1);
  assert(scan(filter, 1000, point(42,1000,900)).count == 1);
}

void multiContact() {
  for (unsigned gap : {961u, 962u}) {
    TouchpadFilter filter{};
    const uint16_t y = uint16_t(500 + gap);
    assert(!scan(filter, 1, point(3,10,500), point(8,10,y)).count);
    assert(filter.candidate() == (gap == 961 ? Motion::TwoSwipe : Motion::TwoPinch));
    assert(!scan(filter, 2, point(8,60,y), point(3,60,500)).count);
    assert(!scan(filter, 3, point(3,61,500), point(8,60,y)).count);
    assert(filter.pending() == 2);
    assert(scan(filter, 4, point(8,61,y), point(3,61,500)).count == 2);
  }
  TouchpadFilter filter{};
  for (uint16_t x : {10,110,111}) {
    auto r = scan(filter, x == 10 ? 0 : x - 109,
                  point(1,x,600), point(128,x,950), point(99,x,1300));
    assert(filter.candidate() == Motion::ThreeSwipe);
    assert(r.count == (x == 111 ? 3 : 0));
  }
  filter.reset();
  const auto middle = point(90,900,800);
  auto r = scan(filter, 1, point(2,100,800), middle);
  assert(r.count == 1 && r.fingers[0].id == 90);
  r = scan(filter, 2, middle, point(2,151,800));
  assert(r.count == 2 && r.fingers[0].id == 90 && r.fingers[1].id == 2);
  r = scan(filter, 3, point(2,152,800), middle);
  assert(r.fingers[0].id == 90); // preserve fallback primary through reordering
  r.fingers[0].tip = false;
  assert(filter.process(r, 4) && r.count == 1 && r.fingers[0].id == 2);
  assert(!r.fingers[1].tip);
  assert(!scan(filter, 5).count);
  // New low-confidence companion cannot be promoted by suppressing an edge.
  auto palm = middle;
  palm.valid = false;
  assert(!scan(filter, 6, point(2,100,800), palm).count);
  r = scan(filter, 7, palm);
  assert(r.count == 1 && !r.fingers[0].valid); // leave the lone policy to the sink
}

void lifetime() {
  TouchpadFilter filter{};
  const auto edge = point(0,100,500);
  for (uint32_t n = 1; n <= 140; ++n) {
    assert(!scan(filter, n, edge).count);
    assert(filter.shielded() == (n == 140) && filter.pending() == (n != 140));
  }
  assert(!scan(filter, 141, point(0,1000,800)).count);
  assert(filter.candidate() == Motion::None);
  assert(scan(filter, 142, edge, {}, {}, 2).count == 1 && !filter.shielded());
  assert(scan(filter, 143, edge).count == 1);
  assert(!scan(filter, 144, {}, {}, {}, 1).count);
  assert(!scan(filter, 145).count);
  assert(scan(filter, 146, edge, {}, {}, 1).count == 1);
  filter.reset();
  assert(!scan(filter, UINT32_MAX-9u, edge).count);
  assert(!filter.expired(50) && filter.expired(51));
  assert(!scan(filter, 51, point(0,301,500)).count); // no motion across a gap
  assert(filter.pending() == 1);
  assert(!scan(filter, 52).count && !filter.pending() && !filter.expired(999));
}

void rejection() {
  TouchpadFilter filter{};
  auto reject = [&](TouchpadReport r) {
    assert(scan(filter, 1, point(0,1000,1000)).count == 1);
    assert(!filter.process(r, 2));
    assert(!r.count && !r.buttons && !filter.pending() && !filter.shielded());
    for (const auto &f : r.fingers) assert(!f.tip);
    assert(!scan(filter, 3, point(0,100,500)).count);
    filter.reset();
  };
  TouchpadReport r{};
  r.buttons = 1;
  r.fingers[0] = point(0,1000,1000);
  reject(r); // count == 0, unexpected continuation
  for (unsigned n = 4; n <= 255; ++n) {
    r.count = uint8_t(n);
    reject(r);
  }
  r.count = 2;
  r.fingers[1] = r.fingers[0];
  reject(r);
  r.count = 1;
  reject(r); // live tip outside the announced count
  r.fingers[1] = {};
  r.fingers[0].x = 3200;
  reject(r);
  r.fingers[0] = point(1,1000,2136);
  reject(r);
  r.fingers[0] = point(1,1000,1000);
  r.buttons = 4;
  reject(r);
}
} // namespace

int main() {
  edges();
  multiContact();
  lifetime();
  rejection();
  std::puts("O81 touchpad edge filter, ID ordering, suppression thresholds and malformed scans passed");
}
