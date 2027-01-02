// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "MuyuSleep.h"
#include "Policy.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace muyusleep;

static_assert(!Board::sleepEnabled && !Board::hallRouteVerified && !Board::hallWakeEnabled && !Board::sdamWritesAllowed);
static_assert(power == sm8750policy::kWakePowerKey && known == 0x1fu);
static_assert(Board::rpmhDrv2 + Board::tcsOffset == 0x17a20d00);

static Model idle(bool byPower = true)
{
  Model m;
  assert(m.begin(power, 10, 5010, byPower) == Phase::preparing);
  assert(m.armed() == 0);
  assert(m.step(Event::quiesceReady, 11) == Phase::preparing);
  assert(m.step(Event::rpmhAck, 12) == Phase::preparing);
  assert(m.step(Event::llccAck, 13) == Phase::preparing);
  assert(m.acknowledgements() == requiredAcks);
  assert(m.step(Event::ready, 20) == Phase::simulatedIdle);
  assert(m.armed() == power);
  return m;
}

int main()
{
  for (uint32_t mask = 0; mask < 64; ++mask)
    assert(allowed(mask) == (mask == power));
  assert(!allowed(UINT32_MAX));
  assert(Model{}.begin(power | lid, 0, 1, false) == Phase::fallback);
  assert(Model{}.begin(power, 9, 9, false) == Phase::fallback);
  assert(Model{}.step(Event::ready, 1) == Phase::fallback);
  assert(!mayWriteSdam(0x50, 1));
  assert(!mayWriteSdam(0x57, 1));
  assert(!mayWriteSdam(0x4f, 2));
  assert(!mayWriteSdam(0x58, 1));
  assert(!mayWriteSdam(0x50, 0));
  assert(!mayWriteSdam(0xfffffff0u, 0x40));

  Model missingAck;
  assert(missingAck.begin(power, 1, 99, false) == Phase::preparing);
  assert(missingAck.step(Event::quiesceReady, 2) == Phase::preparing);
  assert(missingAck.step(Event::rpmhAck, 3) == Phase::preparing);
  assert(missingAck.step(Event::ready, 4) == Phase::fallback);
  assert(missingAck.armed() == 0);

  for (Event failure : {Event::quiesceFailure, Event::rpmhTimeout,
                        Event::llccTimeout, Event::tcsFailure,
                        Event::sdamWriteRequest}) {
    Model pending;
    assert(pending.begin(power, 1, 99, false) == Phase::preparing);
    assert(pending.step(failure, 2) == Phase::fallback);
    assert(pending.armed() == 0);
  }

  Model echo = idle();
  assert(echo.step(Event::wake, 2019, power) == Phase::simulatedIdle);
  assert(echo.step(Event::wake, 2020, power) == Phase::resumed);
  assert(echo.armed() == 0);
  Model fresh = idle();
  fresh.powerReleased();
  assert(fresh.step(Event::wake, 21, power) == Phase::resumed);
  assert(idle(false).step(Event::wake, 21, power) == Phase::resumed);
  assert(idle().step(Event::wake, 21, lid) == Phase::fallback);
  assert(idle().step(Event::wake, 21, power | usb) == Phase::fallback);
  assert(idle().step(Event::tick, 19) == Phase::fallback);
  assert(idle().step(Event::tick, 5010) == Phase::fallback);
  assert(idle().step(Event::ready, 22) == Phase::fallback);

  for (Event e : {Event::driverVeto, Event::parkTimeout, Event::tcsFailure,
                  Event::rpmhTimeout, Event::llccTimeout, Event::quiesceFailure,
                  Event::sdamWriteRequest, Event::irqFailure, Event::lidOpened}) {
    Model preparing;
    assert(preparing.begin(power, 1, 99, false) == Phase::preparing);
    assert(preparing.step(e, 2) == Phase::fallback);
    Model m = idle();
    assert(m.step(e, 22) == Phase::fallback && m.armed() == 0);
    assert(m.step(Event::wake, 23, power) == Phase::fallback);
  }
  std::puts("muyu_sleep_host: all passed");
}
