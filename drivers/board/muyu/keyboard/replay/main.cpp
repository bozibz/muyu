// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only MUYU cover report inspection. No event sink and no raw output.
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/acl.h>
#endif

#include "../Wn8030Protocol.h"

namespace {
using namespace muyukb;
constexpr unsigned kLimit = kFrameBytes * 65536u;
enum class Format { i2c, vendor, android, tx };

bool privateFile(const struct stat &s) {
  const mode_t mode = s.st_mode & 07777;
  return S_ISREG(s.st_mode) && s.st_uid == getuid() && s.st_nlink == 1 &&
         (mode == 0400 || mode == 0600);
}

bool sameFile(const struct stat &a, const struct stat &b) {
  if (!privateFile(b) || a.st_dev != b.st_dev || a.st_ino != b.st_ino ||
      a.st_mode != b.st_mode || a.st_size != b.st_size) return false;
  auto same = [](timespec x, timespec y) {
    return x.tv_sec == y.tv_sec && x.tv_nsec == y.tv_nsec;
  };
#if defined(__APPLE__)
  return same(a.st_mtimespec, b.st_mtimespec) && same(a.st_ctimespec, b.st_ctimespec);
#else
  return same(a.st_mtim, b.st_mtim) && same(a.st_ctim, b.st_ctim);
#endif
}

struct File {
  int fd = -1;
  struct stat initial{};
  unsigned remaining = 0;
  ~File() { if (fd >= 0) close(fd); }

  bool unchanged(const char *path) const {
    struct stat check{};
    return !fstat(fd, &check) && sameFile(initial, check) &&
           !lstat(path, &check) && sameFile(initial, check);
  }

  bool begin(const char *path) {
    // The preliminary check excludes FIFOs and device nodes before open.
    if (getuid() != geteuid() || lstat(path, &initial) || !privateFile(initial) ||
        initial.st_size < 0 || uint64_t(initial.st_size) > kLimit) return false;
    fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 || !unchanged(path)) return false;
#if defined(__APPLE__)
    acl_t acl = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
    if (acl) {
      acl_entry_t entry;
      const bool present = acl_get_entry(acl, ACL_FIRST_ENTRY, &entry) == 0;
      acl_free(acl);
      if (present) return false;
    } else if (errno != ENOENT) return false;
#endif
    remaining = unsigned(initial.st_size);
    return true;
  }

  bool take(uint8_t *dst, unsigned count) {
    if (count > remaining) return false;
    while (count) {
      const ssize_t n = read(fd, dst, count);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      count -= unsigned(n);
      remaining -= unsigned(n);
      dst += n;
    }
    return true;
  }
};

struct Summary {
  unsigned records = 0, accepted = 0, idle = 0;
  unsigned badHeader = 0, badSum = 0, badReport = 0;
  unsigned repeats = 0, jumps = 0;
  unsigned keyboards = 0, consumers = 0, mice = 0, touch = 0, vendor = 0;
  unsigned peak = 0, declared = 0, tips = 0;
  unsigned ready = 0, removed = 0, pogo = 0, transport = 0, overCurrent = 0, rejected = 0;
  unsigned queued = 0, unsupported = 0, disconnected = 0, busy = 0, failed = 0, other = 0;
  unsigned effects = 0, outsideProfile = 0, commands = 0;
  bool haveSeq = false;
  uint8_t previous = 0;

  void countTouch(const TouchpadReport &packet) {
    ++touch;
    declared += packet.count;
    if (packet.count > peak) peak = packet.count;
    for (const auto &slot : packet.fingers) if (slot.tip) ++tips;
  }

  void countVendor(const VendorEvent &v) {
    switch (v.attachment) {
      case Attachment::unknown: break;
      case Attachment::ready: ++ready; break;
      case Attachment::removed: ++removed; break;
      case Attachment::pogoFault: ++pogo; break;
      case Attachment::transportFault: ++transport; break;
      case Attachment::overCurrent: ++overCurrent; break;
      case Attachment::rejected: ++rejected; break;
    }
    for (unsigned j = 0; j < v.replyCount; ++j) {
      const auto &r = v.replies[j];
      if (r.kind == ReplyKind::effect) {
        ++effects;
        if (!validRuntimeCommand(r.cmd, r.value)) ++outsideProfile;
        continue;
      }
      switch (static_cast<BridgeStatus>(r.value)) {
        case BridgeStatus::success: ++queued; break;
        case BridgeStatus::unsupported: ++unsupported; break;
        case BridgeStatus::disconnected: ++disconnected; break;
        case BridgeStatus::busy: ++busy; break;
        case BridgeStatus::sendFailed: ++failed; break;
        default: ++other; break;
      }
    }
  }

  void frame(const uint8_t *raw) {
    // Do not carry key values between frames. Only the control and touch
    // metadata in a fully validated transfer can affect the summary.
    auto result = parseFrame(raw, nullptr, kFrameBytes);
    if (!result.usable()) {
      if (!result.validHeader) ++badHeader;
      else if (!result.frameSumOk && !result.idleMarker) ++badSum;
      else ++badReport;
      haveSeq = false;
      return;
    }
    ++accepted;
    if (haveSeq) {
      const auto delta = uint8_t(result.seq - previous);
      if (delta == 0) ++repeats;
      else if (delta != 1) ++jumps;
    }
    previous = result.seq;
    haveSeq = true;
    if (!result.frameType) { ++idle; return; }
    unsigned inputs = 0;
    for (unsigned n = 0; n <= result.extra; ++n) {
      const auto &part = result.part(n);
      if (part.hasKeyboard) { ++keyboards; ++inputs; }
      if (part.hasConsumer) { ++consumers; ++inputs; }
      if (part.hasMouse) { ++mice; ++inputs; }
      if (part.hasTouchpad) { countTouch(part.touchpad); ++inputs; }
    }
    vendor += result.reports - inputs;
    if (result.hasVendor) countVendor(result.vendor);
  }

  void reply(const uint8_t *data, unsigned size) {
    VendorEvent event{};
    if (!parseVendor(event, data, size)) { ++badReport; return; }
    ++accepted;
    ++vendor;
    countVendor(event);
  }

  void tx(const uint8_t *data) {
    uint8_t expected[kCommandWireBytes]{};
    if (validRuntimeCommand(data[7], data[9])) {
      buildRuntimeCommand(data[7], data[9], expected);
      if (!std::memcmp(expected, data, sizeof expected)) {
        ++accepted;
        ++commands;
        return;
      }
    }
    ++badReport;
  }

  int finish() {
    const bool ok = accepted == records;
    std::printf(
      "{\"ok\":%s,\"records\":%u,\"accepted\":%u,\"idle\":%u,\"tx\":%u,"
      "\"errors\":{\"header\":%u,\"outer_sum\":%u,\"report\":%u},"
      "\"counter\":{\"repeated\":%u,\"jumps\":%u},"
      "\"reports\":{\"keyboard\":%u,\"consumer\":%u,\"mouse\":%u,\"touch\":%u,\"vendor\":%u},"
      "\"contacts\":{\"declared\":%u,\"peak\":%u,\"tip_slots\":%u},"
      "\"attachment\":{\"ready\":%u,\"removed\":%u,\"pogo_fault\":%u,"
      "\"transport_fault\":%u,\"overcurrent\":%u,\"rejected\":%u},"
      "\"bridge\":{\"queued\":%u,\"unsupported\":%u,\"disconnected\":%u,"
      "\"busy\":%u,\"send_failed\":%u,\"other\":%u},"
      "\"effects\":%u,\"outside_tx_profile\":%u}\n",
      ok ? "true" : "false", records, accepted, idle, commands,
      badHeader, badSum, badReport, repeats, jumps, keyboards, consumers, mice, touch, vendor,
      declared, peak, tips, ready, removed, pogo, transport,
      overCurrent, rejected, queued, unsupported, disconnected, busy, failed, other, effects,
      outsideProfile);
    return ok ? 0 : 1;
  }
};

int error(const char *reason, int status) {
  std::printf("{\"ok\":false,\"error\":\"%s\"}\n", reason);
  return status;
}

bool vendorSize(unsigned size) {
  return size == reportSize(kReportVendor16, size) || size == reportSize(kReportVendor32, size) ||
         size == kReportAreaBytes;
}

int inspect(Format format, const char *path) {
  File input;
  if (!input.begin(path)) return error("private_file_required", 2);
  if (!input.remaining || (format == Format::i2c && input.remaining % kFrameBytes) ||
      (format == Format::tx && input.remaining != kCommandWireBytes) ||
      (format == Format::vendor && !vendorSize(input.remaining))) return error("length", 1);

  Summary summary;
  while (input.remaining) {
    uint8_t raw[kFrameBytes]{};
    unsigned bytes = kFrameBytes;
    if (format == Format::tx || format == Format::vendor) bytes = input.remaining;
    if (format == Format::android) {
      uint8_t envelope[2]{};
      if (input.remaining < 2) return error("envelope", 1);
      if (!input.take(envelope, 2)) return error("read", 2);
      bytes = envelope[1];
      if (envelope[0] != 0xAA || !vendorSize(bytes) || bytes > input.remaining)
        return error("envelope", 1);
    }
    if (bytes > sizeof raw || !input.take(raw, bytes)) return error("read", 2);
    ++summary.records;
    if (format == Format::i2c) summary.frame(raw);
    else if (format == Format::tx) summary.tx(raw);
    else summary.reply(raw, bytes);
  }
  if (!input.unchanged(path)) return error("changed", 2);
  return summary.finish();
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 4 || std::strcmp(argv[1], "--format") || !argv[3][0] || argv[3][0] == '-')
    return error("arguments", 2);
  if (!std::strcmp(argv[2], "i2c")) return inspect(Format::i2c, argv[3]);
  if (!std::strcmp(argv[2], "vendor")) return inspect(Format::vendor, argv[3]);
  if (!std::strcmp(argv[2], "android")) return inspect(Format::android, argv[3]);
  if (!std::strcmp(argv[2], "tx")) return inspect(Format::tx, argv[3]);
  return error("arguments", 2);
}
