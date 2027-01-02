// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include "AdspRailHandover.h"

using Rail = muyuadsp::RailHandover;
using Op = Rail::Operation;

int main()
{
  Rail s;
  s.releaseOwed = true;
  assert(!s.settled());
  assert(s.next(10).op == Op::none);
  s.signal();
  assert(s.next(10).op == Op::accept);
  assert(!s.complete(s.next(10), -60, 10));
  assert(!s.accepted && s.releaseOwed && s.retryAt == 20);
  s.signal();
  assert(s.next(19).op == Op::none);
  assert(s.complete(s.next(20), 0, 21));
  assert(s.accepted && s.next(21).op == Op::release);
  assert(!s.complete(s.next(21), -16, 21));
  assert(s.accepted && s.releaseOwed && s.next(30).op == Op::none);
  assert(!s.settled());
  const auto stale = s.next(31);
  s.invalidate();
  assert(!s.complete(stale, 0, 31) && s.releaseOwed);
  s.signal();
  assert(s.next(32).op == Op::clear);
  assert(!s.complete(s.next(32), -60, 32));
  assert(s.next(42).op == Op::clear && s.complete(s.next(42), 0, 42));
  assert(s.next(42).op == Op::accept && s.complete(s.next(42), 0, 42));
  assert(!s.complete(stale, 0, 43) && s.releaseOwed);
  assert(s.next(43).op == Op::release && s.complete(s.next(43), 0, 43));
  assert(!s.releaseOwed && s.accepted);
  assert(s.settled());
  Rail invalid = s;
  invalid.invalidate();
  assert(!invalid.settled());
  s.signal();
  assert(s.next(45).op == Op::none);
  s.invalidate();
  assert(s.complete(s.next(46), 0, 46) && !s.pendingClear);
  assert(s.next(47).op == Op::none);

  Rail busy;
  busy.signal();
  busy.releaseOwed = true;
  for (unsigned i = 0; i < Rail::kAttempts; ++i) {
    busy.signal();
    const auto action = busy.next(i * 100);
    assert(action.op == Op::accept && !busy.complete(action, -60, i * 100));
  }
  busy.signal();
  assert(!busy.accepted && busy.releaseOwed && !busy.retryAt && busy.next(1000000).op == Op::none);
  busy.recordCleanup(-16);
  assert(busy.releaseOwed);
  busy.recordCleanup(0);
  assert(!busy.releaseOwed);
  Rail warm;
  warm.signal();
  assert(warm.complete(warm.next(9), 0, 9));
  assert(warm.next(9).op == Op::none);
  puts("adsp_handover_host: all passed");
}
