// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace muyuadsp {

// OS4.0.4.0 adsp_sleepmon.ko, sleepmon_get_dsppm_client_stats and
// sleepmon_rpmsg_callback. Only the fixed client-statistics query is supported.
// These are DSP power clients, not application PIDs or APPS RPMh votes.
struct AdspPowerClients {
  static constexpr uint32_t kBytes = 0x930;
  static constexpr uint32_t kLimit = 16;
  static constexpr uint32_t kStride = 136;
  static constexpr uint32_t kRecords = 32;
  static constexpr uint32_t kAggregate = kRecords + kLimit * kStride;
  static_assert(kAggregate + 96 + 48 == kBytes, "Cliffs sleep monitor layout");

  struct Client {
    char name[25], process[21];
    uint64_t requested;
    uint32_t id, percent, power, latency, island;
    bool valid;
  };
  struct Report {
    uint64_t ticks, ab, ib, snocAb, snocIb;
    uint32_t count, format;
    Client list[kLimit];
  };

  static uint32_t read32(const uint8_t *p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
  }
  static uint64_t read64(const uint8_t *p) {
    return read32(p) | (uint64_t(read32(p + 4)) << 32);
  }
  template <unsigned N> static void label(char (&out)[N], const uint8_t *p) {
    unsigned n = 0;
    for (; n < N - 1 && p[n]; ++n) {
      const uint8_t c = p[n];
      out[n] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '-' || c == '_' ? char(c) : '_';
    }
    out[n] = 0;
  }

  static bool frame(const uint8_t *p, uint32_t length, uint32_t kind) {
    if (!p || length != kBytes || read32(p) != kBytes || read32(p + 8) != kind) return false;
    // Only the version announcement establishes a peer. OS4.0.4.0 sends
    // ver_info=2 in that frame and leaves it zero in the DSPPM reply.
    const uint32_t ver = read32(p + 4);
    return (kind == 1 && (ver == 1 || ver == 2)) || (kind == 2 && ver <= 2);
  }

  static bool decode(const uint8_t *p, uint32_t length, uint32_t peer, Report &out) {
    out.count = 0;
    if (!frame(p, length, 2) || (peer != 1 && peer != 2)) return false;
    const uint32_t ver = read32(p + 4);
    if (ver != peer && !(peer == 2 && ver == 0)) return false;
    const uint8_t *agg = p + kAggregate;
    const uint32_t count = read32(agg + 100);
    if (agg[96] != 1 || count > kLimit) return false;
    out.ticks = read64(p + 24);
    out.format = read32(agg + 104);
    out.ab = read64(agg + 16);
    out.ib = read64(agg + 24);
    out.snocAb = read64(agg + 32);
    out.snocIb = read64(agg + 40);
    for (unsigned i = 0; i < count; ++i) {
      const uint8_t *c = p + kRecords + i * kStride;
      Client &r = out.list[i];
      label(r.name, c);
      label(r.process, c + 84);
      r.id = read32(c + 24);
      r.valid = c[40] == 1;
      r.power = read32(c + 44);
      r.requested = read64(c + 64);
      r.percent = read32(c + 72);
      r.latency = read32(c + 80);
      r.island = read32(c + 104);
    }
    out.count = count;
    return true;
  }
};
}  // namespace muyuadsp
