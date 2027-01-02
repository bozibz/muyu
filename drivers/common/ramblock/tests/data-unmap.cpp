// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unmap of the direct Data disk, from the extent APFS frees to the UNMAP the UFS command path lets through: the page mapping
// (DirectUnmap.h), the window run and the command and its guard (RootUnmap.h), and the support decision from the LU's answers.
//   c++ -std=c++17 -Wall -Wextra -Werror -o data-unmap drivers/common/ramblock/tests/data-unmap.cpp && ./data-unmap
#include "../DirectUnmap.h"
#include "../../../soc/ufs/RootUnmap.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

// The mapping against a page-by-page model: the run is exactly the pages wholly inside the extent, in the page area.
static void mappingMatchesModel(uint64_t pages)
{
  const uint64_t sectors = pages * 8, floor = persist::pageBlock(pages, 0), end = persist::windowBlocks(pages);
  for (uint64_t first = 0; first <= sectors + 1; ++first)
    for (uint64_t count = 0; count <= sectors + 2; ++count) {
      DirectRun run{};
      const bool inside = count && first < sectors && count <= sectors - first;
      uint64_t lo = ~0ULL, hi = 0;
      for (uint64_t page = 0; inside && page < pages; ++page)
        if (page * 8 >= first && page * 8 + 8 <= first + count) { if (lo == ~0ULL) lo = page; hi = page + 1; }
      const bool mapped = directUnmapRun(sectors, pages, first, count, &run);
      assert(mapped == (inside && lo != ~0ULL));
      if (!mapped) continue;
      assert(run.block == floor + lo && run.count == hi - lo);
      assert(run.block >= floor && run.block + run.count <= end);   // never the header or the bitmap, never past the window
    }
}

int main()
{
  // Page area: a 100000-page store has 4 bitmap blocks (32768 bits each), so page i is window block 5 + i.
  const uint64_t pages = 100000, sectors = pages * 8;
  const uint64_t floor = persist::pageBlock(pages, 0), window = persist::windowBlocks(pages);
  assert(floor == 5 && window == 100005);
  DirectRun run{};
  assert(directUnmapRun(sectors, pages, 80, 40, &run) && run.block == 15 && run.count == 5);    // pages 10..14
  assert(directUnmapRun(sectors, pages, 81, 40, &run) && run.block == 16 && run.count == 4);    // partial first and last page kept
  assert(!directUnmapRun(sectors, pages, 81, 6, &run));                                         // inside one page: nothing
  assert(!directUnmapRun(sectors, pages, 80, 7, &run));                                         // 7 of 8 sectors: nothing
  assert(!directUnmapRun(sectors, pages, 84, 8, &run));                                         // two half pages: nothing
  assert(!directUnmapRun(sectors, pages, 0, 0, &run));
  assert(directUnmapRun(sectors, pages, 0, 8, &run) && run.block == floor && run.count == 1);   // page 0: the first page block
  assert(directUnmapRun(sectors, pages, sectors - 8, 8, &run) && run.block == window - 1 && run.count == 1);
  assert(directUnmapRun(sectors, pages, 0, sectors, &run) && run.block == floor && run.count == pages);
  assert(!directUnmapRun(sectors, pages, sectors - 4, 8, &run));   // past the disk's end
  assert(!directUnmapRun(sectors, pages, sectors, 8, &run));
  assert(!directUnmapRun(sectors, pages, ~0ULL - 3, 8, &run));
  for (uint64_t small : {1ULL, 2ULL, 3ULL, 9ULL}) mappingMatchesModel(small);

  // Window blocks to absolute LBAs: only [floor, window) of the window at `first`.
  const uint64_t first = 7340032;   // the window's first LBA (the Data partition's first block)
  uint64_t lba = 0;
  assert(ufsUnmapWindowRun(first, window, floor, floor, window - floor, &lba) && lba == first + floor);
  assert(ufsUnmapWindowRun(first, window, floor, window - 1, 1, &lba) && lba == first + window - 1);
  assert(!ufsUnmapWindowRun(first, window, floor, 0, 1, &lba));            // the header
  assert(!ufsUnmapWindowRun(first, window, floor, floor - 1, 2, &lba));    // the last bitmap block
  assert(!ufsUnmapWindowRun(first, window, floor, 1, floor - 1, &lba));    // the bitmap
  assert(!ufsUnmapWindowRun(first, window, floor, window - 1, 2, &lba));   // across the window's end
  assert(!ufsUnmapWindowRun(first, window, floor, window, 1, &lba));       // past it
  assert(!ufsUnmapWindowRun(first, window, floor, floor, 0, &lba));
  assert(!ufsUnmapWindowRun(first, window, 0, floor, 1, &lba));            // unmap not opened
  assert(!ufsUnmapWindowRun(first, window, window, window - 1, 1, &lba));  // no page area

  // The command: Linux sd_setup_unmap_cmnd's CDB and 24-byte list, one descriptor.
  uint8_t cdb[10], list[kUfsUnmapListBytes];
  ufsUnmapCommand(cdb, list, 0x0123456789abcdefULL, 0x00fedcbaU);
  const uint8_t wantCdb[10] = {0x42, 0, 0, 0, 0, 0, 0, 0, 24, 0};
  const uint8_t wantList[24] = {0, 22, 0, 16, 0, 0, 0, 0, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x00, 0xfe, 0xdc, 0xba, 0, 0, 0, 0};
  assert(!memcmp(cdb, wantCdb, 10) && !memcmp(list, wantList, 24));

  // The command path's guard: inside [first + floor, first + window) only, the list exactly as made.
  const uint64_t lo = first + floor, hi = first + window;
  uint32_t blocks = 0;
  auto allowed = [&](uint64_t at, uint32_t n) {
    ufsUnmapCommand(cdb, list, at, n);
    return ufsUnmapAllowed(cdb, list, kUfsUnmapListBytes, lo, hi, &lba, &blocks);
  };
  assert(allowed(lo, uint32_t(hi - lo)) && lba == lo && blocks == hi - lo);
  assert(allowed(hi - 1, 1));
  assert(!allowed(first, 1));            // the header
  assert(!allowed(lo - 1, 1));           // the bitmap
  assert(!allowed(lo - 1, 2));           // from the bitmap into the pages
  assert(!allowed(hi - 1, 2));           // across the window's end
  assert(!allowed(hi, 1));               // past it
  assert(!allowed(first - 1000, 10));    // before the window (the rest of the Data partition, other partitions)
  assert(!allowed(lo, 0));
  assert(!allowed(~0ULL - 1, 4));        // a wrapping range
  ufsUnmapCommand(cdb, list, lo, 8);
  assert(!ufsUnmapAllowed(cdb, list, 32, lo, hi, &lba, &blocks));   // more data than the list
  assert(!ufsUnmapAllowed(cdb, list, kUfsUnmapListBytes, 0, hi, &lba, &blocks));
  auto altered = [&](uint8_t *p, unsigned at, uint8_t v) {
    ufsUnmapCommand(cdb, list, lo, 8);
    p[at] = v;
    return ufsUnmapAllowed(cdb, list, kUfsUnmapListBytes, lo, hi, &lba, &blocks);
  };
  assert(!altered(cdb, 0, 0x2a) && !altered(cdb, 1, 1) && !altered(cdb, 8, 40) && !altered(cdb, 6, 1) && !altered(cdb, 9, 4));
  assert(!altered(list, 1, 38) && !altered(list, 3, 32) && !altered(list, 5, 1) && !altered(list, 22, 1));

  // Support, as sd_discard_mode decides SD_LBP_UNMAP.
  uint8_t rc16[32] = {}, b0[64] = {}, b2[8] = {};
  rc16[14] = 0xc0;                                   // LBPME, LBPRZ
  b0[1] = 0xb0; b0[3] = 0x3c;                        // page length 60: 64 bytes
  b0[21] = 0x01;                                     // MAXIMUM UNMAP LBA COUNT 0x10000
  b0[27] = 1;                                        // MAXIMUM UNMAP BLOCK DESCRIPTOR COUNT 1
  b0[31] = 8;                                        // OPTIMAL UNMAP GRANULARITY 8
  b0[32] = 0x80; b0[35] = 2;                         // UNMAP GRANULARITY ALIGNMENT 2, valid
  b2[1] = 0xb2; b2[3] = 4; b2[5] = 0x80;             // LBPU
  UfsUnmapLimits limits;
  const char *why = nullptr;
  assert(ufsUnmapSupport(rc16, 32, b0, 64, b2, 8, &limits, &why) == 0x10000 && !*why);
  assert(limits.lbprz && limits.provisioningPage && limits.granularity == 8 && limits.alignment == 2 && limits.maxDescriptors == 1);
  assert(ufsUnmapSupport(rc16, 32, b0, 64, nullptr, 0, &limits, &why) == 0x10000 && !limits.provisioningPage);   // no B2h: B0h decides
  b2[5] = 0;
  assert(!ufsUnmapSupport(rc16, 32, b0, 64, b2, 8, &limits, &why) && *why);                                     // LBPU clear
  b2[5] = 0x80;
  rc16[14] = 0x40;
  assert(!ufsUnmapSupport(rc16, 32, b0, 64, b2, 8, &limits, &why));                                             // LBPME clear
  rc16[14] = 0x80;
  assert(!ufsUnmapSupport(nullptr, 0, b0, 64, b2, 8, &limits, &why));
  assert(!ufsUnmapSupport(rc16, 32, nullptr, 0, b2, 8, &limits, &why));                                          // no B0h
  assert(!ufsUnmapSupport(rc16, 32, b0, 16, b2, 8, &limits, &why));                                              // B0h cut short
  b0[3] = 0x10;
  assert(!ufsUnmapSupport(rc16, 32, b0, 20, b2, 8, &limits, &why));                                              // a short B0h page
  b0[3] = 0x3c; b0[27] = 0;
  assert(!ufsUnmapSupport(rc16, 32, b0, 64, b2, 8, &limits, &why));                                              // no descriptors
  b0[27] = 1; b0[21] = 0;
  assert(!ufsUnmapSupport(rc16, 32, b0, 64, b2, 8, &limits, &why));                                              // no LBA count
  b0[20] = b0[21] = b0[22] = b0[23] = 0xff;
  assert(ufsUnmapSupport(rc16, 32, b0, 64, b2, 8, &limits, &why) == kUfsUnmapLinuxMaxBlocks && limits.deviceMaxBlocks == 0xffffffffU);
  b0[20] = b0[21] = b0[22] = 0; b0[23] = 64;
  assert(ufsUnmapSupport(rc16, 32, b0, 64, b2, 8, &limits, &why) == 64 && !limits.lbprz);                      // the device's lower limit
  std::puts("data-unmap: ok");
  return 0;
}
