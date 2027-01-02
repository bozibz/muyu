// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "DarwinBoot/WindowSize.h"

#define KIB(n) ((unsigned long long)(n) * 1024ULL)
#define MIB(n) ((unsigned long long)(n) * 1024ULL * 1024ULL)
#define GIB(n) ((unsigned long long)(n) * 1024ULL * 1024ULL * 1024ULL)

static void test_window_size_valid(void) {
  assert(DARWINBOOT_WINDOW_MIN == MIB(256));
  assert(DARWINBOOT_WINDOW_MAX == GIB(64));
  assert(DARWINBOOT_WINDOW_ALIGN == KIB(4));
  assert(DARWINBOOT_BLOCK_SIZE == MIB(32));

  /* Valid bounds: 4 KiB floor, 4 KiB-only alignment, 8 GB/12 GB SM8635 spans, 64 GiB cap. */
  assert(DarwinWindowSizeValid(0x10000000ULL) == 1);      /* 256 MiB */
  assert(DarwinWindowSizeValid(0x10001000ULL) == 1);      /* 256 MiB + 4 KiB (4K compat) */
  assert(DarwinWindowSizeValid(0x20000000ULL) == 1);      /* 512 MiB */
  assert(DarwinWindowSizeValid(0x180000000ULL) == 1);     /* 6 GiB (8 GB SKU main span) */
  assert(DarwinWindowSizeValid(0x200000000ULL) == 1);     /* 8 GiB (former cap) */
  assert(DarwinWindowSizeValid(0x27ff00000ULL) == 1);     /* SM8635 12 GB high DDR span (1 MiB-aligned) */
  assert(DarwinWindowSizeValid(0x1000000000ULL) == 1);    /* 64 GiB cap */

  /* Invalid bounds: below floor, misaligned, above cap, near UINT64_MAX. */
  assert(DarwinWindowSizeValid(0ULL) == 0);
  assert(DarwinWindowSizeValid(0x0f000000ULL) == 0);
  assert(DarwinWindowSizeValid(0x0ffff000ULL) == 0);
  assert(DarwinWindowSizeValid(0x0fffffffULL) == 0);
  assert(DarwinWindowSizeValid(0x10000001ULL) == 0);
  assert(DarwinWindowSizeValid(0x180000800ULL) == 0);
  assert(DarwinWindowSizeValid(0x27ff00400ULL) == 0);
  assert(DarwinWindowSizeValid(0x1000001000ULL) == 0);    /* 64 GiB + 4 KiB */
  assert(DarwinWindowSizeValid(0xfffffffffffff000ULL) == 0);
  assert(DarwinWindowSizeValid(~0ULL) == 0);
}

static void test_checked_math(void) {
  unsigned long long out = 123ULL;

  assert(DarwinCheckedAddU64(0ULL, ~0ULL, &out) == 1 && out == ~0ULL);
  assert(DarwinCheckedAddU64(1ULL, ~0ULL, &out) == 0);
  assert(DarwinCheckedAddU64(0x8000000000000000ULL, 0x8000000000000000ULL, &out) == 0);
  assert(DarwinCheckedAddU64(1ULL, 2ULL, NULL) == 0);

  assert(DarwinCheckedAlignUpU64(0ULL, KIB(16), &out) == 1 && out == 0ULL);
  assert(DarwinCheckedAlignUpU64(1ULL, KIB(16), &out) == 1 && out == KIB(16));
  assert(DarwinCheckedAlignUpU64(KIB(16), KIB(16), &out) == 1 && out == KIB(16));
  assert(DarwinCheckedAlignUpU64((~0ULL) - 0xfffULL, KIB(4), &out) == 1 &&
         out == 0xfffffffffffff000ULL);
  assert(DarwinCheckedAlignUpU64((~0ULL) - 0xffeULL, KIB(4), &out) == 0);
  assert(DarwinCheckedAlignUpU64((~0ULL) - 0x3fffULL, KIB(16), &out) == 1 &&
         out == 0xffffffffffffc000ULL);
  assert(DarwinCheckedAlignUpU64((~0ULL) - 0x3ffeULL, KIB(16), &out) == 0);
  assert(DarwinCheckedAlignUpU64(16ULL, 0ULL, &out) == 0);
  assert(DarwinCheckedAlignUpU64(16ULL, 3ULL, &out) == 0);
  assert(DarwinCheckedAlignUpU64(16ULL, KIB(12), &out) == 0);
  assert(DarwinCheckedAlignUpU64(16ULL, KIB(4), NULL) == 0);
}

static void test_align_load_base(void) {
  unsigned long long cand = 0ULL;
  const unsigned long long kBase = 0xfffffe0007004000ULL;
  const unsigned long long slide32 = kBase & (MIB(32) - 1ULL);

  assert(slide32 == 0x01004000ULL);

  /* Exact 32 MiB aligned run start. */
  assert(DarwinAlignLoadBase(0x80000000ULL, kBase, MIB(32), &cand) == 1);
  assert(cand == 0x81004000ULL);

  /* Run start already congruent to kernel_base mod 32 MiB: zero padding. */
  assert(DarwinAlignLoadBase(0x81004000ULL, kBase, MIB(32), &cand) == 1);
  assert(cand == 0x81004000ULL);

  /* Run start just past slide: wraps cleanly to next 32 MiB slot (pad < 32 MiB). */
  assert(DarwinAlignLoadBase(0x81005000ULL, kBase, MIB(32), &cand) == 1);
  assert(cand == 0x83004000ULL);
  assert(cand - 0x81005000ULL == MIB(32) - KIB(4));

  /* Run start slightly above 32 MiB boundary but below slide: stays in same 32 MiB block. */
  assert(DarwinAlignLoadBase(0x80001000ULL, kBase, MIB(32), &cand) == 1);
  assert(cand == 0x81004000ULL);

  /* Sweep starts and slides across a 32 MiB window; verify congruence and 4K compat. */
  for (unsigned long long s_off = 0ULL; s_off < MIB(32); s_off += MIB(1)) {
    for (unsigned long long k_off = 0ULL; k_off < MIB(32); k_off += MIB(1)) {
      unsigned long long start = 0x80000000ULL + s_off + KIB(4);
      unsigned long long kb = 0xfffffe0006000000ULL + k_off;
      assert(DarwinAlignLoadBase(start, kb, MIB(32), &cand) == 1);
      assert(cand >= start);
      assert(cand - start < MIB(32));
      assert((cand & (MIB(32) - 1ULL)) == (kb & (MIB(32) - 1ULL)));
      assert((cand & (MIB(2) - 1ULL)) == (kb & (MIB(2) - 1ULL)));
      assert((cand & (KIB(16) - 1ULL)) == (kb & (KIB(16) - 1ULL)));
      assert((cand & (KIB(4) - 1ULL)) == (kb & (KIB(4) - 1ULL)));
    }
  }

  /* 4K 2 MiB alignment mode remains exact. */
  assert(DarwinAlignLoadBase(0x80001000ULL, 0xfffffe0007004000ULL, MIB(2), &cand) == 1);
  assert(cand == 0x80004000ULL);
  assert((cand & (MIB(2) - 1ULL)) == (0xfffffe0007004000ULL & (MIB(2) - 1ULL)));

  /* UINT64_MAX overflow boundaries. */
  assert(DarwinAlignLoadBase(0xfffffffffe000000ULL, kBase, MIB(32), &cand) == 1);
  assert(cand == 0xffffffffff004000ULL);
  assert(DarwinAlignLoadBase(0xfffffffffe000000ULL, 0xffffffffffffffffULL, MIB(32), &cand) == 1);
  assert(cand == 0xffffffffffffffffULL);
  assert(DarwinAlignLoadBase(0xffffffffff005000ULL, kBase, MIB(32), &cand) == 0);
  assert(DarwinAlignLoadBase(~0ULL, 0ULL, MIB(32), &cand) == 0);

  /* Invalid parameters. */
  assert(DarwinAlignLoadBase(0x80000000ULL, kBase, 0ULL, &cand) == 0);
  assert(DarwinAlignLoadBase(0x80000000ULL, kBase, MIB(3), &cand) == 0);
  assert(DarwinAlignLoadBase(0x80000000ULL, kBase, MIB(32), NULL) == 0);
}

static void test_window_layout_and_budgets(void) {
  DARWIN_WINDOW_LAYOUT layout;
  const unsigned long long base = 0x81004000ULL;

  /* 4K baseline: 112 MiB KC + 128 MiB RD + 1 MiB ADT + 1 MiB TC fits in 256 MiB with 2 MiB reserve. */
  assert(DarwinComputeWindowLayout(
      base, MIB(112), MIB(1), MIB(128), MIB(1), 0ULL, 0ULL,
      MIB(256), MIB(2), &layout) == 1);
  assert((layout.ArgsAddress & (KIB(16) - 1ULL)) == 0ULL);
  assert(layout.TreeAddress == layout.ArgsAddress + KIB(4));
  assert((layout.RamdiskAddress & (KIB(4) - 1ULL)) == 0ULL);
  assert(layout.TrustCacheAddress == layout.RamdiskAddress + layout.RamdiskBytes);
  assert((layout.AddonAddress & (KIB(16) - 1ULL)) == 0ULL);
  assert((layout.PolicyAddress & (KIB(16) - 1ULL)) == 0ULL);
  assert((layout.Used & (KIB(16) - 1ULL)) == 0ULL);
  assert(layout.Used <= MIB(256) - MIB(2));

  /* 137 MiB KC + 100 MiB RD fits 4K 2 MiB reserve (237 <= 254), rejected by 16K 32 MiB reserve (237 > 224). */
  assert(DarwinComputeWindowLayout(
      base, MIB(137), KIB(64), MIB(100), KIB(64), 0ULL, 0ULL,
      MIB(256), MIB(2), &layout) == 1);
  assert(DarwinComputeWindowLayout(
      base, MIB(137), KIB(64), MIB(100), KIB(64), 0ULL, 0ULL,
      MIB(256), MIB(32), &layout) == 0);
  assert(layout.Used > MIB(256) - MIB(32));
  assert(layout.RamdiskBytes == MIB(100));

  /* Project Overlay (max 256 MiB seed+project) + ~112 MiB KC + ADT + trustcache under 32 MiB reserve. */
  assert(DarwinComputeWindowLayout(
      base, MIB(112), MIB(1), MIB(256), MIB(1), 0ULL, 0ULL,
      MIB(256), MIB(32), &layout) == 0);
  assert(layout.Used == MIB(370) + KIB(16));
  assert(layout.RamdiskBytes == MIB(256));

  /* Minimum 32 MiB-multiple window for typical KC + 256 MiB seed+project + 1 MiB ADT + 1 MiB TC is 416 MiB. */
  assert(DarwinComputeWindowLayout(
      base, MIB(112), MIB(1), MIB(256), MIB(1), 0ULL, 0ULL,
      MIB(384), MIB(32), &layout) == 0);
  assert(DarwinComputeWindowLayout(
      base, MIB(112), MIB(1), MIB(256), MIB(1), 0ULL, 0ULL,
      MIB(416), MIB(32), &layout) == 1);

  /* 137 MiB KC + 256 MiB seed+project + 16 MiB ADT + 16 MiB TC: needs > 448 MiB, fits in 480 MiB / 512 MiB. */
  assert(DarwinComputeWindowLayout(
      base, MIB(137), MIB(16), MIB(256), MIB(16), 0ULL, 0ULL,
      MIB(448), MIB(32), &layout) == 0);
  assert(DarwinComputeWindowLayout(
      base, MIB(137), MIB(16), MIB(256), MIB(16), 0ULL, 0ULL,
      MIB(480), MIB(32), &layout) == 1);
  assert(layout.Used == MIB(425) + KIB(16));

  /* Full worst-case ReadFile ceilings (224 MiB KC + 16 ADT + 256 RD + 16 TC + 64 Addon + 128 vroot) + 32 reserve. */
  assert(DarwinComputeWindowLayout(
      0x80000000ULL, MIB(224), MIB(16), MIB(256), MIB(16), MIB(64), MIB(128),
      MIB(736), MIB(32), &layout) == 0);
  assert(layout.Used == MIB(704) + KIB(16));
  assert(DarwinComputeWindowLayout(
      0x80000000ULL, MIB(224), MIB(16), MIB(256), MIB(16), MIB(64), MIB(128),
      MIB(768), MIB(32), &layout) == 1);

  /* Real SM8635 8 GB and 12 GB windows fit full worst-case ceilings comfortably. */
  assert(DarwinComputeWindowLayout(
      base, MIB(224), MIB(16), MIB(256), MIB(16), MIB(64), MIB(128),
      0x180000000ULL, MIB(32), &layout) == 1);
  assert(DarwinComputeWindowLayout(
      base, MIB(224), MIB(16), MIB(256), MIB(16), MIB(64), MIB(128),
      0x27ff00000ULL, MIB(32), &layout) == 1);

  /* Exact boundary: Used == window_size - block_size passes; +1 byte bumps by 16 KiB and fails. */
  assert(DarwinComputeWindowLayout(
      0x80000000ULL, MIB(224), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
      MIB(256) + KIB(16), MIB(32), &layout) == 1);
  assert(layout.Used == MIB(224) + KIB(16));
  assert(DarwinComputeWindowLayout(
      0x80000000ULL, MIB(224), 0ULL, 0ULL, 0ULL, 0ULL, 1ULL,
      MIB(256) + KIB(16), MIB(32), &layout) == 0);
  assert(layout.Used == MIB(224) + KIB(32));

  /* Worst-case intra-layout alignment overhead: 4096 + 4*16383 + 2*4095 = 77818 bytes. */
  {
    unsigned long long raw_sum = 1ULL + 4097ULL + 1ULL + 1ULL + 1ULL + 1ULL;
    assert(DarwinComputeWindowLayout(
        0x80000000ULL, 1ULL, 4097ULL, 1ULL, 1ULL, 1ULL, 1ULL,
        MIB(256), MIB(32), &layout) == 1);
    assert(layout.Used - raw_sum == 77818ULL);
  }

  /* Overflow and invalid-argument rejection (must leave out->Used == 0). */
  assert(DarwinComputeWindowLayout(
      0xfffffffff0000000ULL, MIB(512), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
      MIB(512), MIB(32), &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      0xffffffffffffc000ULL, 0x3fffULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
      MIB(256), MIB(32), &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), ~0ULL - 0x100ULL, 0ULL, 0ULL, 0ULL, 0ULL,
      MIB(512), MIB(32), &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), 0ULL, ~0ULL, 0ULL, 0ULL, 0ULL,
      MIB(512), MIB(32), &layout) == 0 && layout.Used == 0ULL && layout.RamdiskBytes == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), 0ULL, 0ULL, ~0ULL, 0ULL, 0ULL,
      MIB(512), MIB(32), &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), 0ULL, 0ULL, 0ULL, ~0ULL, 0ULL,
      MIB(512), MIB(32), &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), 0ULL, 0ULL, 0ULL, 0ULL, ~0ULL,
      MIB(512), MIB(32), &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
      MIB(16), MIB(32), &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
      MIB(256), 0ULL, &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
      MIB(256), MIB(3), &layout) == 0 && layout.Used == 0ULL);
  assert(DarwinComputeWindowLayout(
      base, MIB(1), 0ULL, 0ULL, 0ULL, 0ULL, 0ULL,
      MIB(256), MIB(32), NULL) == 0);
}

int main(void) {
  test_window_size_valid();
  test_checked_math();
  test_align_load_base();
  test_window_layout_and_budgets();
  puts("darwinboot_layout_test: ok");
  return 0;
}
