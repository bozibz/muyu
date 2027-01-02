// SPDX-License-Identifier: BSD-2-Clause-Patent
// The host witness (dock-power.patch, PortRole.h hostGate): the data role comes from the partner type whichever way VBUS flows.
#include "PortRole.h"
#include <cassert>
#include <cstdio>
using namespace pianousbhost;

static PortView view(bool connected, int vbus, Role role)
{
  PortView v;
  v.known = true;
  v.connected = connected;
  v.vbus = vbus;
  v.role.role = role;
  return v;
}

static void registration()
{
  unsigned attempts = 0, waited = 0;
  auto pause = [&](unsigned ms) { assert(ms == 50); waited += ms; };
  auto unavailable = [&] { ++attempts; return -3; };
  auto running = [] { return false; };
  assert(registerPort(unavailable, running, pause) == kPortTimedOut);
  assert(waited == 10000 && attempts == 200);
  attempts = waited = 0;
  assert(registerPort(unavailable, [&] { return waited >= 100; }, pause) == kPortStopped);
  assert(attempts == 2 && waited == 100);
  assert(registerPort(unavailable, [] { return true; }, pause) == kPortStopped && attempts == 2);
  assert(registerPort([] { return -1; }, running, pause) == -1 && waited == 100);
  assert(registerPort([&] { return ++attempts == 4 ? 0 : -3; }, running, pause) == 0);
  assert(attempts == 4 && waited == 150);
}

int main()
{
  registration();
  PanSettle settle;
  assert(settle.waiting(true, 10) && settle.waiting(true, 259));
  assert(!settle.waiting(true, 260) && !settle.waiting(true, 400)); // no sliding deadline
  assert(!settle.waiting(false, 410) && settle.deadline == 0);
  assert(settle.waiting(true, 420) && !settle.waiting(false, 440));
  using namespace pianoucsi;
  assert(usbMux(true,kMuxUsb3Dp) && usbMux(true,kMuxUsb3));
  assert(panAllowsLoan(true,kMuxUsb3Dp,2,2));
  assert(!panAllowsLoan(true,kMuxUsb3Dp,1,2));
  assert(!panAllowsLoan(true,kMuxUsb3Dp,0,1));
  assert(panAllowsLoan(false,kMuxNone,0,1));
  assert(!usbMux(true,kMuxDp4) && !usbMux(true,kMuxTunnel) && !usbMux(true,kMuxNone));
  assert(hostGate(true, view(true, 1, Role::host)));     // OTG adapter, bus-powered hub: we source VBUS
  assert(!hostGate(true, view(true, 0, Role::host)));
  assert(hostGate(true, view(true, 0, Role::host), true));     // a dock with its own supply charges the tablet and is a UFP
  assert(!hostGate(true, view(true, 0, Role::device)));  // a computer or charger (DFP): device mode
  assert(!hostGate(true, view(true, 1, Role::device)));
  assert(!hostGate(true, view(true, -1, Role::host)));   // power direction not known yet
  assert(!hostGate(false, view(true, 0, Role::host)));   // stale snapshot
  assert(!hostGate(true, view(false, 0, Role::host)));   // nothing attached
  PortView unknown = view(true, 0, Role::host);
  unknown.known = false;
  assert(!hostGate(true, unknown));
  puts("PASS: host witness for sourced and sink-powered UFP partners");
}
