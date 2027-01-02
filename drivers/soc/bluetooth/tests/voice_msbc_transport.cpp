// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pipe fixture for check_muyu_msbc.py. No device, file, SCO or RFCOMM access.
// Both sides use the production shim. Input/output are synthetic mSBC frames.
#include "HfpH2.h"
#include "VoiceTestPeer.h"
#include <cstdio>

namespace {
using namespace voice_test;

bool roundTrip(const Bytes &frames, unsigned chunk, bool accept, Bytes &decoded)
{
  Peer host;
  host.start();
  auto &link = host.open(enhanced(accept, 3, 3, 8000, 0, 12, 0x380, 2), 3);
  if (link.rate || link.format.path != Route::transparent) return false;
  HfpH2 encoder(HfpH2::Codec::msbc), receiver(HfpH2::Codec::msbc);
  Bytes encoded((frames.size() / 57) * 60);
  for (size_t i = 0; i < frames.size() / 57; ++i)
    if (!encoder.pack(frames.data() + 57 * i, 57, encoded.data() + 60 * i, 60)) return false;
  unsigned packetCount = 0;
  decoded.clear();
  for (size_t off = 0; off < encoded.size();) {
    const auto size = std::min<size_t>(chunk, encoded.size() - off);
    auto h4 = sco(9, unsigned(size));
    std::memcpy(h4.data() + 4, encoded.data() + off, size);
    auto wire = host.tx(h4, false, 1 + packetCount % 13);
    if (wire != h4) return false;
    // Vary UART and TTY boundaries independently of the HCI payload.
    Bytes input;
    for (size_t i = 0; i < wire.size();) {
      const size_t n = std::min<size_t>(1 + (i + packetCount) % 17, wire.size() - i);
      auto bytes = host.feed(Bytes(wire.begin() + i, wire.begin() + i + n), 1 + packetCount % 7);
      input.insert(input.end(), bytes.begin(), bytes.end());
      i += n;
    }
    if (input != h4 || !receiver.feed(input.data() + 4, input[3], [&](const uint8_t *p, size_t n) {
          decoded.insert(decoded.end(), p, p + n);
          return true;
        }))
      return false;
    host.rx({4, 0x13, 5, 1, 9, 0, 1, 0}, 1);
    host.now += (size * HfpH2::kIntervalUs) / HfpH2::kBytes;
    ++packetCount;
    off += size;
  }
  host.rx(down(9), 1);
  const auto &m = host.shim.voice.previous;
  return receiver.atBoundary() && !receiver.rejected && !receiver.discontinuities &&
         receiver.frames == frames.size() / 57 && decoded == frames && m.sent == packetCount &&
         m.completed == packetCount && m.received == packetCount && m.rxBytes == encoded.size() &&
         m.txBytes == m.rxBytes && !m.dropped && !m.firstError;
}
} // namespace

int main()
{
  constexpr size_t kLimit = 57u * 1024;
  Bytes data(kLimit + 1), result;
  const auto size = std::fread(data.data(), 1, data.size(), stdin);
  if (std::ferror(stdin) || !size || size > kLimit || size % 57) return 2;
  data.resize(size);
  for (bool accept : {false, true})
    for (unsigned chunk : {24, 60, 72})
      if (!roundTrip(data, chunk, accept, result)) return 1;
  return std::fwrite(result.data(), 1, result.size(), stdout) == result.size() && !std::fflush(stdout) ? 0
                                                                                                       : 3;
}
