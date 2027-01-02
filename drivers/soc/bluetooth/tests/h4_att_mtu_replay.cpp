// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline H4 / BLE ATT MTU replay suite for ErhaiBtHciShim (ASan + UBSan).
#include "ErhaiBtHciShim.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using sm8750bt::ErhaiBtHciShim;

struct ByteFifo {
  std::vector<uint8_t> bytes;
  size_t pos = 0;

  void push(const uint8_t *p, size_t n) { bytes.insert(bytes.end(), p, p + n); }
  void push(const std::vector<uint8_t> &v) { bytes.insert(bytes.end(), v.begin(), v.end()); }
  void push(std::initializer_list<uint8_t> il) { bytes.insert(bytes.end(), il.begin(), il.end()); }
  size_t remaining() const { return bytes.size() - pos; }

  uint32_t take(uint8_t *out, uint32_t max)
  {
    const size_t avail = remaining();
    const size_t n = avail < max ? avail : max;
    if (n) {
      std::memcpy(out, bytes.data() + pos, n);
      pos += n;
    }
    return uint32_t(n);
  }
};

// Build a 12-byte unfragmented H4 ACL frame carrying an ATT Exchange MTU Request (0x02) or Response (0x03).
static std::vector<uint8_t> makeAttMtuAcl(uint16_t handle, uint8_t pbFlags, uint8_t attOpcode, uint16_t mtu)
{
  const uint16_t hdr = uint16_t((handle & 0x0fffu) | (uint16_t(pbFlags & 0x0fu) << 12));
  return {
      0x02u,
      uint8_t(hdr & 0xffu),
      uint8_t(hdr >> 8),
      0x07u, 0x00u,                    // ACL length = 4 (L2CAP) + 3 (ATT)
      0x03u, 0x00u,                    // L2CAP length = 3
      0x04u, 0x00u,                    // L2CAP CID = 0x0004 (ATT)
      attOpcode,                       // 0x02 = Exchange MTU Request, 0x03 = Exchange MTU Response
      uint8_t(mtu & 0xffu),
      uint8_t(mtu >> 8),
  };
}

static std::vector<uint8_t> makeAttErrorAcl(uint16_t handle, uint8_t reqOpcode, uint16_t attrHandle, uint8_t errCode)
{
  const uint16_t hdr = uint16_t((handle & 0x0fffu) | (0x2u << 12));
  return {
      0x02u,
      uint8_t(hdr & 0xffu),
      uint8_t(hdr >> 8),
      0x09u, 0x00u,                    // ACL length = 4 (L2CAP) + 5 (ATT Error Response)
      0x05u, 0x00u,
      0x04u, 0x00u,
      0x01u,                           // ATT Error Response
      reqOpcode,
      uint8_t(attrHandle & 0xffu),
      uint8_t(attrHandle >> 8),
      errCode,
  };
}

static std::vector<uint8_t> makeNocpEvent(uint16_t handle, uint16_t completed)
{
  return {
      0x04u, 0x13u, 0x05u, 0x01u,
      uint8_t(handle & 0xffu), uint8_t(handle >> 8),
      uint8_t(completed & 0xffu), uint8_t(completed >> 8),
  };
}

static std::vector<uint8_t> makeLeConnCompleteEvent(uint16_t handle)
{
  std::vector<uint8_t> ev(3 + 19, 0x00u);
  ev[0] = 0x04u;
  ev[1] = 0x3eu;
  ev[2] = 19u;
  ev[3] = 0x01u;                       // LE Connection Complete
  ev[4] = 0x00u;                       // status = success
  ev[5] = uint8_t(handle & 0xffu);
  ev[6] = uint8_t(handle >> 8);
  ev[7] = 0x00u;                       // role = central
  return ev;
}

static std::vector<uint8_t> makeLeRemoteFeaturesEvent(uint16_t handle)
{
  std::vector<uint8_t> ev(3 + 12, 0x00u);
  ev[0] = 0x04u;
  ev[1] = 0x3eu;
  ev[2] = 12u;
  ev[3] = 0x04u;                       // LE Read Remote Features Complete
  ev[4] = 0x00u;
  ev[5] = uint8_t(handle & 0xffu);
  ev[6] = uint8_t(handle >> 8);
  ev[7] = 0x21u;                       // LE Encryption + LE Data Packet Length Extension
  return ev;
}

static std::vector<uint8_t> makeLeDataLengthChangeEvent(uint16_t handle, uint16_t octets)
{
  return {
      0x04u, 0x3eu, 0x0bu, 0x07u,
      uint8_t(handle & 0xffu), uint8_t(handle >> 8),
      uint8_t(octets & 0xffu), uint8_t(octets >> 8), 0x48u, 0x08u,
      uint8_t(octets & 0xffu), uint8_t(octets >> 8), 0x48u, 0x08u,
  };
}

static std::vector<uint8_t> makeLePhyUpdateEvent(uint16_t handle)
{
  return {
      0x04u, 0x3eu, 0x06u, 0x0cu, 0x00u,
      uint8_t(handle & 0xffu), uint8_t(handle >> 8),
      0x02u, 0x02u,                    // 2M TX/RX PHY
  };
}

static std::vector<uint8_t> makeReadLocalSupportedCmdsReply(uint8_t byte18)
{
  std::vector<uint8_t> ev(71, 0x00u);
  ev[0] = 0x04u;
  ev[1] = 0x0eu;
  ev[2] = 0x44u;
  ev[3] = 0x01u;
  ev[4] = 0x02u;
  ev[5] = 0x10u;
  ev[6] = 0x00u;
  ev[25] = byte18;
  return ev;
}

static std::vector<uint8_t> makeReadBufferSizeReply(uint8_t scoMtu)
{
  return {
      0x04u, 0x0eu, 0x0bu, 0x01u, 0x05u, 0x10u, 0x00u,
      0xfdu, 0x03u, scoMtu, 0x08u, 0x00u, 0x08u, 0x00u,
  };
}

// Parse a complete host-side H4 RX byte stream into whole packets; asserts zero framing error or truncation.
static std::vector<std::vector<uint8_t>> parseH4RxFrames(const std::vector<uint8_t> &stream)
{
  std::vector<std::vector<uint8_t>> frames;
  size_t off = 0;
  while (off < stream.size()) {
    const uint8_t type = stream[off];
    size_t total = 0;
    if (type == 0x04u) {
      assert(off + 3 <= stream.size());
      total = 3u + size_t(stream[off + 2]);
    } else if (type == 0x03u) {
      assert(off + 4 <= stream.size());
      total = 4u + size_t(stream[off + 3]);
    } else if (type == 0x02u) {
      assert(off + 5 <= stream.size());
      total = 5u + (size_t(stream[off + 3]) | (size_t(stream[off + 4]) << 8));
    } else if (type == 0x05u) {
      assert(off + 5 <= stream.size());
      total = 5u + ((size_t(stream[off + 3]) | (size_t(stream[off + 4]) << 8)) & 0x3fffu);
    } else {
      assert(false && "unexpected H4 indicator in host RX stream");
    }
    assert(off + total <= stream.size());
    frames.emplace_back(stream.begin() + ptrdiff_t(off), stream.begin() + ptrdiff_t(off + total));
    off += total;
  }
  return frames;
}

// Mirror of Sm8750Bluetooth::pump() flush() + drainShimRx() over a bounded TTY RX FIFO.
struct PumpRxHarness {
  ErhaiBtHciShim shim;
  std::vector<uint8_t> gStream;
  std::vector<uint8_t> ttyRx;
  size_t ttyCap = 32768;

  size_t receive(const uint8_t *buf, size_t len)
  {
    const size_t freeSpace = ttyRx.size() < ttyCap ? (ttyCap - ttyRx.size()) : 0;
    const size_t n = std::min(len, freeSpace);
    if (n) ttyRx.insert(ttyRx.end(), buf, buf + n);
    return n;
  }

  void drainShimRx()
  {
    if (shim.rxFramer.pos != 0 || !shim.rxAvailable()) return;
    (void)shim.drainRx([&](const uint8_t *buf, size_t len) -> size_t {
      return receive(buf, len);
    });
  }

  void flush()
  {
    drainShimRx();
    while (!gStream.empty() && !(shim.rxFramer.pos == 0 && shim.rxAvailable())) {
      const size_t taken = shim.forwardRealRx(gStream.data(), gStream.size(),
          [&](const uint8_t *buf, size_t len) -> size_t { return receive(buf, len); });
      if (taken) gStream.erase(gStream.begin(), gStream.begin() + ptrdiff_t(taken));
      drainShimRx();
      if (!taken) break;
    }
  }
};

// 1. 12 B BLE ATT Exchange MTU Request (185 / 293) and Response, ATT Error, and multi-fragment PB=10/01 ACL
// across every split point, byte-by-byte reads, glued frames, and TTY short writes.
static void testAttMtu12ByteSplitAndGlued()
{
  const auto req185 = makeAttMtuAcl(0x0040u, 0x0u, 0x02u, 185u);
  const auto req293 = makeAttMtuAcl(0x0040u, 0x0u, 0x02u, 293u);
  const auto rsp185 = makeAttMtuAcl(0x0040u, 0x2u, 0x03u, 185u);
  const auto rsp293 = makeAttMtuAcl(0x0040u, 0x2u, 0x03u, 293u);
  const auto errRsp = makeAttErrorAcl(0x0040u, 0x02u, 0x0000u, 0x06u);
  assert(req185.size() == 12u && req293.size() == 12u && rsp185.size() == 12u && rsp293.size() == 12u);

  // TX: every 2-way split point 1..11 and byte-by-byte for both MTU 185 and 293.
  for (const auto &pkt : {req185, req293}) {
    for (size_t cut = 1; cut < pkt.size(); ++cut) {
      ErhaiBtHciShim shim;
      shim.resetController();
      ByteFifo tx;
      tx.push(pkt.data(), cut);
      assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 0);
      assert(shim.txPending());
      tx.push(pkt.data() + cut, pkt.size() - cut);
      assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 1);
      assert(shim.txHave == pkt.size() && std::memcmp(shim.txBuf, pkt.data(), pkt.size()) == 0);
      shim.consumeForwarded();
      assert(!shim.txPending());
    }
  }

  // RX: every 2-way split point 1..11 and every short-write cap 1..12 for MTU Response 185/293 + ATT Error.
  for (const auto &pkt : {rsp185, rsp293, errRsp}) {
    for (size_t cut = 1; cut < pkt.size(); ++cut) {
      for (size_t cap = 1; cap <= pkt.size(); ++cap) {
        PumpRxHarness h;
        h.shim.resetController();
        h.ttyCap = cap;
        std::vector<uint8_t> collected;
        auto pushAndDrain = [&](const uint8_t *p, size_t n) {
          h.gStream.insert(h.gStream.end(), p, p + n);
          for (;;) {
            h.flush();
            if (!h.ttyRx.empty()) {
              collected.insert(collected.end(), h.ttyRx.begin(), h.ttyRx.end());
              h.ttyRx.clear();
            }
            if (h.gStream.empty()) break;
          }
        };
        pushAndDrain(pkt.data(), cut);
        pushAndDrain(pkt.data() + cut, pkt.size() - cut);
        assert(collected == pkt);
        assert(h.shim.rxFramer.pos == 0);
      }
    }
  }

  // Multi-fragment ACL (PB=10 start + PB=01 continuation) glued with NOCP 0x13 and 12 B ATT MTU Response.
  const std::vector<uint8_t> fragStart = {0x02u, 0x40u, 0x20u, 0x05u, 0x00u, 0x03u, 0x00u, 0x04u, 0x00u, 0x03u};
  const std::vector<uint8_t> fragCont  = {0x02u, 0x40u, 0x10u, 0x02u, 0x00u, 0xb9u, 0x00u};
  const auto nocp = makeNocpEvent(0x0040u, 1u);
  std::vector<uint8_t> glued;
  glued.insert(glued.end(), fragStart.begin(), fragStart.end());
  glued.insert(glued.end(), nocp.begin(), nocp.end());
  glued.insert(glued.end(), fragCont.begin(), fragCont.end());
  glued.insert(glued.end(), rsp293.begin(), rsp293.end());

  ErhaiBtHciShim shim;
  shim.resetController();
  std::vector<uint8_t> out;
  for (uint8_t b : glued) {
    const size_t took = shim.forwardRealRx(&b, 1u, [&](const uint8_t *p, size_t n) {
      out.insert(out.end(), p, p + n);
      return n;
    });
    assert(took == 1u);
  }
  assert(out == glued && shim.rxFramer.pos == 0);
  const auto frames = parseH4RxFrames(out);
  assert(frames.size() == 4u && frames[0] == fragStart && frames[1] == nocp && frames[2] == fragCont && frames[3] == rsp293);
}

// 2. H4 TX short writes, budget clamping, rxBuf backpressure, wraparound drainRx, and short-write RX filtering.
static void testTxShortWritesAndRxBackpressure()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // Fill rxBuf (1024 B) with 0xfc79 synthetic replies (13 B each): 78 * 13 = 1014 B fit, 79th must backpressure.
  ByteFifo tx;
  for (unsigned i = 0; i < 80u; ++i) tx.push({0x01u, 0x79u, 0xfcu, 0x00u});
  unsigned handled = 0;
  for (;;) {
    const size_t before = tx.remaining();
    const int rc = shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, std::min<uint32_t>(m, 2u)); });
    if (rc == 0) {
      if (tx.remaining() == before) break;  // genuinely stalled on rxBuf full (or empty FIFO)
      continue;                             // short read made forward progress
    }
    assert(rc == 2);
    ++handled;
  }
  assert(handled == 78u && shim.rxAvailable() == 78u * 13u);
  assert(shim.txPending());  // 79th VSC is retained intact in txBuf awaiting rxBuf room.

  // Drain 20 bytes in 3-byte short writes -> forces rxHead != 0 and later wraparound across kRxBufBytes.
  std::vector<uint8_t> drained;
  size_t allow = 10u;
  const size_t d1 = shim.drainRx([&](const uint8_t *p, size_t n) -> size_t {
    const size_t k = std::min({n, allow, size_t(3u)});
    drained.insert(drained.end(), p, p + k);
    allow -= k;
    return k;
  });
  assert(d1 == 10u && shim.rxAvailable() == 78u * 13u - 10u);

  // Now the 79th VSC fits (wraps around rxBuf end!), and after draining more the 80th fits too.
  assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 2);
  assert(shim.vscCount == 79u);
  assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 0);
  assert(shim.txPending());  // 80th still blocked.

  // Drain everything with 5-byte short writes, then finish 80th VSC.
  auto drainAllShort = [&](size_t step) {
    while (shim.rxAvailable()) {
      const size_t got = shim.drainRx([&](const uint8_t *p, size_t n) -> size_t {
        const size_t k = std::min(n, step);
        drained.insert(drained.end(), p, p + k);
        return k;
      });
      assert(got > 0);
    }
  };
  drainAllShort(5u);
  assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 2);
  assert(!shim.txPending() && shim.vscCount == 80u);
  drainAllShort(1u);
  assert(drained.size() == 80u * 13u);
  const auto frames = parseH4RxFrames(drained);
  assert(frames.size() == 80u);
  for (const auto &f : frames) {
    assert(f.size() == 13u && f[0] == 0x04u && f[1] == 0x0eu && f[4] == 0x79u && f[5] == 0xfcu && f[7] == 0xb8u);
  }

  // Short-write forwardRealRx across 0x1002 (byte-25 patch) and 0x1005 (scoMtu byte-9 capture).
  auto ev1002 = makeReadLocalSupportedCmdsReply(0x83u);
  auto ev1005 = makeReadBufferSizeReply(60u);
  std::vector<uint8_t> combined;
  combined.insert(combined.end(), ev1002.begin(), ev1002.end());
  combined.insert(combined.end(), ev1005.begin(), ev1005.end());

  shim.resetController();
  std::vector<uint8_t> rxOut;
  size_t off = 0;
  size_t cap = 1;
  while (off < combined.size()) {
    const size_t took = shim.forwardRealRx(combined.data() + off, combined.size() - off,
        [&](const uint8_t *p, size_t n) -> size_t {
          const size_t k = std::min(n, cap);
          rxOut.insert(rxOut.end(), p, p + k);
          return k;
        });
    assert(took == std::min(combined.size() - off, cap));
    off += took;
    cap = (cap % 11u) + 1u;
  }
  assert(rxOut.size() == combined.size());
  assert(rxOut[25] == 0x8fu && shim.scoMtu == 60u && shim.rxFramer.pos == 0);
}

// 3. TTY close/reopen (resetSession) vs controller power cycle (resetController).
static void testTtyCloseReopenAndControllerReset()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // Establish random address, SCO MTU, pending partial ACL TX, active oversized discard, and queued synthetic RX.
  ByteFifo tx;
  tx.push({0x01u, 0x05u, 0x20u, 0x06u, 0xc0u, 0x11u, 0x22u, 0x33u, 0x44u, 0xc5u});  // LE_Set_Random_Address
  assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 1);
  shim.consumeForwarded();
  assert(shim.hasRandomAddress);

  // Controller starts a 12 B ATT MTU Response (first 5 B delivered before close), then host queues a VSC + partial ACL TX.
  const auto rsp185 = makeAttMtuAcl(0x0040u, 0x2u, 0x03u, 185u);
  std::vector<uint8_t> rxDrop;
  assert(shim.forwardRealRx(rsp185.data(), 5u, [&](const uint8_t *p, size_t n) {
    rxDrop.insert(rxDrop.end(), p, p + n);
    return n;
  }) == 5u);
  assert(shim.rxFramer.pos == 5u);

  tx.push({0x01u, 0x79u, 0xfcu, 0x00u});  // queues 13 B synthetic reply while mid-RX-frame
  assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 2);
  assert(shim.rxAvailable() == 13u);

  // Partial 12 B ATT MTU Request left mid-write when client closes TTY.
  tx.push({0x02u, 0x40u, 0x00u});
  assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 0);
  assert(shim.txPending());

  // TTY close -> resetSession(): discards partial TX + queued synthetic RX, preserves rxFramer & controller state.
  shim.resetSession();
  assert(!shim.txPending() && shim.rxAvailable() == 0u);
  assert(shim.rxFramer.pos == 5u && shim.hasRandomAddress);

  // Finish the remaining 7 bytes of that in-flight RX packet; rxFramer returns cleanly to 0.
  assert(shim.forwardRealRx(rsp185.data() + 5u, 7u, [&](const uint8_t *p, size_t n) {
    rxDrop.insert(rxDrop.end(), p, p + n);
    return n;
  }) == 7u);
  assert(shim.rxFramer.pos == 0u);

  // Reopened session immediately sends clean ATT MTU Request (293) with no contamination from pre-close partial TX.
  const auto req293 = makeAttMtuAcl(0x0040u, 0x0u, 0x02u, 293u);
  tx.push(req293);
  assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 1);
  assert(shim.txHave == req293.size() && std::memcmp(shim.txBuf, req293.data(), req293.size()) == 0);
  shim.consumeForwarded();

  // Active oversized txDiscard also clears cleanly on resetSession().
  tx.push({0x02u, 0x40u, 0x00u, 0xb8u, 0x0bu, 0xaau, 0xbbu});  // 3000 B ACL, only 2 payload bytes arrived
  assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 0);
  assert(shim.txDiscard == 2998u && shim.txPending());
  shim.resetSession();
  assert(!shim.txPending() && shim.txDiscard == 0u);

  // Controller reset clears rxFramer, hasRandomAddress, advSetRandomMask, scoMtu, TX and RX.
  assert(shim.forwardRealRx(rsp185.data(), 4u, [&](const uint8_t *, size_t n) { return n; }) == 4u);
  assert(shim.rxFramer.pos == 4u);
  shim.resetController();
  assert(shim.rxFramer.pos == 0u && !shim.hasRandomAddress && shim.advSetRandomMask == 0u && shim.scoMtu == 0u);
}

// 4. H4 oversized TX (> kTxBufBytes) and RX recovery (#74).
static void testOversizedTxAndRxRecovery()
{
  const auto req185 = makeAttMtuAcl(0x0040u, 0x0u, 0x02u, 185u);
  const auto rsp185 = makeAttMtuAcl(0x0040u, 0x2u, 0x03u, 185u);

  // 4a. TX exact kTxBufBytes boundary: 2059 B ACL payload (total 2064 B) is forwarded; 2060 B (total 2065 B) is dropped.
  {
    ErhaiBtHciShim shim;
    shim.resetController();
    std::vector<uint8_t> maxAcl(5u + 2059u, 0x33u);
    maxAcl[0] = 0x02u; maxAcl[1] = 0x40u; maxAcl[2] = 0x00u; maxAcl[3] = 0x0bu; maxAcl[4] = 0x08u;  // 2059 LE
    std::vector<uint8_t> overAcl1(5u + 2060u, 0x44u);
    overAcl1[0] = 0x02u; overAcl1[1] = 0x40u; overAcl1[2] = 0x00u; overAcl1[3] = 0x0cu; overAcl1[4] = 0x08u;  // 2060 LE

    ByteFifo tx;
    tx.push(maxAcl);
    tx.push(overAcl1);
    tx.push(req185);

    assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 1);
    assert(shim.txHave == maxAcl.size() && std::memcmp(shim.txBuf, maxAcl.data(), maxAcl.size()) == 0);
    shim.consumeForwarded();

    // Next pullFrame must drain overAcl1 completely and immediately return req185 in one call.
    assert(shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 1);
    assert(shim.txHave == req185.size() && std::memcmp(shim.txBuf, req185.data(), req185.size()) == 0);
    shim.consumeForwarded();
    assert(tx.remaining() == 0u);
  }

  // 4b. Multi-chunk oversized TX already buffered in FIFO (> kTxBufBytes, e.g., 3000 B ACL + 16383 B ISO + 12 B ATT MTU Req).
  // Regression for ErhaiBtHciShim::pullFrame() returning 0 after the first 2064 B discard chunk even when got == want.
  {
    ErhaiBtHciShim shim;
    shim.resetController();

    std::vector<uint8_t> bigAcl(5u + 3000u, 0x55u);
    bigAcl[0] = 0x02u; bigAcl[1] = 0x40u; bigAcl[2] = 0x00u; bigAcl[3] = 0xb8u; bigAcl[4] = 0x0bu;
    // Embed fake HCI_Reset and 0xfc79 inside payload to verify they are drained, never interpreted.
    const uint8_t fakeCmds[] = {0x01u, 0x03u, 0x0cu, 0x00u, 0x01u, 0x79u, 0xfcu, 0x00u};
    std::memcpy(bigAcl.data() + 2069u, fakeCmds, sizeof(fakeCmds));

    std::vector<uint8_t> maxIso(5u + 16383u, 0xaau);
    maxIso[0] = 0x05u; maxIso[1] = 0x10u; maxIso[2] = 0x00u; maxIso[3] = 0xffu; maxIso[4] = 0x3fu;  // 16383 (14-bit max)

    ByteFifo tx;
    tx.push(bigAcl);
    tx.push(maxIso);
    tx.push(req185);

    // Single pullFrame() must drain both multi-chunk oversized frames and immediately return req185!
    const int rc = shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); });
    assert(rc == 1);
    assert(shim.txHave == req185.size() && std::memcmp(shim.txBuf, req185.data(), req185.size()) == 0);
    assert(shim.vscCount == 0u && shim.txDiscard == 0u && tx.remaining() == 0u);
    shim.consumeForwarded();
  }

  // 4c. RX full-MTU ACL (2064 B) split across arbitrary chunks followed immediately by 12 B ATT MTU Response + 0x1002 + 0x1005.
  {
    ErhaiBtHciShim shim;
    shim.resetController();
    std::vector<uint8_t> bigRxAcl(5u + 2064u, 0x77u);
    bigRxAcl[0] = 0x02u; bigRxAcl[1] = 0x40u; bigRxAcl[2] = 0x20u; bigRxAcl[3] = 0x10u; bigRxAcl[4] = 0x08u;
    const auto ev1002 = makeReadLocalSupportedCmdsReply(0x01u);
    const auto ev1005 = makeReadBufferSizeReply(48u);
    // Embed a look-alike 0x1002 inside bigRxAcl to verify rxFramer does NOT patch inside oversized ACL payload.
    std::memcpy(bigRxAcl.data() + 100u, ev1002.data(), ev1002.size());

    std::vector<uint8_t> stream;
    stream.insert(stream.end(), bigRxAcl.begin(), bigRxAcl.end());
    stream.insert(stream.end(), rsp185.begin(), rsp185.end());
    stream.insert(stream.end(), ev1002.begin(), ev1002.end());
    stream.insert(stream.end(), ev1005.begin(), ev1005.end());

    std::vector<uint8_t> out;
    for (size_t off = 0; off < stream.size();) {
      const size_t step = std::min<size_t>(stream.size() - off, 137u);
      const size_t took = shim.forwardRealRx(stream.data() + off, step, [&](const uint8_t *p, size_t n) {
        out.insert(out.end(), p, p + n);
        return n;
      });
      assert(took == step);
      off += took;
    }
    assert(shim.rxFramer.pos == 0u && shim.scoMtu == 48u);
    const auto frames = parseH4RxFrames(out);
    assert(frames.size() == 4u);
    assert(frames[0] == bigRxAcl);  // look-alike inside ACL stayed untouched!
    assert(frames[1] == rsp185);
    assert(frames[2][25] == 0x0du);  // real 0x1002 after oversized ACL was patched!
    assert(frames[3] == ev1005);
  }
}

// 5. LE link-up interleaved ACL + Command/Event + pending synthetic VSC boundary (#123).
static void testLeLinkInterleavedSyntheticBoundary()
{
  const auto rsp185 = makeAttMtuAcl(0x0040u, 0x2u, 0x03u, 185u);
  const auto rsp293 = makeAttMtuAcl(0x0040u, 0x2u, 0x03u, 293u);
  const auto leConn = makeLeConnCompleteEvent(0x0040u);
  const auto leFeat = makeLeRemoteFeaturesEvent(0x0040u);
  const auto leDle  = makeLeDataLengthChangeEvent(0x0040u, 251u);
  const auto lePhy  = makeLePhyUpdateEvent(0x0040u);
  const auto nocp   = makeNocpEvent(0x0040u, 1u);

  // 5a. Regression for pending synthetic VSC reply starved across glued real RX frames:
  // Read 1 delivers 5 B of a 12 B ACL frame -> host sends 0xfc79 (queues 13 B reply) ->
  // Read 2 delivers remaining 7 B of ACL #1 glued with 12 B ATT MTU Response + 4 B head of next event.
  // forwardRealRx MUST stop at byte 7 (frame boundary) so drainShimRx emits the 13 B reply cleanly
  // between ACL #1 and ATT MTU Response, and flush() MUST loop so ATT MTU Response is NOT stranded in gStream!
  {
    PumpRxHarness h;
    h.shim.resetController();

    // Read 1: first 5 bytes of rsp185.
    h.gStream.insert(h.gStream.end(), rsp185.begin(), rsp185.begin() + 5);
    h.flush();
    assert(h.gStream.empty() && h.shim.rxFramer.pos == 5u && h.ttyRx.size() == 5u);

    // Host sends 0xfc79 while real RX is mid-frame.
    ByteFifo tx;
    tx.push({0x01u, 0x79u, 0xfcu, 0x00u});
    assert(h.shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 2);
    assert(h.shim.rxAvailable() == 13u);
    h.drainShimRx();
    assert(h.shim.rxAvailable() == 13u && h.ttyRx.size() == 5u);  // Must NOT inject mid-frame!

    // Read 2: remaining 7 bytes of rsp185 glued with full rsp293 + first 4 bytes of nocp (partial!).
    h.gStream.insert(h.gStream.end(), rsp185.begin() + 5, rsp185.end());
    h.gStream.insert(h.gStream.end(), rsp293.begin(), rsp293.end());
    h.gStream.insert(h.gStream.end(), nocp.begin(), nocp.begin() + 4);
    h.flush();

    // Synthetic reply MUST be drained immediately at the rsp185 boundary, and rsp293 + partial nocp MUST NOT stay stranded!
    assert(h.shim.rxAvailable() == 0u);
    assert(h.gStream.empty());
    assert(h.shim.rxFramer.pos == 4u);

    // Read 3: remaining 4 bytes of nocp.
    h.gStream.insert(h.gStream.end(), nocp.begin() + 4, nocp.end());
    h.flush();
    assert(h.gStream.empty() && h.shim.rxFramer.pos == 0u);

    const auto frames = parseH4RxFrames(h.ttyRx);
    assert(frames.size() == 4u);
    assert(frames[0] == rsp185);
    assert(frames[1].size() == 13u && frames[1][0] == 0x04u && frames[1][4] == 0x79u && frames[1][5] == 0xfcu);
    assert(frames[2] == rsp293);
    assert(frames[3] == nocp);
  }

  // 5a-2. Multi-chunk (> 256 B) remaining real ACL frame + glued 12 B ATT MTU Response with pending VSC reply.
  {
    PumpRxHarness h;
    h.shim.resetController();
    std::vector<uint8_t> bigAcl(5u + 320u, 0x66u);
    bigAcl[0] = 0x02u; bigAcl[1] = 0x40u; bigAcl[2] = 0x20u; bigAcl[3] = 0x40u; bigAcl[4] = 0x01u;  // 320 B payload

    // First 20 B of bigAcl delivered (305 B remaining > 256 B tmp buffer!).
    h.gStream.insert(h.gStream.end(), bigAcl.begin(), bigAcl.begin() + 20);
    h.flush();
    assert(h.gStream.empty() && h.shim.rxFramer.pos == 20u);

    ByteFifo tx;
    tx.push({0x01u, 0x79u, 0xfcu, 0x00u});
    assert(h.shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); }) == 2);
    assert(h.shim.rxAvailable() == 13u);

    // Remaining 305 B of bigAcl glued with 12 B rsp185.
    h.gStream.insert(h.gStream.end(), bigAcl.begin() + 20, bigAcl.end());
    h.gStream.insert(h.gStream.end(), rsp185.begin(), rsp185.end());
    h.flush();
    assert(h.gStream.empty() && h.shim.rxAvailable() == 0u && h.shim.rxFramer.pos == 0u);
    const auto frames = parseH4RxFrames(h.ttyRx);
    assert(frames.size() == 3u && frames[0] == bigAcl && frames[1].size() == 13u && frames[2] == rsp185);
  }

  // 5b. Full LE link-up + ATT MTU negotiation with interleaved VSCs, look-alike ACLs, and short TTY RX FIFO (17 B).
  {
    PumpRxHarness h;
    h.shim.resetController();
    h.shim.enableLeReadyEvents = false;  // Isolate interleaved VSC framing from synthetic LE-ready events tested in hci_shim.cpp.
    h.ttyCap = 17u;

    std::vector<std::vector<uint8_t>> realSeq = {
        leConn, leFeat, leDle, lePhy, nocp, rsp185, nocp, rsp293,
    };
    std::vector<uint8_t> rawWire;
    for (const auto &f : realSeq) rawWire.insert(rawWire.end(), f.begin(), f.end());

    std::vector<uint8_t> hostRx;
    ByteFifo tx;
    size_t wireOff = 0;
    unsigned vscSent = 0;
    while (wireOff < rawWire.size() || !h.gStream.empty() || h.shim.rxAvailable() || !h.ttyRx.empty()) {
      if (wireOff < rawWire.size()) {
        const size_t step = std::min<size_t>(rawWire.size() - wireOff, 7u);
        h.gStream.insert(h.gStream.end(), rawWire.data() + wireOff, rawWire.data() + wireOff + step);
        wireOff += step;
      }
      // Inject Broadcom VSCs mid-stream right while RX frames are split across reads!
      if (vscSent < 3u && (wireOff == 7u || wireOff == 35u || wireOff == 63u)) {
        tx.push({0x01u, 0x5au, 0x0cu, 0x00u});  // Read_Default_Erroneous_Data_Reporting -> 8 B synthetic reply
        const int rc = h.shim.pullFrame([&](uint8_t *d, uint32_t m) { return tx.take(d, m); });
        assert(rc == 2);
        ++vscSent;
      }
      h.flush();
      if (!h.ttyRx.empty()) {
        hostRx.insert(hostRx.end(), h.ttyRx.begin(), h.ttyRx.end());
        h.ttyRx.clear();
      }
    }
    assert(vscSent == 3u && h.shim.rxFramer.pos == 0u);
    const auto decoded = parseH4RxFrames(hostRx);
    assert(decoded.size() == realSeq.size() + 3u);

    // Every real frame must appear in exact original order and byte-for-byte intact; every synthetic reply must be intact.
    size_t realIdx = 0, synthIdx = 0;
    for (const auto &f : decoded) {
      if (f.size() == 8u && f[0] == 0x04u && f[1] == 0x0eu && f[4] == 0x5au && f[5] == 0x0cu) {
        assert(f[6] == 0x00u && f[7] == 0x00u);
        ++synthIdx;
      } else {
        assert(realIdx < realSeq.size() && f == realSeq[realIdx]);
        ++realIdx;
      }
    }
    assert(realIdx == realSeq.size() && synthIdx == 3u);
  }
}

}  // namespace

int main()
{
  testAttMtu12ByteSplitAndGlued();
  testTxShortWritesAndRxBackpressure();
  testTtyCloseReopenAndControllerReset();
  testOversizedTxAndRxRecovery();
  testLeLinkInterleavedSyntheticBoundary();
  std::puts("h4_att_mtu_replay: 12 B ATT MTU split/glued, TX/RX backpressure, TTY reopen, oversized recovery, and LE synthetic boundary PASS");
  return 0;
}
