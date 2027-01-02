// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of UsbIdle.h: the USB thread's tier and period for every state of the link, and the wake-ups a second each gives.
#include "UsbIdle.h"
#include <cstdio>

using namespace pianousb;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

int main()
{
  const UsbActivity quiet{false, false, false, false, false, 0, 60000, 60000};
  // No cable (nothing ever configured, no event): idle, 250 ms polled (4 wake-ups a second instead of ~1000), 1 s with the IRQ.
  CHECK(usbTier(quiet) == UsbTier::idle);
  CHECK(periodMs(usbTier(quiet), kPolledPeriods) == 250 && periodMs(usbTier(quiet), kIrqPeriods) == 1000);
  CHECK(1000 / periodMs(UsbTier::idle, kPolledPeriods) == 4);
  {   // enumeration: events within the last 3 s, not configured yet
    UsbActivity a = quiet;
    a.sinceEventMs = 500;
    CHECK(usbTier(a) == UsbTier::attached);
    a.sinceActivityMs = 150;
    CHECK(usbTier(a) == UsbTier::busy && periodMs(UsbTier::busy, kPolledPeriods) == 1);
    a.sinceActivityMs = 200;
    CHECK(usbTier(a) == UsbTier::attached);
    a.sinceEventMs = 3000;
    CHECK(usbTier(a) == UsbTier::idle);
  }
  {   // configured
    UsbActivity a = quiet;
    a.configured = true;
    CHECK(usbTier(a) == UsbTier::attached && periodMs(UsbTier::attached, kPolledPeriods) == 50);
    a.portOpen = true;
    CHECK(usbTier(a) == UsbTier::open && periodMs(UsbTier::open, kPolledPeriods) == 20 && periodMs(UsbTier::open, kIrqPeriods) == 20);
    a.portOpen = false;
    a.netUp = true;
    CHECK(usbTier(a) == UsbTier::open);
    a.linkState = 3;   // the Mac asleep: suspend
    CHECK(usbTier(a) == UsbTier::idle);
    a.linkState = 0;
    a.ep0Active = true;
    CHECK(usbTier(a) == UsbTier::busy);
    a.ep0Active = false;
    a.txPending = true;
    CHECK(usbTier(a) == UsbTier::busy);
    a.txPending = false;
    a.sinceActivityMs = 0;
    CHECK(usbTier(a) == UsbTier::busy);
  }
  CHECK(linkAsleep(3) && linkAsleep(4) && linkAsleep(5) && !linkAsleep(0) && !linkAsleep(2) && !linkAsleep(14) && !linkAsleep(15));
  // Activity always wins over a sleeping link (a resume or reset arrives as an event).
  UsbActivity woke = quiet;
  woke.linkState = 3;
  woke.sinceActivityMs = 1;
  CHECK(usbTier(woke) == UsbTier::busy);
  CHECK(tierName(UsbTier::idle)[0] == 'i' && tierName(UsbTier::busy)[0] == 'b');
  // The interrupt handler's decision.
  CHECK(dwc3IrqAction(4, 0x1000) == IrqAction::mask);
  CHECK(dwc3IrqAction(4, 0x80001000u) == IrqAction::stray);   // masked and still entered: the mask did not drop the line
  CHECK(dwc3IrqAction(0, 0x1000) == IrqAction::stray);        // nothing pending
  CHECK(dwc3IrqAction(0x10000, 0x1000) == IrqAction::stray);  // only bits 15:0 count
  // dwc3WaitMs(): pure CDC-NCM link (netUp && !portOpen) in polled and IRQ mode, plus runtime override.
  {
    UsbActivity netIdle = quiet;
    netIdle.configured = true;
    netIdle.netUp = true;
    CHECK(usbTier(netIdle) == UsbTier::open);
    // IRQ mode on pure NCM: 1000 ms (1 wake/s) instead of 20 ms (50 wakes/s); override tunable 1..1000.
    CHECK(dwc3WaitMs(netIdle, true) == 1000);
    CHECK(dwc3WaitMs(netIdle, true, 250) == 250);
    CHECK(dwc3WaitMs(netIdle, true, 5000) == 1000);
    // Polled mode on pure NCM: 50 ms (20 wakes/s) default; override tunable 1..1000 (e.g. 20 ms rollback).
    CHECK(dwc3WaitMs(netIdle, false) == 50);
    CHECK(dwc3WaitMs(netIdle, false, 20) == 20);
    CHECK(dwc3WaitMs(netIdle, false, 5000) == 1000);
    // Pure NCM busy burst: 1 ms polled (breaks 4 ms / 32 Mbps ceiling -> 131+ Mbps), 10 ms IRQ (SPI 133 wakes immediately).
    UsbActivity netBusy = netIdle;
    netBusy.sinceActivityMs = 10;
    CHECK(usbTier(netBusy) == UsbTier::busy);
    CHECK(dwc3WaitMs(netBusy, false) == 1);
    CHECK(dwc3WaitMs(netBusy, true) == 10);
    // ACM port open keeps original kPolledPeriods / kIrqPeriods unchanged (override does not alter ACM pump).
    UsbActivity acmOpen = netIdle;
    acmOpen.portOpen = true;
    CHECK(dwc3WaitMs(acmOpen, false, 100) == 20);
    CHECK(dwc3WaitMs(acmOpen, true, 100) == 20);
    UsbActivity acmBusy = acmOpen;
    acmBusy.sinceActivityMs = 10;
    CHECK(dwc3WaitMs(acmBusy, false) == 1);
    CHECK(dwc3WaitMs(acmBusy, true) == 10);
    // Suspended or unconfigured idle still hits idle period.
    CHECK(dwc3WaitMs(quiet, false) == 250);
    CHECK(dwc3WaitMs(quiet, true) == 1000);
    UsbActivity netSuspended = netIdle;
    netSuspended.linkState = 3;
    CHECK(dwc3WaitMs(netSuspended, false) == 250);
    CHECK(dwc3WaitMs(netSuspended, true) == 1000);
  }
  CHECK(clampIdleOverrideMs(0) == 0 && clampIdleOverrideMs(20) == 20 && clampIdleOverrideMs(1500) == 1000);
  if (failures) {
    std::printf("usb_idle_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("usb_idle_host: all passed\n");
  return 0;
}
