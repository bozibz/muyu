// SPDX-License-Identifier: BSD-2-Clause-Patent
// DramStage1.h: the runs from the kernel's memory callbacks and the tables built from them, walked as the SMMU walks them.
// The memory is this board's DarwinBoot map (granted minus reserved: the ramoops region is reserved).
#include "DramStage1.h"
#include <cassert>
#include <algorithm>
#include <cstdio>
#include <vector>
using namespace smmudram;

struct Range { uint64_t base, end; };
static const std::vector<Range> granted = {
  {0x81960000, 0x81a00000}, {0x81a40000, 0x81c00000}, {0x81cf4000, 0x81d00000}, {0x82460000, 0x824a0000},
  {0x84800000, 0x84a00000}, {0x89d80000, 0x8ba00000}, {0x9b09c000, 0x9b0a0000}, {0x9eb80000, 0x9ec00000},
  {0xa3e80000, 0xb8000000}, {0xb81c0000, 0xbd930000}, {0xbe360000, 0xd4e23000}, {0xd5100000, 0xd8000000},
  {0xe3720000, 0xf3800000}, {0xfc800000, 0xff800000}, {0x880000000, 0x8af6fd000}, {0x8b0000000, 0x8b5500000},
  {0x8c0000000, 0xc00000000}};
static const std::vector<Range> reserved = {{0xfc800000, 0xff300000}, {0xafff00000, 0xb00000000}};

static uint64_t walk(const std::vector<uint64_t> &pages, uint64_t pa0, uint64_t iova)
{
  constexpr uint64_t outputAddress = 0x0000fffffffff000ull;
  static_assert((kBlockDesc & kDataXN) == kDataXN && (kPageDesc & kDataXN) == kDataXN);
  static_assert((kTableDesc & kDataXN) == 0);
  auto entry = [&](uint64_t table, uint64_t index) { return pages[(table - pa0) / 8 + index]; };
  uint64_t d = entry(pa0, iova >> 30);
  if ((d & 3) == 1) return (d & outputAddress) | (iova & (kL1Block - 1));
  if ((d & 3) != 3) return ~0ull;
  d = entry(d & outputAddress, (iova >> 21) & 511);
  if ((d & 3) == 1) return (d & outputAddress) | (iova & (kL2Block - 1));
  if ((d & 3) != 3) return ~0ull;
  d = entry(d & outputAddress, (iova >> 12) & 511);
  return (d & 3) == 3 ? (d & outputAddress) | (iova & (kPage - 1)) : ~0ull;
}

int main()
{
  // The window from the first to the last granted byte, the gaps and the reserved ranges excluded, sorted as XNU keeps them; the
  // low 2-4 GiB part comes in as a run outside the window whose pages are valid where granted.
  const uint64_t base = 0x880000000, end = 0xc00000000;
  std::vector<Range> holes;
  for (size_t i = 15; i < granted.size(); ++i) holes.push_back({granted[i - 1].end, granted[i].base});
  holes.push_back(reserved[1]);
  std::sort(holes.begin(), holes.end(), [](Range a, Range b) { return a.base < b.base; });
  auto excluded = [&](uint64_t pa, uint64_t *b, uint64_t *e) {
    for (const Range &h : holes) if (pa < h.end) { *b = h.base; *e = h.end; return true; }
    return false;
  };
  auto outside = [](unsigned i, uint64_t *b, uint64_t *e) { *b = 0x81000000; *e = 0x100000000; return i == 0; };
  auto valid = [](uint64_t pa) {
    for (const Range &r : reserved) if (pa >= r.base && pa < r.end) return false;
    for (const Range &r : granted) if (pa >= r.base && pa < r.end) return true;
    return false;
  };
  Map m;
  collect(m, base, end - base, excluded, outside, valid);
  assert(!m.overflow);
  uint64_t want = 0;
  for (const Range &r : granted) want += r.end - r.base;
  for (const Range &r : reserved) want -= r.end - r.base;
  assert(m.bytes() == want);

  const unsigned n = buildTables(m, nullptr, 0, ~0u);
  const uint64_t pa0 = 0x8d0000000;
  std::vector<uint64_t> pages(512 * n, ~0ull);
  assert(n && buildTables(m, pages.data(), pa0, n) == n && buildTables(m, pages.data(), pa0, n - 1) == 0);
  for (const Range &r : granted)
    for (uint64_t pa = r.base; pa < r.end; pa += kPage) assert(walk(pages, pa0, pa) == (valid(pa) ? pa : ~0ull));
  for (uint64_t pa : {0x0ull, 0x0a600000ull, 0x80000000ull, 0x81a00000ull, 0xafffa0000ull, 0x8af700000ull, 0xbffffffffull + 1,
                      0xfffffffffull})
    assert(walk(pages, pa0, pa) == ~0ull);
  assert(pages[0x8c0000000 >> 30] == (0x8c0000000 | kBlockDesc));   // a whole GiB: one block
  // A run split in the middle, a hole over a whole run and an overflow of the run table.
  Map s;
  s.add(0x80000000, 0x80400000);
  s.subtract(0x80100800, 0x80200000);
  assert(s.count == 2 && s.covers(0x80000000, 0x100000) && !s.covers(0x80100000, kPage) && s.covers(0x80200000, 0x200000));
  s.subtract(0x80000000, 0x80100000);
  assert(s.count == 1 && s.runs[0].base == 0x80200000);
  Map full;
  for (unsigned i = 0; i < Map::kMaxRuns; ++i)
    full.add(uint64_t(i) * 4 * kPage, (uint64_t(i) * 4 + 3) * kPage);
  full.subtract(kPage, 2 * kPage);
  assert(full.overflow && full.count == Map::kMaxRuns && !full.covers(kPage, kPage));
  Map o;
  for (unsigned i = 0; i <= Map::kMaxRuns; ++i) o.add(uint64_t(i) * 2 * kPage, uint64_t(i) * 2 * kPage + kPage);
  assert(o.overflow && !o.covers(0, kPage) && buildTables(o, nullptr, 0, ~0u) == 0);
  // CPU page size contract: 4 KiB stays bit-for-bit equivalent to pa / kPage, while 16 KiB CPU pages divide by 16384
  // without changing the 4 KiB SMMU device page table granularity.
  assert(validCpuPage(4096) && validCpuPage(16384) && validCpuPage(65536));
  assert(!validCpuPage(0) && !validCpuPage(2048) && !validCpuPage(12288) && !validCpuPage(4097));
  uint32_t pn = 0;
  for (uint64_t pa : {0x0ull, 0x81960000ull, 0x880000000ull, 0xafff00000ull, 0x3ffffff000ull}) {
    assert(cpuPpnum(pa, 4096, &pn) && pn == uint32_t(pa / kPage) && pn == uint32_t(pa >> 12));
  }
  assert(cpuPpnum(0x880000000ull, 16384, &pn) && pn == uint32_t(0x880000000ull / 16384));
  for (uint64_t off : {0x0ull, 0x1000ull, 0x2000ull, 0x3000ull}) {
    uint32_t sub = 0;
    assert(cpuPpnum(0x81960000ull + off, 16384, &sub) && sub == uint32_t(0x81960000ull / 16384));
  }
  assert(!cpuPpnum(0x880000000ull, 0, &pn) && !cpuPpnum(0x880000000ull, 12288, &pn) && !cpuPpnum(0x880000000ull, 2048, &pn));
  assert(!cpuPpnum(0x880000000ull, 4096, nullptr));
  assert(!cpuPpnum(uint64_t(UINT32_MAX + 1ull) * 4096ull, 4096, &pn));
  assert(cpuPpnum(uint64_t(UINT32_MAX + 1ull) * 4096ull, 16384, &pn) && pn == 0x40000000u);
  assert(!cpuPpnum(uint64_t(UINT32_MAX + 1ull) * 16384ull, 16384, &pn));
  // On a 16 KiB XNU kernel, every granted physical frame in outside ranges is 16 KiB-aligned; check exact equality for whole
  // 16 KiB pages (note the 4 KiB-only synthetic boundary 0xd4e23000 shares ppnum with 0xd4e20000).
  Map m16;
  auto valid16 = [&](uint64_t pa) {
    uint32_t p16 = 0;
    if (!cpuPpnum(pa, 16384, &p16)) return false;
    const uint64_t base16 = uint64_t(p16) * 16384ull;
    return valid(base16) && valid(base16 + 0x3000ull);
  };
  collect(m16, base, end - base, excluded, outside, valid16);
  assert(!m16.overflow);
  uint64_t want16 = m.bytes() - 0x3000ull;  // 0xd4e20000..0xd4e23000 is only 3 of 4 subpages in its 16 KiB frame
  assert(m16.bytes() == want16);
  assert(buildTables(m16, nullptr, 0, ~0u) > 0);
  // And for a fully 16 KiB-aligned outside run, valid16 produces bit-for-bit identical 4 KiB SMMU tables.
  Map m4a, m16a;
  auto outside16 = [](unsigned i, uint64_t *b, uint64_t *e) { *b = 0x82000000; *e = 0x82020000; return i == 0; };
  auto valid4a = [](uint64_t pa) { return pa >= 0x82004000 && pa < 0x82018000; };
  auto valid16a = [&](uint64_t pa) {
    uint32_t p16 = 0;
    return cpuPpnum(pa, 16384, &p16) && valid4a(uint64_t(p16) * 16384ull);
  };
  collect(m4a, base, end - base, excluded, outside16, valid4a);
  collect(m16a, base, end - base, excluded, outside16, valid16a);
  assert(!m4a.overflow && !m16a.overflow && m16a.bytes() == m4a.bytes());
  assert(buildTables(m16a, nullptr, 0, ~0u) == buildTables(m4a, nullptr, 0, ~0u));

  std::printf("PASS: %llu MiB of XNU memory in %u table pages; carveouts, ramoops and MMIO unmapped (4K+16K CPU page contract ok)\n",
              (unsigned long long)(m.bytes() >> 20), n);
}
