// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic controller and host. Uses the production H4 worker methods
// for all input, status mapping, scheduling and credit accounting.
#pragma once
#include "ErhaiBtHciShim.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <vector>

namespace voice_test {
using namespace sm8750bt;
using Bytes = std::vector<uint8_t>;
using Route = BtScoFormat::Path;

inline void put16(Bytes &p, size_t at, unsigned v)
{
  assert(at + 1 < p.size() && v <= 0xffff);
  p[at] = uint8_t(v);
  p[at + 1] = uint8_t(v >> 8);
}
inline Bytes features(uint8_t bits = 0x18)
{
  Bytes e{4, 14, 68, 1, 2, 16, 0};
  e.resize(71);
  e[36] = bits;
  return e;
}
inline Bytes mtu(uint8_t bytes = 240, uint16_t packets = 4)
{
  return {4, 14, 11, 1, 5, 16, 0, 0, 4, bytes, 7, 0, uint8_t(packets), uint8_t(packets >> 8)};
}
inline Bytes classic(uint8_t id = 1, uint8_t h = 2)
{
  return {4, 3, 11, 0, h, 0, id, 2, 3, 4, 5, 6, 1, 0};
}
inline Bytes down(uint8_t h)
{
  return {4, 5, 4, 0, h, 0, 0x13};
}
inline Bytes complete(uint8_t air, uint8_t id = 1, uint8_t h = 9)
{
  return {4, 0x2c, 17, 0, h, 0, id, 2, 3, 4, 5, 6, 2, 12, 2, 60, 0, 60, 0, air};
}
inline Bytes status(bool accept, uint8_t result = 0)
{
  return {4, 15, 4, result, 1, uint8_t(accept ? 0x3e : 0x3d), 4};
}
inline Bytes legacy(bool accept, uint8_t setting = 0x60)
{
  Bytes p = accept ? Bytes{1, 0x29, 4, 21, 1, 2, 3, 4, 5, 6} : Bytes{1, 0x28, 4, 17, 2, 0};
  p.insert(p.end(), {0x40, 31, 0, 0, 0x40, 31, 0, 0, 12, 0, setting, 0, 2, 0x80, 3});
  return p;
}
// The caller selects each codec and transport explicitly. Preserve the
// Android table's frame-size field even for the CVSD variant.
inline Bytes enhanced(bool accept, uint8_t air, uint8_t host, unsigned byteRate, uint8_t path = 0,
                      unsigned latency = 12, unsigned types = 0x380, uint8_t effort = 2)
{
  Bytes p = accept ? Bytes{1, 0x3e, 4, 63, 1, 2, 3, 4, 5, 6} : Bytes{1, 0x3d, 4, 59, 2, 0};
  const auto base = p.size();
  p.resize(base + 57);
  put16(p, base, 8000);
  put16(p, base + 4, 8000);
  p[base + 8] = p[base + 13] = air;
  p[base + 18] = p[base + 20] = 60;
  put16(p, base + 22, byteRate);
  put16(p, base + 26, byteRate);
  p[base + 30] = p[base + 35] = host;
  p[base + 40] = p[base + 42] = host == 3 ? 8 : 16;
  p[base + 44] = p[base + 45] = host == 4 ? 2 : 0;
  p[base + 48] = p[base + 49] = path;
  put16(p, base + 52, latency);
  put16(p, base + 54, types);
  p[base + 56] = effort;
  return p;
}
inline Bytes sco(uint8_t handle, unsigned bytes, uint8_t state = 0)
{
  assert(bytes <= 255);
  Bytes p{3, handle, uint8_t(state << 4), uint8_t(bytes)};
  p.resize(4 + bytes);
  return p;
}

struct Peer {
  ErhaiBtHciShim shim{};
  uint64_t now = 1000000;
  Bytes feed(const Bytes &data, unsigned window = 256)
  {
    assert(window);
    Bytes out;
    size_t position = 0;
    while (position < data.size() || shim.rxFramer.evFlush || shim.advRandFlushPos < shim.advRandFlushLen) {
      const auto before = out.size();
      const auto n = shim.forwardRealRx(
          data.data() + position, data.size() - position,
          [&](const uint8_t *p, size_t size) {
            size = std::min<size_t>(size, window);
            out.insert(out.end(), p, p + size);
            return size;
          },
          now);
      assert(n || out.size() != before);
      position += n;
    }
    return out;
  }
  void rx(const Bytes &data, unsigned window = 256) { assert(feed(data, window) == data); }
  void blocked(const Bytes &data)
  {
    assert(!shim.forwardRealRx(
        data.data(), data.size(), [](const uint8_t *, size_t) { return size_t(0); }, now));
  }
  Bytes drain()
  {
    Bytes out;
    shim.drainRx([&](const uint8_t *p, size_t n) {
      out.insert(out.end(), p, p + n);
      return n;
    });
    return out;
  }
  Bytes tx(const Bytes &b, bool local = false, unsigned chunk = 260)
  {
    size_t at = 0;
    assert(chunk && !b.empty());
    for (unsigned pass = 0; pass < 512; ++pass) {
      auto act = shim.nextPacket(
          [&](uint8_t *p, uint32_t want) {
            const size_t n = std::min<size_t>(std::min(want, chunk), b.size() - at);
            if (n) std::memcpy(p, b.data() + at, n);
            at += n;
            return uint32_t(n);
          },
          now);
      if (act == 2 && local) {
        assert(at == b.size());
        return drain();
      }
      if (act != 1) continue;
      assert(at == b.size() && !local);
      assert(!shim.voiceTx() || shim.recheckVoice(now));
      Bytes wire(shim.outgoing(), shim.outgoing() + shim.outgoingBytes());
      shim.consumeForwarded(now);
      return wire;
    }
    assert(false && "stuck synthetic H4 stream");
    return {};
  }
  void start()
  {
    auto caps = feed(features(), 1);
    assert(caps.size() == 71);
    rx(mtu(), 1);
    rx(classic(), 1);
  }
  void wide(bool enabled = true)
  {
    auto result = tx({1, 0xd0, 0xfd, 5, 7, 4, uint8_t(enabled), 2, 0}, true);
    assert(result.size() == 9 && result[6] == 0);
  }
  BtVoice::Link &open(const Bytes &cmd, uint8_t air)
  {
    const bool accept = cmd[1] == 0x29 || cmd[1] == 0x3e;
    const auto wire = tx(cmd);
    assert(wire[1] == (accept ? 0x3e : 0x3d));
    auto reply = feed(status(accept), 1);
    assert(reply[5] == cmd[1]);
    rx(complete(air), 1);
    auto *link = shim.voice.link(9);
    assert(link);
    return *link;
  }
};
} // namespace voice_test
