// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline single-peer metadata replay. No Bluetooth service, network, audio
// device or event injection. The grammar excludes identifiers and SCO data.
#include "../BtVoice.h"
#include "../HfpNegotiation.h"
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace sm8750bt;
using Text = std::string_view;
using Hfp = HfpNegotiation;
using Path = BtScoFormat::Path;

bool integer(Text s, uint64_t limit, uint64_t &result)
{
  if (s.empty() || (s.size() > 1 && s.front() == '0')) return false;
  const auto end = s.data() + s.size();
  auto r = std::from_chars(s.data(), end, result);
  return r.ec == std::errc{} && r.ptr == end && result <= limit;
}
Text field(Text &s)
{
  const auto at = s.find(' ');
  const auto value = s.substr(0, at);
  s.remove_prefix(at == Text::npos ? s.size() : at + 1);
  return value;
}
template <size_t N> bool values(Text s, unsigned (&out)[N])
{
  for (auto &item : out) {
    uint64_t value = 0;
    if (!integer(field(s), 65535, value)) return false;
    item = unsigned(value);
  }
  return s.empty();
}

struct Analysis {
  enum class Phase { idle, command, sync, media };
  Phase phase = Phase::idle;
  Hfp hfp{};
  BtVoice voice{};
  BtVoiceReplies::Entry command{};
  bool swb = false, hasFeatures = false, hasAttempt = false;
  uint64_t timeUs = 0;
  unsigned records = 0, sessions = 0, offers = 0, explicitCodec[4]{}, defaultCvsd = 0;
  unsigned rejected = 0, opened = 0, both = 0, txOnly = 0, rxOnly = 0, quiet = 0;
  unsigned paths[7]{}, inconsistent = 0, uncertain = 0, airMismatch = 0;
  unsigned tx = 0, rx = 0, txBytes = 0, rxBytes = 0, cleanRxBytes = 0, badRx = 0, empty = 0, partial = 0,
           gaps = 0, odd = 0;
  uint64_t maxTxGap = 0, maxRxGap = 0;
  static constexpr uint8_t peer[]{1, 2, 3, 4, 5, 6}; // local placeholder, never taken from input

  const char *control(bool fromHF, Text line)
  {
    if (phase != Phase::idle) return "sequence";
    auto old = hfp.proposed;
    const auto rc = hfp.feed(fromHF ? Hfp::Direction::hfToAg : Hfp::Direction::agToHf, line.data(),
                             line.size(), uint32_t(timeUs / 1000));
    switch (rc) {
    case Hfp::Result::accepted:
      break;
    case Hfp::Result::failed:
      ++rejected;
      return nullptr;
    case Hfp::Result::unsupported:
      return "unsupported";
    case Hfp::Result::timedOut:
      return "timeout";
    case Hfp::Result::malformed:
      return "control";
    default:
      return "sequence";
    }
    hasFeatures = hfp.featuresReady;
    if (hfp.proposed != Hfp::Codec::none && old == Hfp::Codec::none) ++offers;
    if (old != Hfp::Codec::none && !fromHF && line == "OK" && hfp.selected == old)
      ++explicitCodec[unsigned(old)];
    return nullptr;
  }

  const char *setup(bool passive, Text body)
  {
    // The HCI parameter suffix after removing the ACL handle / address.
    // It contains fixed-width numbers, never a variable payload.
    if (phase != Phase::idle || hfp.pending()) return "sequence";
    if (body.size() != 114) return "suffix";
    uint8_t p[63]{};
    if (passive)
      std::memcpy(p, peer, sizeof(peer));
    else
      p[0] = 2;
    auto *wire = p + (passive ? 6 : 2);
    for (unsigned i = 0; i < 57; ++i) {
      const char *start = body.data() + 2 * i;
      const auto r = std::from_chars(start, start + 2, wire[i], 16);
      if (r.ec != std::errc{} || r.ptr != start + 2) return "suffix";
    }
    command = voice.issued(p, passive, false, voice.generation);
    if (!command.generation) return "sequence";
    hasAttempt = true;
    phase = Phase::command;
    return nullptr;
  }

  const char *connected(Text args)
  {
    unsigned a[6]{};
    if (phase != Phase::sync) return "sequence";
    if (!values(args, a) || (a[0] != 0 && a[0] != 2) || a[1] > 255 || a[2] > 255 || a[5] > 3) return "link";
    uint8_t event[]{4,
                    0x2c,
                    17,
                    0,
                    9,
                    0,
                    1,
                    2,
                    3,
                    4,
                    5,
                    6,
                    uint8_t(a[0]),
                    uint8_t(a[1]),
                    uint8_t(a[2]),
                    uint8_t(a[3]),
                    uint8_t(a[3] >> 8),
                    uint8_t(a[4]),
                    uint8_t(a[4] >> 8),
                    uint8_t(a[5])};
    voice.event(event, sizeof(event));
    auto *s = voice.link(9);
    if (!s) return "link";
    ++opened;
    auto path = s->format.path;
    ++paths[unsigned(path)];
    const auto codec = hfp.selected;
    // A transparent air interface alone is never proof of mSBC or LC3.
    if (path == Path::unknown || path == Path::other || path == Path::external)
      ++uncertain;
    else if (!s->format.matches(s->linkType, s->airMode))
      ++airMismatch;
    if (path == Path::cvsdPcm || path == Path::msbcPcm || path == Path::lc3) {
      const auto expected = path == Path::cvsdPcm   ? Hfp::Codec::cvsd
                            : path == Path::msbcPcm ? Hfp::Codec::msbc
                                                    : Hfp::Codec::lc3;
      if (codec != Hfp::Codec::none && codec != expected) ++inconsistent;
    } else if (path == Path::transparent)
      ++uncertain;
    phase = Phase::media;
    return nullptr;
  }

  void close()
  {
    const auto &m = voice.current;
    if (m.txBytes && m.rxBytes)
      ++both;
    else if (m.txBytes)
      ++txOnly;
    else if (m.rxBytes)
      ++rxOnly;
    else
      ++quiet;
    tx += m.sent;
    rx += m.received;
    txBytes += m.txBytes;
    rxBytes += m.rxBytes;
    cleanRxBytes += m.cleanRxBytes;
    badRx += m.possiblyInvalid;
    empty += m.empty;
    partial += m.partial;
    gaps += m.missing;
    odd += m.oddPcm;
    if (m.maxGapUs > maxTxGap) maxTxGap = m.maxGapUs;
    if (m.maxRxGapUs > maxRxGap) maxRxGap = m.maxRxGapUs;
    voice.forget(9);
    phase = Phase::idle;
  }

  const char *step(Text line)
  {
    if (line.empty() || line.back() == ' ' || ++records > 2000000) return "line";
    uint64_t at = 0;
    if (!integer(field(line), 86400000000ULL, at) || at < timeUs) return "clock";
    timeUs = at;
    const auto action = field(line);
    if (action == "BEGIN" && line.empty()) {
      if (hfp.active) return "sequence";
      hfp.start(swb);
      voice.connect(2, peer);
      hasFeatures = hasAttempt = false;
      ++sessions;
      return nullptr;
    }
    if (!hfp.active) return "sequence";
    if (hfp.expire(uint32_t(at / 1000))) return "timeout";
    if (action == "END" && line.empty()) {
      if (phase != Phase::idle || hfp.pending() || (!hasFeatures && !hasAttempt)) return "incomplete";
      if (hasFeatures && hfp.selected == Hfp::Codec::none) ++defaultCvsd;
      hfp.reset();
      voice.reset();
      return nullptr;
    }
    if (action == "HF" || action == "AG") return control(action == "HF", line);
    if (action == "SETUP" || action == "ACCEPT") return setup(action == "ACCEPT", line);
    if (action == "STATUS") {
      uint64_t status = 0;
      if (phase != Phase::command || !integer(line, 255, status)) return "status";
      voice.status(command, uint8_t(status));
      if (status) ++rejected;
      phase = status ? Phase::idle : Phase::sync;
      return nullptr;
    }
    if (action == "SYNC") return connected(line);
    if (action == "SYNCERR") {
      uint64_t status = 0;
      if (phase != Phase::sync || !integer(line, 255, status) || !status) return "link";
      uint8_t event[20]{4, 0x2c, 17, uint8_t(status), 0, 0, 1, 2, 3, 4, 5, 6};
      voice.event(event, sizeof(event));
      ++rejected;
      phase = Phase::idle;
      return nullptr;
    }
    if (phase != Phase::media) return "sequence";
    if (action == "CLOSE" && line.empty()) {
      close();
      return nullptr;
    }
    if (action == "TX") {
      uint64_t size = 0;
      if (!integer(line, 255, size) || !size) return "size";
      voice.sent(*voice.link(9), timeUs + 1, uint8_t(size), false);
      return nullptr;
    }
    if (action == "RX") {
      unsigned a[2]{};
      if (!values(line, a) || a[0] > 3 || a[1] > 255) return "size";
      voice.received(uint16_t(9 | (a[0] << 12)), uint8_t(a[1]), timeUs + 1);
      return nullptr;
    }
    if (action == "CHANGE") {
      unsigned a[4]{};
      if (!values(line, a) || a[0] > 255 || a[1] > 255) return "link";
      uint8_t event[]{4,
                      0x2d,
                      9,
                      0,
                      9,
                      0,
                      uint8_t(a[0]),
                      uint8_t(a[1]),
                      uint8_t(a[2]),
                      uint8_t(a[2] >> 8),
                      uint8_t(a[3]),
                      uint8_t(a[3] >> 8)};
      voice.event(event, sizeof(event));
      return nullptr;
    }
    return "record";
  }

  int finish() const
  {
    if (!sessions || hfp.active) return fail("incomplete", 1);
    const bool consistent = !airMismatch && !inconsistent;
    std::printf("{\"consistent\":%s,\"records\":%u,\"sessions\":%u,\"offers\":%u,"
                "\"confirmed\":{\"cvsd\":%u,\"msbc\":%u,\"lc3\":%u},\"default_cvsd\":%u,\"rejected\":%u,"
                "\"opened\":%u,\"routes\":{\"unknown\":%u,\"cvsd_pcm\":%u,\"msbc_pcm\":%u,"
                "\"transparent\":%u,\"lc3\":%u,\"external\":%u,\"other\":%u},"
                "\"unresolved\":%u,\"air_mismatch\":%u,\"codec_mismatch\":%u,"
                "\"links\":{\"both\":%u,\"tx_only\":%u,\"rx_only\":%u,\"quiet\":%u},"
                "\"tx\":%u,\"rx\":%u,\"tx_bytes\":%u,\"rx_bytes\":%u,\"clean_rx_bytes\":%u,\"rx_suspect\":%u,"
                "\"rx_missing\":%u,\"rx_partial\":%u,\"rx_empty\":%u,\"odd_pcm\":%u,"
                "\"max_tx_gap_us\":%llu,\"max_rx_gap_us\":%llu,\"device_verified\":false}\n",
                consistent ? "true" : "false", records, sessions, offers, explicitCodec[1], explicitCodec[2],
                explicitCodec[3], defaultCvsd, rejected, opened, paths[0], paths[1], paths[2], paths[3],
                paths[4], paths[5], paths[6], uncertain, airMismatch, inconsistent, both, txOnly, rxOnly,
                quiet, tx, rx, txBytes, rxBytes, cleanRxBytes, badRx, gaps, partial, empty, odd,
                static_cast<unsigned long long>(maxTxGap), static_cast<unsigned long long>(maxRxGap));
    return consistent ? 0 : 1;
  }
  static int fail(const char *reason, int rc)
  {
    std::printf("{\"consistent\":false,\"error\":\"%s\"}\n", reason);
    return rc;
  }
};

bool eligible(const struct stat &s)
{
  return S_ISREG(s.st_mode) && s.st_size > 0 && s.st_size <= (64 << 20);
}
bool same(const struct stat &a, const struct stat &b)
{
#if defined(__APPLE__)
  const auto x = a.st_mtimespec, y = b.st_mtimespec;
#else
  const auto x = a.st_mtim, y = b.st_mtim;
#endif
  return eligible(b) && a.st_size == b.st_size && a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
         x.tv_sec == y.tv_sec && x.tv_nsec == y.tv_nsec;
}
struct File {
  int fd = -1;
  ~File()
  {
    if (fd >= 0) ::close(fd);
  }
};
int inspect(const char *path, bool swb)
{
  struct stat before{}, after{};
  File file;
  if (::lstat(path, &before) || !eligible(before) ||
      (file.fd = ::open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0 ||
      ::fstat(file.fd, &after) || !same(before, after))
    return Analysis::fail("input", 2);
  Analysis stats;
  stats.swb = swb;
  size_t used = 0;
  char line[160]{};
  char block[4096]{};
  off_t left = before.st_size;
  while (left) {
    const auto n = ::read(file.fd, block, left > off_t(sizeof(block)) ? sizeof(block) : size_t(left));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return Analysis::fail("read", 2);
    left -= n;
    for (ssize_t i = 0; i < n; ++i) {
      const char ch = block[i];
      if (ch == '\n') {
        if (const auto *reason = stats.step(Text(line, used))) return Analysis::fail(reason, 1);
        used = 0;
      } else {
        if (ch < ' ' || ch > '~' || used == sizeof(line)) return Analysis::fail("line", 1);
        line[used++] = ch;
      }
    }
  }
  if (::fstat(file.fd, &after) || !same(before, after) || ::lstat(path, &after) || !same(before, after))
    return Analysis::fail("changed", 2);
  if (used)
    if (const auto *reason = stats.step(Text(line, used))) return Analysis::fail(reason, 1);
  return stats.finish();
}
} // namespace

int main(int argc, char **argv)
{
  if ((argc != 3 && argc != 4) || std::strcmp(argv[1], "--trace") || !argv[2][0] || argv[2][0] == '-' ||
      (argc == 4 && std::strcmp(argv[3], "--allow-lc3")))
    return Analysis::fail("arguments", 2);
  return inspect(argv[2], argc == 4);
}
