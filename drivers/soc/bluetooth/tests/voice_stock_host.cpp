// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline comparison of the O81 HFP parameter table with the host HCI
// fixtures. Never load a library into the process or print file contents.
#include "VoiceTestPeer.h"
#include "../../wifi/PianoWifi/WifiSha256.h"
#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
using namespace voice_test;

struct Profile {
  uint8_t air;
  uint16_t pcmRate;
  uint16_t latency;
  uint16_t types;
  uint8_t effort;
};

// Scalar facts only. The default test constructs independent in-memory
// fixtures. No vendor image or raw parameter records are linked in.
constexpr Profile profiles[] = {
    {2, 16000, 65535, 0x0007, 0}, {2, 16000, 7, 0x03bf, 1},  {2, 16000, 10, 0x03bf, 1},
    {2, 16000, 12, 0x03bf, 2},    {5, 32000, 8, 0x03c8, 2},  {5, 32000, 13, 0x0388, 2},
    {6, 64000, 8, 0x03c8, 2},     {6, 64000, 13, 0x0380, 2},
};
constexpr size_t count = sizeof(profiles) / sizeof(profiles[0]);
constexpr size_t stride = 64, tableBytes = count * stride;
constexpr size_t librarySize = 16266672;
constexpr size_t templateOffset = 0x147294, restrictedOffset = 0x147594;
constexpr uint16_t restricted[] = {0x03b8, 0x0380, 0x0380, 0, 0x0380};
constexpr char digest[] = "b507aab32133057b23eccc92dde0e5f92805a650c3aec855b7ce306db579f213";

struct Counts {
  unsigned templates = 0, dynamic = 0;
};

bool stockFile(const char *path, Bytes &out)
{
  struct stat before{}, check{};
  if (!path || !path[0] || path[0] == '-' || lstat(path, &before) || !S_ISREG(before.st_mode) ||
      before.st_size != off_t(librarySize))
    return false;
  const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return false;
  struct Close {
    int fd;
    ~Close() { close(fd); }
  } guard{fd};
  auto unchanged = [&] {
    return S_ISREG(check.st_mode) && check.st_dev == before.st_dev && check.st_ino == before.st_ino &&
           check.st_size == before.st_size;
  };
  if (fstat(fd, &check) || !unchanged()) return false;

  // Pin the same snapshot used for the comparisons, even if the path changes.
  out.resize(librarySize);
  size_t used = 0;
  while (used < out.size()) {
    const ssize_t n = read(fd, out.data() + used, out.size() - used);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    used += size_t(n);
  }
  if (fstat(fd, &check) || !unchanged() || lstat(path, &check) || !unchanged()) return false;
  pianowifi::Sha256 hash{};
  uint8_t fingerprint[32]{};
  pianowifi::sha256Update(hash, out.data(), out.size());
  pianowifi::sha256Final(hash, fingerprint);
  constexpr char hex[] = "0123456789abcdef";
  for (unsigned i = 0; i < sizeof fingerprint; ++i)
    if (hex[fingerprint[i] >> 4] != digest[2 * i] || hex[fingerprint[i] & 15u] != digest[2 * i + 1])
      return false;

  // Verify this release's AArch64 ELF64 .rodata section maps the referenced
  // virtual addresses to the same file offsets. Never search for similar data.
  const uint8_t *b = out.data();
  if (std::memcmp(b,
                  "\x7f"
                  "ELF\x02\x01",
                  6) ||
      BtScoFormat::word(b + 18) != 183 || BtScoFormat::word(b + 58) != 64 ||
      BtScoFormat::word(b + 60) <= 13 || BtScoFormat::dword(b + 44))
    return false;
  const size_t sections = BtScoFormat::dword(b + 40);
  if (sections > out.size() - 14 * 64) return false;
  const auto *ro = b + sections + 13 * 64;
  if (BtScoFormat::dword(ro + 4) != 1 || BtScoFormat::dword(ro + 20) || BtScoFormat::dword(ro + 28) ||
      BtScoFormat::dword(ro + 36))
    return false;
  const size_t address = BtScoFormat::dword(ro + 16);
  const size_t start = BtScoFormat::dword(ro + 24), length = BtScoFormat::dword(ro + 32);
  return address == start && start <= templateOffset && length <= out.size() - start &&
         restrictedOffset + sizeof restricted <= start + length;
}

void little(Bytes &v, size_t offset, unsigned value)
{
  v[offset] = uint8_t(value);
  v[offset + 1] = uint8_t(value >> 8);
}

Bytes synthetic()
{
  Bytes table(tableBytes + sizeof restricted);
  for (size_t i = 0; i < count; ++i) {
    const auto &p = profiles[i];
    const size_t k = i * stride;
    for (size_t channel : {0u, 1u}) {
      little(table, k + 4 * channel, 8000);
      table[k + 8 + 6 * channel] = p.air;
      little(table, k + 20 + 2 * channel, 60);
      little(table, k + 24 + 4 * channel, p.pcmRate);
      table[k + 32 + 6 * channel] = 4;
      little(table, k + 44 + 2 * channel, 16);
      table[k + 48 + channel] = 2;
      table[k + 52 + channel] = 1;
    }
    little(table, k + 56, p.latency);
    little(table, k + 58, p.types);
    table[k + 60] = p.effort;
    table[k + 61] = p.air;
  }
  for (size_t i = 0; i < 5; ++i)
    little(table, tableBytes + 2 * i, restricted[i]);
  return table;
}

bool compare(const Bytes &data, size_t start, size_t masks, Counts &totals)
{
  if (data.size() < tableBytes || start > data.size() - tableBytes || masks < start + tableBytes ||
      masks > data.size() - sizeof restricted)
    return false;
  for (size_t i = 0; i < 5; ++i)
    if (BtScoFormat::word(data.data() + masks + 2 * i) != restricted[i]) return false;

  for (size_t i = 0; i < count; ++i) {
    const auto &p = profiles[i];
    const auto *row = data.data() + start + i * stride;
    if (row[61] != p.air || row[62] || row[63]) return false;
    for (bool accept : {false, true}) {
      // Rebuild just the common 57-byte suffix from the aligned native
      // record. The four coding descriptors each have a one-byte ABI gap.
      const size_t base = accept ? 10 : 6;
      auto command = enhanced(accept, p.air, 4, p.pcmRate, 1, p.latency, p.types, p.effort);
      if (command.size() != base + 57 || command[0] != 1 || command[2] != 4 ||
          command[1] != (accept ? 0x3e : 0x3d) || command[3] != (accept ? 63 : 59))
        return false;
      Bytes observed(command.begin(), command.begin() + base);
      for (size_t k = 0; k < 61; ++k) {
        if (k == 9 || k == 15 || k == 33 || k == 39) {
          if (row[k]) return false;
        } else
          observed.push_back(row[k]);
      }
      if (observed != command) return false;
      const auto initial = BtScoFormat::inspect(observed.data() + 4, observed.size() - 4, accept);
      if (initial.path != Route::external || initial.pcmBytesPerSecond()) return false;
      ++totals.templates;

      // Model esco_parameters_for_codec before later provider/link changes.
      // For LC3, the early return preserves path 1. The software mSBC
      // branch selects transparent air + I/O. Both retain the PCM metadata.
      auto *b = observed.data() + base;
      if (i < 6) b[48] = b[49] = 0;
      if (i >= 4) {
        b[30] = b[35] = i < 6 ? 3 : 6;
        if (i < 6) b[8] = b[13] = 3;
        little(observed, base + 22, 8000);
        little(observed, base + 26, 8000);
      }
      if (i > 0 && i <= 5 && (0x17u & (1u << (i - 1)))) {
        little(observed, base + 54, BtScoFormat::word(data.data() + masks + 2 * (i - 1)));
      }
      const uint16_t mask = i > 0 && i <= 5 && restricted[i - 1] ? restricted[i - 1] : p.types;
      auto expected = enhanced(accept,
                               i < 4   ? 2
                               : i < 6 ? 3
                                       : 6,
                               i < 4   ? 4
                               : i < 6 ? 3
                                       : 6,
                               i < 4 ? 16000 : 8000, i >= 6 ? 1 : 0, p.latency, mask, p.effort);
      expected[base + 40] = expected[base + 42] = 16;
      expected[base + 44] = expected[base + 45] = 2;
      if (observed != expected) return false;
      const auto fmt = BtScoFormat::inspect(observed.data() + 4, observed.size() - 4, accept);
      const auto route = i < 4 ? Route::cvsdPcm : i < 6 ? Route::transparent : Route::external;
      if (fmt.path != route || fmt.pcmBytesPerSecond() != (i < 4 ? 16000 : 0) || fmt.translated ||
          fmt.passive != accept || fmt.packetTypes != mask || fmt.latencyMs != p.latency ||
          fmt.effort != p.effort)
        return false;
      ++totals.dynamic;
    }
  }
  return true;
}

bool negatives(Bytes data, unsigned &checks)
{
  auto reject = [&](size_t start, size_t masks) {
    Counts discarded;
    ++checks;
    return !compare(data, start, masks, discarded);
  };
  // Offset errors must be rejected even with an intact table elsewhere.
  if (!reject(1, tableBytes) || !reject(SIZE_MAX, tableBytes) || !reject(0, tableBytes - 1) ||
      !reject(0, SIZE_MAX))
    return false;
  for (size_t i = 0; i < data.size(); ++i) {
    data[i] ^= 1;
    if (!reject(0, tableBytes)) return false;
    data[i] ^= 1;
  }
  data.pop_back();
  if (!reject(0, tableBytes)) return false;
  data.clear();
  return reject(0, tableBytes);
}
} // namespace

int main(int argc, char **argv)
{
  if (argc != 1 && argc != 2) {
    std::fputs("usage: voice_stock_host [LIBRARY]\n", stderr);
    return 2;
  }
  const bool stock = argc == 2;
  Bytes inputs;
  unsigned rejected = 0;
  if (stock) {
    if (!stockFile(argv[1], inputs)) {
      std::fputs("rejected=stock_input\n", stderr);
      return 1;
    }
  } else {
    inputs = synthetic();
    if (!negatives(inputs, rejected)) {
      std::fputs("failed=synthetic_negative\n", stderr);
      return 1;
    }
  }
  Counts totals;
  if (!compare(inputs, stock ? templateOffset : 0, stock ? restrictedOffset : tableBytes, totals) ||
      totals.templates != 16 || totals.dynamic != 16) {
    std::fputs("failed=voice_layout\n", stderr);
    return 1;
  }
  std::printf("source=%s templates=%u dynamic=%u negative=%u\n", stock ? "stock" : "synthetic",
              totals.templates, totals.dynamic, rejected);
  return 0;
}
