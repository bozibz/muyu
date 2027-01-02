// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for WifiBip.h (RFC 4493 AES-CMAC-128, MMIE IE 76, 6-byte IPN replay,
// BIP AAD masking) and WifiSta.h PMF group deauth/disassoc integration.
#include <cstdio>
#include <cstring>
#include "WifiBip.h"
#include "WifiSta.h"

using namespace pianowifi;

static int gFailures = 0;

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
      ++gFailures;                                                                          \
    }                                                                                       \
  } while (0)

static bool bytesEqual(const uint8_t *a, const uint8_t *b, uint32_t n)
{
  return std::memcmp(a, b, n) == 0;
}

static uint32_t buildGroupDeauth(uint8_t *buf, uint32_t cap, uint8_t subtype, uint8_t fc1,
                                 const uint8_t bssid[6], uint16_t reason, uint8_t keyId,
                                 uint64_t ipn, const uint8_t key[16], bool computeValidMic)
{
  if (cap < kBipFrameMin) return 0;
  std::memset(buf, 0, kBipFrameMin);
  buf[0] = subtype;   // 0xc0 deauth, 0xa0 disassoc
  buf[1] = fc1;
  // A1 = broadcast
  for (unsigned i = 0; i < 6; ++i) buf[4 + i] = 0xff;
  // A2 = BSSID, A3 = BSSID
  for (unsigned i = 0; i < 6; ++i) buf[10 + i] = bssid[i];
  for (unsigned i = 0; i < 6; ++i) buf[16 + i] = bssid[i];
  // Seq ctrl = 0x1230
  buf[22] = 0x30;
  buf[23] = 0x12;
  // Reason code (LE16)
  buf[24] = uint8_t(reason & 0xffu);
  buf[25] = uint8_t(reason >> 8);
  // MMIE (IE 76, len 16, keyId LE16, IPN 6B LE, MIC 8B)
  uint8_t *mmie = buf + 26;
  mmie[0] = 76;
  mmie[1] = 16;
  mmie[2] = keyId;
  mmie[3] = 0;
  for (unsigned i = 0; i < kBipIpnBytes; ++i) mmie[4 + i] = uint8_t(ipn >> (8 * i));
  if (computeValidMic) {
    // Construct BIP AAD || body (with zeroed MIC) directly and compute RFC 4493 CMAC.
    uint8_t input[20 + 2 + kBipMmieBytes] = {};
    input[0] = buf[0];
    input[1] = uint8_t(buf[1] & ~0x38u);
    std::memcpy(input + 2, buf + 4, 18);   // A1, A2, A3
    std::memcpy(input + 20, buf + 24, 2 + kBipMmieBytes);
    std::memset(input + sizeof(input) - kBipMicBytes, 0, kBipMicBytes);
    uint8_t tag[16] = {};
    bipCmac(key, input, uint32_t(sizeof input), tag);
    std::memcpy(mmie + 10, tag, kBipMicBytes);
  }
  return kBipFrameMin;
}

static void testRfc4493Vectors()
{
  // Official RFC 4493 Section 4 test vectors for AES-128-CMAC.
  static const uint8_t key[16] = {
      0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
      0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
  static const uint8_t msg[64] = {
      0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
      0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
      0x30, 0xc8, 0x1c, 0x46, 0xa3, 0x5c, 0xe4, 0x11, 0xe5, 0xfb, 0xc1, 0x19, 0x1a, 0x0a, 0x52, 0xef,
      0xf6, 0x9f, 0x24, 0x45, 0xdf, 0x4f, 0x9b, 0x17, 0xad, 0x2b, 0x41, 0x7b, 0xe6, 0x6c, 0x37, 0x10};
  static const uint8_t exp0[16] = {
      0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59, 0x37, 0x28, 0x7f, 0xa3, 0x7d, 0x12, 0x9b, 0x75, 0x67, 0x46};
  static const uint8_t exp16[16] = {
      0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d, 0x41, 0x44, 0xf7, 0x9b, 0xdd, 0x9d, 0xd0, 0x4a, 0x28, 0x7c};
  static const uint8_t exp40[16] = {
      0xdf, 0xa6, 0x67, 0x47, 0xde, 0x9a, 0xe6, 0x30, 0x30, 0xca, 0x32, 0x61, 0x14, 0x97, 0xc8, 0x27};
  static const uint8_t exp64[16] = {
      0x51, 0xf0, 0xbe, 0xbf, 0x7e, 0x3b, 0x9d, 0x92, 0xfc, 0x49, 0x74, 0x17, 0x79, 0x36, 0x3c, 0xfe};

  uint8_t tag[16] = {};
  bipCmac(key, msg, 0, tag);
  CHECK(bytesEqual(tag, exp0, 16));
  bipCmac(key, msg, 16, tag);
  CHECK(bytesEqual(tag, exp16, 16));
  bipCmac(key, msg, 40, tag);
  CHECK(bytesEqual(tag, exp40, 16));
  bipCmac(key, msg, 64, tag);
  CHECK(bytesEqual(tag, exp64, 16));
}

static void testMmieAndIpn()
{
  const uint8_t key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  const uint8_t bssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  uint8_t frame[kBipFrameMin + 8] = {};
  const uint32_t len = buildGroupDeauth(frame, sizeof frame, 0xc0, 0x00, bssid, 3, 4, 0x000001020304ull, key, true);
  CHECK(len == kBipFrameMin);

  uint8_t keyId = 0;
  const uint8_t *mic = nullptr, *ipn = nullptr;
  CHECK(bipParseMmie(frame, len, keyId, mic, ipn));
  CHECK(keyId == 4 && mic == frame + len - kBipMicBytes && ipn == frame + len - kBipMicBytes - kBipIpnBytes);
  CHECK(bipMicOk(key, frame, len, mic));

  // Retry (0x08), Power Management (0x10), More Data (0x20) must be masked out in BIP AAD.
  frame[1] = 0x38;
  CHECK(bipMicOk(key, frame, len, mic));
  // Non-masked bit (e.g., Protected 0x40) invalidates MIC.
  frame[1] = 0x40;
  CHECK(!bipMicOk(key, frame, len, mic));
  frame[1] = 0x00;

  // Flipping one bit in reason code or MIC fails verification.
  frame[24] ^= 0x01;
  CHECK(!bipMicOk(key, frame, len, mic));
  frame[24] ^= 0x01;
  frame[len - 1] ^= 0x80;
  CHECK(!bipMicOk(key, frame, len, mic));
  frame[len - 1] ^= 0x80;

  // Reject bad IE ID, bad IE length, high byte of key ID, key ID != 4/5, truncated frame, oversized frame.
  CHECK(!bipParseMmie(nullptr, len, keyId, mic, ipn));
  CHECK(!bipParseMmie(frame, kBipFrameMin - 1, keyId, mic, ipn));
  CHECK(!bipParseMmie(frame, kAssocFrameBytes + 1, keyId, mic, ipn));
  frame[26] = 75;
  CHECK(!bipParseMmie(frame, len, keyId, mic, ipn));
  frame[26] = 76;
  frame[27] = 15;
  CHECK(!bipParseMmie(frame, len, keyId, mic, ipn));
  frame[27] = 16;
  frame[28] = 3;
  CHECK(!bipParseMmie(frame, len, keyId, mic, ipn));
  frame[28] = 6;
  CHECK(!bipParseMmie(frame, len, keyId, mic, ipn));
  frame[28] = 5;
  frame[29] = 1;
  CHECK(!bipParseMmie(frame, len, keyId, mic, ipn));
  frame[29] = 0;
  CHECK(bipParseMmie(frame, len, keyId, mic, ipn) && keyId == 5);

  // 6-byte little-endian IPN ordering & replay rejection.
  const uint8_t ipn0[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t ipn1[6] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t ipnCarryLow[6] = {0xff, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t ipnCarryHigh[6] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
  const uint8_t ipnMsb[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x80};
  CHECK(!bipIpnNewer(ipn0, ipn0));
  CHECK(bipIpnNewer(ipn1, ipn0));
  CHECK(!bipIpnNewer(ipn0, ipn1));
  CHECK(bipIpnNewer(ipnCarryHigh, ipnCarryLow));
  CHECK(!bipIpnNewer(ipnCarryLow, ipnCarryHigh));
  CHECK(bipIpnNewer(ipnMsb, ipnCarryHigh));
  CHECK(!bipIpnNewer(ipnCarryHigh, ipnMsb));
}

static void testStaPmfBipIntegration()
{
  const uint8_t key4[16] = {
      0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
      0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};
  const uint8_t bssid[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x66};
  const uint8_t ownMac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};

  Sta s;
  s.pmf = false;
  CHECK(!staPmfArm(s, 4, key4, 1));   // refused without PMF
  s.pmf = true;
  s.assocAnswered = true;
  s.assocStatus = kDot11StatusSuccess;
  std::memcpy(s.bssid, bssid, 6);
  s.env.ownMac = ownMac;
  CHECK(!staPmfArm(s, 3, key4, 1));   // invalid key ID
  CHECK(!staPmfArm(s, 6, key4, 1));   // invalid key ID
  CHECK(!staPmfArm(s, 4, nullptr, 1));
  CHECK(staPmfArm(s, 4, key4, 10));

  uint8_t frame[kBipFrameMin] = {};
  Dot11Answer ans;

  // 1. Valid broadcast deauth with IPN 11 (> 10) -> accepted, advances lastIpn to 11.
  uint32_t len = buildGroupDeauth(frame, sizeof frame, 0xc0, 0x00, bssid, 3, 4, 11, key4, true);
  ans = dot11Classify(frame, len, ownMac, bssid);
  CHECK(ans.kind == kDot11AnsDeauth && ans.broadcast && !ans.protectedFrame);
  CHECK(staPmfEndAllowed(s, frame, len, ans));

  // 2. Exact replay (IPN 11) -> refused!
  CHECK(!staPmfEndAllowed(s, frame, len, ans));

  // 3. Older IPN (IPN 10) with valid MIC -> refused!
  len = buildGroupDeauth(frame, sizeof frame, 0xc0, 0x00, bssid, 3, 4, 10, key4, true);
  ans = dot11Classify(frame, len, ownMac, bssid);
  CHECK(!staPmfEndAllowed(s, frame, len, ans));

  // 4. Wrong key ID (5 instead of armed 4) -> refused even with newer IPN!
  len = buildGroupDeauth(frame, sizeof frame, 0xa0, 0x00, bssid, 8, 5, 12, key4, true);
  ans = dot11Classify(frame, len, ownMac, bssid);
  CHECK(ans.kind == kDot11AnsDisassoc && ans.broadcast);
  CHECK(!staPmfEndAllowed(s, frame, len, ans));

  // 5. Tampered MIC with newer IPN -> refused and does NOT advance lastIpn!
  len = buildGroupDeauth(frame, sizeof frame, 0xa0, 0x00, bssid, 8, 4, 20, key4, true);
  frame[len - 1] ^= 0x01;
  ans = dot11Classify(frame, len, ownMac, bssid);
  CHECK(!staPmfEndAllowed(s, frame, len, ans));
  // Because IPN 20 was rejected, valid IPN 12 must STILL be accepted.
  len = buildGroupDeauth(frame, sizeof frame, 0xa0, 0x08, bssid, 8, 4, 12, key4, true);
  ans = dot11Classify(frame, len, ownMac, bssid);
  CHECK(staPmfEndAllowed(s, frame, len, ans));

  // 6. Protected-bit set on broadcast management frame is forbidden by 802.11w (BIP uses MMIE, not Protected=1).
  len = buildGroupDeauth(frame, sizeof frame, 0xc0, 0x40, bssid, 3, 4, 13, key4, true);
  ans = dot11Classify(frame, len, ownMac, bssid);
  CHECK(!staPmfEndAllowed(s, frame, len, ans));

  // 7. Unprotected broadcast deauth without MMIE -> refused.
  uint8_t bare[26] = {};
  bare[0] = 0xc0;
  for (unsigned i = 0; i < 6; ++i) bare[4 + i] = 0xff;
  std::memcpy(bare + 10, bssid, 6);
  std::memcpy(bare + 16, bssid, 6);
  bare[24] = 3;
  ans = dot11Classify(bare, sizeof bare, ownMac, bssid);
  CHECK(ans.kind == kDot11AnsDeauth && ans.broadcast);
  CHECK(!staPmfEndAllowed(s, bare, sizeof bare, ans));

  // 8. Disarm wipes key material and rejects subsequent frames.
  staPmfDisarm(s);
  CHECK(!s.pmfBipHave);
  bool allZero = true;
  for (uint8_t b : s.pmfBipKey) allZero = allZero && (b == 0);
  CHECK(allZero);
  len = buildGroupDeauth(frame, sizeof frame, 0xc0, 0x00, bssid, 3, 4, 99, key4, true);
  ans = dot11Classify(frame, len, ownMac, bssid);
  CHECK(!staPmfEndAllowed(s, frame, len, ans));
}

int main()
{
  testRfc4493Vectors();
  testMmieAndIpn();
  testStaPmfBipIntegration();
  if (gFailures) {
    std::printf("bip_host: %d check(s) failed\n", gFailures);
    return 1;
  }
  std::printf("bip_host: all passed\n");
  return 0;
}
