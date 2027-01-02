// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding SM8635 (muyu) dynamic FDT memory-map parser and FD layout planner.
//
// Pure C11 with no heap allocation and no libc I/O dependencies. Matches the
// contract of tools/muyu_memory_dynamic.py and
#ifndef MUYU_MEMORY_FDT_H
#define MUYU_MEMORY_FDT_H

#ifdef __UINT8_TYPE__
typedef __UINT8_TYPE__  mm_u8;
typedef __UINT32_TYPE__ mm_u32;
typedef __UINT64_TYPE__ mm_u64;
typedef __SIZE_TYPE__   mm_size;
#else
typedef unsigned char      mm_u8;
typedef unsigned int       mm_u32;
typedef unsigned long long mm_u64;
typedef unsigned long      mm_size;
#endif

#define MM_PAGE_SIZE      4096ULL
#define MM_LOW_LIMIT      0x100000000ULL
#define MM_MAIN_ALIGN     0x200000ULL

// Conservative SM8635 12 GiB top-of-DRAM guard matching tools/muyu_memory_dynamic.py.
// Live 12 GiB FDT omits a named /reserved-memory node for this 1 MiB tail; 8 GiB and
// non-SM8635 geometries must never receive it.
#define MM_MUYU_12G_DRAM_SIZE         (12ULL * 1024ULL * 1024ULL * 1024ULL)
#define MM_MUYU_12G_TOP_RESERVE_START 0xAFFF00000ULL
#define MM_MUYU_12G_TOP_RESERVE_END   0xB00000000ULL

#define MM_MAX_FDT_SIZE   (16U * 1024U * 1024U)
#define MM_MAX_BANKS      16U
#define MM_MAX_MAIN       64U
#define MM_MAX_EXCLUDED   64U
#define MM_MAX_OUTSIDE    128U
#define MM_MAX_FD_ROWS    128U
#define MM_MAX_DEPTH_TRACK 16U
#define MM_MAX_WALK_DEPTH 256U
#define MM_MAX_TEMP       256U
#define MM_MAX_HELD       320U
#define MM_MAX_RESERVED   512U
#define MM_MAX_DDR_PROPS  64U
#define MM_FD_NAME_MAX    48U

#define MM_FLAG_REJECT_RESERVED_OVERLAP   (1U << 0)
#define MM_FLAG_REJECT_UNKNOWN_RESERVED   (1U << 1)
#define MM_FLAG_REJECT_UNALIGNED_RESERVED (1U << 2)
// Default (neither flag set) is "auto": reserve [0xafff00000, 0xb00000000) only for
// SM8635 12 GiB DDR geometry. NONE disables it (raw FDT view); 12G requires it (fail-closed).
#define MM_FLAG_SKU_TOP_RESERVE_NONE      (1U << 3)
#define MM_FLAG_SKU_TOP_RESERVE_12G       (1U << 4)

enum mm_status {
    MM_OK = 0,
    MM_ERR_INVALID_ARG,
    MM_ERR_HEADER_TRUNCATED,
    MM_ERR_BAD_MAGIC,
    MM_ERR_BAD_TOTALSIZE,
    MM_ERR_BAD_VERSION,
    MM_ERR_MISALIGNED_HEADER,
    MM_ERR_BOUNDS,
    MM_ERR_RSVMAP_TRUNCATED,
    MM_ERR_RSVMAP_INVALID,
    MM_ERR_STRUCT_TRUNCATED,
    MM_ERR_DEPTH_OVERFLOW,
    MM_ERR_BAD_STRING,
    MM_ERR_BAD_ROOT,
    MM_ERR_UNBALANCED_NODE,
    MM_ERR_PROP_MALFORMED,
    MM_ERR_PROP_BOUNDS,
    MM_ERR_BAD_TOKEN,
    MM_ERR_MISSING_END,
    MM_ERR_MISSING_ROOT,
    MM_ERR_MISSING_DDR,
    MM_ERR_MISSING_RESV,
    MM_ERR_BAD_CELLS,
    MM_ERR_DDR_SHORT,
    MM_ERR_MEMORY_MISSING_REG,
    MM_ERR_REG_MISALIGNED,
    MM_ERR_U64_OVERFLOW,
    MM_ERR_RESERVED_CONFLICT,
    MM_ERR_RESERVED_OVERLAP,
    MM_ERR_RESERVED_UNKNOWN,
    MM_ERR_UNALIGNED_RESERVED,
    MM_ERR_NO_BANKS,
    MM_ERR_OVERLAPPING_BANKS,
    MM_ERR_NO_HLOS,
    MM_ERR_HLOS_OUTSIDE_BANKS,
    MM_ERR_STRADDLES_4GIB,
    MM_ERR_NO_HIGH_DDR,
    MM_ERR_MAIN_UNALIGNED,
    MM_ERR_BOARD_RSV_LEAK,
    MM_ERR_CAP_BANKS,
    MM_ERR_CAP_HLOS,
    MM_ERR_CAP_RETAINED,
    MM_ERR_CAP_RESERVED,
    MM_ERR_CAP_MAIN,
    MM_ERR_CAP_EXCLUDED,
    MM_ERR_CAP_OUTSIDE,
    MM_ERR_CAP_FD_ROWS,
    MM_ERR_NO_DXE_HEAP,
    MM_ERR_RAMOOPS_CONFLICT,
    MM_ERR_DDR_ROW_OVERLAP,
    MM_ERR_NAME_TOO_LONG,
    MM_ERR_INVALID_REGION_KIND,
    MM_ERR_SKU_TOP_RESERVE_MISMATCH,
};

struct mm_range {
    mm_u64 start;
    mm_u64 end;
};

struct mm_parse_info {
    mm_u32 fdt_totalsize;
    mm_u32 fdt_version;
    mm_u32 fdt_last_comp_version;
    mm_u32 memreserve_count;
    mm_u32 reserved_no_map_count;
    mm_u32 reserved_reusable_count;
    mm_u32 reserved_static_other_count;
    mm_u32 reserved_dynamic_count;
    mm_u32 reserved_disabled_count;
    mm_u32 reserved_unknown_count;
    mm_u32 reserved_overlap_count;
    mm_u32 zero_len_ddr;
    mm_u32 zero_len_memory;
    mm_u32 zero_len_reserved_static;
    mm_u32 sku_top_reserved_count;
};

struct mm_memory_layout {
    struct mm_range banks[MM_MAX_BANKS];
    mm_u32 bank_count;
    struct mm_range granted[MM_MAX_TEMP];
    mm_u32 granted_count;
    struct mm_range reserved[MM_MAX_RESERVED];
    mm_u32 reserved_count;
    struct mm_range main[MM_MAX_MAIN];
    mm_u32 main_count;
    struct mm_range excluded[MM_MAX_EXCLUDED];
    mm_u32 excluded_count;
    struct mm_range outside[MM_MAX_OUTSIDE];
    mm_u32 outside_count;
    mm_u64 dram_base;
    mm_u64 dram_size;
    mm_u64 main_base;
    mm_u64 main_span;
    mm_u64 main_usable;
};

enum mm_region_kind {
    MM_REGION_DXE_HEAP = 0,
    MM_REGION_SPLIT_BOOT = 1,
    MM_REGION_FIXED = 2,
    MM_REGION_USABLE = 3,
};

struct mm_base_region {
    const char *name;
    mm_u64 start;
    mm_u64 end;
    enum mm_region_kind kind;
    mm_u8 uncached;
};

struct mm_fd_entry {
    char name[MM_FD_NAME_MAX];
    mm_u64 start;
    mm_u64 end;
    enum mm_region_kind kind;
    mm_u8 uncached;
};

struct mm_fd_plan {
    struct mm_fd_entry rows[MM_MAX_FD_ROWS];
    mm_u32 row_count;
    struct mm_range outside_eligible[MM_MAX_OUTSIDE];
    mm_u32 eligible_count;
};

// Returns 1 on success and 0 on any validation failure (leaving *out zeroed).
int mm_parse_fdt(
    const void *fdt,
    mm_size fdt_cap,
    const struct mm_range *board_reserved,
    mm_u32 board_reserved_count,
    struct mm_memory_layout *out);

// Extended parser exposing strict policy flags, privacy-safe counts, and status code.
// Returns 1 on success and 0 on failure.
int mm_parse_fdt_ex(
    const void *fdt,
    mm_size fdt_cap,
    const struct mm_range *board_reserved,
    mm_u32 board_reserved_count,
    mm_u32 flags,
    struct mm_memory_layout *out,
    struct mm_parse_info *info,
    enum mm_status *err_out);

// Plans UEFI MemoryMapLib rows and outside-eligible runs from a parsed layout.
// Checks whether an existing Fixed + uncached row already fully covers
// [ramoops_start, ramoops_end) before appending Ramoops, and rejects conflicts.
// DDR non-overlap is verified for all rows with start >= layout->dram_base.
// Returns 1 on success and 0 on failure (leaving *out zeroed).
int mm_build_fd_plan(
    const struct mm_memory_layout *layout,
    const struct mm_base_region *base_regions,
    mm_u32 base_count,
    mm_u64 ramoops_start,
    mm_u64 ramoops_end,
    struct mm_fd_plan *out);

// Extended FD planner allowing a custom row limit (1..MM_MAX_FD_ROWS) and status code.
// Returns 1 on success and 0 on failure.
int mm_build_fd_plan_ex(
    const struct mm_memory_layout *layout,
    const struct mm_base_region *base_regions,
    mm_u32 base_count,
    mm_u64 ramoops_start,
    mm_u64 ramoops_end,
    mm_u32 max_rows,
    struct mm_fd_plan *out,
    enum mm_status *err_out);

// Returns a static human-readable reason string for status.
const char *mm_status_string(enum mm_status status);

#endif
