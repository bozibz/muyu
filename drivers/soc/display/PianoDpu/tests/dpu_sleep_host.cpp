// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../DpuSleep.h"
#include <cassert>
#include <cstdio>

using namespace pianodpu::dpusleep;

int main()
{
  FaultWake veto;
  for (unsigned flags = 0; flags < 16; ++flags) {
    veto.begin(flags & 1, flags & 2);
    assert(veto.take(flags & 4, flags & 8) == (flags == 15));
    assert(!veto.take(true, true));
  }
  veto.begin(true, true);
  veto.begin(false, false);
  assert(!veto.take(true, true));
  Gate gate;
  auto step = [&](Request r, bool asleep = false) { return gate.next(r, true, true, asleep, false); };
  for (unsigned n = 0; n < 1000; ++n) {
    assert(step(Request::blank) == Action::hold);
    assert(step(Request::blank) == Action::hold);
    assert(gate.phase(false, false, false, false) == Phase::blanked);
    assert(step(Request::show) == Action::wake);
    gate.blanked = false;
    assert(step(Request::suspend) == Action::hold);
    // A late blank after PreSleep must never start a hardware transaction.
    assert(step(Request::blank) == Action::hold);
    assert(step(Request::show) == Action::defer);
    assert(step(Request::resume) == Action::hold);
    assert(step(Request::suspend) == Action::cold);
    assert(step(Request::resume, true) == Action::hold);
    assert(gate.phase(false, false, true, true) == Phase::domainOff);
    assert(step(Request::suspend, true) == Action::hold);
    assert(step(Request::resume, true) == Action::hold);
    assert(step(Request::show, true) == Action::wake);
    assert(gate.phase(false, true, false, true) == Phase::awaitingFrames);
    assert(gate.phase(true, true, true, true) == Phase::fault);
    gate.blanked = false;
  }
  assert(gate.next(Request::blank, false, false, false, false) == Action::light);
  gate.lightDisabled = true;
  assert(gate.next(Request::blank, false, false, false, false) == Action::hold);
  assert(gate.next(Request::show, false, false, false, true) == Action::fault);
  assert(gate.next(Request::show, false, false, false, false) == Action::wake);
  puts("display sleep: 1000 interleaved display-only, late blank, suspend and dark resume sequences passed");
}
