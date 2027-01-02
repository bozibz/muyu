// SPDX-License-Identifier: BSD-2-Clause-Patent
// Coupled H4Decoder (kMax=4+2064) + ErhaiBtHciShim offline replay test (ASan + UBSan).
#include "ErhaiBtHciShim.h"
#include "HciH4.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using sm8750bt::ErhaiBtHciShim;
using sm8750bt::H4Decoder;

static std::vector<uint8_t> makeAttMtuAcl(uint16_t handle, uint8_t pbFlags, uint8_t attOpcode, uint16_t mtu)
{
  const uint16_t hdr = uint16_t((handle & 0x0fffu) | (uint16_t(pbFlags & 0x0fu) << 12));
  return {
      0x02u,
      uint8_t(hdr & 0xffu),
      uint8_t(hdr >> 8),
      0x07u, 0x00u,
      0x03u, 0x00u,
      0x04u, 0x00u,
      attOpcode,
      uint8_t(mtu & 0xffu),
      uint8_t(mtu >> 8),
  };
}

// 1. Verify H4Decoder (kMax = 4 + 2064) and ErhaiBtHciShim::rxFramer stay in exact lockstep across:
//    - 48 boot resync bytes (matches boot-serial baseline)
//    - exact kMax ACL (2064 B payload -> decoded, oversized=0)
//    - oversized ACL (2065 B and 4096 B -> skipped cleanly, oversized incremented, resyncs unchanged)
//    - immediate recovery on a 12 B BLE ATT Exchange MTU Response + Read_Local_Supported_Commands (0x1002) + 0x1005.
static void testDecoderAndShimOversizedRecovery()
{
  static_assert(H4Decoder::kMax == 4u + ErhaiBtHciShim::kTxBufBytes, "H4Decoder::kMax must match ErhaiBtHciShim::kTxBufBytes");

  H4Decoder dec;
  ErhaiBtHciShim shim;
  shim.resetController();

  std::vector<uint8_t> stream(48u, 0x00u);  // 48 non-indicator boot resync bytes

  std::vector<uint8_t> maxOkAcl(5u + 2064u, 0x22u);
  maxOkAcl[0] = 0x02u; maxOkAcl[1] = 0x40u; maxOkAcl[2] = 0x20u; maxOkAcl[3] = 0x10u; maxOkAcl[4] = 0x08u;  // 2064 LE

  std::vector<uint8_t> overAcl1(5u + 2065u, 0x33u);
  overAcl1[0] = 0x02u; overAcl1[1] = 0x40u; overAcl1[2] = 0x20u; overAcl1[3] = 0x11u; overAcl1[4] = 0x08u;  // 2065 LE

  std::vector<uint8_t> overAclBig(5u + 4096u, 0x44u);
  overAclBig[0] = 0x02u; overAclBig[1] = 0x40u; overAclBig[2] = 0x20u; overAclBig[3] = 0x00u; overAclBig[4] = 0x10u;  // 4096 LE

  const auto rsp185 = makeAttMtuAcl(0x0040u, 0x2u, 0x03u, 185u);
  const auto rsp293 = makeAttMtuAcl(0x0040u, 0x2u, 0x03u, 293u);
  std::vector<uint8_t> ev1002(71u, 0x00u);
  ev1002[0] = 0x04u; ev1002[1] = 0x0eu; ev1002[2] = 0x44u; ev1002[3] = 0x01u;
  ev1002[4] = 0x02u; ev1002[5] = 0x10u; ev1002[6] = 0x00u; ev1002[25] = 0x01u;
  const std::vector<uint8_t> ev1005 = {
      0x04u, 0x0eu, 0x0bu, 0x01u, 0x05u, 0x10u, 0x00u,
      0xfdu, 0x03u, 60u, 0x08u, 0x00u, 0x08u, 0x00u,
  };

  stream.insert(stream.end(), maxOkAcl.begin(), maxOkAcl.end());
  stream.insert(stream.end(), overAcl1.begin(), overAcl1.end());
  stream.insert(stream.end(), rsp185.begin(), rsp185.end());
  stream.insert(stream.end(), overAclBig.begin(), overAclBig.end());
  stream.insert(stream.end(), rsp293.begin(), rsp293.end());
  stream.insert(stream.end(), ev1002.begin(), ev1002.end());
  stream.insert(stream.end(), ev1005.begin(), ev1005.end());

  std::vector<std::pair<uint8_t, std::vector<uint8_t>>> decoded;
  std::vector<uint8_t> shimOut;

  // Feed in 19-byte chunks to split headers, lengths, and oversized boundaries.
  for (size_t off = 0; off < stream.size();) {
    const size_t step = std::min<size_t>(stream.size() - off, 19u);
    dec.feed(stream.data() + off, step, [&](uint8_t type, const uint8_t *pkt, size_t len) {
      if (!pkt) return;
      decoded.emplace_back(type, std::vector<uint8_t>(pkt, pkt + len));
    });
    const size_t took = shim.forwardRealRx(stream.data() + off, step, [&](const uint8_t *p, size_t n) {
      shimOut.insert(shimOut.end(), p, p + n);
      return n;
    });
    assert(took == step);
    off += step;
  }

  assert(dec.idle() && shim.rxFramer.pos == 0u);
  assert(dec.stats().resyncs == 48u);
  assert(dec.stats().oversized == 2u);
  assert(dec.stats().packets == 5u);
  assert(decoded.size() == 5u);
  assert(decoded[0].first == 0x02u && decoded[0].second.size() == 4u + 2064u);
  assert(decoded[1].first == 0x02u && decoded[1].second == std::vector<uint8_t>(rsp185.begin() + 1, rsp185.end()));
  assert(decoded[2].first == 0x02u && decoded[2].second == std::vector<uint8_t>(rsp293.begin() + 1, rsp293.end()));
  assert(decoded[3].first == 0x04u && decoded[3].second.size() == 70u);
  assert(decoded[4].first == 0x04u && decoded[4].second.size() == 13u);

  // Shim drained both oversized packets, patched 0x1002 byte 25, and learned scoMtu = 60.
  assert(shimOut.size() == stream.size() - overAcl1.size() - overAclBig.size() && shim.scoMtu == 60u);
  const size_t ev1002Off = shimOut.size() - ev1005.size() - ev1002.size();
  assert(shimOut[ev1002Off + 25u] == 0x0du);
}

// 2. Verify TX pipeline: ErhaiBtHciShim::pullFrame preserves 12 B ATT MTU Requests
//    and look-alike ACL payloads while patching LE_Set_Event_Mask (0x2001) 0x101f -> 0x185f.
static void testTxShimAndLeMaskPatcherInterleaved()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  const std::vector<uint8_t> leMaskCmd = {
      0x01u, 0x01u, 0x20u, 0x08u, 0x1fu, 0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
  };
  const auto req185 = makeAttMtuAcl(0x0040u, 0x0u, 0x02u, 185u);
  const auto req293 = makeAttMtuAcl(0x0040u, 0x0u, 0x02u, 293u);

  // ACL frame whose payload looks identical to LE_Set_Event_Mask (0x2001) must remain untouched.
  std::vector<uint8_t> lookAlikeAcl = {0x02u, 0x40u, 0x00u, 0x0cu, 0x00u};
  lookAlikeAcl.insert(lookAlikeAcl.end(), leMaskCmd.begin(), leMaskCmd.end());

  std::vector<uint8_t> wire;
  wire.insert(wire.end(), leMaskCmd.begin(), leMaskCmd.end());
  wire.insert(wire.end(), req185.begin(), req185.end());
  wire.insert(wire.end(), lookAlikeAcl.begin(), lookAlikeAcl.end());
  wire.insert(wire.end(), req293.begin(), req293.end());

  size_t pos = 0;
  std::vector<std::vector<uint8_t>> sent;
  while (pos < wire.size()) {
    const int rc = shim.pullFrame([&](uint8_t *dst, uint32_t max) -> uint32_t {
      const size_t avail = wire.size() - pos;
      const size_t n = std::min<size_t>(avail, std::min<size_t>(max, 3u));
      if (n) {
        std::memcpy(dst, wire.data() + pos, n);
        pos += n;
      }
      return uint32_t(n);
    });
    if (rc == 0) continue;
    assert(rc == 1);
    sent.emplace_back(shim.txBuf, shim.txBuf + shim.txHave);
    shim.consumeForwarded();
  }

  assert(sent.size() == 4u);
  assert(shim.leMaskCount == 1u && shim.leMaskPatched == 1u);
  assert(shim.lastLeMaskFrom == 0x101fu && shim.lastLeMaskTo == 0x185fu);
  assert(sent[0][4] == 0x5fu && sent[0][5] == 0x18u);
  assert(sent[1] == req185);
  assert(sent[2] == lookAlikeAcl);
  assert(sent[3] == req293);
}

}  // namespace

int main()
{
  testDecoderAndShimOversizedRecovery();
  testTxShimAndLeMaskPatcherInterleaved();
  std::puts("h4_decoder_replay: H4Decoder kMax/oversized lockstep + H4LeMaskPatcher + ErhaiBtHciShim PASS");
  return 0;
}
