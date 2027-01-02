// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef DARWINBOOT_WINDOW_SIZE_H
#define DARWINBOOT_WINDOW_SIZE_H

#define DARWINBOOT_WINDOW_MIN    0x10000000ULL    /* 256 MiB */
#define DARWINBOOT_WINDOW_MAX    0x1000000000ULL  /* 64 GiB */
#define DARWINBOOT_WINDOW_ALIGN  0x1000ULL        /* 4 KiB page boundary */
#define DARWINBOOT_BLOCK_SIZE    0x2000000ULL     /* 32 MiB (16 KiB L2 block; multiple of 2 MiB) */
#define DARWINBOOT_PAGE_SIZE     0x1000ULL        /* 4 KiB (EFI_PAGE_SIZE) */
#define DARWINBOOT_ALIGN_16KB    0x4000ULL        /* 16 KiB (SIZE_16KB) */

// Allocation still requires one real conventional-memory run. This is a
// parser bound, never a declaration of available RAM or an allocation fallback.
// Matches MuyuMemoryHandoff.c so SM8635 12 GB spans (> 8 GiB and 1 MiB-aligned,
// e.g. 0x27ff00000) are accepted while preserving the 256 MiB 4K floor.
static inline int DarwinWindowSizeValid(unsigned long long size) {
  return size >= DARWINBOOT_WINDOW_MIN &&
         size <= DARWINBOOT_WINDOW_MAX &&
         !(size & (DARWINBOOT_WINDOW_ALIGN - 1ULL));
}

static inline int DarwinCheckedAddU64(
    unsigned long long a,
    unsigned long long b,
    unsigned long long *out) {
  if (!out || a > (~0ULL) - b) {
    return 0;
  }
  *out = a + b;
  return 1;
}

static inline int DarwinCheckedAlignUpU64(
    unsigned long long value,
    unsigned long long align,
    unsigned long long *out) {
  unsigned long long mask;
  if (!out || align == 0ULL || (align & (align - 1ULL)) != 0ULL) {
    return 0;
  }
  mask = align - 1ULL;
  if (value > (~0ULL) - mask) {
    return 0;
  }
  *out = (value + mask) & ~mask;
  return 1;
}

// Smallest physical address >= start congruent to kernel_base modulo block_size,
// so TTBR1 L2 block mappings match gVirtBase without overflowing u64.
static inline int DarwinAlignLoadBase(
    unsigned long long start,
    unsigned long long kernel_base,
    unsigned long long block_size,
    unsigned long long *candidate) {
  unsigned long long mask;
  unsigned long long aligned;
  unsigned long long slide;

  if (!candidate || block_size == 0ULL || (block_size & (block_size - 1ULL)) != 0ULL) {
    return 0;
  }
  mask = block_size - 1ULL;
  aligned = start & ~mask;
  slide = kernel_base & mask;
  if (slide >= start - aligned) {
    *candidate = aligned + slide;
    return 1;
  }
  if (aligned > (~0ULL) - block_size) {
    return 0;
  }
  *candidate = aligned + block_size + slide;
  return 1;
}

typedef struct {
  unsigned long long ArgsAddress;
  unsigned long long TreeAddress;
  unsigned long long RamdiskAddress;
  unsigned long long RamdiskBytes;
  unsigned long long TrustCacheAddress;
  unsigned long long AddonAddress;
  unsigned long long PolicyAddress;
  unsigned long long Used;
} DARWIN_WINDOW_LAYOUT;

// Computes boot payload placement and enforces Used <= window_size - block_size
// with full u64 overflow protection. When arithmetic succeeds but Used exceeds
// the reserve, out->Used and out->RamdiskBytes stay populated for diagnostics.
static inline int DarwinComputeWindowLayout(
    unsigned long long address,
    unsigned long long kernel_span,
    unsigned long long tree_size,
    unsigned long long raw_ramdisk_size,
    unsigned long long trust_cache_size,
    unsigned long long addon_size,
    unsigned long long policy_size,
    unsigned long long window_size,
    unsigned long long block_size,
    DARWIN_WINDOW_LAYOUT *out) {
  unsigned long long cursor;
  unsigned long long end;

  if (!out) {
    return 0;
  }
  out->ArgsAddress = 0ULL;
  out->TreeAddress = 0ULL;
  out->RamdiskAddress = 0ULL;
  out->RamdiskBytes = 0ULL;
  out->TrustCacheAddress = 0ULL;
  out->AddonAddress = 0ULL;
  out->PolicyAddress = 0ULL;
  out->Used = 0ULL;

  if (block_size == 0ULL || (block_size & (block_size - 1ULL)) != 0ULL ||
      window_size < block_size) {
    return 0;
  }
  if (!DarwinCheckedAddU64(address, kernel_span, &cursor) ||
      !DarwinCheckedAlignUpU64(cursor, DARWINBOOT_ALIGN_16KB, &out->ArgsAddress)) {
    return 0;
  }
  if (!DarwinCheckedAddU64(out->ArgsAddress, DARWINBOOT_PAGE_SIZE, &out->TreeAddress)) {
    return 0;
  }
  if (!DarwinCheckedAddU64(out->TreeAddress, tree_size, &cursor) ||
      !DarwinCheckedAlignUpU64(cursor, DARWINBOOT_PAGE_SIZE, &out->RamdiskAddress)) {
    return 0;
  }
  if (!DarwinCheckedAlignUpU64(raw_ramdisk_size, DARWINBOOT_PAGE_SIZE, &out->RamdiskBytes)) {
    return 0;
  }
  if (!DarwinCheckedAddU64(out->RamdiskAddress, out->RamdiskBytes, &out->TrustCacheAddress)) {
    return 0;
  }
  if (!DarwinCheckedAddU64(out->TrustCacheAddress, trust_cache_size, &cursor) ||
      !DarwinCheckedAlignUpU64(cursor, DARWINBOOT_ALIGN_16KB, &out->AddonAddress)) {
    return 0;
  }
  if (!DarwinCheckedAddU64(out->AddonAddress, addon_size, &cursor) ||
      !DarwinCheckedAlignUpU64(cursor, DARWINBOOT_ALIGN_16KB, &out->PolicyAddress)) {
    return 0;
  }
  if (!DarwinCheckedAddU64(out->PolicyAddress, policy_size, &cursor) ||
      !DarwinCheckedAlignUpU64(cursor, DARWINBOOT_ALIGN_16KB, &end)) {
    return 0;
  }
  if (end < address) {
    return 0;
  }
  out->Used = end - address;
  if (out->Used > window_size - block_size) {
    return 0;
  }
  return 1;
}

#endif
