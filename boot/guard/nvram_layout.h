/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Single authoritative layout table for the 8 MiB macos_nvram partition on
 * Xiaomi Pad 7 Pro (muyu, 4 KiB UFS 4.0 LUN 0 LBAs).
 *
 * Background:
 *   Previously, boot_guard ("BGRD") reserved LBAs 0..1 while NativeUfs
 *   hardcoded guardBlocks = 2 for DBGC logging, with no shared header and no
 *   dedicated space for trial-boot metadata ("TRLB"). This header is the single
 *   source of truth included by UEFI (DarwinLoader), XNU kexts (NativeUfs,
 *   ErhaiBootMailbox), Linux tools, and host unit tests.
 *
 * Region map (2048 x 4 KiB LBAs = 8 MiB = 0x800000 B):
 *   LBAs    0..1    (0x000000..0x001FFF,    8 KiB): boot_guard dual-slot ("BGRD")
 *   LBAs    2..3    (0x002000..0x003FFF,    8 KiB): trial_boot dual-slot ("TRLB")
 *   LBAs    4..1027 (0x004000..0x403FFF,    4 MiB): dbgc_log ring buffer ("DBGC")
 *   LBAs 1028..2047 (0x404000..0x7FFFFF, 4080 KiB): reserved (write-denied)
 *
 * Freestanding C11 / C++17: zero external header dependencies.
 */
#ifndef BOOT_GUARD_NVRAM_LAYOUT_H
#define BOOT_GUARD_NVRAM_LAYOUT_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __UINT64_TYPE__
typedef __UINT64_TYPE__ nvram_layout_u64;
typedef __UINT32_TYPE__ nvram_layout_u32;
#else
typedef unsigned long long nvram_layout_u64;
typedef unsigned int       nvram_layout_u32;
#endif

/* Partition identity (matches boards/muyu/board.toml macos_nvram_mib = 8). */
#define NVRAM_LAYOUT_PART_NAME       "macos_nvram"
#define NVRAM_LAYOUT_BLOCK_BYTES     4096u
#define NVRAM_LAYOUT_TOTAL_BYTES     0x00800000u /* 8 MiB */
#define NVRAM_LAYOUT_TOTAL_LBAS      2048u       /* 8 MiB / 4 KiB */

/* Region 0: boot_guard dual-slot ("BGRD"), LBAs 0..1 (8 KiB). */
#define NVRAM_LAYOUT_GUARD_LBA_START 0u
#define NVRAM_LAYOUT_GUARD_LBA_COUNT 2u
#define NVRAM_LAYOUT_GUARD_LBA_END   (NVRAM_LAYOUT_GUARD_LBA_START + NVRAM_LAYOUT_GUARD_LBA_COUNT)
#define NVRAM_LAYOUT_GUARD_BYTE_OFF  0x000000u
#define NVRAM_LAYOUT_GUARD_BYTES     0x002000u

/* Region 1: trial_boot dual-slot ("TRLB"), LBAs 2..3 (8 KiB). */
#define NVRAM_LAYOUT_TRIAL_LBA_START 2u
#define NVRAM_LAYOUT_TRIAL_LBA_COUNT 2u
#define NVRAM_LAYOUT_TRIAL_LBA_END   (NVRAM_LAYOUT_TRIAL_LBA_START + NVRAM_LAYOUT_TRIAL_LBA_COUNT)
#define NVRAM_LAYOUT_TRIAL_BYTE_OFF  0x002000u
#define NVRAM_LAYOUT_TRIAL_BYTES     0x002000u

/* Region 2: dbgc_log ring buffer ("DBGC"), LBAs 4..1027 (4 MiB).
 * Matches NativeUfs nvramLogThread() pstore-console-size ceiling (0x400000). */
#define NVRAM_LAYOUT_DBGC_LBA_START  4u
#define NVRAM_LAYOUT_DBGC_LBA_COUNT  1024u
#define NVRAM_LAYOUT_DBGC_LBA_END    (NVRAM_LAYOUT_DBGC_LBA_START + NVRAM_LAYOUT_DBGC_LBA_COUNT)
#define NVRAM_LAYOUT_DBGC_BYTE_OFF   0x004000u
#define NVRAM_LAYOUT_DBGC_BYTES      0x400000u

/* Region 3: reserved tail, LBAs 1028..2047 (4080 KiB). Unallocated / write-denied. */
#define NVRAM_LAYOUT_RSVD_LBA_START  1028u
#define NVRAM_LAYOUT_RSVD_LBA_COUNT  1020u
#define NVRAM_LAYOUT_RSVD_LBA_END    (NVRAM_LAYOUT_RSVD_LBA_START + NVRAM_LAYOUT_RSVD_LBA_COUNT)
#define NVRAM_LAYOUT_RSVD_BYTE_OFF   0x404000u
#define NVRAM_LAYOUT_RSVD_BYTES      0x3FC000u

/* Compile-time assertion helper compatible with C11 and C++17. */
#if defined(__cplusplus)
#define NVRAM_LAYOUT_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define NVRAM_LAYOUT_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#else
#define NVRAM_LAYOUT_STATIC_ASSERT(cond, msg)
#endif

/* Overflow-safe range geometry checks (half-open intervals [start, start + count)). */
#define NVRAM_LAYOUT_FITS(start, count, total) \
	((count) > 0u && (start) < (total) && (count) <= ((total) - (start)))

#define NVRAM_LAYOUT_DISJOINT(a_start, a_count, b_start, b_count) \
	(((a_start) + (a_count) <= (b_start)) || ((b_start) + (b_count) <= (a_start)))

/* Total partition geometry invariants. */
NVRAM_LAYOUT_STATIC_ASSERT(
	(NVRAM_LAYOUT_TOTAL_LBAS * NVRAM_LAYOUT_BLOCK_BYTES) == NVRAM_LAYOUT_TOTAL_BYTES,
	"macos_nvram total LBAs * block bytes must equal 8 MiB");

/* Non-empty and in-bounds invariants for every region. */
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_FITS(NVRAM_LAYOUT_GUARD_LBA_START, NVRAM_LAYOUT_GUARD_LBA_COUNT, NVRAM_LAYOUT_TOTAL_LBAS),
	"boot_guard region must be non-empty and fit within macos_nvram");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_FITS(NVRAM_LAYOUT_TRIAL_LBA_START, NVRAM_LAYOUT_TRIAL_LBA_COUNT, NVRAM_LAYOUT_TOTAL_LBAS),
	"trial_boot region must be non-empty and fit within macos_nvram");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_FITS(NVRAM_LAYOUT_DBGC_LBA_START, NVRAM_LAYOUT_DBGC_LBA_COUNT, NVRAM_LAYOUT_TOTAL_LBAS),
	"dbgc_log region must be non-empty and fit within macos_nvram");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_FITS(NVRAM_LAYOUT_RSVD_LBA_START, NVRAM_LAYOUT_RSVD_LBA_COUNT, NVRAM_LAYOUT_TOTAL_LBAS),
	"reserved region must be non-empty and fit within macos_nvram");

/* Byte-offset and byte-size consistency checks. */
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_GUARD_BYTE_OFF == NVRAM_LAYOUT_GUARD_LBA_START * NVRAM_LAYOUT_BLOCK_BYTES &&
	NVRAM_LAYOUT_GUARD_BYTES == NVRAM_LAYOUT_GUARD_LBA_COUNT * NVRAM_LAYOUT_BLOCK_BYTES,
	"boot_guard byte offset/size mismatch");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_TRIAL_BYTE_OFF == NVRAM_LAYOUT_TRIAL_LBA_START * NVRAM_LAYOUT_BLOCK_BYTES &&
	NVRAM_LAYOUT_TRIAL_BYTES == NVRAM_LAYOUT_TRIAL_LBA_COUNT * NVRAM_LAYOUT_BLOCK_BYTES,
	"trial_boot byte offset/size mismatch");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_DBGC_BYTE_OFF == NVRAM_LAYOUT_DBGC_LBA_START * NVRAM_LAYOUT_BLOCK_BYTES &&
	NVRAM_LAYOUT_DBGC_BYTES == NVRAM_LAYOUT_DBGC_LBA_COUNT * NVRAM_LAYOUT_BLOCK_BYTES,
	"dbgc_log byte offset/size mismatch");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_RSVD_BYTE_OFF == NVRAM_LAYOUT_RSVD_LBA_START * NVRAM_LAYOUT_BLOCK_BYTES &&
	NVRAM_LAYOUT_RSVD_BYTES == NVRAM_LAYOUT_RSVD_LBA_COUNT * NVRAM_LAYOUT_BLOCK_BYTES,
	"reserved byte offset/size mismatch");

/* Complete pairwise non-overlap proofs (4 choose 2 = 6 pairs). */
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_DISJOINT(NVRAM_LAYOUT_GUARD_LBA_START, NVRAM_LAYOUT_GUARD_LBA_COUNT,
	                      NVRAM_LAYOUT_TRIAL_LBA_START, NVRAM_LAYOUT_TRIAL_LBA_COUNT),
	"boot_guard overlaps trial_boot");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_DISJOINT(NVRAM_LAYOUT_GUARD_LBA_START, NVRAM_LAYOUT_GUARD_LBA_COUNT,
	                      NVRAM_LAYOUT_DBGC_LBA_START, NVRAM_LAYOUT_DBGC_LBA_COUNT),
	"boot_guard overlaps dbgc_log");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_DISJOINT(NVRAM_LAYOUT_GUARD_LBA_START, NVRAM_LAYOUT_GUARD_LBA_COUNT,
	                      NVRAM_LAYOUT_RSVD_LBA_START, NVRAM_LAYOUT_RSVD_LBA_COUNT),
	"boot_guard overlaps reserved");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_DISJOINT(NVRAM_LAYOUT_TRIAL_LBA_START, NVRAM_LAYOUT_TRIAL_LBA_COUNT,
	                      NVRAM_LAYOUT_DBGC_LBA_START, NVRAM_LAYOUT_DBGC_LBA_COUNT),
	"trial_boot overlaps dbgc_log");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_DISJOINT(NVRAM_LAYOUT_TRIAL_LBA_START, NVRAM_LAYOUT_TRIAL_LBA_COUNT,
	                      NVRAM_LAYOUT_RSVD_LBA_START, NVRAM_LAYOUT_RSVD_LBA_COUNT),
	"trial_boot overlaps reserved");
NVRAM_LAYOUT_STATIC_ASSERT(
	NVRAM_LAYOUT_DISJOINT(NVRAM_LAYOUT_DBGC_LBA_START, NVRAM_LAYOUT_DBGC_LBA_COUNT,
	                      NVRAM_LAYOUT_RSVD_LBA_START, NVRAM_LAYOUT_RSVD_LBA_COUNT),
	"dbgc_log overlaps reserved");

/* Contiguous full-partition accounting (no unowned gaps, no overhang). */
NVRAM_LAYOUT_STATIC_ASSERT(NVRAM_LAYOUT_GUARD_LBA_START == 0u,
                           "boot_guard must begin at relative LBA 0");
NVRAM_LAYOUT_STATIC_ASSERT(NVRAM_LAYOUT_GUARD_LBA_END == NVRAM_LAYOUT_TRIAL_LBA_START,
                           "trial_boot must immediately follow boot_guard");
NVRAM_LAYOUT_STATIC_ASSERT(NVRAM_LAYOUT_DBGC_LBA_START >= 4u,
                           "dbgc_log must start at relative LBA >= 4 to protect guard+trial");
NVRAM_LAYOUT_STATIC_ASSERT(NVRAM_LAYOUT_TRIAL_LBA_END == NVRAM_LAYOUT_DBGC_LBA_START,
                           "dbgc_log must follow trial_boot");
NVRAM_LAYOUT_STATIC_ASSERT(NVRAM_LAYOUT_DBGC_LBA_END == NVRAM_LAYOUT_RSVD_LBA_START,
                           "reserved tail must follow dbgc_log");
NVRAM_LAYOUT_STATIC_ASSERT(NVRAM_LAYOUT_RSVD_LBA_END == NVRAM_LAYOUT_TOTAL_LBAS,
                           "reserved tail must end exactly at 8 MiB boundary");

/* Cross-check against boot_guard.h when both headers are included together. */
#ifdef BOOT_GUARD_H
NVRAM_LAYOUT_STATIC_ASSERT(BOOT_GUARD_SLOT_BYTES == NVRAM_LAYOUT_BLOCK_BYTES,
                           "BOOT_GUARD_SLOT_BYTES must match NVRAM_LAYOUT_BLOCK_BYTES");
NVRAM_LAYOUT_STATIC_ASSERT(BOOT_GUARD_SLOTS == NVRAM_LAYOUT_GUARD_LBA_COUNT,
                           "BOOT_GUARD_SLOTS must match NVRAM_LAYOUT_GUARD_LBA_COUNT");
#endif

/* Overflow-safe runtime range helpers for relative partition LBAs. */
static inline int nvram_layout_range_within(
	nvram_layout_u64 rel_lba,
	nvram_layout_u32 blocks,
	nvram_layout_u64 region_start,
	nvram_layout_u64 region_count)
{
	if (blocks == 0u || rel_lba < region_start)
		return 0;
	if (rel_lba - region_start >= region_count)
		return 0;
	return (nvram_layout_u64)blocks <= region_count - (rel_lba - region_start);
}

static inline int nvram_layout_is_guard_write(nvram_layout_u64 rel_lba, nvram_layout_u32 blocks)
{
	return blocks == 1u &&
	       nvram_layout_range_within(rel_lba, blocks,
	                                 NVRAM_LAYOUT_GUARD_LBA_START,
	                                 NVRAM_LAYOUT_GUARD_LBA_COUNT);
}

static inline int nvram_layout_is_trial_write(nvram_layout_u64 rel_lba, nvram_layout_u32 blocks)
{
	return blocks == 1u &&
	       nvram_layout_range_within(rel_lba, blocks,
	                                 NVRAM_LAYOUT_TRIAL_LBA_START,
	                                 NVRAM_LAYOUT_TRIAL_LBA_COUNT);
}

static inline int nvram_layout_is_dbgc_write(nvram_layout_u64 rel_lba, nvram_layout_u32 blocks)
{
	return nvram_layout_range_within(rel_lba, blocks,
	                                 NVRAM_LAYOUT_DBGC_LBA_START,
	                                 NVRAM_LAYOUT_DBGC_LBA_COUNT);
}

#ifdef __cplusplus
}
#endif

#endif /* BOOT_GUARD_NVRAM_LAYOUT_H */
