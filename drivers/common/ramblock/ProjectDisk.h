// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// The project image: a second packed disk (DBRDISK1, as the Data seed) that follows the seed in the boot bundle's RAM disk field. It is
// served read-only straight from the boot memory, which stays the loader's until reboot, so it costs no other memory.
#include <stdint.h>
#include <string.h>
#include "SparseDisk.h"

// Bytes the packed image at the start of p occupies; more images may follow it within n.
static bool ramPackedSpan(const uint8_t *p, uint64_t n, uint64_t *span) {
  if (!p || n < 32 || memcmp(p, "DBRDISK1", 8) || ramU32(p + 8) != 1 || ramU32(p + 12) != 4096) return false;
  uint64_t count = ramU64(p + 24);
  if (count > 65536 || count > (n - 32) / 16) return false;
  uint64_t cursor = 32 + count * 16;
  for (uint64_t i = 0; i < count; ++i) {
    uint64_t len = ramU64(p + 40 + i * 16);
    if (len > n - cursor) return false;
    cursor += len;
  }
  *span = cursor;
  return true;
}

struct PackedView {
  const uint8_t *image = nullptr;
  uint64_t bytes = 0, count = 0;
  uint64_t *data = nullptr;   // count entries: where each extent's bytes begin in the image
  uint64_t at(uint64_t i) const { return ramU64(image + 32 + i * 16); }
  uint64_t length(uint64_t i) const { return ramU64(image + 40 + i * 16); }
};

// Ops.allocate(bytes) returns zeroed memory or null. The image must outlive the view.
template<class Ops> static bool packedViewOpen(PackedView &v, const uint8_t *p, uint64_t n, Ops &ops) {
  uint64_t logical = 0;
  if (!ramPackedLayout(p, n, &logical)) return false;
  uint64_t count = ramU64(p + 24);
  uint64_t *data = static_cast<uint64_t *>(ops.allocate((count ? count : 1) * sizeof(uint64_t)));
  if (!data) return false;
  v.image = p; v.bytes = logical; v.count = count; v.data = data;
  uint64_t cursor = 32 + count * 16;
  for (uint64_t i = 0; i < count; ++i) { data[i] = cursor; cursor += v.length(i); }
  return true;
}

// Ops.copy(done, source, n) stores n bytes at position done of the request and returns the bytes stored.
template<class Ops> static uint64_t packedViewRead(const PackedView &v, uint64_t offset, uint64_t length, Ops &ops) {
  static const uint8_t zero[4096] = {};
  if (!v.image || !length || offset > v.bytes || length > v.bytes - offset) return 0;
  uint64_t lo = 0, hi = v.count;   // the first extent that ends after offset
  while (lo < hi) {
    uint64_t mid = lo + (hi - lo) / 2;
    if (v.at(mid) + v.length(mid) <= offset) lo = mid + 1; else hi = mid;
  }
  uint64_t done = 0;
  while (done < length) {
    uint64_t position = offset + done, n = length - done;
    const uint8_t *source = zero;
    while (lo < v.count && v.at(lo) + v.length(lo) <= position) ++lo;
    if (lo < v.count && v.at(lo) <= position) {
      uint64_t inside = position - v.at(lo);
      if (n > v.length(lo) - inside) n = v.length(lo) - inside;
      source = v.image + v.data[lo] + inside;
    } else {
      if (lo < v.count && n > v.at(lo) - position) n = v.at(lo) - position;
      if (n > sizeof(zero)) n = sizeof(zero);
    }
    uint64_t stored = ops.copy(done, source, n);
    done += stored;
    if (stored != n) break;
  }
  return done;
}
