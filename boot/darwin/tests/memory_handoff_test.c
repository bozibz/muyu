// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host integration and boundary unit tests for MuyuMemoryFdt, MuyuBoardReserved,
// MuyuMemoryHandoff, DARWIN_ADT_EXTRA_BYTES, and parameterized finalize_outside()
// in boot/darwin/MemoryHandoff.inc.
//
// Uses purely synthetic in-memory FDT blobs, ADT trees, and EFI memory maps.
// Offline host test only; NOT hardware validation.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DARWIN_IDENTITY_HOST_TEST
#define DARWIN_IDENTITY_HOST_TEST
#endif

// Minimal UEFI-compatible stubs so MemoryHandoff.inc is compiled and tested verbatim.
typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef size_t   UINTN;
typedef char     CHAR8;
typedef bool     BOOLEAN;
typedef void     VOID;
#define CONST const
#define TRUE  true
#define FALSE false
#define MAX_UINT64 UINT64_MAX
#define EFI_PAGE_SHIFT 12U
#define EFI_MEMORY_RUNTIME 0x8000000000000000ULL
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define ALIGN_VALUE(v, align) (((v) + ((align) - 1U)) & ~((align) - 1U))

enum {
    EfiReservedMemoryType = 0,
    EfiLoaderCode = 1,
    EfiLoaderData = 2,
    EfiBootServicesCode = 3,
    EfiBootServicesData = 4,
    EfiRuntimeServicesCode = 5,
    EfiRuntimeServicesData = 6,
    EfiConventionalMemory = 7,
    EfiMemoryMappedIO = 11,
};

typedef struct {
    UINT32 Type;
    UINT32 Pad;
    UINT64 PhysicalStart;
    UINT64 VirtualStart;
    UINT64 NumberOfPages;
    UINT64 Attribute;
} EFI_MEMORY_DESCRIPTOR;

struct memory_run {
    UINT64 base;
    UINT64 size;
};

static inline UINT32 U32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}
static inline int AsciiStrCmp(const CHAR8 *a, const CHAR8 *b) { return strcmp(a, b); }
static inline UINTN AsciiStrLen(const CHAR8 *a) { return strlen(a); }
static inline int CompareMem(const VOID *a, const VOID *b, UINTN n) { return n ? memcmp(a, b, n) : 0; }
static inline VOID ZeroMem(VOID *dst, UINTN n) { if (n) memset(dst, 0, n); }
static inline VOID CopyMem(VOID *dst, const VOID *src, UINTN n) { if (n) memmove(dst, src, n); }

#include "../DarwinBundle.h"
#include "../muyu/MuyuMemoryFdt.h"
#include "../muyu/MuyuBoardReserved.h"
#include "../muyu/MuyuMemoryHandoff.h"
#include "../MemoryHandoff.inc"

_Static_assert(DARWIN_ADT_EXTRA_BYTES == 4096, "DARWIN_ADT_EXTRA_BYTES must be 4096");
_Static_assert(MUYU_DYNAMIC_MEMORY_ALLOW_STATIC_FALLBACK == 0, "Default must fail closed (no static fallback)");
_Static_assert(MUYU_BOARD_RESERVED_COUNT == 5U, "Expected 5 reserved regions in muyu.dts");
_Static_assert(MUYU_RAMOOPS_BASE == 0xa7000000ULL, "Expected ramoops base 0xa7000000");
_Static_assert(MUYU_RAMOOPS_SIZE == 0x100000ULL, "Expected ramoops size 1 MiB");
_Static_assert(MUYU_ADT_OUTSIDE_BYTES == 2048U, "Expected fixed 2048-byte outside property");
_Static_assert(MM_MAX_OUTSIDE == 128U, "Expected 128 outside slots");

// ---- Minimal synthetic FDT builder ----

struct fdt_builder {
    uint8_t st[8192];
    size_t  st_len;
    char    str[1024];
    size_t  str_len;
};

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put_be64(uint8_t *p, uint64_t v)
{
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4U, (uint32_t)v);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_le64(uint8_t *p, uint64_t v)
{
    put_le32(p, (uint32_t)v);
    put_le32(p + 4U, (uint32_t)(v >> 32));
}

static uint64_t get_le64(const uint8_t *p)
{
    return (uint64_t)U32(p) | ((uint64_t)U32(p + 4U) << 32);
}

static uint32_t fb_intern(struct fdt_builder *b, const char *s)
{
    size_t pos = 0U;
    while (pos < b->str_len) {
        if (strcmp(b->str + pos, s) == 0) {
            return (uint32_t)pos;
        }
        pos += strlen(b->str + pos) + 1U;
    }
    size_t n = strlen(s) + 1U;
    assert(b->str_len + n <= sizeof(b->str));
    uint32_t off = (uint32_t)b->str_len;
    memcpy(b->str + b->str_len, s, n);
    b->str_len += n;
    return off;
}

static void fb_align4(struct fdt_builder *b)
{
    while ((b->st_len & 3U) != 0U) {
        assert(b->st_len < sizeof(b->st));
        b->st[b->st_len++] = 0U;
    }
}

static void fb_begin(struct fdt_builder *b, const char *name)
{
    assert(b->st_len + 4U <= sizeof(b->st));
    put_be32(b->st + b->st_len, 1U);
    b->st_len += 4U;
    size_t n = strlen(name) + 1U;
    assert(b->st_len + n <= sizeof(b->st));
    memcpy(b->st + b->st_len, name, n);
    b->st_len += n;
    fb_align4(b);
}

static void fb_end(struct fdt_builder *b)
{
    assert(b->st_len + 4U <= sizeof(b->st));
    put_be32(b->st + b->st_len, 2U);
    b->st_len += 4U;
}

static void fb_prop(struct fdt_builder *b, const char *key, const void *val, uint32_t len)
{
    uint32_t nameoff = fb_intern(b, key);
    assert(b->st_len + 12U + len <= sizeof(b->st));
    put_be32(b->st + b->st_len, 3U);
    put_be32(b->st + b->st_len + 4U, len);
    put_be32(b->st + b->st_len + 8U, nameoff);
    b->st_len += 12U;
    if (len > 0U) {
        memcpy(b->st + b->st_len, val, len);
        b->st_len += len;
    }
    fb_align4(b);
}

static void fb_prop_u32(struct fdt_builder *b, const char *key, uint32_t v)
{
    uint8_t buf[4];
    put_be32(buf, v);
    fb_prop(b, key, buf, 4U);
}

static void fb_prop_reg(struct fdt_builder *b, const char *key, const struct mm_range *rows, size_t count)
{
    uint8_t buf[256];
    assert(count * 16U <= sizeof(buf));
    for (size_t i = 0U; i < count; ++i) {
        assert(rows[i].end >= rows[i].start);
        put_be64(buf + i * 16U, rows[i].start);
        put_be64(buf + i * 16U + 8U, rows[i].end - rows[i].start);
    }
    fb_prop(b, key, buf, (uint32_t)(count * 16U));
}

static size_t fb_finish(struct fdt_builder *b, uint8_t *out, size_t cap, uint32_t magic, uint32_t totalsize_override)
{
    assert(b->st_len + 4U <= sizeof(b->st));
    put_be32(b->st + b->st_len, 9U);
    b->st_len += 4U;

    uint32_t off_rsv = 40U;
    uint32_t rsv_len = 16U;
    uint32_t off_st = off_rsv + rsv_len;
    uint32_t off_str = off_st + (uint32_t)b->st_len;
    uint32_t total = off_str + (uint32_t)b->str_len;
    assert(total <= cap);

    memset(out, 0, total);
    put_be32(out + 0U, magic);
    put_be32(out + 4U, totalsize_override ? totalsize_override : total);
    put_be32(out + 8U, off_st);
    put_be32(out + 12U, off_str);
    put_be32(out + 16U, off_rsv);
    put_be32(out + 20U, 17U);
    put_be32(out + 24U, 16U);
    put_be32(out + 28U, 0U);
    put_be32(out + 32U, (uint32_t)b->str_len);
    put_be32(out + 36U, (uint32_t)b->st_len);
    memcpy(out + off_st, b->st, b->st_len);
    memcpy(out + off_str, b->str, b->str_len);
    return total;
}

static size_t build_syn_fdt(
    uint8_t *out,
    size_t cap,
    int is_12g,
    int include_ddr,
    int empty_ddr,
    int include_resv,
    int zero_memory,
    int overflow_bank,
    int hlos_oob,
    int nomap_reusable_conflict)
{
    struct fdt_builder b;
    memset(&b, 0, sizeof(b));

    fb_begin(&b, "");
    fb_prop_u32(&b, "#address-cells", 2U);
    fb_prop_u32(&b, "#size-cells", 2U);

    if (include_ddr) {
        fb_begin(&b, "ddr-regions");
        if (!empty_ddr) {
            if (overflow_bank) {
                uint8_t bad[16];
                put_be64(bad, 0xFFFFFFFFFFFFF000ULL);
                put_be64(bad + 8U, 0x2000ULL);
                fb_prop(&b, "region0", bad, 16U);
            } else {
                struct mm_range r0 = { 0x80000000ULL, 0x100000000ULL };
                fb_prop_reg(&b, "region0", &r0, 1U);
                if (is_12g) {
                    struct mm_range r1 = { 0x880000000ULL, 0x980000000ULL };
                    struct mm_range r2 = { 0x980000000ULL, 0xB00000000ULL };
                    fb_prop_reg(&b, "region1", &r1, 1U);
                    fb_prop_reg(&b, "region2", &r2, 1U);
                } else {
                    struct mm_range r1 = { 0x880000000ULL, 0xA00000000ULL };
                    fb_prop_reg(&b, "region1", &r1, 1U);
                }
            }
        }
        fb_end(&b);
    }

    fb_begin(&b, "memory");
    fb_prop(&b, "device_type", "memory\0", 7U);
    if (zero_memory) {
        uint8_t z[16] = {0};
        fb_prop(&b, "reg", z, 16U);
    } else if (hlos_oob) {
        struct mm_range mem[] = {
            { 0x80000000ULL, 0x100000000ULL },
            { 0x880000000ULL, 0xD00000000ULL }, // exceeds 8 GB / 12 GB banks
        };
        fb_prop_reg(&b, "reg", mem, ARRAY_SIZE(mem));
    } else if (is_12g) {
        struct mm_range mem[] = {
            { 0x80000000ULL, 0x100000000ULL },
            { 0x880000000ULL, 0x8B7E00000ULL },
            { 0x8B8000000ULL, 0xAFFE00000ULL },
        };
        fb_prop_reg(&b, "reg", mem, ARRAY_SIZE(mem));
    } else {
        struct mm_range mem[] = {
            { 0x80000000ULL, 0x100000000ULL },
            { 0x880000000ULL, 0x8B9F00000ULL },
            { 0x8BA100000ULL, 0xA00000000ULL },
        };
        fb_prop_reg(&b, "reg", mem, ARRAY_SIZE(mem));
    }
    fb_end(&b);

    if (include_resv) {
        fb_begin(&b, "reserved-memory");
        fb_prop_u32(&b, "#address-cells", 2U);
        fb_prop_u32(&b, "#size-cells", 2U);
        if (nomap_reusable_conflict) {
            struct mm_range bad = { 0x900000000ULL, 0x900100000ULL };
            fb_begin(&b, "conflict@900000000");
            fb_prop_reg(&b, "reg", &bad, 1U);
            fb_prop(&b, "no-map", "", 0U);
            fb_prop(&b, "reusable", "", 0U);
            fb_end(&b);
        } else {
            struct mm_range ram_rsv = { 0xA7000000ULL, 0xA7400000ULL };
            fb_begin(&b, "ramoops_region@a7000000");
            fb_prop_reg(&b, "reg", &ram_rsv, 1U);
            fb_prop(&b, "no-map", "", 0U);
            fb_end(&b);
        }
        fb_end(&b);
    }

    fb_end(&b);
    return fb_finish(&b, out, cap, 0xD00DFEEDU, 0U);
}

// ---- Minimal synthetic ADT builder ----

static size_t adt_append_prop(uint8_t *buf, size_t off, const char *key, const void *val, uint32_t vlen)
{
    size_t pad = ALIGN_VALUE((size_t)vlen, 4U);
    memset(buf + off, 0, 36U + pad);
    memcpy(buf + off, key, strlen(key));
    put_le32(buf + off + 32U, vlen);
    if (vlen > 0U) {
        memcpy(buf + off + 36U, val, vlen);
    }
    return off + 36U + pad;
}

static size_t build_syn_adt(uint8_t *buf, size_t cap, int include_optional_dram, int short_outside, int dup_outside)
{
    uint32_t chosen_props = 5U + (include_optional_dram ? 2U : 0U) + (dup_outside ? 1U : 0U);
    size_t off = 0U;
    put_le32(buf + off, 1U);
    put_le32(buf + off + 4U, 2U);
    off += 8U;
    off = adt_append_prop(buf, off, "name", "device-tree", 12U);

    // Child 0: /chosen (1 child: memory-map)
    put_le32(buf + off, chosen_props);
    put_le32(buf + off + 4U, 1U);
    off += 8U;
    off = adt_append_prop(buf, off, "name", "chosen", 7U);

    uint8_t u64_zero[8] = {0};
    if (include_optional_dram) {
        off = adt_append_prop(buf, off, "dram-base", u64_zero, 8U);
        off = adt_append_prop(buf, off, "dram-size", u64_zero, 8U);
    }
    uint8_t banks[32] = {0};
    off = adt_append_prop(buf, off, "darwinboot-dram-banks", banks, 32U);
    uint8_t msize[8];
    put_le64(msize, 0x180000000ULL);
    off = adt_append_prop(buf, off, "darwinboot-memory-size", msize, 8U);
    uint8_t excl[16] = {0};
    off = adt_append_prop(buf, off, "darwinboot-memory-excluded", excl, 16U);
    if (short_outside) {
        uint8_t out_s[16] = {0};
        off = adt_append_prop(buf, off, "darwinboot-memory-outside", out_s, 16U);
    } else {
        uint8_t out_f[MUYU_ADT_OUTSIDE_BYTES];
        memset(out_f, 0, sizeof(out_f));
        off = adt_append_prop(buf, off, "darwinboot-memory-outside", out_f, (uint32_t)sizeof(out_f));
    }
    if (dup_outside) {
        uint8_t dup[16] = {0};
        off = adt_append_prop(buf, off, "darwinboot-memory-outside", dup, 16U);
    }

    // Grandchild: /chosen/memory-map
    put_le32(buf + off, 3U);
    put_le32(buf + off + 4U, 0U);
    off += 8U;
    off = adt_append_prop(buf, off, "name", "memory-map", 11U);
    uint8_t pair[16] = {0};
    off = adt_append_prop(buf, off, "PackedRAMDisk", pair, 16U);
    off = adt_append_prop(buf, off, "TrustCache", pair, 16U);

    // Child 1: /tail sentinel (verifies shifts never corrupt sibling nodes)
    put_le32(buf + off, 2U);
    put_le32(buf + off + 4U, 0U);
    off += 8U;
    off = adt_append_prop(buf, off, "name", "tail", 5U);
    off = adt_append_prop(buf, off, "marker", "OK!", 4U);

    assert(off <= cap);
    return off;
}

static struct muyu_mem_config base_cfg(
    const uint8_t *fdt,
    size_t fdt_len,
    const struct muyu_mem_run *st_out,
    uint32_t st_out_n,
    const struct muyu_mem_run *st_elig,
    uint32_t st_elig_n)
{
    struct muyu_mem_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.dynamic_enabled = 1;
    cfg.fallback_policy = MUYU_MEM_FALLBACK_PRE_INJECTED;
    cfg.has_fdt = (fdt != NULL) ? 1 : 0;
    cfg.fdt = fdt;
    cfg.fdt_cap = fdt_len;
    cfg.board_reserved = kMuyuBoardReserved;
    cfg.board_reserved_count = MUYU_BOARD_RESERVED_COUNT;
    cfg.ramoops_start = MUYU_RAMOOPS_BASE;
    cfg.ramoops_end = MUYU_RAMOOPS_BASE + MUYU_RAMOOPS_SIZE;
    cfg.ram_region_base = 0x880000000ULL;
    cfg.ram_region_size = 0x39F00000ULL;
    cfg.static_outside = st_out;
    cfg.static_outside_count = st_out_n;
    cfg.static_eligible = st_elig;
    cfg.static_eligible_count = st_elig_n;
    cfg.static_main_base = 0x880000000ULL;
    cfg.static_main_span = 0x180000000ULL;
    cfg.static_main_usable = 0x17FE00000ULL;
    return cfg;
}

static void assert_excludes_ramoops_and_uefi_fd(const struct mm_range *rows, uint32_t count)
{
    const uint64_t r_a = MUYU_EXPECTED_RAMOOPS_BASE;
    const uint64_t r_b = MUYU_EXPECTED_RAMOOPS_BASE + MUYU_EXPECTED_RAMOOPS_SIZE;
    const uint64_t u_a = MUYU_EXPECTED_UEFI_FD_BASE;
    const uint64_t u_b = MUYU_EXPECTED_UEFI_FD_BASE + MUYU_EXPECTED_UEFI_FD_SIZE;
    for (uint32_t i = 0U; i < count; ++i) {
        assert(rows[i].start < rows[i].end);
        assert(((rows[i].start | rows[i].end) & (MM_PAGE_SIZE - 1ULL)) == 0ULL);
        assert(!(rows[i].start < r_b && r_a < rows[i].end));
        assert(!(rows[i].start < u_b && u_a < rows[i].end));
    }
}

static void test_board_reserved_split_1_plus_3_mib(void)
{
    // Verify generated MuyuBoardReserved.h reflects 1 MiB ramoops + 3 MiB uefi-fd (4 MiB contiguous).
    assert(kMuyuBoardReserved[3].start == 0xa7000000ULL && kMuyuBoardReserved[3].end == 0xa7100000ULL);
    assert(kMuyuBoardReserved[4].start == 0xa7100000ULL && kMuyuBoardReserved[4].end == 0xa7400000ULL);
    assert(kMuyuBoardReserved[3].end == kMuyuBoardReserved[4].start);
    assert((kMuyuBoardReserved[3].end - kMuyuBoardReserved[3].start) +
           (kMuyuBoardReserved[4].end - kMuyuBoardReserved[4].start) == 0x400000ULL);

    assert(muyu_mem_validate_board_reserved(
        kMuyuBoardReserved, MUYU_BOARD_RESERVED_COUNT,
        MUYU_EXPECTED_RAMOOPS_BASE, MUYU_EXPECTED_RAMOOPS_SIZE,
        MUYU_EXPECTED_UEFI_FD_BASE, MUYU_EXPECTED_UEFI_FD_SIZE) == 1);

    // Merged single 4 MiB entry must fail the 1+3 MiB split check.
    struct mm_range merged[4] = {
        kMuyuBoardReserved[0],
        kMuyuBoardReserved[1],
        kMuyuBoardReserved[2],
        { 0xa7000000ULL, 0xa7400000ULL },
    };
    assert(muyu_mem_validate_board_reserved(
        merged, 4U,
        MUYU_EXPECTED_RAMOOPS_BASE, MUYU_EXPECTED_RAMOOPS_SIZE,
        MUYU_EXPECTED_UEFI_FD_BASE, MUYU_EXPECTED_UEFI_FD_SIZE) == 0);

    // Missing uefi-fd, overlapping entries, unaligned entry, and NULL/empty must all fail.
    assert(muyu_mem_validate_board_reserved(
        kMuyuBoardReserved, 4U,
        MUYU_EXPECTED_RAMOOPS_BASE, MUYU_EXPECTED_RAMOOPS_SIZE,
        MUYU_EXPECTED_UEFI_FD_BASE, MUYU_EXPECTED_UEFI_FD_SIZE) == 0);

    struct mm_range overlapping[2] = {
        { 0xa7000000ULL, 0xa7100000ULL },
        { 0xa70ff000ULL, 0xa7400000ULL },
    };
    assert(muyu_mem_validate_board_reserved(
        overlapping, 2U,
        MUYU_EXPECTED_RAMOOPS_BASE, MUYU_EXPECTED_RAMOOPS_SIZE,
        MUYU_EXPECTED_UEFI_FD_BASE, MUYU_EXPECTED_UEFI_FD_SIZE) == 0);

    struct mm_range unaligned[2] = {
        { 0xa7000000ULL, 0xa7100000ULL },
        { 0xa7100800ULL, 0xa7400000ULL },
    };
    assert(muyu_mem_validate_board_reserved(
        unaligned, 2U,
        MUYU_EXPECTED_RAMOOPS_BASE, MUYU_EXPECTED_RAMOOPS_SIZE,
        MUYU_EXPECTED_UEFI_FD_BASE, MUYU_EXPECTED_UEFI_FD_SIZE) == 0);

    assert(muyu_mem_validate_board_reserved(NULL, 0U, 0xa7000000ULL, 0x100000ULL, 0xa7100000ULL, 0x300000ULL) == 0);
}

static void test_dynamic_success_and_ramoops_dedup(void)
{
    uint8_t fdt8[4096], fdt12[4096];
    size_t len8 = build_syn_fdt(fdt8, sizeof(fdt8), 0, 1, 0, 1, 0, 0, 0, 0);
    size_t len12 = build_syn_fdt(fdt12, sizeof(fdt12), 1, 1, 0, 1, 0, 0, 0, 0);

    // Static low-RAM tables marking [0x81600000, 0x82000000) as firmware-fixed.
    const struct muyu_mem_run st_out[] = {
        { 0x80e00000ULL, 0x26200000ULL },
        { 0xa7400000ULL, 0x3c540000ULL },
    };
    const struct muyu_mem_run st_elig[] = {
        { 0x80e00000ULL, 0x00800000ULL },
        { 0x82000000ULL, 0x25000000ULL },
        { 0xa7400000ULL, 0x3c540000ULL },
    };

    struct mm_fd_plan *plan = (struct mm_fd_plan *)calloc(1U, sizeof(*plan));
    struct muyu_mem_selection *sel = (struct muyu_mem_selection *)calloc(1U, sizeof(*sel));
    assert(plan && sel);

    // Case 1: 8 GB dynamic FDT without base_regions (DarwinLoader.c mode).
    struct muyu_mem_config cfg = base_cfg(fdt8, len8, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    assert(muyu_mem_select(&cfg, plan, sel) == 1);
    assert(sel->use_dynamic == 1U);
    assert(sel->diag.decision == MUYU_MEM_DECISION_DYNAMIC_OK);
    assert(sel->diag.dynamic_ok == 1U && sel->diag.fallback_static == 0U && sel->diag.fail_closed == 0U);
    assert(sel->main_base == 0x880000000ULL);
    assert(sel->main_span == 0x180000000ULL);
    assert(sel->main_usable == 0x17FE00000ULL);
    assert_excludes_ramoops_and_uefi_fd(sel->eligible, sel->eligible_count);
    // [0x81600000, 0x82000000) from static_outside \ static_eligible must stay excluded.
    for (uint32_t i = 0U; i < sel->eligible_count; ++i) {
        assert(!(sel->eligible[i].start < 0x82000000ULL && 0x81600000ULL < sel->eligible[i].end));
    }

    // Case 2: 12 GB dynamic FDT with base_regions including FD_Reserved -> no duplicate Ramoops row.
    const struct mm_base_region base_with_fd[] = {
        { "FD_Reserved", 0xa7000000ULL, 0xa7100000ULL, MM_REGION_FIXED, 1U },
        { "Kernel",      0xa8000000ULL, 0xc0000000ULL, MM_REGION_SPLIT_BOOT, 0U },
        { "DXE_Heap",    0xc0000000ULL, 0xd3a00000ULL, MM_REGION_DXE_HEAP, 0U },
    };
    cfg = base_cfg(fdt12, len12, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    cfg.adt_window_size = 0x27FE00000ULL;
    cfg.base_regions = base_with_fd;
    cfg.base_count = ARRAY_SIZE(base_with_fd);
    assert(muyu_mem_select(&cfg, plan, sel) == 1);
    assert(sel->use_dynamic == 1U && sel->layout.bank_count == 3U);
    assert(sel->diag.ramoops_covered == 1U && sel->diag.ramoops_appended == 0U);
    assert_excludes_ramoops_and_uefi_fd(sel->eligible, sel->eligible_count);
    for (uint32_t i = 0U; i < plan->row_count; ++i) {
        assert(strcmp(plan->rows[i].name, "Ramoops") != 0);
    }

    // Case 3: Without FD_Reserved, Ramoops is appended exactly once.
    cfg.base_regions = base_with_fd + 1;
    cfg.base_count = ARRAY_SIZE(base_with_fd) - 1U;
    assert(muyu_mem_select(&cfg, plan, sel) == 1);
    assert(sel->diag.ramoops_covered == 0U && sel->diag.ramoops_appended == 1U);
    uint32_t ramoops_rows = 0U;
    for (uint32_t i = 0U; i < plan->row_count; ++i) {
        if (strcmp(plan->rows[i].name, "Ramoops") == 0) {
            ramoops_rows += 1U;
            assert(plan->rows[i].start == MUYU_EXPECTED_RAMOOPS_BASE);
            assert(plan->rows[i].end == MUYU_EXPECTED_RAMOOPS_BASE + MUYU_EXPECTED_RAMOOPS_SIZE);
            assert(plan->rows[i].kind == MM_REGION_FIXED && plan->rows[i].uncached == 1U);
        }
    }
    assert(ramoops_rows == 1U);

    // Case 4: Partial FD_Reserved covering only half of ramoops -> fail closed (MM_ERR_RAMOOPS_CONFLICT).
    const struct mm_base_region bad_fd[] = {
        { "FD_Reserved", 0xa7000000ULL, 0xa7080000ULL, MM_REGION_FIXED, 1U },
        { "Kernel",      0xa8000000ULL, 0xc0000000ULL, MM_REGION_SPLIT_BOOT, 0U },
        { "DXE_Heap",    0xc0000000ULL, 0xd3a00000ULL, MM_REGION_DXE_HEAP, 0U },
    };
    cfg.base_regions = bad_fd;
    cfg.base_count = ARRAY_SIZE(bad_fd);
    assert(muyu_mem_select(&cfg, plan, sel) == 0);
    assert(sel->diag.decision == MUYU_MEM_DECISION_FAIL_FD_PLAN);
    assert(sel->diag.parse_status == MM_ERR_RAMOOPS_CONFLICT);
    assert(sel->diag.fail_closed == 1U && sel->diag.fallback_static == 0U);

    // Case 5: ADT patch (12 GB with growing banks + short outside expanded to 2048 B within +4096 B).
    cfg.base_regions = NULL;
    cfg.base_count = 0U;
    assert(muyu_mem_select(&cfg, plan, sel) == 1);

    uint8_t adt[8192];
    size_t adt_len = build_syn_adt(adt, sizeof(adt), 1, 1, 0);
    size_t adt_cap = adt_len + DARWIN_ADT_EXTRA_BYTES;
    assert(adt_cap <= sizeof(adt));
    mm_size outside_off = MUYU_SIZE_NONE;
    enum muyu_mem_decision patch_err = MUYU_MEM_DECISION_DYNAMIC_OK;
    assert(muyu_mem_patch_adt_chosen(adt, &adt_len, adt_cap, &sel->layout, &outside_off, &patch_err) == 1);
    assert(patch_err == MUYU_MEM_DECISION_DYNAMIC_OK);
    assert(outside_off != MUYU_SIZE_NONE && outside_off + MUYU_ADT_OUTSIDE_BYTES <= adt_len);
    assert(get_le64(adt + outside_off) == sel->layout.outside[0].start);
    assert(get_le64(adt + outside_off + 8U) == sel->layout.outside[0].end - sel->layout.outside[0].start);

    struct muyu_adt_scan scan;
    assert(muyu_mem_rescan_adt(adt, adt_len, &scan) == 1);
    assert(scan.window_size == sel->layout.main_span);
    assert(scan.keep_packed == 1U);
    assert(scan.ramdisk_off != MUYU_SIZE_NONE && scan.trust_off != MUYU_SIZE_NONE);

    // Tail sentinel node survived ADT growth untouched.
    const uint8_t needle[4] = {'O', 'K', '!', '\0'};
    int saw_tail = 0;
    for (size_t i = 0U; i + 4U <= adt_len; ++i) {
        if (memcmp(adt + i, needle, 4U) == 0) {
            saw_tail = 1;
            break;
        }
    }
    assert(saw_tail == 1);

    // Exercise MemoryHandoff.inc ADT readers against the patched tree.
    UINTN mm_pos = 0U, mm_len = 0U;
    UINT8 *packed_prop = chosen_child_property(adt, &mm_pos, 0U, FALSE, "memory-map", "PackedRAMDisk", &mm_len);
    assert(packed_prop != NULL && mm_len == 16U);
    UINT8 expected_msize[8];
    put_le64(expected_msize, sel->layout.main_span);
    assert(match_chosen(adt, "darwinboot-memory-size", expected_msize, sizeof(expected_msize), sizeof(expected_msize)) != NULL);
    expected_msize[0] ^= 1U;
    assert(match_chosen(adt, "darwinboot-memory-size", expected_msize, sizeof(expected_msize), sizeof(expected_msize)) == NULL);

    // Case 6: ADT without optional dram-base/dram-size still succeeds.
    size_t adt_min_len = build_syn_adt(adt, sizeof(adt), 0, 1, 0);
    assert(muyu_mem_patch_adt_chosen(adt, &adt_min_len, adt_min_len + DARWIN_ADT_EXTRA_BYTES,
                                     &sel->layout, &outside_off, &patch_err) == 1);
    assert(muyu_mem_rescan_adt(adt, adt_min_len, &scan) == 1);
    assert(scan.window_size == sel->layout.main_span);

    // Case 7: Shrink + grow with exact-fit capacity (banks 3->2, excluded 1->2, cap == adt_len).
    uint8_t adt_sg[8192];
    size_t sg_len = build_syn_adt(adt_sg, sizeof(adt_sg), 1, 0, 0);
    // First grow banks to 3 and excluded to 1 via 12 GB layout.
    assert(muyu_mem_patch_adt_chosen(adt_sg, &sg_len, sizeof(adt_sg), &sel->layout, &outside_off, &patch_err) == 1);
    struct mm_memory_layout sg_layout = sel->layout;
    sg_layout.bank_count = 2U;           // -16 bytes
    sg_layout.excluded_count = 2U;       // +16 bytes (net 0)
    sg_layout.excluded[0] = (struct mm_range){ 0x8af000000ULL, 0x8b0000000ULL };
    sg_layout.excluded[1] = (struct mm_range){ 0x8b8000000ULL, 0x8b8100000ULL };
    assert(muyu_mem_patch_adt_chosen(adt_sg, &sg_len, sg_len, &sg_layout, &outside_off, &patch_err) == 1);
    assert(muyu_mem_rescan_adt(adt_sg, sg_len, &scan) == 1);

    // Real SM8635 12 GB geometry has main_span > 8 GiB and 1 MiB (not 2 MiB) aligned (0x27ff00000).
    struct mm_memory_layout span_12g_top1m = sel->layout;
    span_12g_top1m.main_span = 0x27ff00000ULL;
    assert(muyu_mem_patch_adt_chosen(adt_sg, &sg_len, sizeof(adt_sg), &span_12g_top1m, &outside_off, &patch_err) == 1);
    assert(muyu_mem_rescan_adt(adt_sg, sg_len, &scan) == 1 && scan.window_size == 0x27ff00000ULL);
    // Tiny or non-page-aligned window sizes must still fail closed.
    struct mm_memory_layout bad_span = sel->layout;
    bad_span.main_span = 0x0f000000ULL;
    assert(muyu_mem_patch_adt_chosen(adt_sg, &sg_len, sizeof(adt_sg), &bad_span, &outside_off, &patch_err) == 0);
    assert(patch_err == MUYU_MEM_DECISION_FAIL_ADT_INVALID);
    bad_span.main_span = 0x180000800ULL;
    assert(muyu_mem_patch_adt_chosen(adt_sg, &sg_len, sizeof(adt_sg), &bad_span, &outside_off, &patch_err) == 0);
    assert(patch_err == MUYU_MEM_DECISION_FAIL_ADT_INVALID);

    free(plan);
    free(sel);
}

static void test_pre_injected_fallback_and_policies(void)
{
    uint8_t fdt_missing_ddr[4096], fdt_empty_ddr[4096], fdt_zero_mem[4096], fdt_no_resv[4096], fdt_bad_magic[4096];
    size_t l_miss = build_syn_fdt(fdt_missing_ddr, sizeof(fdt_missing_ddr), 0, 0, 0, 1, 0, 0, 0, 0);
    size_t l_empty = build_syn_fdt(fdt_empty_ddr, sizeof(fdt_empty_ddr), 0, 1, 1, 1, 0, 0, 0, 0);
    size_t l_zmem = build_syn_fdt(fdt_zero_mem, sizeof(fdt_zero_mem), 0, 1, 0, 1, 1, 0, 0, 0);
    size_t l_norsv = build_syn_fdt(fdt_no_resv, sizeof(fdt_no_resv), 0, 1, 0, 0, 0, 0, 0, 0);
    size_t l_bad = build_syn_fdt(fdt_bad_magic, sizeof(fdt_bad_magic), 0, 1, 0, 1, 0, 0, 0, 0);
    put_be32(fdt_bad_magic, 0xDEADBEEFU);

    const struct muyu_mem_run st_out[] = { { 0x80e00000ULL, 0x26200000ULL } };
    const struct muyu_mem_run st_elig[] = { { 0x80e00000ULL, 0x26200000ULL } };
    struct muyu_mem_selection *sel = (struct muyu_mem_selection *)calloc(1U, sizeof(*sel));
    assert(sel);

    // Pre-injected / unpopulated FDT cases safely fall back under default policy.
    struct {
        const uint8_t *buf;
        size_t len;
        enum mm_status expected_err;
    } pre_cases[] = {
        { fdt_missing_ddr, l_miss, MM_ERR_MISSING_DDR },
        { fdt_empty_ddr,   l_empty, MM_ERR_NO_BANKS },
        { fdt_zero_mem,    l_zmem, MM_ERR_NO_HLOS },
        { fdt_no_resv,     l_norsv, MM_ERR_MISSING_RESV },
    };
    for (size_t i = 0U; i < ARRAY_SIZE(pre_cases); ++i) {
        struct muyu_mem_config cfg = base_cfg(pre_cases[i].buf, pre_cases[i].len,
                                              st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
        assert(muyu_mem_select(&cfg, NULL, sel) == 1);
        assert(sel->use_dynamic == 0U);
        assert(sel->diag.decision == MUYU_MEM_DECISION_FALLBACK_PRE_INJECTED);
        assert(sel->diag.parse_status == pre_cases[i].expected_err);
        assert(sel->diag.rejected_pre_injected == 1U && sel->diag.fallback_static == 1U);
        assert(sel->diag.dynamic_ok == 0U && sel->diag.fail_closed == 0U);
        assert(sel->main_base == cfg.static_main_base && sel->main_span == cfg.static_main_span);
        assert(sel->eligible_count == 1U && sel->eligible[0].start == 0x80e00000ULL);
    }

    // Strict MUYU_MEM_FALLBACK_NONE fails closed on missing, corrupted, truncated, and all pre-injected FDTs.
    {
        struct muyu_mem_config none_missing = base_cfg(NULL, 0U, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
        none_missing.fallback_policy = MUYU_MEM_FALLBACK_NONE;
        assert(muyu_mem_select(&none_missing, NULL, sel) == 0);
        assert(sel->use_dynamic == 0U && sel->diag.decision == MUYU_MEM_DECISION_FAIL_PARSE_CLOSED);
        assert(sel->diag.fail_closed == 1U && sel->diag.fallback_static == 0U);

        struct muyu_mem_config none_corrupt = base_cfg(fdt_bad_magic, l_bad, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
        none_corrupt.fallback_policy = MUYU_MEM_FALLBACK_NONE;
        assert(muyu_mem_select(&none_corrupt, NULL, sel) == 0);
        assert(sel->use_dynamic == 0U && sel->diag.decision == MUYU_MEM_DECISION_FAIL_PARSE_CLOSED);
        assert(sel->diag.parse_status == MM_ERR_BAD_MAGIC);
        assert(sel->diag.parse_failed == 1U && sel->diag.fail_closed == 1U && sel->diag.fallback_static == 0U);

        for (size_t i = 0U; i < ARRAY_SIZE(pre_cases); ++i) {
            struct muyu_mem_config strict_pre = base_cfg(pre_cases[i].buf, pre_cases[i].len,
                                                         st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
            strict_pre.fallback_policy = MUYU_MEM_FALLBACK_NONE;
            assert(muyu_mem_select(&strict_pre, NULL, sel) == 0);
            assert(sel->use_dynamic == 0U && sel->diag.decision == MUYU_MEM_DECISION_FAIL_PARSE_CLOSED);
            assert(sel->diag.parse_status == pre_cases[i].expected_err);
            assert(sel->diag.rejected_pre_injected == 1U && sel->diag.fail_closed == 1U && sel->diag.fallback_static == 0U);
        }
    }

    // No FDT & dynamic disabled switches.
    struct muyu_mem_config no_fdt = base_cfg(NULL, 0U, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    assert(muyu_mem_select(&no_fdt, NULL, sel) == 1);
    assert(sel->use_dynamic == 0U && sel->diag.decision == MUYU_MEM_DECISION_FALLBACK_NO_FDT);
    assert(sel->diag.fallback_static == 1U);

    struct muyu_mem_config disabled = base_cfg(fdt_empty_ddr, l_empty,
                                               st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    disabled.dynamic_enabled = 0;
    assert(muyu_mem_select(&disabled, NULL, sel) == 1);
    assert(sel->use_dynamic == 0U && sel->diag.decision == MUYU_MEM_DECISION_FALLBACK_DISABLED);
    assert(sel->diag.fallback_static == 1U);

    // Under default PRE_INJECTED policy, bad magic fails closed.
    struct muyu_mem_config bad_default = base_cfg(fdt_bad_magic, l_bad,
                                                  st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    assert(muyu_mem_select(&bad_default, NULL, sel) == 0);
    assert(sel->diag.decision == MUYU_MEM_DECISION_FAIL_PARSE_CLOSED);
    assert(sel->diag.parse_status == MM_ERR_BAD_MAGIC);
    assert(sel->diag.parse_failed == 1U && sel->diag.fail_closed == 1U && sel->diag.fallback_static == 0U);

    // Under explicit MUYU_MEM_FALLBACK_PARSE policy, bad magic falls back safely.
    bad_default.fallback_policy = MUYU_MEM_FALLBACK_PARSE;
    assert(muyu_mem_select(&bad_default, NULL, sel) == 1);
    assert(sel->use_dynamic == 0U && sel->diag.decision == MUYU_MEM_DECISION_FALLBACK_PARSE_FAILED);
    assert(sel->diag.parse_failed == 1U && sel->diag.fallback_static == 1U && sel->diag.fail_closed == 0U);

    free(sel);
}

static void test_fail_closed_oob_overflow_and_adt_space(void)
{
    uint8_t fdt_ovf[4096], fdt_oob[4096], fdt_conflict[4096], fdt_trunc[4096], fdt_ok[4096];
    size_t l_ovf = build_syn_fdt(fdt_ovf, sizeof(fdt_ovf), 0, 1, 0, 1, 0, 1, 0, 0);
    size_t l_oob = build_syn_fdt(fdt_oob, sizeof(fdt_oob), 0, 1, 0, 1, 0, 0, 1, 0);
    size_t l_conf = build_syn_fdt(fdt_conflict, sizeof(fdt_conflict), 0, 1, 0, 1, 0, 0, 0, 1);
    size_t l_trunc = build_syn_fdt(fdt_trunc, sizeof(fdt_trunc), 0, 1, 0, 1, 0, 0, 0, 0);
    size_t l_ok = build_syn_fdt(fdt_ok, sizeof(fdt_ok), 1, 1, 0, 1, 0, 0, 0, 0);
    put_be32(fdt_trunc + 4U, (uint32_t)(l_trunc + 64U)); // totalsize > fdt_cap

    const struct muyu_mem_run st_out[] = { { 0x80e00000ULL, 0x26200000ULL } };
    const struct muyu_mem_run st_elig[] = { { 0x80e00000ULL, 0x26200000ULL } };
    struct muyu_mem_selection *sel = (struct muyu_mem_selection *)calloc(1U, sizeof(*sel));
    assert(sel);

    // Even under the most permissive fallback policy, overflow/OOB/conflict/truncation ALWAYS fail closed.
    struct {
        const uint8_t *buf;
        size_t len;
        enum mm_status expected_err;
    } hard_cases[] = {
        { fdt_ovf,      l_ovf,   MM_ERR_U64_OVERFLOW },
        { fdt_oob,      l_oob,   MM_ERR_HLOS_OUTSIDE_BANKS },
        { fdt_conflict, l_conf,  MM_ERR_RESERVED_CONFLICT },
        { fdt_trunc,    l_trunc, MM_ERR_BAD_TOTALSIZE },
    };
    for (size_t i = 0U; i < ARRAY_SIZE(hard_cases); ++i) {
        struct muyu_mem_config cfg = base_cfg(hard_cases[i].buf, hard_cases[i].len,
                                              st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
        cfg.fallback_policy = MUYU_MEM_FALLBACK_PARSE;
        assert(muyu_mem_select(&cfg, NULL, sel) == 0);
        assert(sel->diag.decision == MUYU_MEM_DECISION_FAIL_PARSE_CLOSED);
        assert(sel->diag.parse_status == hard_cases[i].expected_err);
        assert(sel->diag.fail_closed == 1U && sel->diag.fallback_static == 0U);
    }

    // Dynamic main_base != XNU_RAM base must fail closed.
    struct muyu_mem_config mismatch = base_cfg(fdt_ok, l_ok, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    mismatch.ram_region_base = 0x900000000ULL;
    assert(muyu_mem_select(&mismatch, NULL, sel) == 0);
    assert(sel->diag.decision == MUYU_MEM_DECISION_FAIL_RAM_MISMATCH);
    assert(sel->diag.fail_closed == 1U);

    // Static fallback overlapping board_reserved (uefi-fd) must fail closed.
    const struct muyu_mem_run bad_elig[] = { { 0xa7000000ULL, 0x00400000ULL } };
    struct muyu_mem_config bad_fb = base_cfg(NULL, 0U, st_out, ARRAY_SIZE(st_out), bad_elig, ARRAY_SIZE(bad_elig));
    assert(muyu_mem_select(&bad_fb, NULL, sel) == 0);
    assert(sel->diag.decision == MUYU_MEM_DECISION_FAIL_BOARD_RSV);
    assert(sel->diag.fail_closed == 1U);

    // Obtain a valid layout for ADT failure tests.
    struct muyu_mem_config ok_cfg = base_cfg(fdt_ok, l_ok, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    ok_cfg.adt_window_size = 0x27FE00000ULL;
    assert(muyu_mem_select(&ok_cfg, NULL, sel) == 1);

    // Insufficient ADT space (short outside needs +2032 B, plus +16 B banks) -> fail closed, tree untouched.
    uint8_t adt[8192], snap[8192];
    size_t adt_len = build_syn_adt(adt, sizeof(adt), 1, 1, 0);
    memcpy(snap, adt, sizeof(adt));
    mm_size outside_off = 0U;
    enum muyu_mem_decision err = MUYU_MEM_DECISION_DYNAMIC_OK;
    size_t saved = adt_len;
    assert(muyu_mem_patch_adt_chosen(adt, &adt_len, adt_len + 2047U, &sel->layout, &outside_off, &err) == 0);
    assert(err == MUYU_MEM_DECISION_FAIL_ADT_SPACE);
    assert(adt_len == saved && memcmp(adt, snap, sizeof(adt)) == 0);
    // Exact boundary (+2048 B) succeeds.
    assert(muyu_mem_patch_adt_chosen(adt, &adt_len, adt_len + 2048U, &sel->layout, &outside_off, &err) == 1);

    // Duplicate darwinboot-memory-outside in /chosen -> fail closed, tree untouched.
    size_t dup_len = build_syn_adt(adt, sizeof(adt), 1, 1, 1);
    memcpy(snap, adt, sizeof(adt));
    assert(muyu_mem_patch_adt_chosen(adt, &dup_len, sizeof(adt), &sel->layout, &outside_off, &err) == 0);
    assert(err == MUYU_MEM_DECISION_FAIL_ADT_INVALID);
    assert(memcmp(adt, snap, sizeof(adt)) == 0);

    // Standalone muyu_adt_set_chosen_property insert/replace/reject.
    size_t p_len = build_syn_adt(adt, sizeof(adt), 1, 1, 0);
    assert(muyu_adt_set_chosen_property(adt, &p_len, p_len + DARWIN_ADT_EXTRA_BYTES,
                                        "muyu-test-prop", (const mm_u8 *)"abc", 4U) == 1);
    assert(muyu_adt_set_chosen_property(adt, &p_len, p_len,
                                        "muyu-test-prop", (const mm_u8 *)"xyz", 4U) == 1);
    memcpy(snap, adt, sizeof(adt));
    size_t p_saved = p_len;
    assert(muyu_adt_set_chosen_property(adt, &p_len, p_len + 8U,
                                        "too-tight", (const mm_u8 *)"1", 2U) == 0);
    assert(p_len == p_saved && memcmp(adt, snap, sizeof(adt)) == 0);
    assert(muyu_adt_set_chosen_property(adt, &p_len, sizeof(adt), "", (const mm_u8 *)"1", 2U) == 0);
    assert(muyu_adt_set_chosen_property(adt, &p_len, sizeof(adt),
                                        "01234567890123456789012345678901", (const mm_u8 *)"1", 2U) == 0);

    free(sel);
}

static void test_parameterized_finalize_outside(void)
{
    uint8_t out[MUYU_ADT_OUTSIDE_BYTES];
    const struct mm_range eligible[] = {
        { 0x80e00000ULL, 0x81000000ULL },
        { 0xa7400000ULL, 0xa7600000ULL },
    };
    EFI_MEMORY_DESCRIPTOR map[] = {
        { EfiConventionalMemory, 0, 0x80e00000ULL, 0, 0x100ULL, 0 }, // 1 MiB reclaimable
        { EfiBootServicesData,   0, 0x80f00000ULL, 0, 0x080ULL, 0 }, // 512 KiB reclaimable (coalesces)
        { EfiReservedMemoryType, 0, 0x80f80000ULL, 0, 0x080ULL, 0 }, // 512 KiB held
        { EfiLoaderData,         0, 0xa7400000ULL, 0, 0x100ULL, 0 }, // 1 MiB reclaimable
        { EfiConventionalMemory, 0, 0xa7500000ULL, 0, 0x100ULL, EFI_MEMORY_RUNTIME }, // runtime held
    };
    assert(finalize_outside(out, eligible, ARRAY_SIZE(eligible), map, sizeof(map), sizeof(map[0])) == TRUE);
    struct memory_run runs[128];
    memcpy(runs, out, sizeof(runs));
    assert(runs[0].base == 0x80e00000ULL && runs[0].size == 0x180000ULL);
    assert(runs[1].base == 0xa7400000ULL && runs[1].size == 0x100000ULL);
    for (size_t i = 2U; i < 128U; ++i) {
        assert(runs[i].base == 0ULL && runs[i].size == 0ULL);
    }

    // Fail-closed checks: NULL args, count > 128, misaligned stride, descriptor overflow, >= 4 GiB eligible.
    assert(finalize_outside(NULL, eligible, 1U, map, sizeof(map), sizeof(map[0])) == FALSE);
    assert(finalize_outside(out, NULL, 1U, map, sizeof(map), sizeof(map[0])) == FALSE);
    assert(finalize_outside(out, eligible, 129U, map, sizeof(map), sizeof(map[0])) == FALSE);
    assert(finalize_outside(out, eligible, 1U, map, sizeof(map), sizeof(map[0]) - 1U) == FALSE);
    assert(finalize_outside(out, eligible, 1U, map, sizeof(map) - 1U, sizeof(map[0])) == FALSE);

    const struct mm_range bad_high[] = { { 0x100000000ULL, 0x100100000ULL } };
    assert(finalize_outside(out, bad_high, 1U, map, sizeof(map), sizeof(map[0])) == FALSE);

    EFI_MEMORY_DESCRIPTOR ovf_map[] = {
        { EfiConventionalMemory, 0, 0x80e00000ULL, 0, UINT64_MAX >> 10, 0 },
    };
    assert(finalize_outside(out, eligible, 1U, ovf_map, sizeof(ovf_map), sizeof(ovf_map[0])) == FALSE);

    // > 128 output runs must fail closed.
    struct mm_range many_elig[128];
    EFI_MEMORY_DESCRIPTOR many_map[129];
    for (size_t i = 0U; i < 128U; ++i) {
        many_elig[i] = (struct mm_range){ 0x81000000ULL + (uint64_t)i * 0x2000ULL,
                                          0x81001000ULL + (uint64_t)i * 0x2000ULL };
        many_map[i] = (EFI_MEMORY_DESCRIPTOR){ EfiConventionalMemory, 0, many_elig[i].start, 0, 1ULL, 0 };
    }
    assert(finalize_outside(out, many_elig, 128U, many_map, 128U * sizeof(many_map[0]), sizeof(many_map[0])) == TRUE);
    struct mm_range span_elig = { 0x82000000ULL, 0x82000000ULL + 129ULL * 0x2000ULL };
    for (size_t i = 0U; i < 129U; ++i) {
        many_map[i] = (EFI_MEMORY_DESCRIPTOR){ EfiConventionalMemory, 0,
                                               0x82000000ULL + (uint64_t)i * 0x2000ULL, 0, 1ULL, 0 };
    }
    assert(finalize_outside(out, &span_elig, 1U, many_map, sizeof(many_map), sizeof(many_map[0])) == FALSE);
}

static void test_main_span_consistency_checks(void)
{
    uint8_t fdt8[4096], fdt12[4096];
    size_t len8 = build_syn_fdt(fdt8, sizeof(fdt8), 0, 1, 0, 1, 0, 0, 0, 0);   // main_span = 0x180000000
    size_t len12 = build_syn_fdt(fdt12, sizeof(fdt12), 1, 1, 0, 1, 0, 0, 0, 0); // main_span = 0x27fe00000
    const uint64_t span8 = 0x180000000ULL;
    const uint64_t span12 = 0x27FE00000ULL;
    const uint64_t span_other = 0x200000000ULL;
    const struct muyu_mem_run st_out[] = { { 0x80e00000ULL, 0x26200000ULL } };
    const struct muyu_mem_run st_elig[] = { { 0x80e00000ULL, 0x26200000ULL } };
    struct muyu_mem_selection *sel = (struct muyu_mem_selection *)calloc(1U, sizeof(*sel));
    assert(sel);

    // (1) Dynamic main_span matches static MAIN_SPAN -> dynamic-ok with no mismatch reason.
    struct muyu_mem_config eq = base_cfg(fdt8, len8, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    eq.static_main_span = span8;
    assert(muyu_mem_select(&eq, NULL, sel) == 1);
    assert(sel->use_dynamic == 1U && sel->main_span == span8);
    assert(sel->diag.decision == MUYU_MEM_DECISION_DYNAMIC_OK);
    assert(sel->diag.span_mismatch == 0U && sel->diag.reason[0] == '\0');

    // (2) 8G static + 12G live FDT -> always trust live 12G unconditionally,
    // regardless of adt_window_size or fallback_policy (never silently fall back to stale 8G static).
    struct muyu_mem_config dyn_gt = base_cfg(fdt12, len12, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    dyn_gt.static_main_span = span8;
    dyn_gt.ram_region_base = 0x880000000ULL;
    dyn_gt.ram_region_size = 0x2f900000ULL; // universal 761 MiB staging window
    const uint64_t adt_cases[] = { span12, span8, span_other, 0ULL };
    const enum muyu_mem_fallback_policy policy_cases[] = {
        MUYU_MEM_FALLBACK_NONE,
        MUYU_MEM_FALLBACK_PRE_INJECTED,
        MUYU_MEM_FALLBACK_PARSE,
    };
    for (size_t pi = 0U; pi < ARRAY_SIZE(policy_cases); ++pi) {
        for (size_t ai = 0U; ai < ARRAY_SIZE(adt_cases); ++ai) {
            dyn_gt.fallback_policy = policy_cases[pi];
            dyn_gt.adt_window_size = adt_cases[ai];
            assert(muyu_mem_select(&dyn_gt, NULL, sel) == 1);
            assert(sel->use_dynamic == 1U && sel->main_span == span12);
            assert(sel->diag.decision == MUYU_MEM_DECISION_DYNAMIC_OK);
            assert(sel->diag.dynamic_ok == 1U && sel->diag.fallback_static == 0U && sel->diag.fail_closed == 0U);
            assert(sel->diag.span_mismatch == 1U);
            assert(sel->diag.span_dyn == span12 && sel->diag.span_static == span8 && sel->diag.span_adt == adt_cases[ai]);
        }
    }
    dyn_gt.adt_window_size = span12;
    dyn_gt.fallback_policy = MUYU_MEM_FALLBACK_NONE;
    assert(muyu_mem_select(&dyn_gt, NULL, sel) == 1);
    assert(strcmp(sel->diag.reason, "span-mismatch dyn=0x27fe00000 static=0x180000000 adt=0x27fe00000") == 0);
    dyn_gt.adt_window_size = 0ULL;
    assert(muyu_mem_select(&dyn_gt, NULL, sel) == 1);
    assert(strcmp(sel->diag.reason, "span-mismatch dyn=0x27fe00000 static=0x180000000 adt=0x0") == 0);

    // (3) 12G static + 8G live FDT -> always trust live 8G unconditionally,
    // regardless of adt_window_size or fallback_policy (never silently fall back to stale 12G static).
    struct muyu_mem_config st_gt = base_cfg(fdt8, len8, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    st_gt.static_main_span = span12;
    st_gt.ram_region_base = 0x880000000ULL;
    st_gt.ram_region_size = 0x2f900000ULL; // universal 761 MiB staging window
    for (size_t pi = 0U; pi < ARRAY_SIZE(policy_cases); ++pi) {
        for (size_t ai = 0U; ai < ARRAY_SIZE(adt_cases); ++ai) {
            st_gt.fallback_policy = policy_cases[pi];
            st_gt.adt_window_size = adt_cases[ai];
            assert(muyu_mem_select(&st_gt, NULL, sel) == 1);
            assert(sel->use_dynamic == 1U && sel->main_span == span8);
            assert(sel->diag.decision == MUYU_MEM_DECISION_DYNAMIC_OK);
            assert(sel->diag.dynamic_ok == 1U && sel->diag.fallback_static == 0U && sel->diag.fail_closed == 0U);
            assert(sel->diag.span_mismatch == 1U);
            assert(sel->diag.span_dyn == span8 && sel->diag.span_static == span12 && sel->diag.span_adt == adt_cases[ai]);
        }
    }
    st_gt.adt_window_size = span8;
    st_gt.fallback_policy = MUYU_MEM_FALLBACK_NONE;
    assert(muyu_mem_select(&st_gt, NULL, sel) == 1);
    assert(strcmp(sel->diag.reason, "span-mismatch dyn=0x180000000 static=0x27fe00000 adt=0x180000000") == 0);

    // (4) Universal staging window headroom check (matches DarwinLoader.c:548-549).
    const uint64_t staging_window_size = 0x2f900000ULL; // 761 MiB (0x880000000..0x8af900000)
    const uint64_t staging_payload_est = 190ULL * 1024ULL * 1024ULL;
    assert(staging_payload_est + span8 / 64ULL <= staging_window_size);
    assert(staging_payload_est + span12 / 64ULL <= staging_window_size);
    assert(staging_payload_est + (16ULL * 1024ULL * 1024ULL * 1024ULL) / 64ULL <= staging_window_size);

    free(sel);
}

static uint32_t mh_test_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t mh_test_rd64(const uint8_t *p)
{
    return (uint64_t)mh_test_rd32(p) | ((uint64_t)mh_test_rd32(p + 4U) << 32);
}

static const uint8_t *find_chosen_prop_raw(const uint8_t *tree, size_t tlen, const char *key, uint32_t *len_out)
{
    if (tlen < 8U) return NULL;
    uint32_t rprops = mh_test_rd32(tree);
    size_t off = 8U;
    for (uint32_t i = 0; i < rprops && off + 36U <= tlen; ++i) {
        uint32_t vlen = mh_test_rd32(tree + off + 32U);
        off += 36U + ((vlen + 3U) & ~3U);
    }
    if (off + 8U > tlen) return NULL;
    uint32_t cprops = mh_test_rd32(tree + off);
    off += 8U;
    for (uint32_t i = 0; i < cprops && off + 36U <= tlen; ++i) {
        const char *name = (const char *)(tree + off);
        uint32_t vlen = mh_test_rd32(tree + off + 32U);
        const uint8_t *val = tree + off + 36U;
        if (strcmp(name, key) == 0) {
            if (len_out) *len_out = vlen;
            return val;
        }
        off += 36U + ((vlen + 3U) & ~3U);
    }
    return NULL;
}

static void test_emit_extra_ram_adt(void)
{
    uint8_t tree[8192];
    size_t tlen = build_syn_adt(tree, sizeof(tree), 0, 0, 0);
    assert(tlen > 0);

    // 12 GB muyu 9 GiB XNU window: [0x8c0000000, 0xafff00000) -> all 16 runs (1,630 MiB) emitted, 0 overlap.
    const uint64_t xnu_base = 0x8c0000000ULL;
    const uint64_t xnu_size = 0x23ff00000ULL;
    mm_u32 emitted = 0;
    assert(muyu_mem_emit_extra_ram(tree, &tlen, sizeof(tree), xnu_base, xnu_size, NULL, 0, &emitted) == 1);
    assert(emitted == 16U);

    uint32_t vlen = 0;
    const uint8_t *prop = find_chosen_prop_raw(tree, tlen, "piano-extra-ram", &vlen);
    assert(prop != NULL);
    assert(vlen == 16U * 24U);

    uint64_t r0_bytes = 0, r1_bytes = 0;
    for (uint32_t i = 0; i < 16U; ++i) {
        const uint8_t *r = prop + i * 24U;
        uint64_t base = mh_test_rd64(r + 0U);
        uint64_t size = mh_test_rd64(r + 8U);
        uint32_t bank = mh_test_rd32(r + 16U);
        uint32_t use = mh_test_rd32(r + 20U);
        assert(size > 0 && (base % (2ULL << 20)) == 0 && (size % (2ULL << 20)) == 0);
        assert(bank <= 1U && use <= 5U);
        // Zero overlap with XNU 9 GiB window.
        assert(!(base < xnu_base + xnu_size && xnu_base < base + size));
        // Zero overlap with earlier records.
        for (uint32_t j = 0; j < i; ++j) {
            const uint8_t *p = prop + j * 24U;
            uint64_t pb = mh_test_rd64(p + 0U);
            uint64_t ps = mh_test_rd64(p + 8U);
            assert(!(base < pb + ps && pb < base + size));
        }
        if (bank == 0U) r0_bytes += size;
        else r1_bytes += size;
    }
    assert((r0_bytes >> 20) == 716ULL);
    assert((r1_bytes >> 20) == 914ULL);

    // If XNU window starts at 0x880000000, Region1 runs must be excluded (only 13 Region0 runs = 716 MiB).
    assert(muyu_mem_emit_extra_ram(tree, &tlen, sizeof(tree), 0x880000000ULL, 0x280000000ULL, NULL, 0, &emitted) == 1);
    assert(emitted == 13U);
    prop = find_chosen_prop_raw(tree, tlen, "piano-extra-ram", &vlen);
    assert(prop != NULL && vlen == 13U * 24U);
    for (uint32_t i = 0; i < 13U; ++i) {
        assert(mh_test_rd32(prop + i * 24U + 16U) == 0U);
    }

    // Passing kMuyuBoardReserved preserves all 16 verified 12 GB pools; probed_reserved excludes overlapping pool.
    const struct mm_range probed[] = { { 0x081800000ULL, 0x081a00000ULL } };
    assert(muyu_mem_emit_extra_ram_checked(
               tree, &tlen, sizeof(tree), xnu_base, xnu_size,
               kMuyuBoardReserved, MUYU_BOARD_RESERVED_COUNT,
               probed, 1U, &emitted) == 1);
    assert(emitted == 15U);
}

static void test_reclaim_opt_in_and_exclusions(void)
{
    // 1. Boot-arg parser strictness and default-OFF semantics.
    assert(muyu_mem_boot_arg_enabled(NULL, "outside-splash-tail") == 0);
    assert(muyu_mem_boot_arg_enabled("", "outside-splash-tail") == 0);
    assert(muyu_mem_boot_arg_enabled("outside-splash-tail", "outside-splash-tail") == 0);
    assert(muyu_mem_boot_arg_enabled("outside-splash-tail=0", "outside-splash-tail") == 0);
    assert(muyu_mem_boot_arg_enabled("outside-splash-tail=2", "outside-splash-tail") == 0);
    assert(muyu_mem_boot_arg_enabled("outside-splash-tail-extra=1", "outside-splash-tail") == 0);
    assert(muyu_mem_boot_arg_enabled("foo=1 outside-splash-tail=1 bar=0", "outside-splash-tail") == 1);
    assert(muyu_mem_boot_arg_enabled("outside-splash-tail=1\toutside-splash-tail=0", "outside-splash-tail") == 0);
    assert(muyu_mem_boot_arg_enabled("outside-splash-tail=0\noutside-splash-tail=1", "outside-splash-tail") == 1);
    assert(muyu_mem_boot_arg_enabled("outside-unused-pil=1", "outside-unused-pil") == 1);
    assert(muyu_mem_boot_arg_enabled("outside-unused-pil=1 outside-unused-pil", "outside-unused-pil") == 0);

    struct mm_range out[MUYU_MAX_RECLAIM_RANGES];
    mm_u32 count = 0U;
    struct muyu_reclaim_stats st;
    struct muyu_reclaim_config cfg;

    // 2. Default OFF: 0 ranges, 0 bytes.
    memset(&cfg, 0, sizeof(cfg));
    cfg.video_base = MUYU_SPLASH_BASE;
    cfg.video_bytes = 3200ULL * 2136ULL * 4ULL;
    cfg.board_reserved = kMuyuBoardReserved;
    cfg.board_reserved_count = MUYU_BOARD_RESERVED_COUNT;
    assert(muyu_mem_compute_reclaim_ranges(&cfg, out, MUYU_MAX_RECLAIM_RANGES, &count, &st) == 1);
    assert(count == 0U && st.splash_tail_bytes == 0ULL && st.unused_pil_bytes == 0ULL);

    // 3. Opt-in splash tail only: active framebuffer [0xe3940000, 0xe5400000) protected.
    cfg.enable_splash_tail = 1;
    assert(muyu_mem_compute_reclaim_ranges(&cfg, out, MUYU_MAX_RECLAIM_RANGES, &count, &st) == 1);
    assert(count == 1U);
    assert(out[0].start == 0xe5400000ULL && out[0].end == 0xe6440000ULL);
    assert(st.splash_tail_ranges == 1U && st.splash_tail_bytes == 0x01040000ULL);
    assert(st.unused_pil_ranges == 0U && st.unused_pil_bytes == 0ULL);
    assert((out[0].start % MUYU_RECLAIM_PAGE_ALIGN) == 0ULL);
    assert((out[0].end % MUYU_RECLAIM_PAGE_ALIGN) == 0ULL);

    // 4. Opt-in unused PIL + splash tail: verify exact ranges and strict exclusions.
    cfg.enable_unused_pil = 1;
    assert(muyu_mem_compute_reclaim_ranges(&cfg, out, MUYU_MAX_RECLAIM_RANGES, &count, &st) == 1);
    assert(count == 3U);
    assert(out[0].start == 0x99900000ULL && out[0].end == 0x9ad80000ULL); // cdsp + q6_cdsp_dtb
    assert(out[1].start == 0x9b300000ULL && out[1].end == 0x9bb00000ULL); // camera
    assert(out[2].start == 0xe5400000ULL && out[2].end == 0xe6440000ULL); // splash tail
    assert(st.unused_pil_bytes == 0x01c80000ULL); // 28.5 MiB
    assert(st.splash_tail_bytes == 0x01040000ULL); // 16.25 MiB

    // Strictly zero overlap with cvp_region@9919c000 (Stage 0 mailbox page 0!) and active PIL/board regions.
    const struct mm_range must_exclude[] = {
        { 0x9919c000ULL, 0x9919d000ULL }, // Stage 0 mailbox page 0
        { 0x9919c000ULL, 0x9989c000ULL }, // entire cvp_region
        { 0x9899c000ULL, 0x9919c000ULL }, // video_region
        { 0x9bb00000ULL, 0x9d400000ULL }, // wpss_region
        { 0x9d400000ULL, 0xa1900000ULL }, // adspslpi_region
        { 0xa6400000ULL, 0xa7000000ULL }, // wlan_msa
        { 0xa7000000ULL, 0xa7100000ULL }, // ramoops
        { 0xa7100000ULL, 0xa7400000ULL }, // uefi-fd
        { 0x80000000ULL, 0x80e00000ULL }, // gunyah-hyp
        { 0xe3940000ULL, 0xe5353000ULL }, // active framebuffer
        { 0xff800000ULL, 0xffb80000ULL }, // llcc-lpi
    };
    for (mm_u32 i = 0U; i < count; ++i) {
        for (size_t j = 0U; j < ARRAY_SIZE(must_exclude); ++j) {
            assert(!(out[i].start < must_exclude[j].end && must_exclude[j].start < out[i].end));
        }
    }

    // 5. extra_excluded trims inside unused PIL cleanly.
    const struct mm_range extra_ex[] = { { 0x99900000ULL, 0x99a00000ULL } };
    cfg.extra_excluded = extra_ex;
    cfg.extra_excluded_count = 1U;
    assert(muyu_mem_compute_reclaim_ranges(&cfg, out, MUYU_MAX_RECLAIM_RANGES, &count, &st) == 1);
    assert(count == 3U);
    assert(out[0].start == 0x99a00000ULL && out[0].end == 0x9ad80000ULL);
    cfg.extra_excluded = NULL;
    cfg.extra_excluded_count = 0U;

    // 6. Overflow and invalid-input safety.
    struct muyu_reclaim_config bad = cfg;
    bad.video_base = UINT64_MAX - 0x1000ULL;
    bad.video_bytes = 0x2000ULL;
    assert(muyu_mem_compute_reclaim_ranges(&bad, out, MUYU_MAX_RECLAIM_RANGES, &count, &st) == 0);
    assert(st.rejected_overflow > 0U && count == 0U);

    bad = cfg;
    bad.guard_align = 0x3000ULL; // non-power-of-two
    assert(muyu_mem_compute_reclaim_ranges(&bad, out, MUYU_MAX_RECLAIM_RANGES, &count, &st) == 0);

    bad = cfg;
    bad.main_base = 0x99900000ULL;
    bad.main_span = UINT64_MAX;
    assert(muyu_mem_compute_reclaim_ranges(&bad, out, MUYU_MAX_RECLAIM_RANGES, &count, &st) == 0);

    // 7. Video covering entire splash_region yields 0 splash tail bytes (PIL still safe).
    bad = cfg;
    bad.video_bytes = MUYU_SPLASH_END - MUYU_SPLASH_BASE;
    assert(muyu_mem_compute_reclaim_ranges(&bad, out, MUYU_MAX_RECLAIM_RANGES, &count, &st) == 1);
    assert(st.splash_tail_bytes == 0ULL && count == 2U);

    // 8. Atomic append rejects overflow and cvp_region@9919c000 without mutating eligible[].
    struct mm_range elig[2] = { { 0x81800000ULL, 0x81a00000ULL } };
    mm_u32 elig_n = 1U;
    const struct mm_range cvp_bad[] = { { 0x9919c000ULL, 0x991a0000ULL } };
    assert(muyu_mem_append_reclaim_eligible(elig, 2U, &elig_n, cvp_bad, 1U) == 0);
    assert(elig_n == 1U && elig[0].start == 0x81800000ULL);
    assert(muyu_mem_append_reclaim_eligible(elig, 2U, &elig_n, out, 2U) == 0);
    assert(elig_n == 1U);

    // 9. finalize_outside_ex admits EfiReservedMemoryType ONLY inside reclaim[] and never runtime/MMIO.
    EFI_MEMORY_DESCRIPTOR map[] = {
        { EfiReservedMemoryType, 0, 0x9919c000ULL, 0, 1U, 0 },       // cvp mailbox page 0 (NOT in reclaim)
        { EfiReservedMemoryType, 0, 0x99900000ULL, 0, 0x100U, 0 },   // unused PIL (in reclaim)
        { EfiReservedMemoryType, 0, 0x99a00000ULL, 0, 0x10U, EFI_MEMORY_RUNTIME }, // runtime (MUST reject)
        { EfiMemoryMappedIO,     0, 0x99a10000ULL, 0, 0x10U, 0 },    // MMIO (MUST reject)
    };
    const struct mm_range test_elig[] = {
        { 0x9919c000ULL, 0x9919d000ULL },
        { 0x99900000ULL, 0x99a20000ULL },
    };
    const struct mm_range test_rec[] = { { 0x99900000ULL, 0x99a20000ULL } };
    uint8_t out_buf[128 * sizeof(struct memory_run)];
    assert(finalize_outside_ex(out_buf, test_elig, 2U, test_rec, 1U, map, sizeof(map), sizeof(map[0])) == TRUE);
    struct memory_run runs[128];
    memcpy(runs, out_buf, sizeof(runs));
    assert(runs[0].base == 0x99900000ULL && runs[0].size == 0x100000ULL);
    assert(runs[1].base == 0ULL && runs[1].size == 0ULL);
}

static void test_fdt_mapped_validation_and_efi_map(void)
{
    // 1. Direct muyu_mem_mapped_fdt_cap() boundary and coalescing checks.
    const struct mm_range muyu_mapped[] = {
        { 0x81f20000ULL, 0x824a0000ULL }, // ABL_Boot1 (5.5 MiB)
        { 0xa8000000ULL, 0xc0000000ULL }, // KernelBoot0 (384 MiB)
        { 0xc0000000ULL, 0xd3a00000ULL }, // DXE_Heap (314 MiB, adjacent to KernelBoot0)
        { 0x84c00000ULL, 0x86b00000ULL }, // ABL_Boot3 (unsorted entry)
    };
    // Unmapped 128 KiB adsp_mhi_region gap (old v2 dtb_addr=0x1f00000 -> 0x81F00000) MUST return 0.
    assert(muyu_mem_mapped_fdt_cap(0x81f00000ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == 0U);
    assert(muyu_mem_mapped_fdt_cap(0x81f1fffcULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == 0U);
    // New v2 dtb_addr=0x2000000 -> 0x82000000 inside ABL_Boot1 returns exact remaining 4.625 MiB.
    assert(muyu_mem_mapped_fdt_cap(0x82000000ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == 0x4a0000U);
    // Coalesces adjacent KernelBoot0 + DXE_Heap and clamps to MM_MAX_FDT_SIZE.
    assert(muyu_mem_mapped_fdt_cap(0xbff00000ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == MM_MAX_FDT_SIZE);
    // Fewer than 40 contiguous mapped bytes before end of ABL_Boot1 -> 0; exact 40 -> 40.
    assert(muyu_mem_mapped_fdt_cap(0x824a0000ULL - 36ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == 0U);
    assert(muyu_mem_mapped_fdt_cap(0x824a0000ULL - 40ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == 40U);
    // Invalid / unaligned / overflow inputs -> 0.
    assert(muyu_mem_mapped_fdt_cap(0ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == 0U);
    assert(muyu_mem_mapped_fdt_cap(0x82000001ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == 0U);
    assert(muyu_mem_mapped_fdt_cap(0x82000002ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), MM_MAX_FDT_SIZE) == 0U);
    assert(muyu_mem_mapped_fdt_cap(0x82000000ULL, NULL, 1U, MM_MAX_FDT_SIZE) == 0U);
    assert(muyu_mem_mapped_fdt_cap(0x82000000ULL, muyu_mapped, 0U, MM_MAX_FDT_SIZE) == 0U);
    assert(muyu_mem_mapped_fdt_cap(0x82000000ULL, muyu_mapped, ARRAY_SIZE(muyu_mapped), 39U) == 0U);
    const struct mm_range top_range[] = { { UINT64_MAX - 0x20ULL, UINT64_MAX } };
    assert(muyu_mem_mapped_fdt_cap(UINT64_MAX - 0x1fULL, top_range, 1U, MM_MAX_FDT_SIZE) == 0U);

    // 2. muyu_mem_select() MUST NOT dereference an unmapped FDT pointer (real unmapped 0x81F00000 under ASan).
    const struct muyu_mem_run st_out[] = { { 0x80e00000ULL, 0x26200000ULL } };
    const struct muyu_mem_run st_elig[] = { { 0x80e00000ULL, 0x26200000ULL } };
    struct muyu_mem_selection *sel = (struct muyu_mem_selection *)calloc(1U, sizeof(*sel));
    assert(sel);
    const void *unmapped_ptr = (const void *)(uintptr_t)0x81f00000ULL;
    struct muyu_mem_config unmapped_cfg = base_cfg(NULL, 0U, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    unmapped_cfg.has_fdt = 1;
    unmapped_cfg.fdt = unmapped_ptr;
    unmapped_cfg.fdt_cap = MM_MAX_FDT_SIZE;
    unmapped_cfg.mapped_ranges = muyu_mapped;
    unmapped_cfg.mapped_range_count = ARRAY_SIZE(muyu_mapped);
    unmapped_cfg.fallback_policy = MUYU_MEM_FALLBACK_PARSE; // Must still fail closed!
    assert(muyu_mem_select(&unmapped_cfg, NULL, sel) == 0);
    assert(sel->diag.decision == MUYU_MEM_DECISION_FAIL_FDT_UNMAPPED);
    assert(sel->diag.parse_status == MM_ERR_BOUNDS);
    assert(sel->diag.fail_closed == 1U && sel->diag.fallback_static == 0U);
    assert(strcmp(muyu_mem_decision_string(sel->diag.decision), "fail-closed-fdt-unmapped") == 0);
    assert(strcmp(sel->diag.reason, "fdt-unmapped addr=0x81f00000") == 0);

    // 3. muyu_mem_select() with a real mapped FDT succeeds and clamps fdt_cap to the mapped span.
    uint8_t fdt8[4096];
    size_t len8 = build_syn_fdt(fdt8, sizeof(fdt8), 0, 1, 0, 1, 0, 0, 0, 0);
    uintptr_t fdt_va = (uintptr_t)fdt8;
    const struct mm_range exact_mapped[] = { { (mm_u64)fdt_va, (mm_u64)fdt_va + (mm_u64)len8 } };
    struct muyu_mem_config ok_mapped = base_cfg(fdt8, MM_MAX_FDT_SIZE, st_out, ARRAY_SIZE(st_out), st_elig, ARRAY_SIZE(st_elig));
    ok_mapped.fallback_policy = MUYU_MEM_FALLBACK_NONE;
    ok_mapped.mapped_ranges = exact_mapped;
    ok_mapped.mapped_range_count = 1U;
    assert(muyu_mem_select(&ok_mapped, NULL, sel) == 1);
    assert(sel->use_dynamic == 1U && sel->diag.decision == MUYU_MEM_DECISION_DYNAMIC_OK);

    // If mapped span ends before FDT totalsize, clamped cap triggers MM_ERR_BAD_TOTALSIZE without OOB read.
    const struct mm_range short_mapped[] = { { (mm_u64)fdt_va, (mm_u64)fdt_va + (mm_u64)(len8 - 16U) } };
    ok_mapped.mapped_ranges = short_mapped;
    assert(muyu_mem_select(&ok_mapped, NULL, sel) == 0);
    assert(sel->diag.decision == MUYU_MEM_DECISION_FAIL_PARSE_CLOSED);
    assert(sel->diag.parse_status == MM_ERR_BAD_TOTALSIZE);

    // 4. mapped_fdt_cap_from_efi_map() verbatim from MemoryHandoff.inc against muyu low-DDR layout.
    EFI_MEMORY_DESCRIPTOR efi_map[] = {
        { EfiReservedMemoryType, 0, 0x81d00000ULL, 0, 0x200ULL, 0 }, // SMEM (2 MiB, reserved)
        // Unmapped 128 KiB gap: 0x81f00000..0x81f20000 (adsp_mhi_region)
        { EfiBootServicesData,   0, 0x81f20000ULL, 0, 0x580ULL, 0 }, // ABL_Boot1 (5.5 MiB)
        { EfiReservedMemoryType, 0, 0x824a0000ULL, 0, 0x100ULL, 0 }, // PvmFw (1 MiB, reserved)
        { EfiBootServicesData,   0, 0xa8000000ULL, 0, 0x18000ULL, 0 }, // KernelBoot0 (384 MiB)
        { EfiConventionalMemory, 0, 0xc0000000ULL, 0, 0x13a00ULL, 0 }, // DXE_Heap (314 MiB)
        { EfiBootServicesData,   0, 0x90000000ULL, 0, 0x100ULL, EFI_MEMORY_RUNTIME }, // runtime (reject)
        { EfiMemoryMappedIO,     0, 0x01f00000ULL, 0, 0x100ULL, 0 }, // CLK_TCSR_TCSR_REGS MMIO (reject)
    };
    assert(mapped_fdt_cap_from_efi_map(0x81f00000ULL, efi_map, sizeof(efi_map), sizeof(efi_map[0]), MM_MAX_FDT_SIZE) == 0U);
    assert(mapped_fdt_cap_from_efi_map(0x81d00000ULL, efi_map, sizeof(efi_map), sizeof(efi_map[0]), MM_MAX_FDT_SIZE) == 0U);
    assert(mapped_fdt_cap_from_efi_map(0x824a0000ULL, efi_map, sizeof(efi_map), sizeof(efi_map[0]), MM_MAX_FDT_SIZE) == 0U);
    assert(mapped_fdt_cap_from_efi_map(0x90000000ULL, efi_map, sizeof(efi_map), sizeof(efi_map[0]), MM_MAX_FDT_SIZE) == 0U);
    assert(mapped_fdt_cap_from_efi_map(0x01f00000ULL, efi_map, sizeof(efi_map), sizeof(efi_map[0]), MM_MAX_FDT_SIZE) == 0U);
    assert(mapped_fdt_cap_from_efi_map(0x82000000ULL, efi_map, sizeof(efi_map), sizeof(efi_map[0]), MM_MAX_FDT_SIZE) == 0x4a0000U);
    assert(mapped_fdt_cap_from_efi_map(0xbff00000ULL, efi_map, sizeof(efi_map), sizeof(efi_map[0]), MM_MAX_FDT_SIZE) == MM_MAX_FDT_SIZE);
    // Overflowing EFI descriptor fails closed.
    EFI_MEMORY_DESCRIPTOR bad_efi[] = {
        { EfiConventionalMemory, 0, 0x82000000ULL, 0, UINT64_MAX >> 10, 0 },
    };
    assert(mapped_fdt_cap_from_efi_map(0x82000000ULL, bad_efi, sizeof(bad_efi), sizeof(bad_efi[0]), MM_MAX_FDT_SIZE) == 0U);

    free(sel);
}

int main(void)
{
    test_board_reserved_split_1_plus_3_mib();
    test_dynamic_success_and_ramoops_dedup();
    test_pre_injected_fallback_and_policies();
    test_fail_closed_oob_overflow_and_adt_space();
    test_main_span_consistency_checks();
    test_parameterized_finalize_outside();
    test_emit_extra_ram_adt();
    test_reclaim_opt_in_and_exclusions();
    test_fdt_mapped_validation_and_efi_map();
    puts("memory_handoff_test: ok");
    return 0;
}
