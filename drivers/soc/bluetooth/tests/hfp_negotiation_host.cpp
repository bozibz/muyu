// SPDX-License-Identifier: BSD-2-Clause-Patent
// In-memory traces of profile control only. No calls, audio, ACL or real logs.
#include "../HfpNegotiation.h"
#include <cstdio>
#include <cstdlib>
#include <type_traits>

namespace {
using H = sm8750bt::HfpNegotiation;
using C = H::Codec;
using R = H::Result;
constexpr auto hf = H::Direction::hfToAg;
constexpr auto ag = H::Direction::agToHf;
static_assert(std::is_trivially_copyable_v<H> && sizeof(H) <= 32);

#define CHECK(cond)                                                                                          \
  do {                                                                                                       \
    if (!(cond)) {                                                                                           \
      std::fprintf(stderr, "HFP trace check failed at line %d\n", __LINE__);                                 \
      std::exit(1);                                                                                          \
    }                                                                                                        \
  } while (false)

template <size_t N>
void line(H &state, H::Direction dir, const char (&text)[N], uint32_t now = 0, R expected = R::accepted)
{
  CHECK(state.feed(dir, text, N - 1, now) == expected);
}

void features(H &n, bool lc3 = false)
{
  n.start(lc3);
  CHECK(!n.pending() && !n.featuresReady && n.effective() == C::none);
  line(n, hf, "AT+BRSF=128");
  CHECK(n.pending());
  line(n, ag, "+BRSF: 512");
  CHECK(n.pending() && !n.featuresReady && !n.mutuallySupported());
  line(n, ag, "OK");
  CHECK(!n.pending() && n.mutuallySupported() && n.advertised == 0);
  CHECK(n.effective() == C::cvsd && n.selected == C::none);
}

void advertised(H &n, bool lc3 = false)
{
  features(n, lc3);
  line(n, hf, "AT+BAC=1,2,3");
  CHECK(n.pending() && !n.advertised);
  line(n, ag, "OK");
  CHECK(!n.pending() && n.advertised == 7);
}

void baseline()
{
  H n;
  line(n, hf, "AT+BRSF=128", 0, R::inactive);
  CHECK(!n.expire(UINT32_MAX));
  n.start();
  line(n, hf, "AT+BRSF=0");
  line(n, ag, "+BRSF:512");
  line(n, ag, "OK");
  CHECK(n.featuresReady && !n.mutuallySupported());
  CHECK(n.effective() == C::cvsd && n.selected == C::none);
  line(n, hf, "AT+BAC=1,2", 0, R::unsupported);
  line(n, hf, "AT+BCC", 0, R::unsupported);
  line(n, ag, "+BCS:1", 0, R::unsupported);
  n.start();
  line(n, hf, "AT+BRSF=128");
  line(n, ag, "+BRSF:128");
  line(n, ag, "OK");
  CHECK(!n.mutuallySupported());
  n.reset();
  CHECK(!n.active && !n.featuresReady && !n.hfFeatures && !n.agFeatures);
  CHECK(n.effective() == C::none && !n.advertised);
}

void negotiation()
{
  H n;
  features(n);
  line(n, hf, "AT+BCC", 0, R::outOfOrder);
  line(n, ag, "+BCS: 2", 0, R::outOfOrder);
  line(n, hf, "AT+BAC=1,2");
  line(n, ag, "OK");
  line(n, hf, "AT+BCC");
  CHECK(n.pending());
  line(n, ag, "OK");
  CHECK(n.pending());
  line(n, ag, "+BCS: 2");
  CHECK(n.pending() && n.proposed == C::msbc && n.selected == C::none && n.effective() == C::cvsd);
  line(n, hf, "AT+BCS=2");
  CHECK(n.pending() && n.selected == C::none);
  line(n, ag, "OK");
  CHECK(!n.pending() && n.selected == C::msbc && n.effective() == C::msbc && n.proposed == C::none);
  // AG-initiated negotiation and an explicit downgrade.
  line(n, ag, "+BCS:1");
  line(n, hf, "AT+BCS=1");
  line(n, ag, "ERROR", 0, R::failed);
  CHECK(!n.pending() && n.selected == C::msbc && n.proposed == C::none);
  line(n, ag, "+BCS:1");
  line(n, hf, "AT+BCS=1");
  line(n, ag, "OK");
  CHECK(n.selected == C::cvsd && n.effective() == C::cvsd);
  line(n, ag, "OK", 0, R::outOfOrder);
  line(n, ag, "+BCS:3", 0, R::unsupported);
  line(n, hf, "AT+BCS=3", 0, R::outOfOrder);
  CHECK(n.selected == C::cvsd && n.proposed == C::none);
}

void listChanges()
{
  H n;
  advertised(n);
  line(n, ag, "+BCS:3", 0, R::unsupported);
  advertised(n, true);
  line(n, ag, "+BCS:3");
  line(n, hf, "AT+BCS=3");
  line(n, ag, "OK");
  CHECK(n.selected == C::lc3);
  line(n, ag, "+BCS:2");
  line(n, hf, "AT+BAC=1,2");
  CHECK(n.proposed == C::none && n.advertised == 7);
  line(n, ag, "ERROR", 0, R::failed);
  CHECK(n.advertised == 7 && n.selected == C::lc3);
  line(n, hf, "AT+BAC=1,2");
  line(n, ag, "OK");
  CHECK(n.selected == C::none && n.advertised == 3);
  line(n, ag, "+BCS: 3", 0, R::unsupported);
  line(n, ag, "+BCS:2");
  line(n, hf, "AT+BCS=1", 0, R::outOfOrder);
  line(n, ag, "OK", 0, R::outOfOrder);
  CHECK(n.proposed == C::none && n.selected == C::none);
}

void orderAndTimeout()
{
  H n, other;
  advertised(n);
  advertised(other, true);
  const uint32_t begin = UINT32_MAX - 100;
  line(n, ag, "+BCS:2", begin);
  CHECK(!n.expire(begin + 4999u));
  line(n, hf, "AT+BCS=2", begin + 4999u);
  line(n, ag, "OK", begin + 5000u, R::timedOut);
  CHECK(!n.pending() && n.selected == C::none && n.proposed == C::none && n.advertised == 7);
  line(n, hf, "AT+BCC", 5000);
  CHECK(n.expire(10000));
  line(n, ag, "OK", 10001, R::outOfOrder);
  line(n, hf, "AT+BCC", 10002);
  line(n, ag, "+BCS:2", 10003, R::outOfOrder);
  line(n, ag, "+BCS:2", 10004);
  line(n, ag, "+BCS:1", 10005, R::outOfOrder);
  line(n, hf, "AT+BCS=2", 10006, R::outOfOrder);
  line(other, ag, "+BCS:3");
  line(other, hf, "AT+BCS=3");
  n.start();
  line(n, ag, "OK", 0, R::outOfOrder);
  line(other, ag, "OK");
  CHECK(other.selected == C::lc3 && n.effective() == C::none);
  line(other, ag, "+BCS:2");
  line(other, hf, "AT+BCS=2");
  CHECK(other.pending() && other.selected == C::lc3);
  other.reset();
  CHECK(!other.pending() && other.selected == C::none && other.proposed == C::none);
  line(other, ag, "+BCS:3", 1, R::inactive);
  line(n, hf, "AT+BRSF=128");
  CHECK(n.expire(5000) && !n.hfFeatures && !n.featuresReady);
  line(n, ag, "+BRSF: 512", 5001, R::outOfOrder);
  line(n, hf, "AT+BRSF=128", 5002);
  line(n, ag, "ERROR", 5003, R::failed);
  CHECK(!n.featuresReady && !n.hfFeatures);
}

void invalidInput()
{
  H n;
  n.start();
  line(n, ag, "AT+BRSF=128", 0, R::outOfOrder);
  line(n, hf, "AT+BRSF=", 0, R::malformed);
  line(n, hf, "AT+BRSF=-1", 0, R::malformed);
  line(n, hf, "AT+BRSF=65536", 0, R::malformed);
  line(n, hf, "AT+BRSF=99999999", 0, R::malformed);
  line(n, hf, "AT+BRSF=65535");
  line(n, ag, "+BRSF:65535");
  line(n, ag, "OK");
  CHECK(n.hfFeatures == UINT16_MAX && n.agFeatures == UINT16_MAX);
  line(n, hf, "AT+BAC=2", 0, R::unsupported);
  line(n, hf, "AT+BAC=1,4", 0, R::unsupported);
  line(n, hf, "AT+BAC=1,0", 0, R::unsupported);
  line(n, hf, "AT+BAC=1,2,2", 0, R::malformed);
  line(n, hf, "AT+BAC=1,", 0, R::malformed);
  line(n, hf, "AT+BAC=1,,2", 0, R::malformed);
  line(n, hf, "AT+BAC=1, 2", 0, R::malformed);
  CHECK(!n.advertised);
  advertised(n);
  line(n, hf, "+BCS:2", 0, R::outOfOrder);
  line(n, ag, "AT+BCC", 0, R::outOfOrder);
  line(n, ag, "+BCS:  2", 0, R::malformed);
  line(n, ag, "+BCS:20", 0, R::malformed);
  line(n, ag, "+BCS:2\r\n", 0, R::malformed);
  line(n, ag, "+BCS:2\0", 0, R::malformed);
  line(n, ag, "+BCS:2");
  line(n, hf, "AT+BCS=2");
  line(n, hf, "OK", 0, R::outOfOrder);
  line(n, ag, "OK", 0, R::outOfOrder);
  line(n, ag, "+BCS:2");
  line(n, hf, "!", 0, R::malformed);
  CHECK(n.proposed == C::none && n.selected == C::none);
  CHECK(n.feed(ag, nullptr, 2, 0) == R::malformed);
  CHECK(n.feed(ag, "OK", SIZE_MAX, 0) == R::malformed);
  CHECK(n.feed(ag, "OK", 0, 0) == R::malformed);
  CHECK(n.feed(H::Direction(42), "OK", 2, 0) == R::malformed);
  // A non-terminated line must be accepted without looking past the supplied bytes.
  const char raw[] = {'+', 'B', 'C', 'S', ':', '2'};
  CHECK(n.feed(ag, raw, sizeof raw, 0) == R::accepted);
  CHECK(n.pending());
  n.start();
  CHECK(!n.pending());
  line(n, hf, "AT+BCS=2", 0, R::outOfOrder);
  CHECK(n.selected == C::none && n.proposed == C::none && !n.advertised);
}
} // namespace

int main()
{
  baseline();
  negotiation();
  listChanges();
  orderAndTimeout();
  invalidInput();
  std::puts("HFP codec-only traces passed");
}
