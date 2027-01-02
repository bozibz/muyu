// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for WifiLinkMeta.h (ported from UniXNU-sheng@b33607a and Ath12kWifi@aa9a1b02).
#include "WifiLinkMeta.h"
#include <cstdio>
#include <cstring>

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

static void testPhyModes()
{
  CHECK(linkApplePhyMode(LinkPhyMode::Mode11a, 5180) == kApple80211Mode11a);
  CHECK(linkApplePhyMode(LinkPhyMode::Mode11b, 2412) == kApple80211Mode11b);
  CHECK(linkApplePhyMode(LinkPhyMode::Mode11g, 2437) == kApple80211Mode11g);
  CHECK(linkApplePhyMode(LinkPhyMode::Mode11n, 5200) == kApple80211Mode11n);
  CHECK(linkApplePhyMode(LinkPhyMode::Mode11ac, 5745) == kApple80211Mode11ac);
  CHECK(linkApplePhyMode(LinkPhyMode::Mode11ax, 5955) == kApple80211Mode11ax);
  CHECK(linkApplePhyMode(LinkPhyMode::Mode11be, 6115) == kApple80211Mode11be);
  CHECK(linkApplePhyMode(LinkPhyMode::Unknown, 2412) == kApple80211Mode11g);
  CHECK(linkApplePhyMode(LinkPhyMode::Unknown, 5180) == kApple80211Mode11a);
  CHECK((kApple80211SupportedModes & kApple80211Mode11ax) != 0);
  CHECK((kApple80211SupportedModes & kApple80211Mode11be) != 0);
}

static void testChannelsAndFlags()
{
  CHECK(linkChannelNumber(2412) == 1);
  CHECK(linkChannelNumber(2472) == 13);
  CHECK(linkChannelNumber(2484) == 14);
  CHECK(linkChannelNumber(2413) == 0);  // misaligned
  CHECK(linkChannelNumber(5180) == 36);
  CHECK(linkChannelNumber(5745) == 149);
  CHECK(linkChannelNumber(5825) == 165);
  CHECK(linkChannelNumber(5935) == 2);
  CHECK(linkChannelNumber(5955) == 1);
  CHECK(linkChannelNumber(7115) == 233);
  CHECK(linkChannelNumber(1000) == 0);

  CHECK(linkChannelFlags(2412, LinkBandwidth::Bw20) == (kApple80211ChanFlag2Ghz | kApple80211ChanFlag20Mhz));
  CHECK(linkChannelFlags(5180, LinkBandwidth::Bw40) == (kApple80211ChanFlag5Ghz | kApple80211ChanFlag40Mhz));
  CHECK(linkChannelFlags(5180, LinkBandwidth::Bw80) == (kApple80211ChanFlag5Ghz | kApple80211ChanFlag80Mhz));
  CHECK(linkChannelFlags(5500, LinkBandwidth::Bw160) == (kApple80211ChanFlag5Ghz | kApple80211ChanFlag160Mhz));
  CHECK(linkChannelFlags(5955, LinkBandwidth::Bw320) == (kApple80211ChanFlag6Ghz | kApple80211ChanFlag160Mhz));

  const uint16_t *freqs = nullptr;
  const size_t n = linkSupportedFrequencies(&freqs);
  CHECK(n == 38u && freqs != nullptr);
  CHECK(freqs[0] == 2412u && freqs[n - 1] == 5825u);
  for (size_t i = 0; i < n; ++i) {
    CHECK(linkChannelNumber(freqs[i]) != 0u);
    if (i > 0) CHECK(freqs[i] > freqs[i - 1]);
  }
}

static void testDropCounters()
{
  WifiDropCounters c;
  CHECK(c.total() == 0u);
  c.record(WifiDropReason::AuthTimeout);
  c.record(WifiDropReason::SaeWrongKey, 2u);
  c.record(WifiDropReason::BtCoexDeferred, 5u);
  CHECK(c.get(WifiDropReason::AuthTimeout) == 1u);
  CHECK(c.get(WifiDropReason::SaeWrongKey) == 2u);
  CHECK(c.get(WifiDropReason::BtCoexDeferred) == 5u);
  CHECK(c.total() == 8u);
  CHECK(std::strcmp(wifiDropReasonName(WifiDropReason::SaeWrongKey), "sae_wrong_key") == 0);
  CHECK(std::strcmp(wifiDropReasonName(WifiDropReason::Count), "unknown") == 0);
  c.record(WifiDropReason::Count, 99u);  // out-of-range ignored safely
  CHECK(c.total() == 8u);
  c.reset();
  CHECK(c.total() == 0u);
}

int main()
{
  testPhyModes();
  testChannelsAndFlags();
  testDropCounters();
  if (gFailures) {
    std::fprintf(stderr, "FAIL: link_meta_host (%u/%u failed)\n", gFailures, gChecks);
    return 1;
  }
  std::printf("PASS: link_meta_host (%u checks)\n", gChecks);
  return 0;
}
