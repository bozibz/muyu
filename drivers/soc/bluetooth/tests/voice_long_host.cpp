// SPDX-License-Identifier: BSD-2-Clause-Patent
// Accelerated wall-clock simulation. One HCI PCM link at 8000 Hz and a
// second at 16000 Hz share the production H4 data path. Neither contains
// recordings. Packet widths are independent of the air-interface lengths.
#include "HciH4.h"
#include "VoiceTestPeer.h"
#include <array>
#include <cstdio>

namespace {
using namespace voice_test;
constexpr uint64_t startUs = UINT32_MAX - 10000u;

struct Stream {
  uint8_t handle;
  unsigned rate;
  uint64_t bytes = 0;
  unsigned packets = 0, pending = 0;
  uint64_t due() const { return (bytes * 1000000u + rate - 1u) / rate; }
};

struct Call {
  Peer peer{};
  H4Decoder decoder{};
  QcaIbsState ibs{};
  Stream streams[2]{{9, 16000}, {11, 32000}};
  unsigned credits = 0, wakeups = 0;
  uint64_t maxLate = 0;
  void start()
  {
    peer.start();
    peer.open(legacy(false), 2);
    peer.rx(classic(2, 4));
    auto request = enhanced(true, 5, 4, 32000, 0, 13, 0x388, 2);
    request[4] = 2;
    assert(peer.tx(request) == request);
    peer.rx(status(true));
    peer.rx(complete(3, 2, 11));
    assert(peer.shim.voice.current.opened == 2 && peer.shim.voice.scoPackets == 4);
  }
  void flush()
  {
    Bytes e{4, 0x13, 1, 0};
    for (auto &s : streams)
      if (s.pending) {
        assert(s.pending <= 4 && peer.shim.voice.link(s.handle)->outstanding == s.pending);
        e.insert(e.end(), {s.handle, 0, uint8_t(s.pending), 0});
        s.pending = 0;
        e[2] += 4;
        ++e[3];
      }
    if (e[3]) peer.rx(e, 2);
    credits = 0;
  }
  void exchange(Stream &s, unsigned n)
  {
    auto &shim = peer.shim;
    auto *link = shim.voice.link(s.handle);
    assert(link && link->rate == s.rate && n <= shim.scoMtu);
    // Worker wakes no sooner than the negotiated deadline in 1 ms ticks.
    const uint64_t ideal = startUs + s.due();
    peer.now = startUs + ((s.due() + 999u) / 1000u) * 1000u;
    assert(peer.now >= ideal && peer.now - ideal < 1000u);
    maxLate = std::max(maxLate, peer.now - ideal);
    if (s.packets) assert(link->nextUs == ideal);
    std::array<uint8_t, 244> packet{3, s.handle, 0, uint8_t(n)};
    for (unsigned i = 0; i < n; ++i)
      packet[4 + i] = uint8_t(i + 3 * s.packets);
    // IBS-valued bytes inside a packet must survive framing.
    packet[4] = 0xfc;
    packet[5] = 0xfd;
    packet[6] = 0xfe;
    unsigned offset = 0;
    auto take = [&](uint8_t *dst, uint32_t want) {
      const auto got = std::min(want, n + 4 - offset);
      if (got) std::memcpy(dst, packet.data() + offset, got);
      offset += got;
      return got;
    };
    assert(shim.nextPacket(take, peer.now) == 2 && offset == n + 4);
    assert(shim.nextPacket(take, peer.now) == 1 && shim.recheckVoice(peer.now));
    assert(shim.outgoingBytes() == n + 4 && !std::memcmp(packet.data(), shim.outgoing(), n + 4));
    shim.consumeForwarded(peer.now);
    ++s.packets;
    s.bytes += n;
    ++s.pending;
    assert(link->nextUs == startUs + s.due());
    assert(!link->count && link->rounding < s.rate);

    std::array<uint8_t, 246> uart{};
    const bool signal = (s.packets % 127 == 0);
    if (signal) {
      uart[0] = kIbsSleepInd;
      uart[1] = kIbsWakeInd;
      ++wakeups;
    }
    std::memcpy(uart.data() + (signal ? 2 : 0), packet.data(), n + 4);
    bool wake = false;
    unsigned decoded = 0;
    size_t kept =
        h4ObserveStripIbs(decoder, ibs, uart.data(), 0, n + 4 + (signal ? 2 : 0), wake,
                          [&](uint8_t type, const uint8_t *b, size_t length) {
                            assert(type == 3 && length == n + 3 && !std::memcmp(packet.data() + 1, b, n + 3));
                            ++decoded;
                          });
    assert(wake == signal && kept == n + 4 && decoded == 1);
    size_t accepted = 0;
    while (accepted < kept) {
      const auto got = shim.forwardRealRx(
          uart.data() + accepted, kept - accepted,
          [&](const uint8_t *b, size_t len) {
            const size_t count = std::min<size_t>(len, 37 + s.packets % 167);
            assert(!std::memcmp(packet.data() + accepted, b, count));
            return count;
          },
          peer.now);
      assert(got && got <= kept - accepted);
      accepted += got;
    }
    if (++credits == shim.voice.scoPackets) flush();
  }
  void run(unsigned seconds)
  {
    start();
    constexpr unsigned widths[]{94, 98, 116, 120};
    for (;;) {
      const uint64_t duration = uint64_t(seconds) * 1000000;
      if (streams[0].due() >= duration && streams[1].due() >= duration) break;
      auto &s = streams[streams[1].due() < streams[0].due() ? 1 : 0];
      const unsigned remaining = seconds * s.rate - unsigned(s.bytes);
      unsigned n = s.rate == 16000 ? 120 : widths[s.packets % 4];
      // Fold a sub-millisecond tail into the preceding test packet.
      if (remaining < n + 64) n = remaining;
      assert(n >= 64 && n <= 240);
      exchange(s, n);
    }
    flush();
    assert(wakeups == ibs.wakeInds && wakeups == ibs.sleepInds && !ibs.peerAsleep);
    for (auto &s : streams) {
      assert(s.bytes == uint64_t(seconds) * s.rate);
      assert(shimDeadline(s) == startUs + uint64_t(seconds) * 1000000u);
      peer.rx(down(s.handle));
    }
    const auto &v = peer.shim.voice.previous;
    assert(!v.firstError && !v.dropped && !v.ambiguous && !v.outstandingAtClose && !v.failedSends);
    assert(v.sent == v.completed && v.sent == v.received &&
           v.sent == streams[0].packets + streams[1].packets);
    assert(v.txBytes == v.rxBytes && v.cleanRxBytes == v.rxBytes && v.txBytes == uint64_t(seconds) * 48000u);
    assert(!v.oddPcm && !v.inconsistent && !v.missing && !v.partial && !v.invalidHeader);
    assert(!peer.shim.wirePending() && !peer.shim.rxAvailable());
    std::printf("Voice duration: seconds=%u packets_each_way=%llu bytes_each_way=%llu "
                "deadline_drift_us=0 max_tick_lateness_us=%llu drops=0 ibs_cycles=%u\n",
                seconds, (unsigned long long)v.sent, (unsigned long long)v.txBytes,
                (unsigned long long)maxLate, wakeups);
  }
  uint64_t shimDeadline(const Stream &s) { return peer.shim.voice.link(s.handle)->nextUs; }
};
} // namespace

int main(int argc, char **argv)
{
  if (argc != 1 && !(argc == 2 && !std::strcmp(argv[1], "--hour"))) return 2;
  Call c;
  c.run(argc == 2 ? 3600 : 12);
}
