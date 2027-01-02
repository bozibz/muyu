// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for WifiScanPolicy.h (ported from UniXNU-sheng@b33607a).
#include "WifiScanPolicy.h"
#include <cstdio>

using namespace pianowifi;

static unsigned gChecks = 0;
static unsigned gFailures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    ++gChecks;                                                               \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
      ++gFailures;                                                           \
    }                                                                        \
  } while (0)

static void testHeldStalenessAndResultHelpers()
{
  CHECK(!scanHeldStale(0));
  CHECK(!scanHeldStale(kScanHeldMaxAgeMs));
  CHECK(scanHeldStale(kScanHeldMaxAgeMs + 1u));
  CHECK(scanHeldStale(UINT32_MAX));

  CHECK(scanResultTimestampNs(10000000000ull, 2500u) == 7500000000ull);
  CHECK(scanResultTimestampNs(1000000ull, 2u) == 0ull);
  CHECK(scanResultTimestampNs(0ull, 0u) == 0ull);

  CHECK(scanResultElementsRoom(0u) == 0u);
  CHECK(scanResultElementsRoom(kScanResultElementsOffset) == 0u);
  CHECK(scanResultElementsRoom(kScanResultElementsOffset + 123u) == 123u);
  CHECK(scanResultElementsRoom(kScanResultRecordBytes) == kScanResultElementsMaxBytes);
  CHECK(scanResultElementsRoom(kScanResultRecordBytes + 512u) == kScanResultElementsMaxBytes);
}

static void testLinkAndSettleGating()
{
  ScanAirHistory air{};
  const uint32_t ch[] = {2412u, 5180u};

  // Disconnected first scan (empty air history) goes on air; repeat scans within
  // kScanUnassocCooldownMs (8 s) are throttled to stop airportd scan storms.
  CHECK(scanShouldGoOnAir(air, ScanLinkState::None, 0, true, ch, 2, 1000));
  CHECK(scanShouldGoOnAir(air, ScanLinkState::None, 0, false, ch, 2, 1000));
  scanAirMark(air, ch, 2, 1000);
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::None, 0, true, ch, 2, 1000 + kScanUnassocCooldownMs - 1u));
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::None, 0, false, ch, 2, 1000 + kScanUnassocCooldownMs - 1u));
  CHECK(scanShouldGoOnAir(air, ScanLinkState::None, 0, true, ch, 2, 1000 + kScanUnassocCooldownMs));
  // Full-band scan while unassociated suppresses follow-up full/targeted scans for kScanUnassocCooldownMs.
  scanAirMark(air, nullptr, 0, 20000);
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::None, 0, true, nullptr, 0, 20000 + kScanUnassocCooldownMs - 1u));
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::None, 0, true, ch, 2, 20000 + kScanUnassocCooldownMs - 1u));
  CHECK(scanShouldGoOnAir(air, ScanLinkState::None, 0, true, nullptr, 0, 20000 + kScanUnassocCooldownMs));

  // Empty cache on Joining/Up still scans on air.
  air = ScanAirHistory{};
  CHECK(scanShouldGoOnAir(air, ScanLinkState::Joining, 0, false, ch, 2, 1000));
  CHECK(scanShouldGoOnAir(air, ScanLinkState::Up, 1000, false, ch, 2, 1000));

  // Joining and link-settle period suppress off-channel scans when held results exist.
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Joining, 999999, true, ch, 2, 1000));
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Up, 0, true, ch, 2, 1000));
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs - 1u, true, ch, 2, 1000));
  CHECK(scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, ch, 2, 1000));
}

static void testCooldownAndPartialChannels()
{
  ScanAirHistory air{};
  const uint32_t chA[] = {2412u, 2437u};
  const uint32_t chB[] = {2412u, 2462u};
  const uint32_t ch1[] = {2412u};

  // Mark chA at t=1000.
  scanAirMark(air, chA, 2, 1000);
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, chA, 2, 1000 + kScanRescanCooldownMs - 1u));
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, ch1, 1, 5000));

  // Disjoint channel forces on-air scan.
  CHECK(scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, chB, 2, 5000));
  // Full-band request (count == 0) forces on-air scan if only specific channels were marked.
  CHECK(scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, nullptr, 0, 5000));

  // After cooldown expires, chA goes on air again.
  CHECK(scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, chA, 2, 1000 + kScanRescanCooldownMs));

  // Full-band scan suppresses both targeted and full-band requests during cooldown.
  scanAirMark(air, nullptr, 0, 30000);
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, chB, 2, 30000 + kScanRescanCooldownMs - 1u));
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, nullptr, 0, 40000));
  CHECK(scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, nullptr, 0, 30000 + kScanRescanCooldownMs));

  // Clock going backwards must not falsely suppress a scan.
  CHECK(scanAirRecent(5000, 5000));
  CHECK(!scanAirRecent(5000, 4999));
  CHECK(!scanAirRecent(0, 100));
}

static void testLruEvictionOverCapacity()
{
  ScanAirHistory air{};
  // Fill all 64 slots with distinct channels at increasing timestamps.
  for (uint32_t i = 0; i < kScanAirChannelSlots; ++i) {
    const uint32_t freq = 5000u + i * 5u;
    scanAirMark(air, &freq, 1, 1000u + i);
  }
  // Insert a 65th channel: slot with oldest timestamp (5000 MHz @ 1000) must be evicted.
  const uint32_t extra = 5955u;
  scanAirMark(air, &extra, 1, 2000u);
  const uint32_t evicted = 5000u;
  const uint32_t kept = 5005u;
  CHECK(scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, &evicted, 1, 2500u));
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, &kept, 1, 2500u));
  CHECK(!scanShouldGoOnAir(air, ScanLinkState::Up, kScanLinkSettleMs, true, &extra, 1, 2500u));
  // Updating an existing entry refreshes it in place rather than duplicating.
  scanAirMark(air, &kept, 1, 3000u);
  size_t matches = 0;
  for (size_t i = 0; i < kScanAirChannelSlots; ++i) {
    if (air.mhz[i] == kept) ++matches;
  }
  CHECK(matches == 1u);
}

static void testWiringHelpersAndCaptivePortalFlow()
{
  // scanLinkStateOf mapping
  CHECK(scanLinkStateOf(false, false) == ScanLinkState::None);
  CHECK(scanLinkStateOf(false, false, true) == ScanLinkState::Joining);
  CHECK(scanLinkStateOf(true, false) == ScanLinkState::Joining);
  CHECK(scanLinkStateOf(true, true) == ScanLinkState::Up);
  CHECK(scanLinkStateOf(false, true) == ScanLinkState::None);

  // scanLinkElapsedMs (monotonic / backwards clock guard)
  CHECK(scanLinkElapsedMs(ScanLinkState::None, 1000, 50000) == 0u);
  CHECK(scanLinkElapsedMs(ScanLinkState::Joining, 1000, 50000) == 0u);
  CHECK(scanLinkElapsedMs(ScanLinkState::Up, 0, 50000) == 0u);
  CHECK(scanLinkElapsedMs(ScanLinkState::Up, 5000, 4999) == 0u);
  CHECK(scanLinkElapsedMs(ScanLinkState::Up, 5000, 20000) == 15000u);

  // scanHeldFresh (staleness boundary, 49-day uint32_t clamping, empty cache, joined BSS age 0)
  CHECK(!scanHeldFresh(1000, 1000, 0, false));
  CHECK(scanHeldFresh(1000, 1000, 0, true));
  CHECK(!scanHeldFresh(0, 1000, 3, false));
  CHECK(!scanHeldFresh(2000, 1999, 3, false));
  CHECK(scanHeldFresh(1000, 1000 + kScanHeldMaxAgeMs, 3, false));
  CHECK(!scanHeldFresh(1000, 1000 + kScanHeldMaxAgeMs + 1u, 3, false));
  CHECK(!scanHeldFresh(1000, 1000 + (1ull << 32) + 500u, 3, false));  // >49 days must not wrap to fresh
  CHECK(scanHeldFresh(1000, 1000 + (1ull << 32) + 500u, 3, true));     // joined BSS stays age 0 while up

  // Simulate campus Wi-Fi join + DHCP/captive-portal probe at t=10000..45000 ms.
  ScanAirHistory air{};
  const uint64_t linkUpAt = 10000u;
  const uint64_t publishedAt = 9000u;
  // At t=12000 (2 s after link up): 15 s settle suppresses off-channel scan even when air history is empty.
  ScanLinkState st = scanLinkStateOf(true, true);
  uint64_t linkMs = scanLinkElapsedMs(st, linkUpAt, 12000u);
  bool held = scanHeldFresh(publishedAt, 12000u, 5, true);
  CHECK(!scanShouldGoOnAir(air, st, linkMs, held, nullptr, 0, 12000u));

  // At t=25000 (15 s after link up): settle elapsed, first on-air scan is allowed and marked.
  linkMs = scanLinkElapsedMs(st, linkUpAt, 25000u);
  held = scanHeldFresh(publishedAt, 25000u, 5, true);
  CHECK(scanShouldGoOnAir(air, st, linkMs, held, nullptr, 0, 25000u));
  scanAirMark(air, nullptr, 0, 25000u);

  // At t=44999 (19.999 s after last on-air scan): 20 s cooldown suppresses repeat scan.
  linkMs = scanLinkElapsedMs(st, linkUpAt, 44999u);
  CHECK(!scanShouldGoOnAir(air, st, linkMs, held, nullptr, 0, 44999u));

  // At t=45000 (20 s after last on-air scan): cooldown elapsed, next scan allowed.
  linkMs = scanLinkElapsedMs(st, linkUpAt, 45000u);
  CHECK(scanShouldGoOnAir(air, st, linkMs, held, nullptr, 0, 45000u));
}

int main()
{
  testHeldStalenessAndResultHelpers();
  testLinkAndSettleGating();
  testCooldownAndPartialChannels();
  testLruEvictionOverCapacity();
  testWiringHelpersAndCaptivePortalFlow();
  if (gFailures) {
    std::fprintf(stderr, "FAIL: scan_policy_host (%u/%u failed)\n", gFailures, gChecks);
    return 1;
  }
  std::printf("PASS: scan_policy_host (%u checks)\n", gChecks);
  return 0;
}
