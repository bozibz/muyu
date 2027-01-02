// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MuyuSuidDiscovery.h"
#include <cassert>
#include <cstdio>

int main()
{
  muyusensors::SuidDiscovery d{};
  assert(!d.step(0, 0, false, false).deadline);
  assert(d.step(1, 1, true, false).deadline == 1001);
  assert(!d.needsStatus(1000) && d.needsStatus(1001));
  assert(d.step(1001, 1, true, true).deadline == 2501);
  unsigned sent = 0;
  for (uint64_t t = 1002; t <= 60001; ++t) {
    auto a = d.step(t, 1, true, true);
    // One callback per ms, including unrelated ALS events and QMI replies.
    const bool retry = t == 2501 || t == 3501 || t == 5501 || t == 9501 || t == 17501;
    assert(a.lookup == retry && a.expired == (t == 60001));
    if (a.lookup) ++sent;
    assert(!a.deadline || a.deadline > t);
  }
  assert(sent == 5 && !d.step(61000, 1, true, true).deadline);
  auto first = d.step(61001, 2, true, true);
  assert(!first.expired && !first.lookup && first.deadline == 62501);
  assert(d.step(62501, 2, true, true).lookup);
  assert(!d.step(62502, 2, false, true).deadline);
  assert(!d.needsStatus(90000));
  assert(d.step(90000, 3, true, false).deadline == 91000);
  assert(!d.step(149999, 3, true, false).lookup);
  assert(d.step(150000, 3, true, false).expired);
  std::puts("SUID discovery: five timed retries, no idle polling, timeout and new service passed");
}
