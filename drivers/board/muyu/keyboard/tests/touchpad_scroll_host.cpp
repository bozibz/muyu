// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline synthetic pointer fallback. No OS event injection.
#include "TouchpadFilter.h"
#include "TouchpadScroll.h"
#include <cassert>
#include <cstdio>

namespace {
using namespace muyukb;

TouchpadReport pair(uint16_t y, uint16_t x = 800, uint16_t separation = 400) {
  TouchpadReport r{};
  r.count = 2;
  r.fingers[0] = {true, true, true, 90, x, y};
  r.fingers[1] = {true, true, true, 2, uint16_t(x + separation), y};
  return r;
}

void check(TouchpadScroll &s, const TouchpadReport &r, uint32_t now,
           int16_t expected = 0, bool consume = true) {
  int16_t wheel = 1234;
  assert(s.update(r, now, wheel) == consume);
  assert(wheel == expected);
}

void scroll() {
  TouchpadScroll s{};
  check(s, pair(900), 1);
  check(s, pair(950), 2);
  check(s, pair(951), 3, -1);
  auto swap = pair(1001);
  auto temp = swap.fingers[0];
  swap.fingers[0] = swap.fingers[1];
  swap.fingers[1] = temp;
  check(s, swap, 4); // identity order changed, motion has a 50-count remainder
  check(s, pair(1002), 5, -1);
  check(s, pair(1155), 6, -3);
  check(s, pair(1155), 7);
  check(s, pair(1154), 8); // reverse, never reuse an old partial step
  check(s, pair(1104), 9);
  check(s, pair(1103), 10, 1);
  check(s, pair(1000), 11, 2);
  auto slower = pair(949);
  slower.fingers[1].y = 953;
  check(s, slower, 12);
  check(s, pair(949), 13, 1);
  check(s, {}, 14, 0, false);
  check(s, pair(1000), 15);
  check(s, pair(949, 800, 401), 16, 1); // minor span noise
}

void disqualify() {
  // Each classified pinch, side swipe, malformed scan or third finger
  // consumes the movement and prevents rearming until the next group.
  for (unsigned variant = 0; variant < 16; ++variant) {
    TouchpadScroll s{};
    check(s, pair(900), 10);
    auto r = pair(960);
    auto &a = r.fingers[0];
    auto &b = r.fingers[1];
    switch (variant) {
      case 0: r = pair(960, 800, 962); break;
      case 1: b.y = 870; break;
      case 2: a.x -= 30; b.x += 30; break;
      case 3: a.x += 60; b.x += 60; break;
      case 4: b.y += 40; break;
      case 5: a.valid = false; break;
      case 6: b.tip = false; break;
      case 7: b.inRange = false; break;
      case 8: b.id = a.id; break;
      case 9: b.x = 3200; break;
      case 10: b.y = 2136; break;
      case 11: r.count = 3; r.fingers[2] = {true,true,true,6,1400,900}; break;
      case 12: r.count = 8; break;
      case 13: r.fingers[2].tip = true; break;
      case 14: a.y = 908; b.y = 894; break; // opposite steps, small span change
      case 15: a.x += 2; b.x -= 2; break; // pinch superimposed on vertical translation
    }
    check(s, r, 11);
    check(s, pair(1030), 12);
    check(s, pair(1130), 13);
    check(s, {}, 14, 0, false);
    check(s, pair(1030), 15);
    check(s, pair(1130), 16, -1);
  }
  TouchpadScroll s{};
  check(s, pair(1000, 800, 961), 1);
  check(s, pair(1051, 800, 961), 2, -1);
  s.reset();
  check(s, pair(1000, 800, 962), 3);
  check(s, pair(1051, 800, 962), 4);
}

void lifetimes() {
  TouchpadScroll s{};
  check(s, pair(1000), UINT32_MAX-9u);
  check(s, pair(1051), 50, -1); // 60 ms including wrap
  check(s, pair(1300), 111); // 61 ms, baseline only
  check(s, pair(1351), 112, -1);
  s.reset(); // output mode switch or link loss
  check(s, pair(1200), 113);
  auto changed = pair(1000);
  changed.fingers[1].id = 7;
  check(s, changed, 114);
  changed.buttons = 1;
  check(s, changed, 115, 0, false);
  changed.fingers[0].y = changed.fingers[1].y = 1400;
  check(s, changed, 116, 0, false); // drag goes to the mouse path
  changed.buttons = 0;
  check(s, changed, 117);
  changed.count = 1;
  changed.fingers[1] = {};
  check(s, changed, 118, 0, false);
  check(s, pair(900), 119);
  check(s, pair(1002), 120, -2);
  changed.buttons = 2;
  check(s, changed, 121, 0, false);
}

void combined() {
  TouchpadFilter edge{};
  TouchpadScroll s{};
  auto r = pair(900);
  assert(edge.process(r, 1) && r.count == 2);
  check(s, r, 1);
  r = pair(955);
  assert(edge.process(r, 2) && r.count == 2);
  check(s, r, 2, -1);

  // The full coordinate range must not wrap intermediates.
  s.reset();
  check(s, pair(0, 0), 1);
  check(s, pair(kTouchpadMaxY, 0), 2, -41);
  s.reset();
  check(s, pair(kTouchpadMaxY, 0), 1);
  check(s, pair(0, 0), 2, 41);
}
} // namespace

int main() {
  scroll();
  disqualify();
  lifetimes();
  combined();
  std::puts("O81 fallback wheel, direction, contact identity and rejection tests passed");
}
