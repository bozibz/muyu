// SPDX-License-Identifier: MIT
// Offline ASan/UBSan host tests for HubResume.h (ported from Snapdragon-Hackintosh test_hub_resume.cpp, extended for bus 0..3).
#include "HubResume.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianohubresume;

static int failures;
#define CHECK(c)                                                        \
  do {                                                                  \
    if (!(c)) {                                                         \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

namespace {

void testPredicatesExhaustive()
{
  // Exhaustive 65,536 status check for USB2 and USB3 when change == 0
  unsigned usb2Susp = 0, usb3Susp = 0, usb2Act = 0, usb3Act = 0;
  for (uint32_t s = 0; s <= 0xffffu; ++s) {
    const uint16_t st = uint16_t(s);
    const bool s2 = suspended(false, st, 0u);
    const bool s3 = suspended(true, st, 0u);
    const bool a2 = active(false, st);
    const bool a3 = active(true, st);
    CHECK(s2 == ((st & 0x11fu) == 0x107u));
    CHECK(s3 == ((st & 0x3ffu) == 0x263u));
    CHECK(a2 == ((st & 0x11fu) == 0x103u));
    CHECK(a3 == ((st & 0x3ffu) == 0x203u));
    CHECK(!(s2 && a2));
    CHECK(!(s3 && a3));
    if (s2) ++usb2Susp;
    if (s3) ++usb3Susp;
    if (a2) ++usb2Act;
    if (a3) ++usb3Act;
  }
  CHECK(usb2Susp == (1u << 10) && usb2Act == (1u << 10));
  CHECK(usb3Susp == (1u << 6) && usb3Act == (1u << 6));

  // Any non-zero change bit must reject suspended() for both USB2 and USB3
  for (uint32_t c = 1; c <= 0xffffu; ++c) {
    CHECK(!suspended(false, 0x0107u, uint16_t(c)));
    CHECK(!suspended(true, 0x0263u, uint16_t(c)));
  }

  // child() matching across buses 0..3 (muyu uses bus 0; multi-controller platforms use 1..3)
  for (uint32_t bus = 0; bus <= 3u; ++bus) {
    for (uint32_t p = 1; p <= 15u; ++p) {
      const uint32_t root2 = (bus << 24) | 0x100000u;
      const uint32_t root3 = (bus << 24) | 0x200000u;
      CHECK(child(root2, root2 | (p << 16), p, false));
      CHECK(!child(root2, root2 | (p << 16), p, true));
      CHECK(child(root3, root3 | (p << 16), p, true));
      CHECK(!child(root3, root3 | (p << 16), p, false));
    }
    CHECK(!child((bus << 24) | 0x100000u, (bus << 24) | 0x100000u, 0u, false));
    CHECK(!child((bus << 24) | 0x200000u, (bus << 24) | 0x200000u, 16u, true));
    // Tier-2 nested hubs (non-zero lower nibble) are excluded
    CHECK(!child((bus << 24) | 0x110000u, (bus << 24) | 0x112000u, 2u, false));
  }
  // Bus >= 4 rejected
  CHECK(!child(0x04100000u, 0x04110000u, 1u, false));
  CHECK(!child(0x04200000u, 0x04210000u, 1u, true));

  // Hub class/config/bcdUSB/protocol validation
  bool ss = false;
  CHECK(validHubClass(9u, 1u, 0x210u, 1u, ss) && !ss);
  CHECK(validHubClass(9u, 1u, 0x200u, 0u, ss) && !ss);
  CHECK(validHubClass(9u, 1u, 0x200u, 2u, ss) && !ss);
  CHECK(!validHubClass(9u, 1u, 0x200u, 3u, ss));
  CHECK(validHubClass(9u, 1u, 0x320u, 3u, ss) && ss);
  CHECK(!validHubClass(9u, 1u, 0x300u, 1u, ss));
  CHECK(!validHubClass(8u, 1u, 0x300u, 3u, ss));
  CHECK(!validHubClass(9u, 0u, 0x300u, 3u, ss));
}

void testWakeUsb2AndUsb3()
{
  // USB2 suspended port (0x0107) -> CLEAR_FEATURE(PORT_SUSPEND) -> polls to active (0x0103)
  {
    std::vector<PortRequest> reqs;
    std::vector<uint32_t> sleeps;
    unsigned getCalls = 0;
    const WakeResult r = wakePort(
        false, 3u,
        [&](PortRequest &req, void *buf, uint32_t &transferred, uint32_t timeoutMs) -> int32_t {
          CHECK(timeoutMs == 100u);
          reqs.push_back(req);
          if (req.bmRequestType == 0xa3u) {
            const uint16_t st = (++getCalls <= 2u) ? 0x0107u : 0x0103u;
            const uint8_t bytes[4] = {uint8_t(st), uint8_t(st >> 8), 0u, 0u};
            std::memcpy(buf, bytes, 4);
            transferred = 4u;
          } else {
            transferred = 0u;
          }
          return 0;
        },
        []() { return true; },
        [&](uint32_t ms) { sleeps.push_back(ms); });
    CHECK(r.attempted && r.woke && r.rc == 0);
    CHECK(r.before == 0x0107u && r.change == 0u && r.after == 0x0103u);
    CHECK(reqs.size() == 4u);
    CHECK(reqs[1].bmRequestType == 0x23u && reqs[1].bRequest == 1u && reqs[1].wValue == 2u && reqs[1].wIndex == 3u &&
          reqs[1].wLength == 0u);
    CHECK((sleeps == std::vector<uint32_t>{25u, 4u}));
  }

  // USB3 suspended port (0x0263) -> SET_FEATURE(PORT_LINK_STATE, U0) -> active (0x0203) on first poll
  {
    std::vector<PortRequest> reqs;
    std::vector<uint32_t> sleeps;
    unsigned getCalls = 0;
    const WakeResult r = wakePort(
        true, 2u,
        [&](PortRequest &req, void *buf, uint32_t &transferred, uint32_t) -> int32_t {
          reqs.push_back(req);
          if (req.bmRequestType == 0xa3u) {
            const uint16_t st = (++getCalls == 1u) ? 0x0263u : 0x0203u;
            const uint8_t bytes[4] = {uint8_t(st), uint8_t(st >> 8), 0u, 0u};
            std::memcpy(buf, bytes, 4);
            transferred = 4u;
          }
          return 0;
        },
        []() { return true; },
        [&](uint32_t ms) { sleeps.push_back(ms); });
    CHECK(r.attempted && r.woke && r.rc == 0);
    CHECK(r.before == 0x0263u && r.after == 0x0203u);
    CHECK(reqs.size() == 3u);
    CHECK(reqs[1].bmRequestType == 0x23u && reqs[1].bRequest == 3u && reqs[1].wValue == 5u && reqs[1].wIndex == 2u);
    CHECK((sleeps == std::vector<uint32_t>{2u}));
  }
}

void testWakeEdgeCases()
{
  // Already active port: no resume sent, no sleep
  {
    unsigned reqCount = 0, sleepCount = 0;
    const WakeResult r = wakePort(
        true, 1u,
        [&](PortRequest &, void *buf, uint32_t &transferred, uint32_t) -> int32_t {
          ++reqCount;
          const uint8_t bytes[4] = {0x03u, 0x02u, 0u, 0u};
          std::memcpy(buf, bytes, 4);
          transferred = 4u;
          return 0;
        },
        []() { return true; },
        [&](uint32_t) { ++sleepCount; });
    CHECK(!r.attempted && !r.woke && reqCount == 1u && sleepCount == 0u);
  }

  // Short read (< 4 bytes): refused
  {
    unsigned reqCount = 0;
    const WakeResult r = wakePort(
        false, 1u,
        [&](PortRequest &, void *buf, uint32_t &transferred, uint32_t) -> int32_t {
          ++reqCount;
          const uint8_t bytes[4] = {0x07u, 0x01u, 0u, 0u};
          std::memcpy(buf, bytes, 4);
          transferred = 2u;
          return 0;
        },
        []() { return true; },
        [](uint32_t) {});
    CHECK(!r.attempted && !r.woke && reqCount == 1u);
  }

  // Port disconnects mid-poll (!(after & 1)): stops polling immediately without further sleeps
  {
    unsigned getCalls = 0, sleeps = 0;
    const WakeResult r = wakePort(
        false, 4u,
        [&](PortRequest &req, void *buf, uint32_t &transferred, uint32_t) -> int32_t {
          if (req.bmRequestType == 0xa3u) {
            const uint16_t st = (++getCalls == 1u) ? 0x0107u : 0x0100u;
            const uint8_t bytes[4] = {uint8_t(st), uint8_t(st >> 8), 0u, 0u};
            std::memcpy(buf, bytes, 4);
            transferred = 4u;
          }
          return 0;
        },
        []() { return true; },
        [&](uint32_t) { ++sleeps; });
    CHECK(r.attempted && !r.woke && getCalls == 2u && sleeps == 1u);
  }

  // Stuck suspended: bounded to 4 post-resume polls (3 retry sleeps)
  {
    unsigned getCalls = 0, sleeps = 0;
    const WakeResult r = wakePort(
        true, 1u,
        [&](PortRequest &req, void *buf, uint32_t &transferred, uint32_t) -> int32_t {
          if (req.bmRequestType == 0xa3u) {
            ++getCalls;
            const uint8_t bytes[4] = {0x63u, 0x02u, 0u, 0u};
            std::memcpy(buf, bytes, 4);
            transferred = 4u;
          }
          return 0;
        },
        []() { return true; },
        [&](uint32_t) { ++sleeps; });
    CHECK(r.attempted && !r.woke && getCalls == 5u && sleeps == 4u);
  }

  // Service becomes inactive before resume: aborted cleanly
  {
    unsigned validChecks = 0, reqs = 0;
    const WakeResult r = wakePort(
        false, 1u,
        [&](PortRequest &, void *buf, uint32_t &transferred, uint32_t) -> int32_t {
          ++reqs;
          const uint8_t bytes[4] = {0x07u, 0x01u, 0u, 0u};
          std::memcpy(buf, bytes, 4);
          transferred = 4u;
          return 0;
        },
        [&]() { return ++validChecks == 1u; },
        [](uint32_t) {});
    CHECK(!r.attempted && !r.woke && reqs == 1u);
  }
}

}  // namespace

int main()
{
  testPredicatesExhaustive();
  testWakeUsb2AndUsb3();
  testWakeEdgeCases();
  if (failures) {
    std::printf("hub_resume_host: %d FAILURE(S)\n", failures);
    return 1;
  }
  std::printf("hub_resume_host: all passed\n");
  return 0;
}
