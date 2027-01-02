// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding SM8635 (muyu) dynamic FDT memory handoff, safe static fallback,
// ADT /chosen updater, and board reserved-region invariant checks.
#include "MuyuMemoryHandoff.h"

#ifndef NULL
#define NULL ((void *)0)
#endif
#define MH_U64_MAX (~(mm_u64)0ULL)
#define MH_U32_MAX 0xFFFFFFFFU
#define MH_MAX_BOARD_RSV 64U
#define MH_MAX_BLOCKED (MM_MAX_OUTSIDE * 2U + MH_MAX_BOARD_RSV)

static void mh_zero(void *dst, mm_size n)
{
    mm_u8 *p = (mm_u8 *)dst;
    for (mm_size i = 0U; i < n; ++i) {
        p[i] = 0U;
    }
}

static void mh_memmove(void *dst, const void *src, mm_size n)
{
    mm_u8 *d = (mm_u8 *)dst;
    const mm_u8 *s = (const mm_u8 *)src;
    if (d == s || n == 0U) {
        return;
    }
    if (d < s) {
        for (mm_size i = 0U; i < n; ++i) {
            d[i] = s[i];
        }
    } else {
        for (mm_size i = n; i > 0U; --i) {
            d[i - 1U] = s[i - 1U];
        }
    }
}

static int mh_memeq(const void *a, const void *b, mm_size n)
{
    const mm_u8 *pa = (const mm_u8 *)a;
    const mm_u8 *pb = (const mm_u8 *)b;
    for (mm_size i = 0U; i < n; ++i) {
        if (pa[i] != pb[i]) {
            return 0;
        }
    }
    return 1;
}

static int mh_cstr_eq(const char *a, const char *b)
{
    mm_size i = 0U;
    while (a[i] != '\0' && a[i] == b[i]) {
        i += 1U;
    }
    return a[i] == b[i];
}

static mm_u32 mh_le32(const mm_u8 *p)
{
    return (mm_u32)p[0] |
           ((mm_u32)p[1] << 8) |
           ((mm_u32)p[2] << 16) |
           ((mm_u32)p[3] << 24);
}

static mm_u64 mh_le64(const mm_u8 *p)
{
    return (mm_u64)mh_le32(p) | ((mm_u64)mh_le32(p + 4U) << 32);
}

static void mh_put_le32(mm_u8 *p, mm_u32 v)
{
    p[0] = (mm_u8)(v & 0xFFU);
    p[1] = (mm_u8)((v >> 8) & 0xFFU);
    p[2] = (mm_u8)((v >> 16) & 0xFFU);
    p[3] = (mm_u8)((v >> 24) & 0xFFU);
}

static void mh_put_le64(mm_u8 *p, mm_u64 v)
{
    mh_put_le32(p, (mm_u32)(v & 0xFFFFFFFFULL));
    mh_put_le32(p + 4U, (mm_u32)(v >> 32));
}

static int mh_has_nul(const mm_u8 *p, mm_size n)
{
    for (mm_size i = 0U; i < n; ++i) {
        if (p[i] == 0U) {
            return 1;
        }
    }
    return 0;
}

// Note: SM8635 12 GB live FDT has high DDR span ~0x27ff00000 (> 8 GiB and 1 MiB-aligned,
// not 2 MiB-aligned due to the top 1 MiB reservation). Mirrors DarwinWindowSizeValid() in
// DarwinBoot/WindowSize.h: enforce >= 256 MiB, <= 64 GiB, and 4 KiB page alignment; callers
// still verify exact equality against the selected layout's main_span.
static int mh_window_size_valid(mm_u64 size)
{
    return size >= 0x10000000ULL && size <= 0x1000000000ULL &&
           (size & (MM_PAGE_SIZE - 1ULL)) == 0ULL;
}

static int mh_align4(mm_size v, mm_size *out)
{
    if (v > MUYU_SIZE_NONE - 3U) {
        return 0;
    }
    *out = (v + 3U) & ~(mm_size)3U;
    return 1;
}

static int mh_range_less(struct mm_range a, struct mm_range b)
{
    if (a.start != b.start) {
        return a.start < b.start;
    }
    return a.end < b.end;
}

static void mh_sort_ranges(struct mm_range *arr, mm_u32 count)
{
    for (mm_u32 i = 1U; i < count; ++i) {
        struct mm_range key = arr[i];
        mm_u32 j = i;
        while (j > 0U && mh_range_less(key, arr[j - 1U])) {
            arr[j] = arr[j - 1U];
            j -= 1U;
        }
        arr[j] = key;
    }
}

static mm_u32 mh_merge_ranges(struct mm_range *arr, mm_u32 count)
{
    if (count == 0U) {
        return 0U;
    }
    mh_sort_ranges(arr, count);
    mm_u32 out = 0U;
    for (mm_u32 i = 0U; i < count; ++i) {
        if (arr[i].start >= arr[i].end) {
            continue;
        }
        if (out > 0U && arr[i].start <= arr[out - 1U].end) {
            if (arr[i].end > arr[out - 1U].end) {
                arr[out - 1U].end = arr[i].end;
            }
        } else {
            arr[out++] = arr[i];
        }
    }
    return out;
}

static int mh_subtract_ranges(
    const struct mm_range *ranges,
    mm_u32 range_count,
    const struct mm_range *holes,
    mm_u32 hole_count,
    struct mm_range *out,
    mm_u32 out_cap,
    mm_u32 *out_count)
{
    mm_u32 n = 0U;
    mm_u32 j = 0U;
    for (mm_u32 i = 0U; i < range_count; ++i) {
        mm_u64 a = ranges[i].start;
        mm_u64 b = ranges[i].end;
        if (a >= b) {
            continue;
        }
        while (j < hole_count && holes[j].end <= a) {
            j += 1U;
        }
        for (mm_u32 k = j; k < hole_count; ++k) {
            mm_u64 c = holes[k].start;
            mm_u64 d = holes[k].end;
            if (d <= a) {
                continue;
            }
            if (c >= b) {
                break;
            }
            if (a < c) {
                if (n >= out_cap) {
                    return 0;
                }
                out[n].start = a;
                out[n].end = c;
                n += 1U;
            }
            if (d > a) {
                a = d;
            }
            if (a >= b) {
                break;
            }
        }
        if (a < b) {
            if (n >= out_cap) {
                return 0;
            }
            out[n].start = a;
            out[n].end = b;
            n += 1U;
        }
    }
    *out_count = n;
    return 1;
}

static int mh_convert_runs(
    const struct muyu_mem_run *runs,
    mm_u32 count,
    struct mm_range *out,
    mm_u32 out_cap)
{
    if (count > out_cap || (count > 0U && runs == NULL)) {
        return 0;
    }
    for (mm_u32 i = 0U; i < count; ++i) {
        if (runs[i].size == 0ULL || runs[i].base > MH_U64_MAX - runs[i].size) {
            return 0;
        }
        out[i].start = runs[i].base;
        out[i].end = runs[i].base + runs[i].size;
    }
    return 1;
}

static int mh_no_board_overlap(
    const struct mm_range *ranges,
    mm_u32 range_count,
    const struct mm_range *board_reserved,
    mm_u32 board_count)
{
    const mm_u64 page_mask = MM_PAGE_SIZE - 1ULL;
    for (mm_u32 i = 0U; i < range_count; ++i) {
        mm_u64 a = ranges[i].start;
        mm_u64 b = ranges[i].end;
        if (a >= b || b > MM_LOW_LIMIT || ((a | b) & page_mask) != 0ULL) {
            return 0;
        }
        for (mm_u32 j = 0U; j < board_count; ++j) {
            if (a < board_reserved[j].end && board_reserved[j].start < b) {
                return 0;
            }
        }
    }
    return 1;
}

static void mh_append_cstr(char *dst, mm_size cap, mm_size *pos, const char *src)
{
    mm_size i = 0U;
    while (src[i] != '\0' && *pos + 1U < cap) {
        dst[(*pos)++] = src[i++];
    }
    if (cap > 0U) {
        dst[*pos] = '\0';
    }
}

static void mh_append_hex_u64(char *dst, mm_size cap, mm_size *pos, mm_u64 val)
{
    static const char hex[] = "0123456789abcdef";
    mh_append_cstr(dst, cap, pos, "0x");
    if (val == 0ULL) {
        mh_append_cstr(dst, cap, pos, "0");
        return;
    }
    char rev[16];
    mm_size n = 0U;
    while (val != 0ULL && n < sizeof(rev)) {
        rev[n++] = hex[val & 0xFULL];
        val >>= 4;
    }
    while (n > 0U && *pos + 1U < cap) {
        dst[(*pos)++] = rev[--n];
    }
    if (cap > 0U) {
        dst[*pos] = '\0';
    }
}

static void mh_format_span_mismatch(
    struct muyu_mem_diag *diag,
    mm_u64 dyn_span,
    mm_u64 static_span,
    mm_u64 adt_span)
{
    mm_size pos = 0U;
    diag->span_mismatch = 1U;
    diag->span_dyn = dyn_span;
    diag->span_static = static_span;
    diag->span_adt = adt_span;
    diag->reason[0] = '\0';
    mh_append_cstr(diag->reason, sizeof(diag->reason), &pos, "span-mismatch dyn=");
    mh_append_hex_u64(diag->reason, sizeof(diag->reason), &pos, dyn_span);
    mh_append_cstr(diag->reason, sizeof(diag->reason), &pos, " static=");
    mh_append_hex_u64(diag->reason, sizeof(diag->reason), &pos, static_span);
    mh_append_cstr(diag->reason, sizeof(diag->reason), &pos, " adt=");
    mh_append_hex_u64(diag->reason, sizeof(diag->reason), &pos, adt_span);
}

static void mh_format_fdt_unmapped(struct muyu_mem_diag *diag, mm_u64 fdt_addr)
{
    mm_size pos = 0U;
    diag->reason[0] = '\0';
    mh_append_cstr(diag->reason, sizeof(diag->reason), &pos, "fdt-unmapped addr=");
    mh_append_hex_u64(diag->reason, sizeof(diag->reason), &pos, fdt_addr);
}

const char *muyu_mem_decision_string(enum muyu_mem_decision decision)
{
    switch (decision) {
    case MUYU_MEM_DECISION_DYNAMIC_OK: return "dynamic-ok";
    case MUYU_MEM_DECISION_FALLBACK_DISABLED: return "fallback-static-disabled";
    case MUYU_MEM_DECISION_FALLBACK_NO_FDT: return "fallback-static-no-fdt";
    case MUYU_MEM_DECISION_FALLBACK_PRE_INJECTED: return "fallback-static-pre-injected";
    case MUYU_MEM_DECISION_FALLBACK_PARSE_FAILED: return "fallback-static-parse-failed";
    case MUYU_MEM_DECISION_FALLBACK_SPAN_MISMATCH: return "fallback-static-span-mismatch";
    case MUYU_MEM_DECISION_FAIL_PARSE_CLOSED: return "fail-closed-parse";
    case MUYU_MEM_DECISION_FAIL_BOARD_RSV: return "fail-closed-board-reserved";
    case MUYU_MEM_DECISION_FAIL_FD_PLAN: return "fail-closed-fd-plan";
    case MUYU_MEM_DECISION_FAIL_RAM_MISMATCH: return "fail-closed-ram-mismatch";
    case MUYU_MEM_DECISION_FAIL_SPAN_MISMATCH: return "fail-closed-span-mismatch";
    case MUYU_MEM_DECISION_FAIL_ADT_INVALID: return "fail-closed-adt-invalid";
    case MUYU_MEM_DECISION_FAIL_ADT_SPACE: return "fail-closed-adt-space";
    case MUYU_MEM_DECISION_FAIL_FDT_UNMAPPED: return "fail-closed-fdt-unmapped";
    default: return "fail-closed-unknown";
    }
}

mm_size muyu_mem_mapped_fdt_cap(
    mm_u64 fdt_addr,
    const struct mm_range *mapped,
    mm_u32 mapped_count,
    mm_size max_cap)
{
    if (fdt_addr == 0ULL || (fdt_addr & 3ULL) != 0ULL ||
        mapped == NULL || mapped_count == 0U || max_cap < 40U) {
        return 0U;
    }
    mm_u64 cursor = fdt_addr;
    mm_u64 limit = (fdt_addr <= MH_U64_MAX - (mm_u64)max_cap)
        ? (fdt_addr + (mm_u64)max_cap)
        : MH_U64_MAX;
    for (;;) {
        mm_u64 best_end = cursor;
        for (mm_u32 i = 0U; i < mapped_count; ++i) {
            mm_u64 a = mapped[i].start;
            mm_u64 b = mapped[i].end;
            if (a >= b) {
                continue;
            }
            if (a <= cursor && b > best_end) {
                best_end = b;
            }
        }
        if (best_end == cursor) {
            break;
        }
        cursor = best_end;
        if (cursor >= limit) {
            cursor = limit;
            break;
        }
    }
    mm_u64 span = cursor - fdt_addr;
    if (span < 40ULL) {
        return 0U;
    }
    return (mm_size)span;
}

int muyu_mem_is_pre_injected_error(enum mm_status status)
{
    switch (status) {
    case MM_ERR_MISSING_DDR:
    case MM_ERR_NO_BANKS:
    case MM_ERR_NO_HLOS:
    case MM_ERR_MISSING_RESV:
        return 1;
    default:
        return 0;
    }
}

int muyu_mem_is_always_fail_closed_error(enum mm_status status)
{
    switch (status) {
    case MM_ERR_INVALID_ARG:
    case MM_ERR_HEADER_TRUNCATED:
    case MM_ERR_BAD_TOTALSIZE:
    case MM_ERR_BOUNDS:
    case MM_ERR_RSVMAP_TRUNCATED:
    case MM_ERR_STRUCT_TRUNCATED:
    case MM_ERR_DEPTH_OVERFLOW:
    case MM_ERR_PROP_BOUNDS:
    case MM_ERR_U64_OVERFLOW:
    case MM_ERR_RESERVED_CONFLICT:
    case MM_ERR_RESERVED_OVERLAP:
    case MM_ERR_RESERVED_UNKNOWN:
    case MM_ERR_UNALIGNED_RESERVED:
    case MM_ERR_OVERLAPPING_BANKS:
    case MM_ERR_HLOS_OUTSIDE_BANKS:
    case MM_ERR_STRADDLES_4GIB:
    case MM_ERR_NO_HIGH_DDR:
    case MM_ERR_MAIN_UNALIGNED:
    case MM_ERR_BOARD_RSV_LEAK:
    case MM_ERR_CAP_BANKS:
    case MM_ERR_CAP_HLOS:
    case MM_ERR_CAP_RETAINED:
    case MM_ERR_CAP_RESERVED:
    case MM_ERR_CAP_MAIN:
    case MM_ERR_CAP_EXCLUDED:
    case MM_ERR_CAP_OUTSIDE:
    case MM_ERR_CAP_FD_ROWS:
    case MM_ERR_NO_DXE_HEAP:
    case MM_ERR_RAMOOPS_CONFLICT:
    case MM_ERR_DDR_ROW_OVERLAP:
    case MM_ERR_NAME_TOO_LONG:
    case MM_ERR_INVALID_REGION_KIND:
        return 1;
    default:
        return 0;
    }
}

int muyu_mem_validate_board_reserved(
    const struct mm_range *board_reserved,
    mm_u32 count,
    mm_u64 ramoops_base,
    mm_u64 ramoops_size,
    mm_u64 uefi_fd_base,
    mm_u64 uefi_fd_size)
{
    const mm_u64 page_mask = MM_PAGE_SIZE - 1ULL;
    if (board_reserved == NULL || count == 0U || count > MH_MAX_BOARD_RSV) {
        return 0;
    }
    if (ramoops_size == 0ULL || ramoops_base > MH_U64_MAX - ramoops_size ||
        uefi_fd_size == 0ULL || uefi_fd_base > MH_U64_MAX - uefi_fd_size) {
        return 0;
    }
    mm_u64 ramoops_end = ramoops_base + ramoops_size;
    mm_u64 uefi_fd_end = uefi_fd_base + uefi_fd_size;
    if (((ramoops_base | ramoops_end | uefi_fd_base | uefi_fd_end) & page_mask) != 0ULL) {
        return 0;
    }
    if (ramoops_base < uefi_fd_end && uefi_fd_base < ramoops_end) {
        return 0;
    }

    int saw_ramoops = 0;
    int saw_uefi_fd = 0;
    for (mm_u32 i = 0U; i < count; ++i) {
        mm_u64 a = board_reserved[i].start;
        mm_u64 b = board_reserved[i].end;
        if (a >= b || ((a | b) & page_mask) != 0ULL) {
            return 0;
        }
        for (mm_u32 j = i + 1U; j < count; ++j) {
            if (a < board_reserved[j].end && board_reserved[j].start < b) {
                return 0;
            }
        }
        if (a == ramoops_base && b == ramoops_end) {
            saw_ramoops = 1;
        }
        if (a == uefi_fd_base && b == uefi_fd_end) {
            saw_uefi_fd = 1;
        }
    }
    return saw_ramoops && saw_uefi_fd;
}

int muyu_mem_compute_dynamic_eligible(
    const struct mm_memory_layout *layout,
    const struct muyu_mem_run *static_outside,
    mm_u32 static_outside_count,
    const struct muyu_mem_run *static_eligible,
    mm_u32 static_eligible_count,
    const struct mm_range *board_reserved,
    mm_u32 board_reserved_count,
    struct mm_range *out,
    mm_u32 out_cap,
    mm_u32 *out_count)
{
    if (out_count != NULL) {
        *out_count = 0U;
    }
    if (layout == NULL || out == NULL || out_count == NULL || out_cap == 0U) {
        return 0;
    }
    if (layout->outside_count > MM_MAX_OUTSIDE ||
        static_outside_count > MM_MAX_OUTSIDE ||
        static_eligible_count > MM_MAX_OUTSIDE ||
        board_reserved_count > MH_MAX_BOARD_RSV ||
        (board_reserved_count > 0U && board_reserved == NULL)) {
        return 0;
    }

    struct mm_range st_out[MM_MAX_OUTSIDE];
    struct mm_range st_elig[MM_MAX_OUTSIDE];
    struct mm_range blocked[MH_MAX_BLOCKED];
    mm_u32 blocked_count = 0U;

    if (!mh_convert_runs(static_outside, static_outside_count, st_out, MM_MAX_OUTSIDE) ||
        !mh_convert_runs(static_eligible, static_eligible_count, st_elig, MM_MAX_OUTSIDE)) {
        return 0;
    }
    mm_u32 st_out_n = mh_merge_ranges(st_out, static_outside_count);
    mm_u32 st_elig_n = mh_merge_ranges(st_elig, static_eligible_count);
    if (st_out_n > 0U) {
        if (!mh_subtract_ranges(st_out, st_out_n, st_elig, st_elig_n, blocked, MH_MAX_BLOCKED, &blocked_count)) {
            return 0;
        }
    }

    const mm_u64 page_mask = MM_PAGE_SIZE - 1ULL;
    for (mm_u32 i = 0U; i < board_reserved_count; ++i) {
        mm_u64 a = board_reserved[i].start;
        mm_u64 b = board_reserved[i].end;
        if (a >= b || b > MH_U64_MAX - page_mask || blocked_count >= MH_MAX_BLOCKED) {
            return 0;
        }
        blocked[blocked_count].start = a & ~page_mask;
        blocked[blocked_count].end = (b + page_mask) & ~page_mask;
        blocked_count += 1U;
    }
    blocked_count = mh_merge_ranges(blocked, blocked_count);

    mm_u32 n = 0U;
    if (!mh_subtract_ranges(layout->outside, layout->outside_count, blocked, blocked_count, out, out_cap, &n)) {
        return 0;
    }
    if (!mh_no_board_overlap(out, n, board_reserved, board_reserved_count)) {
        return 0;
    }
    *out_count = n;
    return 1;
}

static int mh_apply_static_fallback(
    const struct muyu_mem_config *cfg,
    enum muyu_mem_decision decision,
    struct muyu_mem_selection *out)
{
    if (cfg->static_main_span == 0ULL ||
        cfg->static_main_base > MH_U64_MAX - cfg->static_main_span ||
        cfg->static_eligible_count > MM_MAX_OUTSIDE) {
        out->diag.decision = MUYU_MEM_DECISION_FAIL_FD_PLAN;
        out->diag.fail_closed = 1U;
        return 0;
    }
    if (!mh_convert_runs(cfg->static_eligible, cfg->static_eligible_count, out->eligible, MM_MAX_OUTSIDE)) {
        out->diag.decision = MUYU_MEM_DECISION_FAIL_FD_PLAN;
        out->diag.fail_closed = 1U;
        return 0;
    }
    if (cfg->board_reserved_count > 0U &&
        !mh_no_board_overlap(out->eligible, cfg->static_eligible_count,
                             cfg->board_reserved, cfg->board_reserved_count)) {
        out->diag.decision = MUYU_MEM_DECISION_FAIL_BOARD_RSV;
        out->diag.fail_closed = 1U;
        return 0;
    }
    out->use_dynamic = 0U;
    out->main_base = cfg->static_main_base;
    out->main_span = cfg->static_main_span;
    out->main_usable = cfg->static_main_usable;
    out->eligible_count = cfg->static_eligible_count;
    out->diag.decision = decision;
    out->diag.fallback_static = 1U;
    return 1;
}

int muyu_mem_select(
    const struct muyu_mem_config *cfg,
    struct mm_fd_plan *fd_plan_out,
    struct muyu_mem_selection *out)
{
    if (fd_plan_out != NULL) {
        mh_zero(fd_plan_out, sizeof(*fd_plan_out));
    }
    if (out == NULL) {
        return 0;
    }
    mh_zero(out, sizeof(*out));
    if (cfg == NULL) {
        out->diag.decision = MUYU_MEM_DECISION_FAIL_PARSE_CLOSED;
        out->diag.parse_status = MM_ERR_INVALID_ARG;
        out->diag.fail_closed = 1U;
        return 0;
    }
    if (cfg->board_reserved_count > 0U &&
        !muyu_mem_validate_board_reserved(
            cfg->board_reserved,
            cfg->board_reserved_count,
            MUYU_EXPECTED_RAMOOPS_BASE,
            MUYU_EXPECTED_RAMOOPS_SIZE,
            MUYU_EXPECTED_UEFI_FD_BASE,
            MUYU_EXPECTED_UEFI_FD_SIZE)) {
        out->diag.decision = MUYU_MEM_DECISION_FAIL_BOARD_RSV;
        out->diag.fail_closed = 1U;
        return 0;
    }

    if (!cfg->dynamic_enabled) {
        return mh_apply_static_fallback(cfg, MUYU_MEM_DECISION_FALLBACK_DISABLED, out);
    }

    if (!cfg->has_fdt || cfg->fdt == NULL || cfg->fdt_cap == 0U) {
        if (cfg->fallback_policy != MUYU_MEM_FALLBACK_NONE) {
            return mh_apply_static_fallback(cfg, MUYU_MEM_DECISION_FALLBACK_NO_FDT, out);
        }
        out->diag.decision = MUYU_MEM_DECISION_FAIL_PARSE_CLOSED;
        out->diag.parse_status = MM_ERR_HEADER_TRUNCATED;
        out->diag.fail_closed = 1U;
        return 0;
    }

    mm_size effective_fdt_cap = cfg->fdt_cap;
    if (cfg->mapped_ranges != NULL || cfg->mapped_range_count > 0U) {
        mm_u64 fdt_addr = (mm_u64)(mm_size)cfg->fdt;
        mm_size mapped_cap = muyu_mem_mapped_fdt_cap(
            fdt_addr, cfg->mapped_ranges, cfg->mapped_range_count, cfg->fdt_cap);
        if (mapped_cap == 0U) {
            out->diag.decision = MUYU_MEM_DECISION_FAIL_FDT_UNMAPPED;
            out->diag.parse_status = MM_ERR_BOUNDS;
            out->diag.fail_closed = 1U;
            mh_format_fdt_unmapped(&out->diag, fdt_addr);
            return 0;
        }
        effective_fdt_cap = mapped_cap;
    }

    enum mm_status parse_err = MM_OK;
    int parsed = mm_parse_fdt_ex(
        cfg->fdt,
        effective_fdt_cap,
        cfg->board_reserved,
        cfg->board_reserved_count,
        cfg->parse_flags,
        &out->layout,
        NULL,
        &parse_err);
    out->diag.parse_status = parse_err;

    if (!parsed) {
        if (muyu_mem_is_pre_injected_error(parse_err)) {
            out->diag.rejected_pre_injected = 1U;
            if (cfg->fallback_policy >= MUYU_MEM_FALLBACK_PRE_INJECTED) {
                return mh_apply_static_fallback(cfg, MUYU_MEM_DECISION_FALLBACK_PRE_INJECTED, out);
            }
            out->diag.decision = MUYU_MEM_DECISION_FAIL_PARSE_CLOSED;
            out->diag.fail_closed = 1U;
            return 0;
        }
        out->diag.parse_failed = 1U;
        if (!muyu_mem_is_always_fail_closed_error(parse_err) &&
            cfg->fallback_policy >= MUYU_MEM_FALLBACK_PARSE) {
            return mh_apply_static_fallback(cfg, MUYU_MEM_DECISION_FALLBACK_PARSE_FAILED, out);
        }
        out->diag.decision = MUYU_MEM_DECISION_FAIL_PARSE_CLOSED;
        out->diag.fail_closed = 1U;
        return 0;
    }

    if (out->layout.main_span == 0ULL ||
        out->layout.main_base > MH_U64_MAX - out->layout.main_span ||
        out->layout.outside_count > MM_MAX_OUTSIDE ||
        out->layout.bank_count > MM_MAX_BANKS ||
        out->layout.excluded_count > MM_MAX_EXCLUDED) {
        mh_zero(&out->layout, sizeof(out->layout));
        out->diag.decision = MUYU_MEM_DECISION_FAIL_PARSE_CLOSED;
        out->diag.parse_status = MM_ERR_U64_OVERFLOW;
        out->diag.fail_closed = 1U;
        return 0;
    }

    if (cfg->ram_region_size != 0ULL && out->layout.main_base != cfg->ram_region_base) {
        mh_zero(&out->layout, sizeof(out->layout));
        out->diag.decision = MUYU_MEM_DECISION_FAIL_RAM_MISMATCH;
        out->diag.fail_closed = 1U;
        return 0;
    }

    if (cfg->static_main_span != 0ULL && out->layout.main_span != cfg->static_main_span) {
        // Live ABL FDT parsed and validated cleanly: trust it unconditionally even if
        // compile-time static MAIN_SPAN or ADT /chosen/darwinboot-memory-size came from
        // a different SKU (8G vs 12G vs 16G). Record the mismatch for diagnostics only.
        mh_format_span_mismatch(
            &out->diag,
            out->layout.main_span,
            cfg->static_main_span,
            cfg->adt_window_size);
    }

    if (cfg->base_regions != NULL || cfg->base_count > 0U) {
        if (cfg->base_regions == NULL || cfg->base_count == 0U || fd_plan_out == NULL) {
            mh_zero(&out->layout, sizeof(out->layout));
            out->diag.decision = MUYU_MEM_DECISION_FAIL_FD_PLAN;
            out->diag.parse_status = MM_ERR_INVALID_ARG;
            out->diag.fail_closed = 1U;
            return 0;
        }
        mm_u32 max_rows = cfg->max_fd_rows ? cfg->max_fd_rows : MM_MAX_FD_ROWS;
        enum mm_status plan_err = MM_OK;
        if (!mm_build_fd_plan_ex(
                &out->layout,
                cfg->base_regions,
                cfg->base_count,
                cfg->ramoops_start,
                cfg->ramoops_end,
                max_rows,
                fd_plan_out,
                &plan_err)) {
            mh_zero(&out->layout, sizeof(out->layout));
            out->diag.decision = MUYU_MEM_DECISION_FAIL_FD_PLAN;
            out->diag.parse_status = plan_err;
            out->diag.fail_closed = 1U;
            return 0;
        }
        int saw_ramoops_row = 0;
        for (mm_u32 i = 0U; i < fd_plan_out->row_count; ++i) {
            if (mh_cstr_eq(fd_plan_out->rows[i].name, "Ramoops")) {
                saw_ramoops_row = 1;
                break;
            }
        }
        out->diag.ramoops_appended = saw_ramoops_row ? 1U : 0U;
        out->diag.ramoops_covered = saw_ramoops_row ? 0U : 1U;
        if (fd_plan_out->eligible_count > MM_MAX_OUTSIDE ||
            !mh_no_board_overlap(fd_plan_out->outside_eligible, fd_plan_out->eligible_count,
                                 cfg->board_reserved, cfg->board_reserved_count)) {
            mh_zero(fd_plan_out, sizeof(*fd_plan_out));
            mh_zero(&out->layout, sizeof(out->layout));
            out->diag.decision = MUYU_MEM_DECISION_FAIL_BOARD_RSV;
            out->diag.fail_closed = 1U;
            return 0;
        }
        for (mm_u32 i = 0U; i < fd_plan_out->eligible_count; ++i) {
            out->eligible[i] = fd_plan_out->outside_eligible[i];
        }
        out->eligible_count = fd_plan_out->eligible_count;
    } else {
        if (!muyu_mem_compute_dynamic_eligible(
                &out->layout,
                cfg->static_outside,
                cfg->static_outside_count,
                cfg->static_eligible,
                cfg->static_eligible_count,
                cfg->board_reserved,
                cfg->board_reserved_count,
                out->eligible,
                MM_MAX_OUTSIDE,
                &out->eligible_count)) {
            mh_zero(&out->layout, sizeof(out->layout));
            out->diag.decision = MUYU_MEM_DECISION_FAIL_FD_PLAN;
            out->diag.fail_closed = 1U;
            return 0;
        }
    }

    out->use_dynamic = 1U;
    out->main_base = out->layout.main_base;
    out->main_span = out->layout.main_span;
    out->main_usable = out->layout.main_usable;
    out->diag.decision = MUYU_MEM_DECISION_DYNAMIC_OK;
    out->diag.dynamic_ok = 1U;
    return 1;
}

struct mh_chosen_loc {
    int found_chosen;
    mm_size node_off;
    mm_size props_end;
    mm_u32 props_count;
};

static int mh_walk_find_chosen(
    const mm_u8 *tree,
    mm_size tlen,
    mm_size *pos,
    mm_u32 depth,
    mm_u32 parent_path,
    struct mh_chosen_loc *loc)
{
    if (depth > MUYU_ADT_MAX_DEPTH || *pos > tlen || tlen - *pos < 8U) {
        return 0;
    }
    mm_size node_off = *pos;
    mm_u32 props = mh_le32(tree + node_off);
    mm_u32 children = mh_le32(tree + node_off + 4U);
    *pos += 8U;
    if (props > (tlen - *pos) / 36U) {
        return 0;
    }
    const mm_u8 *name = NULL;
    mm_u32 name_len = 0U;
    for (mm_u32 i = 0U; i < props; ++i) {
        if (tlen - *pos < 36U || !mh_has_nul(tree + *pos, 32U)) {
            return 0;
        }
        const char *pname = (const char *)(tree + *pos);
        mm_u32 vlen = mh_le32(tree + *pos + 32U);
        *pos += 36U;
        mm_size padded = 0U;
        if (vlen > tlen - *pos || !mh_align4((mm_size)vlen, &padded) || padded > tlen - *pos) {
            return 0;
        }
        if (mh_cstr_eq(pname, "name")) {
            if (name != NULL) {
                return 0;
            }
            name = tree + *pos;
            name_len = vlen;
        }
        *pos += padded;
    }
    mm_u32 path = 3U;
    if (depth == 0U) {
        path = 0U;
    } else if (depth == 1U && parent_path == 0U && name != NULL && name_len == 7U &&
               mh_memeq(name, "chosen\0", 7U)) {
        if (loc->found_chosen) {
            return 0;
        }
        loc->found_chosen = 1;
        loc->node_off = node_off;
        loc->props_end = *pos;
        loc->props_count = props;
        path = 1U;
    }
    if (children > (tlen - *pos) / 8U) {
        return 0;
    }
    for (mm_u32 i = 0U; i < children; ++i) {
        if (!mh_walk_find_chosen(tree, tlen, pos, depth + 1U, path, loc)) {
            return 0;
        }
    }
    return 1;
}

static int mh_chosen_find_prop(
    const mm_u8 *tree,
    const struct mh_chosen_loc *loc,
    const char *key,
    mm_size *prop_off_out,
    mm_size *val_len_out,
    mm_size *pad_len_out)
{
    mm_size pos = loc->node_off + 8U;
    int found = 0;
    for (mm_u32 i = 0U; i < loc->props_count; ++i) {
        const char *pname = (const char *)(tree + pos);
        mm_size vlen = (mm_size)mh_le32(tree + pos + 32U);
        mm_size padded = 0U;
        if (!mh_align4(vlen, &padded)) {
            return -1;
        }
        if (mh_cstr_eq(pname, key)) {
            if (found) {
                return -1;
            }
            *prop_off_out = pos;
            *val_len_out = vlen;
            *pad_len_out = padded;
            found = 1;
        }
        pos += 36U + padded;
    }
    return found;
}

static int mh_set_chosen_slot(
    mm_u8 *tree,
    mm_size *tlen,
    mm_size cap,
    const struct mh_chosen_loc *loc_in,
    const char *key,
    mm_size klen,
    mm_size vlen,
    mm_size *val_off_out)
{
    mm_size new_pad = 0U;
    if (vlen > MH_U32_MAX || !mh_align4(vlen, &new_pad) ||
        new_pad > cap || cap < 36U || new_pad > cap - 36U) {
        return 0;
    }
    mm_size new_span = 36U + new_pad;
    mm_size prop_off = 0U;
    mm_size old_len = 0U;
    mm_size old_pad = 0U;
    int found = mh_chosen_find_prop(tree, loc_in, key, &prop_off, &old_len, &old_pad);
    if (found < 0) {
        return 0;
    }
    mm_size old_span = found ? (36U + old_pad) : 0U;
    mm_size insert_at = found ? prop_off : loc_in->props_end;
    if (new_span > old_span && new_span - old_span > cap - *tlen) {
        return 0;
    }
    if (new_span != old_span) {
        mh_memmove(tree + insert_at + new_span, tree + insert_at + old_span, *tlen - (insert_at + old_span));
    }
    mh_zero(tree + insert_at, new_span);
    for (mm_size i = 0U; i < klen; ++i) {
        tree[insert_at + i] = (mm_u8)key[i];
    }
    mh_put_le32(tree + insert_at + 32U, (mm_u32)vlen);
    if (!found) {
        mh_put_le32(tree + loc_in->node_off, loc_in->props_count + 1U);
    }
    *tlen = *tlen - old_span + new_span;
    if (val_off_out != NULL) {
        *val_off_out = insert_at + 36U;
    }
    return 1;
}

static mm_size mh_key_len_valid(const char *key)
{
    if (key == NULL) {
        return 0U;
    }
    mm_size klen = 0U;
    while (klen < 32U && key[klen] != '\0') {
        klen += 1U;
    }
    if (klen == 0U || klen >= 32U) {
        return 0U;
    }
    return klen;
}

int muyu_adt_set_chosen_property(
    mm_u8 *tree,
    mm_size *tlen,
    mm_size cap,
    const char *key,
    const mm_u8 *val,
    mm_size vlen)
{
    mm_size klen = mh_key_len_valid(key);
    if (tree == NULL || tlen == NULL || klen == 0U || (val == NULL && vlen > 0U)) {
        return 0;
    }
    if (*tlen < 8U || *tlen > cap || vlen > cap) {
        return 0;
    }
    struct mh_chosen_loc loc;
    mh_zero(&loc, sizeof(loc));
    mm_size pos = 0U;
    if (!mh_walk_find_chosen(tree, *tlen, &pos, 0U, 3U, &loc) || pos != *tlen || !loc.found_chosen) {
        return 0;
    }
    mm_size val_off = 0U;
    if (!mh_set_chosen_slot(tree, tlen, cap, &loc, key, klen, vlen, &val_off)) {
        return 0;
    }
    for (mm_size i = 0U; i < vlen; ++i) {
        tree[val_off + i] = val[i];
    }
    return 1;
}

enum mh_patch_kind {
    MH_PATCH_DRAM_BASE = 0,
    MH_PATCH_DRAM_SIZE,
    MH_PATCH_BANKS,
    MH_PATCH_MAIN_SPAN,
    MH_PATCH_EXCLUDED,
    MH_PATCH_OUTSIDE,
};

struct mh_patch_spec {
    const char *key;
    int required;
    enum mh_patch_kind kind;
    mm_size new_len;
    mm_size old_pad;
    mm_size new_pad;
    int present;
};

static void mh_encode_patch_value(mm_u8 *dst, enum mh_patch_kind kind, const struct mm_memory_layout *layout)
{
    switch (kind) {
    case MH_PATCH_DRAM_BASE:
        mh_put_le64(dst, layout->dram_base);
        break;
    case MH_PATCH_DRAM_SIZE:
        mh_put_le64(dst, layout->dram_size);
        break;
    case MH_PATCH_MAIN_SPAN:
        mh_put_le64(dst, layout->main_span);
        break;
    case MH_PATCH_BANKS:
        for (mm_u32 i = 0U; i < layout->bank_count; ++i) {
            mh_put_le64(dst + (mm_size)i * 16U, layout->banks[i].start);
            mh_put_le64(dst + (mm_size)i * 16U + 8U, layout->banks[i].end - layout->banks[i].start);
        }
        break;
    case MH_PATCH_EXCLUDED:
        for (mm_u32 i = 0U; i < layout->excluded_count; ++i) {
            mh_put_le64(dst + (mm_size)i * 16U, layout->excluded[i].start);
            mh_put_le64(dst + (mm_size)i * 16U + 8U, layout->excluded[i].end - layout->excluded[i].start);
        }
        break;
    case MH_PATCH_OUTSIDE:
        mh_zero(dst, MUYU_ADT_OUTSIDE_BYTES);
        for (mm_u32 i = 0U; i < layout->outside_count; ++i) {
            mh_put_le64(dst + (mm_size)i * 16U, layout->outside[i].start);
            mh_put_le64(dst + (mm_size)i * 16U + 8U, layout->outside[i].end - layout->outside[i].start);
        }
        break;
    default:
        break;
    }
}

int muyu_mem_patch_adt_chosen(
    mm_u8 *tree,
    mm_size *tlen,
    mm_size cap,
    const struct mm_memory_layout *layout,
    mm_size *outside_off_out,
    enum muyu_mem_decision *err_out)
{
    if (err_out != NULL) {
        *err_out = MUYU_MEM_DECISION_DYNAMIC_OK;
    }
    if (outside_off_out != NULL) {
        *outside_off_out = MUYU_SIZE_NONE;
    }
    if (tree == NULL || tlen == NULL || layout == NULL || *tlen < 8U || *tlen > cap) {
        if (err_out != NULL) {
            *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
        }
        return 0;
    }
    if (layout->bank_count == 0U || layout->bank_count > MM_MAX_BANKS ||
        layout->excluded_count > MM_MAX_EXCLUDED ||
        layout->outside_count > MM_MAX_OUTSIDE ||
        !mh_window_size_valid(layout->main_span)) {
        if (err_out != NULL) {
            *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
        }
        return 0;
    }
    for (mm_u32 i = 0U; i < layout->bank_count; ++i) {
        if (layout->banks[i].start >= layout->banks[i].end) {
            if (err_out != NULL) {
                *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
            }
            return 0;
        }
    }
    for (mm_u32 i = 0U; i < layout->excluded_count; ++i) {
        if (layout->excluded[i].start >= layout->excluded[i].end) {
            if (err_out != NULL) {
                *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
            }
            return 0;
        }
    }
    for (mm_u32 i = 0U; i < layout->outside_count; ++i) {
        if (layout->outside[i].start >= layout->outside[i].end) {
            if (err_out != NULL) {
                *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
            }
            return 0;
        }
    }

    struct mh_chosen_loc loc;
    mh_zero(&loc, sizeof(loc));
    mm_size pos = 0U;
    if (!mh_walk_find_chosen(tree, *tlen, &pos, 0U, 3U, &loc) || pos != *tlen || !loc.found_chosen) {
        if (err_out != NULL) {
            *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
        }
        return 0;
    }

    struct mh_patch_spec specs[6] = {
        { "dram-base",                  0, MH_PATCH_DRAM_BASE, 8U, 0U, 0U, 0 },
        { "dram-size",                  0, MH_PATCH_DRAM_SIZE, 8U, 0U, 0U, 0 },
        { "darwinboot-dram-banks",      1, MH_PATCH_BANKS,     (mm_size)layout->bank_count * 16U, 0U, 0U, 0 },
        { "darwinboot-memory-size",     1, MH_PATCH_MAIN_SPAN, 8U, 0U, 0U, 0 },
        { "darwinboot-memory-excluded", 1, MH_PATCH_EXCLUDED,  (mm_size)layout->excluded_count * 16U, 0U, 0U, 0 },
        { "darwinboot-memory-outside",  1, MH_PATCH_OUTSIDE,   MUYU_ADT_OUTSIDE_BYTES, 0U, 0U, 0 },
    };

    // Pass 1: validate presence and compute final tree length without mutating tree.
    mm_size sim_len = *tlen;
    mm_size grow_total = 0U;
    mm_size shrink_total = 0U;
    for (mm_u32 i = 0U; i < 6U; ++i) {
        mm_size prop_off = 0U;
        mm_size old_len = 0U;
        mm_size old_pad = 0U;
        int found = mh_chosen_find_prop(tree, &loc, specs[i].key, &prop_off, &old_len, &old_pad);
        if (found < 0) {
            if (err_out != NULL) {
                *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
            }
            return 0;
        }
        if (!found) {
            if (specs[i].required) {
                if (err_out != NULL) {
                    *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
                }
                return 0;
            }
            continue;
        }
        if (!mh_align4(specs[i].new_len, &specs[i].new_pad)) {
            if (err_out != NULL) {
                *err_out = MUYU_MEM_DECISION_FAIL_ADT_SPACE;
            }
            return 0;
        }
        specs[i].present = 1;
        specs[i].old_pad = old_pad;
        if (specs[i].new_pad > old_pad) {
            mm_size d = specs[i].new_pad - old_pad;
            if (d > MUYU_SIZE_NONE - grow_total) {
                if (err_out != NULL) {
                    *err_out = MUYU_MEM_DECISION_FAIL_ADT_SPACE;
                }
                return 0;
            }
            grow_total += d;
        } else {
            shrink_total += (old_pad - specs[i].new_pad);
        }
    }
    if (shrink_total > sim_len) {
        if (err_out != NULL) {
            *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
        }
        return 0;
    }
    sim_len -= shrink_total;
    if (grow_total > cap - sim_len) {
        if (err_out != NULL) {
            *err_out = MUYU_MEM_DECISION_FAIL_ADT_SPACE;
        }
        return 0;
    }

    // Pass 2: apply shrink/same-size updates before grows so intermediate size never exceeds cap.
    for (int phase = 0; phase < 2; ++phase) {
        for (mm_u32 i = 0U; i < 6U; ++i) {
            if (!specs[i].present) {
                continue;
            }
            int is_grow = (specs[i].new_pad > specs[i].old_pad);
            if ((phase == 0 && is_grow) || (phase == 1 && !is_grow)) {
                continue;
            }
            mm_size klen = mh_key_len_valid(specs[i].key);
            mm_size val_off = 0U;
            if (!mh_set_chosen_slot(tree, tlen, cap, &loc, specs[i].key, klen, specs[i].new_len, &val_off)) {
                if (err_out != NULL) {
                    *err_out = MUYU_MEM_DECISION_FAIL_ADT_SPACE;
                }
                return 0;
            }
            mh_encode_patch_value(tree + val_off, specs[i].kind, layout);
        }
    }

    // Return exact byte offset of darwinboot-memory-outside in the updated tree.
    mm_size out_prop_off = 0U;
    mm_size out_len = 0U;
    mm_size out_pad = 0U;
    if (mh_chosen_find_prop(tree, &loc, "darwinboot-memory-outside", &out_prop_off, &out_len, &out_pad) != 1 ||
        out_len != MUYU_ADT_OUTSIDE_BYTES) {
        if (err_out != NULL) {
            *err_out = MUYU_MEM_DECISION_FAIL_ADT_INVALID;
        }
        return 0;
    }
    if (outside_off_out != NULL) {
        *outside_off_out = out_prop_off + 36U;
    }
    return 1;
}

static int mh_rescan_node(
    const mm_u8 *data,
    mm_size size,
    mm_size *offset,
    mm_u32 depth,
    mm_u32 parent_path,
    struct muyu_adt_scan *scan)
{
    if (depth > MUYU_ADT_MAX_DEPTH || *offset > size || size - *offset < 8U) {
        return 0;
    }
    mm_u32 props = mh_le32(data + *offset);
    mm_u32 children = mh_le32(data + *offset + 4U);
    *offset += 8U;
    if (props > (size - *offset) / 36U) {
        return 0;
    }
    const mm_u8 *name = NULL;
    mm_u32 name_len = 0U;
    mm_size cand = MUYU_SIZE_NONE;
    mm_size trust_cand = MUYU_SIZE_NONE;
    mm_size addon_cand = MUYU_SIZE_NONE;
    mm_size policy_cand = MUYU_SIZE_NONE;
    mm_size mem_cand = MUYU_SIZE_NONE;

    for (mm_u32 i = 0U; i < props; ++i) {
        if (size - *offset < 36U || !mh_has_nul(data + *offset, 32U)) {
            return 0;
        }
        const char *key = (const char *)(data + *offset);
        mm_u32 len = mh_le32(data + *offset + 32U);
        *offset += 36U;
        if (len > size - *offset) {
            return 0;
        }
        if (mh_cstr_eq(key, "name")) {
            if (name != NULL) {
                return 0;
            }
            name = data + *offset;
            name_len = len;
        }
        if (mh_cstr_eq(key, "RAMDisk") || mh_cstr_eq(key, "PackedRAMDisk")) {
            if (mh_cstr_eq(key, "PackedRAMDisk")) {
                if (scan->keep_packed) {
                    return 0;
                }
                scan->keep_packed = 1U;
            }
            if (cand != MUYU_SIZE_NONE || len != 16U) {
                return 0;
            }
            cand = *offset;
        }
        if (mh_cstr_eq(key, "TrustCache")) {
            if (trust_cand != MUYU_SIZE_NONE || len != 16U) {
                return 0;
            }
            trust_cand = *offset;
        }
        if (mh_cstr_eq(key, "GpuAddon")) {
            if (addon_cand != MUYU_SIZE_NONE || len != 16U) {
                return 0;
            }
            addon_cand = *offset;
        }
        if (mh_cstr_eq(key, "RootPolicies")) {
            if (policy_cand != MUYU_SIZE_NONE || len != 16U) {
                return 0;
            }
            policy_cand = *offset;
        }
        if (mh_cstr_eq(key, "darwinboot-memory-size")) {
            if (mem_cand != MUYU_SIZE_NONE || len != 8U) {
                return 0;
            }
            mem_cand = *offset;
        }
        mm_size next = 0U;
        if (*offset > MUYU_SIZE_NONE - (mm_size)len || !mh_align4(*offset + (mm_size)len, &next) || next > size) {
            return 0;
        }
        *offset = next;
    }

    mm_u32 path = 3U;
    if (depth == 0U) {
        path = 0U;
    } else if (depth == 1U && parent_path == 0U && name != NULL && name_len == 7U &&
               mh_memeq(name, "chosen\0", 7U)) {
        path = 1U;
    } else if (depth == 2U && parent_path == 1U && name != NULL && name_len == 11U &&
               mh_memeq(name, "memory-map\0", 11U)) {
        path = 2U;
    }

    if (path == 2U && cand != MUYU_SIZE_NONE) {
        if (scan->ramdisk_off != MUYU_SIZE_NONE) {
            return 0;
        }
        scan->ramdisk_off = cand;
    }
    if (path == 2U && trust_cand != MUYU_SIZE_NONE) {
        if (scan->trust_off != MUYU_SIZE_NONE) {
            return 0;
        }
        scan->trust_off = trust_cand;
    }
    if (path == 2U && addon_cand != MUYU_SIZE_NONE) {
        if (scan->addon_off != MUYU_SIZE_NONE) {
            return 0;
        }
        scan->addon_off = addon_cand;
    }
    if (policy_cand != MUYU_SIZE_NONE) {
        if (path != 2U || scan->policy_off != MUYU_SIZE_NONE) {
            return 0;
        }
        scan->policy_off = policy_cand;
    }
    if (mem_cand != MUYU_SIZE_NONE) {
        if (path != 1U || scan->window_size != 0ULL) {
            return 0;
        }
        scan->window_size = mh_le64(data + mem_cand);
        if (!mh_window_size_valid(scan->window_size)) {
            return 0;
        }
    }
    if (children > (size - *offset) / 8U) {
        return 0;
    }
    for (mm_u32 i = 0U; i < children; ++i) {
        if (!mh_rescan_node(data, size, offset, depth + 1U, path, scan)) {
            return 0;
        }
    }
    return 1;
}

int muyu_mem_rescan_adt(
    const mm_u8 *tree,
    mm_size tree_bytes,
    struct muyu_adt_scan *scan_out)
{
    if (tree == NULL || scan_out == NULL) {
        return 0;
    }
    scan_out->ramdisk_off = MUYU_SIZE_NONE;
    scan_out->trust_off = MUYU_SIZE_NONE;
    scan_out->addon_off = MUYU_SIZE_NONE;
    scan_out->policy_off = MUYU_SIZE_NONE;
    scan_out->window_size = 0ULL;
    scan_out->keep_packed = 0U;
    mm_size offset = 0U;
    return mh_rescan_node(tree, tree_bytes, &offset, 0U, 3U, scan_out) && offset == tree_bytes;
}

static int mh_ranges_overlap(mm_u64 a, mm_u64 a_size, mm_u64 b, mm_u64 b_size)
{
    if (a_size == 0ULL || b_size == 0ULL) {
        return 0;
    }
    if (a_size > (~(mm_u64)0) - a || b_size > (~(mm_u64)0) - b) {
        return 1;
    }
    return a < b + b_size && b < a + a_size;
}

static int mh_overlaps_any(mm_u64 base, mm_u64 size, const struct mm_range *ranges, mm_u32 count)
{
    if (ranges == NULL) {
        return 0;
    }
    for (mm_u32 j = 0U; j < count; ++j) {
        const mm_u64 rbase = ranges[j].start;
        const mm_u64 rsize = (ranges[j].end > rbase) ? (ranges[j].end - rbase) : 0ULL;
        if (mh_ranges_overlap(base, size, rbase, rsize)) {
            return 1;
        }
    }
    return 0;
}

int muyu_mem_emit_extra_ram_checked(
    mm_u8 *tree,
    mm_size *tlen,
    mm_size cap,
    mm_u64 xnu_base,
    mm_u64 xnu_size,
    const struct mm_range *board_reserved,
    mm_u32 board_reserved_count,
    const struct mm_range *probed_reserved,
    mm_u32 probed_reserved_count,
    mm_u32 *emitted_out)
{
    // Verified 12 GB muyu 2 MiB-aligned pools matching drivers/soc/gpu/include/PianoExtraRam.h kAllowed[].
    // Region0: 13 runs = 716 MiB (358 slabs); Region1: 3 runs = 914 MiB (457 slabs); total = 1,630 MiB.
    struct extra_ram_entry {
        mm_u64 base;
        mm_u64 size;
        mm_u32 bank;
        mm_u32 use;
    };
    static const struct extra_ram_entry kMuyuExtraRam[] = {
        { 0x081800000ULL, 0x00200000ULL, 0U, 0U }, // r0-low-a (2 MiB, any)
        { 0x082000000ULL, 0x00400000ULL, 0U, 0U }, // r0-low-b (4 MiB, any)
        { 0x084800000ULL, 0x00200000ULL, 0U, 0U }, // r0-low-c (2 MiB, any)
        { 0x084c00000ULL, 0x01e00000ULL, 0U, 0U }, // r0-low-d (30 MiB, any)
        { 0x08a200000ULL, 0x0e600000ULL, 0U, 3U }, // r0-mpss (230 MiB, video)
        { 0x09ae00000ULL, 0x00400000ULL, 0U, 0U }, // r0-cdsp-gap (4 MiB, any)
        { 0x09bc00000ULL, 0x01800000ULL, 0U, 2U }, // r0-wpss (24 MiB, dsp)
        { 0x0a1a00000ULL, 0x05600000ULL, 0U, 3U }, // r0-pre-ramoops (86 MiB, video)
        { 0x0d3a00000ULL, 0x04600000ULL, 0U, 0U }, // r0-post-dxe (70 MiB, any)
        { 0x0e3600000ULL, 0x00200000ULL, 0U, 0U }, // r0-pre-splash (2 MiB, any)
        { 0x0e6600000ULL, 0x0d200000ULL, 0U, 0U }, // r0-post-splash (210 MiB, any)
        { 0x0fc800000ULL, 0x03000000ULL, 0U, 0U }, // r0-post-vm (48 MiB, any)
        { 0x0ffc00000ULL, 0x00400000ULL, 0U, 0U }, // r0-top (4 MiB, any)
        { 0x880000000ULL, 0x2f800000ULL, 1U, 1U }, // region1-a (760 MiB, gpu)
        { 0x8b0000000ULL, 0x07e00000ULL, 1U, 1U }, // region1-b (126 MiB, gpu)
        { 0x8b8200000ULL, 0x01c00000ULL, 1U, 1U }, // region1-c (28 MiB, gpu)
    };

    if (emitted_out != NULL) {
        *emitted_out = 0U;
    }
    if (tree == NULL || tlen == NULL) {
        return 0;
    }

    mm_u8 buf[MUYU_EXTRA_RAM_MAX_RUNS * MUYU_EXTRA_RAM_RECORD_BYTES];
    mm_u32 count = 0U;
    const mm_u32 total = (mm_u32)(sizeof(kMuyuExtraRam) / sizeof(kMuyuExtraRam[0]));
    for (mm_u32 i = 0U; i < total && count < MUYU_EXTRA_RAM_MAX_RUNS; ++i) {
        const struct extra_ram_entry *e = &kMuyuExtraRam[i];
        if (mh_ranges_overlap(e->base, e->size, xnu_base, xnu_size)) {
            continue;
        }
        if (mh_overlaps_any(e->base, e->size, board_reserved, board_reserved_count) ||
            mh_overlaps_any(e->base, e->size, probed_reserved, probed_reserved_count)) {
            continue;
        }
        mm_u8 *rec = buf + (mm_size)count * MUYU_EXTRA_RAM_RECORD_BYTES;
        mh_put_le64(rec + 0U, e->base);
        mh_put_le64(rec + 8U, e->size);
        mh_put_le32(rec + 16U, e->bank);
        mh_put_le32(rec + 20U, e->use);
        count++;
    }

    if (count == 0U) {
        return 0;
    }
    if (!muyu_adt_set_chosen_property(tree, tlen, cap, "piano-extra-ram",
                                      buf, (mm_size)count * MUYU_EXTRA_RAM_RECORD_BYTES)) {
        return 0;
    }
    if (emitted_out != NULL) {
        *emitted_out = count;
    }
    return 1;
}

int muyu_mem_emit_extra_ram(
    mm_u8 *tree,
    mm_size *tlen,
    mm_size cap,
    mm_u64 xnu_base,
    mm_u64 xnu_size,
    const struct mm_range *board_reserved,
    mm_u32 board_reserved_count,
    mm_u32 *emitted_out)
{
    return muyu_mem_emit_extra_ram_checked(
        tree, tlen, cap, xnu_base, xnu_size,
        board_reserved, board_reserved_count, NULL, 0U, emitted_out);
}

static int mh_is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

int muyu_mem_boot_arg_enabled(const char *boot_args, const char *key)
{
    if (boot_args == NULL || key == NULL || key[0] == '\0') {
        return 0;
    }
    mm_size klen = 0U;
    while (key[klen] != '\0') {
        klen += 1U;
    }
    int enabled = 0;
    const char *p = boot_args;
    while (*p != '\0') {
        while (*p != '\0' && mh_is_ws(*p)) {
            p += 1;
        }
        if (*p == '\0') {
            break;
        }
        const char *tok = p;
        while (*p != '\0' && !mh_is_ws(*p)) {
            p += 1;
        }
        mm_size tlen = (mm_size)(p - tok);
        if (tlen >= klen && mh_memeq(tok, key, klen)) {
            if (tlen == klen) {
                enabled = 0;
            } else if (tok[klen] == '=') {
                enabled = (tlen == klen + 2U && tok[klen + 1U] == '1') ? 1 : 0;
            }
        }
    }
    return enabled;
}

static int mh_is_pow2_u64(mm_u64 v)
{
    return v != 0ULL && (v & (v - 1ULL)) == 0ULL;
}

static int mh_align_up_u64(mm_u64 v, mm_u64 align, mm_u64 *out)
{
    if (!mh_is_pow2_u64(align)) {
        return 0;
    }
    mm_u64 mask = align - 1ULL;
    if (v > MH_U64_MAX - mask) {
        return 0;
    }
    *out = (v + mask) & ~mask;
    return 1;
}

static int mh_align_inward_range(mm_u64 start, mm_u64 end, mm_u64 align, struct mm_range *out)
{
    if (start >= end || !mh_align_up_u64(start, align, &start)) {
        return 0;
    }
    end &= ~(align - 1ULL);
    if (start >= end) {
        return 0;
    }
    out->start = start;
    out->end = end;
    return 1;
}

static int mh_add_hole(
    struct mm_range *holes,
    mm_u32 cap,
    mm_u32 *count,
    mm_u64 start,
    mm_u64 end)
{
    if (start >= end) {
        return 1;
    }
    if (*count >= cap) {
        return 0;
    }
    holes[*count].start = start;
    holes[*count].end = end;
    *count += 1U;
    return 1;
}

// Verified SM8635 muyu live FDT unused PIL candidates (macOS does not boot CDSP or Camera DSP).
static const struct mm_range kMuyuUnusedPil[] = {
    { 0x99900000ULL, 0x9ad00000ULL }, // cdsp_region@99900000 (20 MiB)
    { 0x9ad00000ULL, 0x9ad80000ULL }, // q6_cdsp_dtb_region@9ad00000 (512 KiB)
    { 0x9b300000ULL, 0x9bb00000ULL }, // camera_region@9b300000 (8 MiB)
};

// Hard immutable exclusion list that must never be reclaimed regardless of caller input.
static const struct mm_range kMuyuForbiddenReclaim[] = {
    { 0x80000000ULL, 0x80e00000ULL }, // gunyah-hyp@80000000
    { 0x8bc00000ULL, 0x98900000ULL }, // mpss_region@8bc00000
    { 0x9899c000ULL, 0x9919c000ULL }, // video_region@9899c000 (Iris VPU)
    { MUYU_CVP_MAILBOX_REGION_BASE, MUYU_CVP_MAILBOX_REGION_END }, // cvp_region@9919c000 (Stage 0 mailbox page 0!)
    { 0x9bb00000ULL, 0x9d400000ULL }, // wpss_region@9bb00000 (Wi-Fi)
    { 0x9d400000ULL, 0xa1900000ULL }, // adspslpi_region@9d400000 (ADSP/SLPI)
    { 0xa1900000ULL, 0xa1980000ULL }, // q6_adsp_dtb_region@a1900000
    { 0xa6400000ULL, 0xa7000000ULL }, // wlan_msa_region@a6400000
    { 0xa7000000ULL, 0xa7100000ULL }, // ramoops@a7000000
    { 0xa7100000ULL, 0xa7400000ULL }, // uefi-fd@a7100000
    { 0xff800000ULL, 0xffb80000ULL }, // llcc-lpi@ff800000
};

int muyu_mem_compute_reclaim_ranges(
    const struct muyu_reclaim_config *cfg,
    struct mm_range *out,
    mm_u32 out_cap,
    mm_u32 *out_count,
    struct muyu_reclaim_stats *stats_out)
{
    if (out_count != NULL) {
        *out_count = 0U;
    }
    if (stats_out != NULL) {
        mh_zero(stats_out, sizeof(*stats_out));
    }
    if (cfg == NULL || out == NULL || out_count == NULL) {
        return 0;
    }
    if (!cfg->enable_splash_tail && !cfg->enable_unused_pil) {
        return 1;
    }
    if (cfg->board_reserved_count > MH_MAX_BOARD_RSV ||
        (cfg->board_reserved_count > 0U && cfg->board_reserved == NULL) ||
        cfg->extra_excluded_count > MH_MAX_BOARD_RSV ||
        (cfg->extra_excluded_count > 0U && cfg->extra_excluded == NULL)) {
        return 0;
    }

    mm_u64 splash_base = cfg->splash_base ? cfg->splash_base : MUYU_SPLASH_BASE;
    mm_u64 splash_end = cfg->splash_end ? cfg->splash_end : MUYU_SPLASH_END;
    mm_u64 guard_align = cfg->guard_align ? cfg->guard_align : MUYU_SPLASH_GUARD_ALIGN;
    if (splash_base >= splash_end || splash_end > MM_LOW_LIMIT ||
        !mh_is_pow2_u64(guard_align) || guard_align < MM_PAGE_SIZE) {
        if (stats_out != NULL) {
            stats_out->rejected_overflow += 1U;
        }
        return 0;
    }
    if (cfg->main_span > 0ULL && cfg->main_base > MH_U64_MAX - cfg->main_span) {
        if (stats_out != NULL) {
            stats_out->rejected_overflow += 1U;
        }
        return 0;
    }

    enum { MH_MAX_RECLAIM_HOLES = 160U };
    struct mm_range holes[MH_MAX_RECLAIM_HOLES];
    mm_u32 hole_count = 0U;
    const mm_u32 forb_n = (mm_u32)(sizeof(kMuyuForbiddenReclaim) / sizeof(kMuyuForbiddenReclaim[0]));
    for (mm_u32 i = 0U; i < forb_n; ++i) {
        if (!mh_add_hole(holes, MH_MAX_RECLAIM_HOLES, &hole_count,
                         kMuyuForbiddenReclaim[i].start, kMuyuForbiddenReclaim[i].end)) {
            return 0;
        }
    }
    if (cfg->main_span > 0ULL) {
        if (!mh_add_hole(holes, MH_MAX_RECLAIM_HOLES, &hole_count,
                         cfg->main_base, cfg->main_base + cfg->main_span)) {
            return 0;
        }
    }
    for (mm_u32 i = 0U; i < cfg->board_reserved_count; ++i) {
        mm_u64 a = cfg->board_reserved[i].start;
        mm_u64 b = cfg->board_reserved[i].end;
        if (a >= b) {
            return 0;
        }
        // Keep non-splash board reservations hard-excluded; splash active guard is added below.
        if (a == splash_base && b == splash_end) {
            continue;
        }
        if (!mh_add_hole(holes, MH_MAX_RECLAIM_HOLES, &hole_count, a, b)) {
            return 0;
        }
    }
    for (mm_u32 i = 0U; i < cfg->extra_excluded_count; ++i) {
        mm_u64 a = cfg->extra_excluded[i].start;
        mm_u64 b = cfg->extra_excluded[i].end;
        if (a >= b) {
            return 0;
        }
        if (!mh_add_hole(holes, MH_MAX_RECLAIM_HOLES, &hole_count, a, b)) {
            return 0;
        }
    }

    struct mm_range splash_cand[1];
    mm_u32 splash_cand_count = 0U;
    if (cfg->enable_splash_tail) {
        if (cfg->video_base == 0ULL || cfg->video_bytes == 0ULL ||
            cfg->video_base > MH_U64_MAX - cfg->video_bytes) {
            if (stats_out != NULL) {
                stats_out->rejected_overflow += 1U;
            }
            return 0;
        }
        mm_u64 video_end = cfg->video_base + cfg->video_bytes;
        mm_u64 guard_end = 0ULL;
        if (!mh_align_up_u64(video_end, guard_align, &guard_end)) {
            if (stats_out != NULL) {
                stats_out->rejected_overflow += 1U;
            }
            return 0;
        }
        // Active framebuffer must reside inside splash_region before reclaiming its tail.
        if (cfg->video_base < splash_base || cfg->video_base >= splash_end) {
            if (stats_out != NULL) {
                stats_out->rejected_forbidden += 1U;
            }
        } else {
            if (!mh_add_hole(holes, MH_MAX_RECLAIM_HOLES, &hole_count, splash_base, guard_end)) {
                return 0;
            }
            if (guard_end < splash_end) {
                struct mm_range aligned;
                if (mh_align_inward_range(guard_end, splash_end, MUYU_RECLAIM_PAGE_ALIGN, &aligned)) {
                    splash_cand[0] = aligned;
                    splash_cand_count = 1U;
                }
            }
        }
    }

    hole_count = mh_merge_ranges(holes, hole_count);

    struct mm_range combined[MUYU_MAX_RECLAIM_RANGES];
    mm_u32 combined_count = 0U;

    if (splash_cand_count > 0U) {
        struct mm_range trimmed[MUYU_MAX_RECLAIM_RANGES];
        mm_u32 trimmed_count = 0U;
        if (!mh_subtract_ranges(splash_cand, 1U, holes, hole_count,
                                trimmed, MUYU_MAX_RECLAIM_RANGES, &trimmed_count)) {
            return 0;
        }
        for (mm_u32 i = 0U; i < trimmed_count; ++i) {
            struct mm_range aligned;
            if (!mh_align_inward_range(trimmed[i].start, trimmed[i].end, MUYU_RECLAIM_PAGE_ALIGN, &aligned)) {
                continue;
            }
            if (combined_count >= MUYU_MAX_RECLAIM_RANGES) {
                return 0;
            }
            combined[combined_count++] = aligned;
            if (stats_out != NULL) {
                stats_out->splash_tail_ranges += 1U;
                stats_out->splash_tail_bytes += (aligned.end - aligned.start);
            }
        }
    }

    if (cfg->enable_unused_pil) {
        enum { MH_UNUSED_PIL_COUNT = (int)(sizeof(kMuyuUnusedPil) / sizeof(kMuyuUnusedPil[0])) };
        struct mm_range pil_in[MH_UNUSED_PIL_COUNT];
        for (mm_u32 i = 0U; i < (mm_u32)MH_UNUSED_PIL_COUNT; ++i) {
            pil_in[i] = kMuyuUnusedPil[i];
        }
        mm_u32 pil_merged = mh_merge_ranges(pil_in, (mm_u32)MH_UNUSED_PIL_COUNT);
        struct mm_range trimmed[MUYU_MAX_RECLAIM_RANGES];
        mm_u32 trimmed_count = 0U;
        if (!mh_subtract_ranges(pil_in, pil_merged, holes, hole_count,
                                trimmed, MUYU_MAX_RECLAIM_RANGES, &trimmed_count)) {
            return 0;
        }
        for (mm_u32 i = 0U; i < trimmed_count; ++i) {
            struct mm_range aligned;
            if (!mh_align_inward_range(trimmed[i].start, trimmed[i].end, MUYU_RECLAIM_PAGE_ALIGN, &aligned)) {
                continue;
            }
            if (combined_count >= MUYU_MAX_RECLAIM_RANGES) {
                return 0;
            }
            combined[combined_count++] = aligned;
            if (stats_out != NULL) {
                stats_out->unused_pil_ranges += 1U;
                stats_out->unused_pil_bytes += (aligned.end - aligned.start);
            }
        }
    }

    combined_count = mh_merge_ranges(combined, combined_count);
    // Final belt-and-suspenders check: never emit anything overlapping cvp_region or outside low 4 GiB.
    for (mm_u32 i = 0U; i < combined_count; ++i) {
        mm_u64 a = combined[i].start;
        mm_u64 b = combined[i].end;
        if (a >= b || b > MM_LOW_LIMIT ||
            (a < MUYU_CVP_MAILBOX_REGION_END && MUYU_CVP_MAILBOX_REGION_BASE < b)) {
            if (stats_out != NULL) {
                stats_out->rejected_forbidden += 1U;
            }
            return 0;
        }
    }
    if (combined_count > out_cap) {
        return 0;
    }
    for (mm_u32 i = 0U; i < combined_count; ++i) {
        out[i] = combined[i];
    }
    *out_count = combined_count;
    return 1;
}

int muyu_mem_append_reclaim_eligible(
    struct mm_range *eligible,
    mm_u32 eligible_cap,
    mm_u32 *eligible_count,
    const struct mm_range *reclaim,
    mm_u32 reclaim_count)
{
    if (eligible == NULL || eligible_count == NULL || eligible_cap > MM_MAX_OUTSIDE) {
        return 0;
    }
    if (reclaim_count == 0U) {
        return 1;
    }
    if (reclaim == NULL || *eligible_count > eligible_cap) {
        return 0;
    }
    struct mm_range tmp[MM_MAX_OUTSIDE];
    mm_u32 n = 0U;
    for (mm_u32 i = 0U; i < *eligible_count; ++i) {
        if (eligible[i].start >= eligible[i].end || eligible[i].end > MM_LOW_LIMIT || n >= MM_MAX_OUTSIDE) {
            return 0;
        }
        tmp[n++] = eligible[i];
    }
    for (mm_u32 i = 0U; i < reclaim_count; ++i) {
        if (reclaim[i].start >= reclaim[i].end || reclaim[i].end > MM_LOW_LIMIT || n >= MM_MAX_OUTSIDE) {
            return 0;
        }
        if (reclaim[i].start < MUYU_CVP_MAILBOX_REGION_END &&
            MUYU_CVP_MAILBOX_REGION_BASE < reclaim[i].end) {
            return 0;
        }
        tmp[n++] = reclaim[i];
    }
    n = mh_merge_ranges(tmp, n);
    if (n > eligible_cap) {
        return 0;
    }
    for (mm_u32 i = 0U; i < n; ++i) {
        eligible[i] = tmp[i];
    }
    *eligible_count = n;
    return 1;
}
