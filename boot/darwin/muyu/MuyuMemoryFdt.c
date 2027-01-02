// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding SM8635 (muyu) dynamic FDT memory-map parser and FD layout planner.
#include "MuyuMemoryFdt.h"

#ifndef NULL
#define NULL ((void *)0)
#endif
#define MM_U64_MAX (~(mm_u64)0ULL)

#define MM_FDT_HEADER_SIZE 40U
#define MM_FDT_MAGIC       0xD00DFEEDU
#define MM_FDT_BEGIN_NODE  1U
#define MM_FDT_END_NODE    2U
#define MM_FDT_PROP        3U
#define MM_FDT_NOP         4U
#define MM_FDT_END         9U

enum mm_node_role {
    MM_ROLE_ROOT = 0,
    MM_ROLE_DDR,
    MM_ROLE_RESV_DIR,
    MM_ROLE_TOP_CHILD,
    MM_ROLE_RESV_CHILD,
    MM_ROLE_OTHER,
};

struct mm_prop_ref {
    const mm_u8 *ptr;
    mm_u32 len;
    mm_u8 present;
};

struct mm_ddr_prop {
    const char *key;
    mm_size key_len;
    const mm_u8 *val;
    mm_u32 val_len;
};

struct mm_cell_frame {
    struct mm_prop_ref addr_cells;
    struct mm_prop_ref size_cells;
};

struct mm_top_frame {
    struct mm_prop_ref status;
    struct mm_prop_ref device_type;
    struct mm_prop_ref reg;
};

struct mm_resv_frame {
    struct mm_prop_ref status;
    struct mm_prop_ref reg;
    struct mm_prop_ref size_prop;
    mm_u8 has_no_map;
    mm_u8 has_reusable;
};

struct mm_parse_state {
    struct mm_range hlos[MM_MAX_TEMP];
    mm_u32 hlos_count;
    struct mm_range memreserve[MM_MAX_TEMP];
    mm_u32 memreserve_count;
    struct mm_range flat_static[MM_MAX_TEMP];
    mm_u32 flat_static_count;
    struct mm_range held[MM_MAX_HELD];
    mm_u32 held_count;
    struct mm_ddr_prop ddr_props[MM_MAX_DDR_PROPS];
    mm_u32 ddr_prop_count;
    struct mm_cell_frame root;
    struct mm_cell_frame resv_dir;
    struct mm_top_frame top_child;
    struct mm_resv_frame resv_child;
    mm_u8 role_stack[MM_MAX_DEPTH_TRACK];
};

struct mm_fd_scratch {
    struct mm_range covered[MM_MAX_TEMP];
    mm_u32 covered_count;
    struct mm_range fixed[MM_MAX_TEMP];
    mm_u32 fixed_count;
    struct mm_range ddr_sorted[MM_MAX_FD_ROWS];
    mm_u32 ddr_count;
};

static void mm_zero(void *dst, mm_size bytes)
{
    mm_u8 *p = (mm_u8 *)dst;
    for (mm_size i = 0; i < bytes; ++i) {
        p[i] = 0U;
    }
}

static int mm_memeq(const void *a, const void *b, mm_size n)
{
    const mm_u8 *pa = (const mm_u8 *)a;
    const mm_u8 *pb = (const mm_u8 *)b;
    for (mm_size i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) {
            return 0;
        }
    }
    return 1;
}

static int mm_cstr_eq(const char *a, mm_size a_len, const char *lit, mm_size lit_len)
{
    return a_len == lit_len && mm_memeq(a, lit, lit_len);
}

static mm_u32 mm_be32(const mm_u8 *p)
{
    return ((mm_u32)p[0] << 24) |
           ((mm_u32)p[1] << 16) |
           ((mm_u32)p[2] << 8) |
           (mm_u32)p[3];
}

static mm_u64 mm_be64(const mm_u8 *p)
{
    return ((mm_u64)mm_be32(p) << 32) | (mm_u64)mm_be32(p + 4);
}

static int mm_fail(enum mm_status status, enum mm_status *err_out)
{
    if (err_out != NULL) {
        *err_out = status;
    }
    return 0;
}

static int mm_range_less(struct mm_range a, struct mm_range b)
{
    if (a.start != b.start) {
        return a.start < b.start;
    }
    return a.end < b.end;
}

static void mm_swap_range(struct mm_range *a, struct mm_range *b)
{
    struct mm_range tmp = *a;
    *a = *b;
    *b = tmp;
}

// Iterative in-place heapsort: O(n log n) worst case, O(1) extra stack.
static void mm_sort_ranges(struct mm_range *arr, mm_u32 count)
{
    if (count < 2U) {
        return;
    }
    for (mm_u32 start = count / 2U; start > 0U; --start) {
        mm_u32 root = start - 1U;
        for (;;) {
            mm_u32 child = root * 2U + 1U;
            if (child >= count) {
                break;
            }
            if (child + 1U < count && mm_range_less(arr[child], arr[child + 1U])) {
                child += 1U;
            }
            if (!mm_range_less(arr[root], arr[child])) {
                break;
            }
            mm_swap_range(&arr[root], &arr[child]);
            root = child;
        }
    }
    for (mm_u32 end = count; end > 1U; --end) {
        mm_u32 last = end - 1U;
        mm_swap_range(&arr[0], &arr[last]);
        mm_u32 root = 0U;
        for (;;) {
            mm_u32 child = root * 2U + 1U;
            if (child >= last) {
                break;
            }
            if (child + 1U < last && mm_range_less(arr[child], arr[child + 1U])) {
                child += 1U;
            }
            if (!mm_range_less(arr[root], arr[child])) {
                break;
            }
            mm_swap_range(&arr[root], &arr[child]);
            root = child;
        }
    }
}

static mm_u32 mm_merge_in_place(struct mm_range *arr, mm_u32 count)
{
    if (count == 0U) {
        return 0U;
    }
    mm_sort_ranges(arr, count);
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

static int mm_subtract_sorted(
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

static int mm_ranges_contained(
    const struct mm_range *inner,
    mm_u32 inner_count,
    const struct mm_range *outer_merged,
    mm_u32 outer_count)
{
    mm_u32 j = 0U;
    for (mm_u32 i = 0U; i < inner_count; ++i) {
        mm_u64 a = inner[i].start;
        mm_u64 b = inner[i].end;
        while (j < outer_count && outer_merged[j].end <= a) {
            j += 1U;
        }
        if (j >= outer_count || outer_merged[j].start > a || outer_merged[j].end < b) {
            return 0;
        }
    }
    return 1;
}

static int mm_read_ascii_cstr(
    const mm_u8 *buf,
    mm_size start,
    mm_size limit,
    const char **str_out,
    mm_size *len_out,
    mm_size *next_out)
{
    if (start >= limit) {
        return 0;
    }
    for (mm_size p = start; p < limit; ++p) {
        mm_u8 ch = buf[p];
        if (ch == 0U) {
            *str_out = (const char *)(buf + start);
            *len_out = p - start;
            *next_out = p + 1U;
            return 1;
        }
        if (ch > 0x7FU) {
            return 0;
        }
    }
    return 0;
}

static int mm_status_is_okay(const mm_u8 *data, mm_u32 len)
{
    while (len > 0U && data[len - 1U] == 0U) {
        len -= 1U;
    }
    if (len == 2U && data[0] == 'o' && data[1] == 'k') {
        return 1;
    }
    if (len == 4U && data[0] == 'o' && data[1] == 'k' && data[2] == 'a' && data[3] == 'y') {
        return 1;
    }
    return 0;
}

static int mm_is_region_prop_name(const char *name, mm_size len)
{
    if (len < 7U || !mm_memeq(name, "region", 6U)) {
        return 0;
    }
    for (mm_size i = 6U; i < len; ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return 0;
        }
    }
    return 1;
}

static int mm_parse_cell_eq2(const struct mm_prop_ref *prop)
{
    return prop->present && prop->len == 4U && mm_be32(prop->ptr) == 2U;
}

static int mm_parse_reg_pairs(
    const mm_u8 *data,
    mm_u32 len,
    struct mm_range *out,
    mm_u32 out_cap,
    mm_u32 *out_count,
    mm_u32 *zero_count,
    enum mm_status cap_err,
    enum mm_status *err_out)
{
    if ((len % 16U) != 0U) {
        return mm_fail(MM_ERR_REG_MISALIGNED, err_out);
    }
    for (mm_u32 off = 0U; off < len; off += 16U) {
        mm_u64 a = mm_be64(data + off);
        mm_u64 n = mm_be64(data + off + 8U);
        if (a > MM_U64_MAX - n) {
            return mm_fail(MM_ERR_U64_OVERFLOW, err_out);
        }
        if (n == 0U) {
            *zero_count += 1U;
            continue;
        }
        if (*out_count >= out_cap) {
            return mm_fail(cap_err, err_out);
        }
        out[*out_count].start = a;
        out[*out_count].end = a + n;
        *out_count += 1U;
    }
    return 1;
}

static int mm_record_ddr_prop(
    struct mm_parse_state *st,
    const char *key,
    mm_size key_len,
    const mm_u8 *val,
    mm_u32 val_len,
    enum mm_status *err_out)
{
    for (mm_u32 i = 0U; i < st->ddr_prop_count; ++i) {
        if (mm_cstr_eq(st->ddr_props[i].key, st->ddr_props[i].key_len, key, key_len)) {
            st->ddr_props[i].val = val;
            st->ddr_props[i].val_len = val_len;
            return 1;
        }
    }
    if (st->ddr_prop_count >= MM_MAX_DDR_PROPS) {
        return mm_fail(MM_ERR_CAP_BANKS, err_out);
    }
    st->ddr_props[st->ddr_prop_count].key = key;
    st->ddr_props[st->ddr_prop_count].key_len = key_len;
    st->ddr_props[st->ddr_prop_count].val = val;
    st->ddr_props[st->ddr_prop_count].val_len = val_len;
    st->ddr_prop_count += 1U;
    return 1;
}

static void mm_set_prop_ref(struct mm_prop_ref *ref, const mm_u8 *val, mm_u32 len)
{
    ref->ptr = val;
    ref->len = len;
    ref->present = 1U;
}

static int mm_dispatch_prop(
    struct mm_parse_state *st,
    enum mm_node_role role,
    const char *key,
    mm_size key_len,
    const mm_u8 *val,
    mm_u32 val_len,
    enum mm_status *err_out)
{
    switch (role) {
    case MM_ROLE_ROOT:
        if (mm_cstr_eq(key, key_len, "#address-cells", 14U)) {
            mm_set_prop_ref(&st->root.addr_cells, val, val_len);
        } else if (mm_cstr_eq(key, key_len, "#size-cells", 11U)) {
            mm_set_prop_ref(&st->root.size_cells, val, val_len);
        }
        return 1;
    case MM_ROLE_RESV_DIR:
        if (mm_cstr_eq(key, key_len, "#address-cells", 14U)) {
            mm_set_prop_ref(&st->resv_dir.addr_cells, val, val_len);
        } else if (mm_cstr_eq(key, key_len, "#size-cells", 11U)) {
            mm_set_prop_ref(&st->resv_dir.size_cells, val, val_len);
        }
        return 1;
    case MM_ROLE_DDR:
        if (mm_is_region_prop_name(key, key_len)) {
            return mm_record_ddr_prop(st, key, key_len, val, val_len, err_out);
        }
        return 1;
    case MM_ROLE_TOP_CHILD:
        if (mm_cstr_eq(key, key_len, "status", 6U)) {
            mm_set_prop_ref(&st->top_child.status, val, val_len);
        } else if (mm_cstr_eq(key, key_len, "device_type", 11U)) {
            mm_set_prop_ref(&st->top_child.device_type, val, val_len);
        } else if (mm_cstr_eq(key, key_len, "reg", 3U)) {
            mm_set_prop_ref(&st->top_child.reg, val, val_len);
        }
        return 1;
    case MM_ROLE_RESV_CHILD:
        if (mm_cstr_eq(key, key_len, "status", 6U)) {
            mm_set_prop_ref(&st->resv_child.status, val, val_len);
        } else if (mm_cstr_eq(key, key_len, "no-map", 6U)) {
            st->resv_child.has_no_map = 1U;
        } else if (mm_cstr_eq(key, key_len, "reusable", 8U)) {
            st->resv_child.has_reusable = 1U;
        } else if (mm_cstr_eq(key, key_len, "reg", 3U)) {
            mm_set_prop_ref(&st->resv_child.reg, val, val_len);
        } else if (mm_cstr_eq(key, key_len, "size", 4U)) {
            mm_set_prop_ref(&st->resv_child.size_prop, val, val_len);
        }
        return 1;
    case MM_ROLE_OTHER:
    default:
        return 1;
    }
}

static int mm_finish_node(
    struct mm_parse_state *st,
    enum mm_node_role role,
    struct mm_memory_layout *out,
    struct mm_parse_info *info,
    int *seen_root,
    int *seen_resv,
    enum mm_status *err_out)
{
    switch (role) {
    case MM_ROLE_ROOT:
        if (!mm_parse_cell_eq2(&st->root.addr_cells) ||
            !mm_parse_cell_eq2(&st->root.size_cells)) {
            return mm_fail(MM_ERR_BAD_CELLS, err_out);
        }
        *seen_root = 1;
        return 1;
    case MM_ROLE_RESV_DIR:
        if (!mm_parse_cell_eq2(&st->resv_dir.addr_cells) ||
            !mm_parse_cell_eq2(&st->resv_dir.size_cells)) {
            return mm_fail(MM_ERR_BAD_CELLS, err_out);
        }
        *seen_resv = 1;
        return 1;
    case MM_ROLE_DDR:
        for (mm_u32 i = 0U; i < st->ddr_prop_count; ++i) {
            if (st->ddr_props[i].val_len < 16U) {
                return mm_fail(MM_ERR_DDR_SHORT, err_out);
            }
            if (!mm_parse_reg_pairs(
                    st->ddr_props[i].val,
                    16U,
                    out->banks,
                    MM_MAX_BANKS,
                    &out->bank_count,
                    &info->zero_len_ddr,
                    MM_ERR_CAP_BANKS,
                    err_out)) {
                return 0;
            }
        }
        return 1;
    case MM_ROLE_TOP_CHILD: {
        int status_ok = st->top_child.status.present
            ? mm_status_is_okay(st->top_child.status.ptr, st->top_child.status.len)
            : 1;
        int is_memory = st->top_child.device_type.present &&
            st->top_child.device_type.len == 7U &&
            mm_memeq(st->top_child.device_type.ptr, "memory\0", 7U);
        if (status_ok && is_memory) {
            if (!st->top_child.reg.present) {
                return mm_fail(MM_ERR_MEMORY_MISSING_REG, err_out);
            }
            if (!mm_parse_reg_pairs(
                    st->top_child.reg.ptr,
                    st->top_child.reg.len,
                    st->hlos,
                    MM_MAX_TEMP,
                    &st->hlos_count,
                    &info->zero_len_memory,
                    MM_ERR_CAP_HLOS,
                    err_out)) {
                return 0;
            }
        }
        return 1;
    }
    case MM_ROLE_RESV_CHILD: {
        int status_ok = st->resv_child.status.present
            ? mm_status_is_okay(st->resv_child.status.ptr, st->resv_child.status.len)
            : 1;
        if (!status_ok) {
            info->reserved_disabled_count += 1U;
            return 1;
        }
        if (st->resv_child.has_no_map && st->resv_child.has_reusable) {
            return mm_fail(MM_ERR_RESERVED_CONFLICT, err_out);
        }
        if (st->resv_child.reg.present) {
            if (st->resv_child.has_no_map) {
                info->reserved_no_map_count += 1U;
            } else if (st->resv_child.has_reusable) {
                info->reserved_reusable_count += 1U;
            } else {
                info->reserved_static_other_count += 1U;
            }
            if (!mm_parse_reg_pairs(
                    st->resv_child.reg.ptr,
                    st->resv_child.reg.len,
                    st->flat_static,
                    MM_MAX_TEMP,
                    &st->flat_static_count,
                    &info->zero_len_reserved_static,
                    MM_ERR_CAP_RETAINED,
                    err_out)) {
                return 0;
            }
        } else if (st->resv_child.size_prop.present) {
            info->reserved_dynamic_count += 1U;
        } else {
            info->reserved_unknown_count += 1U;
        }
        return 1;
    }
    case MM_ROLE_OTHER:
    default:
        return 1;
    }
}

static int mm_compute_layout(
    struct mm_parse_state *st,
    const struct mm_range *board_reserved,
    mm_u32 board_reserved_count,
    mm_u32 flags,
    struct mm_memory_layout *out,
    struct mm_parse_info *info,
    enum mm_status *err_out)
{
    if (board_reserved_count > 0U && board_reserved == NULL) {
        return mm_fail(MM_ERR_INVALID_ARG, err_out);
    }
    for (mm_u32 i = 0U; i < board_reserved_count; ++i) {
        if (board_reserved[i].start >= board_reserved[i].end) {
            return mm_fail(MM_ERR_INVALID_ARG, err_out);
        }
    }

    if ((flags & MM_FLAG_REJECT_UNALIGNED_RESERVED) != 0U) {
        for (mm_u32 i = 0U; i < st->memreserve_count; ++i) {
            if (((st->memreserve[i].start | st->memreserve[i].end) & (MM_PAGE_SIZE - 1ULL)) != 0ULL) {
                return mm_fail(MM_ERR_UNALIGNED_RESERVED, err_out);
            }
        }
        for (mm_u32 i = 0U; i < st->flat_static_count; ++i) {
            if (((st->flat_static[i].start | st->flat_static[i].end) & (MM_PAGE_SIZE - 1ULL)) != 0ULL) {
                return mm_fail(MM_ERR_UNALIGNED_RESERVED, err_out);
            }
        }
        for (mm_u32 i = 0U; i < board_reserved_count; ++i) {
            if (((board_reserved[i].start | board_reserved[i].end) & (MM_PAGE_SIZE - 1ULL)) != 0ULL) {
                return mm_fail(MM_ERR_UNALIGNED_RESERVED, err_out);
            }
        }
    }

    if (out->bank_count == 0U) {
        return mm_fail(MM_ERR_NO_BANKS, err_out);
    }
    mm_sort_ranges(out->banks, out->bank_count);
    for (mm_u32 i = 1U; i < out->bank_count; ++i) {
        if (out->banks[i - 1U].end > out->banks[i].start) {
            return mm_fail(MM_ERR_OVERLAPPING_BANKS, err_out);
        }
    }

    st->hlos_count = mm_merge_in_place(st->hlos, st->hlos_count);
    if (st->hlos_count == 0U) {
        return mm_fail(MM_ERR_NO_HLOS, err_out);
    }
    for (mm_u32 i = 0U; i < st->hlos_count; ++i) {
        out->granted[i] = st->hlos[i];
    }
    out->granted_count = st->hlos_count;

    // Merge a local copy of banks before checking HLOS containment so adjacent banks coalesce.
    struct mm_range banks_merged[MM_MAX_BANKS];
    for (mm_u32 i = 0U; i < out->bank_count; ++i) {
        banks_merged[i] = out->banks[i];
    }
    mm_u32 banks_merged_count = mm_merge_in_place(banks_merged, out->bank_count);
    if (!mm_ranges_contained(out->granted, out->granted_count, banks_merged, banks_merged_count)) {
        return mm_fail(MM_ERR_HLOS_OUTSIDE_BANKS, err_out);
    }

    mm_u64 total_dram = 0ULL;
    for (mm_u32 i = 0U; i < out->bank_count; ++i) {
        mm_u64 span = out->banks[i].end - out->banks[i].start;
        if (total_dram > MM_U64_MAX - span) {
            return mm_fail(MM_ERR_U64_OVERFLOW, err_out);
        }
        total_dram += span;
    }

    int apply_sku_top = 0;
    if ((flags & MM_FLAG_SKU_TOP_RESERVE_NONE) == 0U) {
        struct mm_range top_bank = out->banks[out->bank_count - 1U];
        int is_muyu_12g =
            total_dram == MM_MUYU_12G_DRAM_SIZE &&
            top_bank.start <= MM_MUYU_12G_TOP_RESERVE_START &&
            top_bank.end == MM_MUYU_12G_TOP_RESERVE_END;
        if ((flags & MM_FLAG_SKU_TOP_RESERVE_12G) != 0U && !is_muyu_12g) {
            return mm_fail(MM_ERR_SKU_TOP_RESERVE_MISMATCH, err_out);
        }
        if (is_muyu_12g) {
            apply_sku_top = 1;
        }
    }

    // Collect and round outward all retained reservations (memreserve + static + board-fixed).
    mm_u32 fdt_retained = st->memreserve_count + st->flat_static_count;
    if (fdt_retained > MM_MAX_TEMP || board_reserved_count > MM_MAX_HELD - fdt_retained) {
        return mm_fail(MM_ERR_CAP_RETAINED, err_out);
    }
    st->held_count = 0U;
    const mm_u64 page_mask = MM_PAGE_SIZE - 1ULL;
    for (mm_u32 i = 0U; i < st->memreserve_count; ++i) {
        mm_u64 a = st->memreserve[i].start;
        mm_u64 b = st->memreserve[i].end;
        if (b > MM_U64_MAX - page_mask) {
            return mm_fail(MM_ERR_U64_OVERFLOW, err_out);
        }
        st->held[st->held_count].start = a & ~page_mask;
        st->held[st->held_count].end = (b + page_mask) & ~page_mask;
        st->held_count += 1U;
    }
    for (mm_u32 i = 0U; i < st->flat_static_count; ++i) {
        mm_u64 a = st->flat_static[i].start;
        mm_u64 b = st->flat_static[i].end;
        if (b > MM_U64_MAX - page_mask) {
            return mm_fail(MM_ERR_U64_OVERFLOW, err_out);
        }
        st->held[st->held_count].start = a & ~page_mask;
        st->held[st->held_count].end = (b + page_mask) & ~page_mask;
        st->held_count += 1U;
    }
    for (mm_u32 i = 0U; i < board_reserved_count; ++i) {
        mm_u64 a = board_reserved[i].start;
        mm_u64 b = board_reserved[i].end;
        if (b > MM_U64_MAX - page_mask) {
            return mm_fail(MM_ERR_U64_OVERFLOW, err_out);
        }
        st->held[st->held_count].start = a & ~page_mask;
        st->held[st->held_count].end = (b + page_mask) & ~page_mask;
        st->held_count += 1U;
    }
    st->held_count = mm_merge_in_place(st->held, st->held_count);
    if (apply_sku_top) {
        int covered = 0;
        for (mm_u32 i = 0U; i < st->held_count; ++i) {
            if (st->held[i].start <= MM_MUYU_12G_TOP_RESERVE_START &&
                st->held[i].end >= MM_MUYU_12G_TOP_RESERVE_END) {
                covered = 1;
                break;
            }
        }
        if (!covered) {
            if (st->held_count >= MM_MAX_HELD) {
                return mm_fail(MM_ERR_CAP_RETAINED, err_out);
            }
            st->held[st->held_count].start = MM_MUYU_12G_TOP_RESERVE_START;
            st->held[st->held_count].end = MM_MUYU_12G_TOP_RESERVE_END;
            st->held_count += 1U;
            st->held_count = mm_merge_in_place(st->held, st->held_count);
        }
        info->sku_top_reserved_count = 1U;
    }

    // Stream subtract(granted, held), shrink inward to 4 KiB pages, and split at 4 GiB.
    mm_u32 j = 0U;
    for (mm_u32 i = 0U; i < out->granted_count; ++i) {
        mm_u64 a = out->granted[i].start;
        mm_u64 b = out->granted[i].end;
        while (j < st->held_count && st->held[j].end <= a) {
            j += 1U;
        }
        for (mm_u32 k = j; k <= st->held_count; ++k) {
            mm_u64 piece_start = a;
            mm_u64 piece_end = b;
            int done = 1;
            if (k < st->held_count && st->held[k].start < b) {
                if (st->held[k].end <= a) {
                    continue;
                }
                if (a < st->held[k].start) {
                    piece_end = st->held[k].start;
                } else {
                    a = st->held[k].end;
                    if (a >= b) {
                        break;
                    }
                    continue;
                }
                a = st->held[k].end;
                done = (a >= b);
            }
            if (piece_start > MM_U64_MAX - page_mask) {
                return mm_fail(MM_ERR_U64_OVERFLOW, err_out);
            }
            mm_u64 pa = (piece_start + page_mask) & ~page_mask;
            mm_u64 pb = piece_end & ~page_mask;
            if (pa < pb) {
                if (pb <= MM_LOW_LIMIT) {
                    if (out->outside_count >= MM_MAX_OUTSIDE) {
                        return mm_fail(MM_ERR_CAP_OUTSIDE, err_out);
                    }
                    out->outside[out->outside_count].start = pa;
                    out->outside[out->outside_count].end = pb;
                    out->outside_count += 1U;
                } else if (pa >= MM_LOW_LIMIT) {
                    if (out->main_count >= MM_MAX_MAIN) {
                        return mm_fail(MM_ERR_CAP_MAIN, err_out);
                    }
                    out->main[out->main_count].start = pa;
                    out->main[out->main_count].end = pb;
                    out->main_count += 1U;
                } else {
                    return mm_fail(MM_ERR_STRADDLES_4GIB, err_out);
                }
            }
            if (done) {
                break;
            }
        }
    }

    if (out->main_count == 0U) {
        return mm_fail(MM_ERR_NO_HIGH_DDR, err_out);
    }
    if ((out->main[0].start % MM_MAIN_ALIGN) != 0ULL) {
        return mm_fail(MM_ERR_MAIN_UNALIGNED, err_out);
    }

    // Build excluded holes strictly between adjacent main runs.
    out->excluded_count = 0U;
    for (mm_u32 i = 1U; i < out->main_count; ++i) {
        if (out->excluded_count >= MM_MAX_EXCLUDED) {
            return mm_fail(MM_ERR_CAP_EXCLUDED, err_out);
        }
        out->excluded[out->excluded_count].start = out->main[i - 1U].end;
        out->excluded[out->excluded_count].end = out->main[i].start;
        out->excluded_count += 1U;
    }

    // Recompute reserved = subtract(granted, outside U main).
    struct mm_range free_all[MM_MAX_OUTSIDE + MM_MAX_MAIN];
    mm_u32 free_count = 0U;
    for (mm_u32 i = 0U; i < out->outside_count; ++i) {
        free_all[free_count++] = out->outside[i];
    }
    for (mm_u32 i = 0U; i < out->main_count; ++i) {
        free_all[free_count++] = out->main[i];
    }
    if (!mm_subtract_sorted(
            out->granted,
            out->granted_count,
            free_all,
            free_count,
            out->reserved,
            MM_MAX_RESERVED,
            &out->reserved_count)) {
        return mm_fail(MM_ERR_CAP_RESERVED, err_out);
    }

    // Ensure no board-fixed or SKU top reservation byte leaked into usable RAM.
    for (mm_u32 i = 0U; i < board_reserved_count; ++i) {
        mm_u64 ra = board_reserved[i].start;
        mm_u64 rb = board_reserved[i].end;
        for (mm_u32 k = 0U; k < free_count; ++k) {
            if (free_all[k].start < rb && ra < free_all[k].end) {
                return mm_fail(MM_ERR_BOARD_RSV_LEAK, err_out);
            }
        }
    }
    if (apply_sku_top) {
        for (mm_u32 k = 0U; k < free_count; ++k) {
            if (free_all[k].start < MM_MUYU_12G_TOP_RESERVE_END &&
                MM_MUYU_12G_TOP_RESERVE_START < free_all[k].end) {
                return mm_fail(MM_ERR_BOARD_RSV_LEAK, err_out);
            }
        }
    }

    out->dram_base = out->banks[0].start;
    out->dram_size = total_dram;

    out->main_base = out->main[0].start;
    out->main_span = out->main[out->main_count - 1U].end - out->main_base;
    out->main_usable = 0U;
    for (mm_u32 i = 0U; i < out->main_count; ++i) {
        mm_u64 span = out->main[i].end - out->main[i].start;
        if (out->main_usable > MM_U64_MAX - span) {
            return mm_fail(MM_ERR_U64_OVERFLOW, err_out);
        }
        out->main_usable += span;
    }
    return 1;
}

int mm_parse_fdt_ex(
    const void *fdt,
    mm_size fdt_cap,
    const struct mm_range *board_reserved,
    mm_u32 board_reserved_count,
    mm_u32 flags,
    struct mm_memory_layout *out,
    struct mm_parse_info *info_out,
    enum mm_status *err_out)
{
    struct mm_parse_info info;
    mm_zero(&info, sizeof(info));
    if (err_out != NULL) {
        *err_out = MM_OK;
    }
    if (out == NULL) {
        if (info_out != NULL) {
            *info_out = info;
        }
        return mm_fail(MM_ERR_INVALID_ARG, err_out);
    }
    mm_zero(out, sizeof(*out));
    if ((flags & MM_FLAG_SKU_TOP_RESERVE_NONE) != 0U &&
        (flags & MM_FLAG_SKU_TOP_RESERVE_12G) != 0U) {
        if (info_out != NULL) {
            *info_out = info;
        }
        return mm_fail(MM_ERR_INVALID_ARG, err_out);
    }
    if (fdt == NULL || fdt_cap < MM_FDT_HEADER_SIZE) {
        if (info_out != NULL) {
            *info_out = info;
        }
        return mm_fail(MM_ERR_HEADER_TRUNCATED, err_out);
    }

    const mm_u8 *data = (const mm_u8 *)fdt;
    mm_u32 magic = mm_be32(data + 0U);
    mm_u32 totalsize = mm_be32(data + 4U);
    mm_u32 off_struct = mm_be32(data + 8U);
    mm_u32 off_strings = mm_be32(data + 12U);
    mm_u32 off_rsvmap = mm_be32(data + 16U);
    mm_u32 version = mm_be32(data + 20U);
    mm_u32 last_comp_version = mm_be32(data + 24U);
    mm_u32 size_strings = mm_be32(data + 32U);
    mm_u32 size_struct = mm_be32(data + 36U);

    info.fdt_totalsize = totalsize;
    info.fdt_version = version;
    info.fdt_last_comp_version = last_comp_version;

    if (magic != MM_FDT_MAGIC) {
        goto fail_bad_magic;
    }
    mm_size effective_cap = (fdt_cap < MM_MAX_FDT_SIZE) ? fdt_cap : (mm_size)MM_MAX_FDT_SIZE;
    if (totalsize < MM_FDT_HEADER_SIZE || (mm_size)totalsize > effective_cap) {
        if (info_out != NULL) {
            *info_out = info;
        }
        return mm_fail(MM_ERR_BAD_TOTALSIZE, err_out);
    }
    if (version < 16U || last_comp_version > 17U) {
        if (info_out != NULL) {
            *info_out = info;
        }
        return mm_fail(MM_ERR_BAD_VERSION, err_out);
    }
    if ((off_struct & 3U) != 0U || (off_rsvmap & 7U) != 0U) {
        if (info_out != NULL) {
            *info_out = info;
        }
        return mm_fail(MM_ERR_MISALIGNED_HEADER, err_out);
    }
    if (off_struct > totalsize || size_struct > totalsize - off_struct ||
        off_strings > totalsize || size_strings > totalsize - off_strings ||
        off_rsvmap > totalsize) {
        if (info_out != NULL) {
            *info_out = info;
        }
        return mm_fail(MM_ERR_BOUNDS, err_out);
    }

    struct mm_parse_state st;
    mm_zero(&st, sizeof(st));

    // 1. /memreserve/ table
    mm_size rsv = off_rsvmap;
    for (;;) {
        if (rsv > (mm_size)totalsize || (mm_size)totalsize - rsv < 16U) {
            mm_zero(out, sizeof(*out));
            if (info_out != NULL) {
                *info_out = info;
            }
            return mm_fail(MM_ERR_RSVMAP_TRUNCATED, err_out);
        }
        mm_u64 a = mm_be64(data + rsv);
        mm_u64 n = mm_be64(data + rsv + 8U);
        rsv += 16U;
        if (a == 0U && n == 0U) {
            break;
        }
        if (n == 0U || a > MM_U64_MAX - n) {
            mm_zero(out, sizeof(*out));
            if (info_out != NULL) {
                *info_out = info;
            }
            return mm_fail(MM_ERR_RSVMAP_INVALID, err_out);
        }
        if (st.memreserve_count >= MM_MAX_TEMP) {
            mm_zero(out, sizeof(*out));
            if (info_out != NULL) {
                *info_out = info;
            }
            return mm_fail(MM_ERR_CAP_RETAINED, err_out);
        }
        st.memreserve[st.memreserve_count].start = a;
        st.memreserve[st.memreserve_count].end = a + n;
        st.memreserve_count += 1U;
    }
    info.memreserve_count = st.memreserve_count;

    // 2. Single-pass structure block walk (property-order independent).
    mm_size pos = off_struct;
    mm_size struct_end = (mm_size)off_struct + size_struct;
    mm_size strings_end = (mm_size)off_strings + size_strings;
    mm_u32 walk_depth = 0U;
    int seen_root = 0;
    int seen_ddr = 0;
    int seen_resv = 0;
    int saw_end = 0;
    enum mm_status status = MM_OK;

    while (pos < struct_end) {
        if (struct_end - pos < 4U) {
            status = MM_ERR_STRUCT_TRUNCATED;
            goto fail_cleanup;
        }
        mm_u32 tag = mm_be32(data + pos);
        pos += 4U;

        if (tag == MM_FDT_BEGIN_NODE) {
            if (walk_depth >= MM_MAX_WALK_DEPTH) {
                status = MM_ERR_DEPTH_OVERFLOW;
                goto fail_cleanup;
            }
            const char *name = NULL;
            mm_size name_len = 0U;
            mm_size name_next = 0U;
            if (!mm_read_ascii_cstr(data, pos, struct_end, &name, &name_len, &name_next)) {
                status = MM_ERR_BAD_STRING;
                goto fail_cleanup;
            }
            mm_size raw_len = name_next - pos;
            mm_size padded = (raw_len + 3U) & ~(mm_size)3U;
            if (padded < raw_len || padded > struct_end - pos) {
                status = MM_ERR_STRUCT_TRUNCATED;
                goto fail_cleanup;
            }
            pos += padded;

            if (walk_depth < MM_MAX_DEPTH_TRACK) {
                enum mm_node_role role = MM_ROLE_OTHER;
                if (walk_depth == 0U) {
                    if (name_len != 0U) {
                        status = MM_ERR_BAD_ROOT;
                        goto fail_cleanup;
                    }
                    role = MM_ROLE_ROOT;
                    mm_zero(&st.root, sizeof(st.root));
                } else if (walk_depth == 1U && st.role_stack[0] == MM_ROLE_ROOT) {
                    if (mm_cstr_eq(name, name_len, "ddr-regions", 11U)) {
                        role = MM_ROLE_DDR;
                        seen_ddr = 1;
                        st.ddr_prop_count = 0U;
                    } else if (mm_cstr_eq(name, name_len, "reserved-memory", 15U)) {
                        role = MM_ROLE_RESV_DIR;
                        mm_zero(&st.resv_dir, sizeof(st.resv_dir));
                    } else {
                        role = MM_ROLE_TOP_CHILD;
                        mm_zero(&st.top_child, sizeof(st.top_child));
                    }
                } else if (walk_depth == 2U && st.role_stack[1] == MM_ROLE_RESV_DIR) {
                    role = MM_ROLE_RESV_CHILD;
                    mm_zero(&st.resv_child, sizeof(st.resv_child));
                }
                st.role_stack[walk_depth] = (mm_u8)role;
            }
            walk_depth += 1U;
        } else if (tag == MM_FDT_END_NODE) {
            if (walk_depth == 0U) {
                status = MM_ERR_UNBALANCED_NODE;
                goto fail_cleanup;
            }
            walk_depth -= 1U;
            if (walk_depth < MM_MAX_DEPTH_TRACK) {
                enum mm_node_role role = (enum mm_node_role)st.role_stack[walk_depth];
                if (!mm_finish_node(&st, role, out, &info, &seen_root, &seen_resv, &status)) {
                    goto fail_cleanup;
                }
            }
        } else if (tag == MM_FDT_PROP) {
            if (walk_depth == 0U || struct_end - pos < 8U) {
                status = MM_ERR_PROP_MALFORMED;
                goto fail_cleanup;
            }
            mm_u32 plen = mm_be32(data + pos);
            mm_u32 nameoff = mm_be32(data + pos + 4U);
            pos += 8U;
            if (nameoff >= size_strings) {
                status = MM_ERR_BAD_STRING;
                goto fail_cleanup;
            }
            const char *key = NULL;
            mm_size key_len = 0U;
            mm_size key_next = 0U;
            if (!mm_read_ascii_cstr(data, (mm_size)off_strings + nameoff, strings_end, &key, &key_len, &key_next)) {
                status = MM_ERR_BAD_STRING;
                goto fail_cleanup;
            }
            if ((mm_size)plen > struct_end - pos) {
                status = MM_ERR_PROP_BOUNDS;
                goto fail_cleanup;
            }
            mm_size padded = ((mm_size)plen + 3U) & ~(mm_size)3U;
            if (padded < (mm_size)plen || padded > struct_end - pos) {
                status = MM_ERR_PROP_BOUNDS;
                goto fail_cleanup;
            }
            const mm_u8 *val = data + pos;
            pos += padded;

            if (walk_depth <= MM_MAX_DEPTH_TRACK) {
                enum mm_node_role role = (enum mm_node_role)st.role_stack[walk_depth - 1U];
                if (!mm_dispatch_prop(&st, role, key, key_len, val, plen, &status)) {
                    goto fail_cleanup;
                }
            }
        } else if (tag == MM_FDT_END) {
            if (walk_depth != 0U) {
                status = MM_ERR_UNBALANCED_NODE;
                goto fail_cleanup;
            }
            saw_end = 1;
            break;
        } else if (tag != MM_FDT_NOP) {
            status = MM_ERR_BAD_TOKEN;
            goto fail_cleanup;
        }
    }

    if (!saw_end) {
        status = MM_ERR_MISSING_END;
        goto fail_cleanup;
    }
    if (!seen_root) {
        status = MM_ERR_MISSING_ROOT;
        goto fail_cleanup;
    }
    if (!seen_ddr) {
        status = MM_ERR_MISSING_DDR;
        goto fail_cleanup;
    }
    if (!seen_resv) {
        status = MM_ERR_MISSING_RESV;
        goto fail_cleanup;
    }

    if (st.memreserve_count > MM_MAX_TEMP || st.flat_static_count > MM_MAX_TEMP - st.memreserve_count) {
        status = MM_ERR_CAP_RETAINED;
        goto fail_cleanup;
    }

    // Detect pairwise overlaps across enabled static /reserved-memory intervals.
    mm_sort_ranges(st.flat_static, st.flat_static_count);
    for (mm_u32 i = 0U; i < st.flat_static_count; ++i) {
        for (mm_u32 j = i + 1U; j < st.flat_static_count; ++j) {
            if (st.flat_static[j].start >= st.flat_static[i].end) {
                break;
            }
            info.reserved_overlap_count += 1U;
        }
    }

    if ((flags & MM_FLAG_REJECT_RESERVED_OVERLAP) != 0U && info.reserved_overlap_count > 0U) {
        status = MM_ERR_RESERVED_OVERLAP;
        goto fail_cleanup;
    }
    if ((flags & MM_FLAG_REJECT_UNKNOWN_RESERVED) != 0U && info.reserved_unknown_count > 0U) {
        status = MM_ERR_RESERVED_UNKNOWN;
        goto fail_cleanup;
    }

    if (!mm_compute_layout(&st, board_reserved, board_reserved_count, flags, out, &info, &status)) {
        goto fail_cleanup;
    }

    if (info_out != NULL) {
        *info_out = info;
    }
    return 1;

fail_bad_magic:
    if (info_out != NULL) {
        *info_out = info;
    }
    return mm_fail(MM_ERR_BAD_MAGIC, err_out);

fail_cleanup:
    mm_zero(out, sizeof(*out));
    if (info_out != NULL) {
        *info_out = info;
    }
    return mm_fail(status, err_out);
}

int mm_parse_fdt(
    const void *fdt,
    mm_size fdt_cap,
    const struct mm_range *board_reserved,
    mm_u32 board_reserved_count,
    struct mm_memory_layout *out)
{
    return mm_parse_fdt_ex(fdt, fdt_cap, board_reserved, board_reserved_count, 0U, out, NULL, NULL);
}

static int mm_copy_str(char *dst, mm_size cap, const char *src, mm_size *out_len)
{
    if (src == NULL) {
        return 0;
    }
    mm_size i = 0U;
    while (src[i] != '\0') {
        if (i + 1U >= cap) {
            return 0;
        }
        dst[i] = src[i];
        i += 1U;
    }
    dst[i] = '\0';
    if (out_len != NULL) {
        *out_len = i;
    }
    return 1;
}

static int mm_append_u32(char *dst, mm_size cap, mm_size *len, mm_u32 val)
{
    char digits[10];
    mm_u32 n = 0U;
    if (val == 0U) {
        digits[n++] = '0';
    } else {
        while (val > 0U) {
            digits[n++] = (char)('0' + (val % 10U));
            val /= 10U;
        }
    }
    if (*len + n + 1U > cap) {
        return 0;
    }
    while (n > 0U) {
        dst[*len] = digits[--n];
        *len += 1U;
    }
    dst[*len] = '\0';
    return 1;
}

static int mm_format_row_name(
    char dst[MM_FD_NAME_MAX],
    const char *base,
    const char *suffix,
    int include_idx,
    mm_u32 idx)
{
    mm_size pos = 0U;
    if (!mm_copy_str(dst, MM_FD_NAME_MAX, base, &pos)) {
        return 0;
    }
    if (suffix != NULL) {
        mm_size slen = 0U;
        if (pos >= MM_FD_NAME_MAX || !mm_copy_str(dst + pos, MM_FD_NAME_MAX - pos, suffix, &slen)) {
            return 0;
        }
        pos += slen;
    }
    if (include_idx && !mm_append_u32(dst, MM_FD_NAME_MAX, &pos, idx)) {
        return 0;
    }
    return 1;
}

static int mm_push_fd_row(
    struct mm_fd_plan *out,
    mm_u32 max_rows,
    const char *base,
    const char *suffix,
    int include_idx,
    mm_u32 idx,
    mm_u64 start,
    mm_u64 end,
    enum mm_region_kind kind,
    mm_u8 uncached,
    enum mm_status *err_out)
{
    if (out->row_count >= max_rows) {
        return mm_fail(MM_ERR_CAP_FD_ROWS, err_out);
    }
    struct mm_fd_entry *row = &out->rows[out->row_count];
    if (!mm_format_row_name(row->name, base, suffix, include_idx, idx)) {
        return mm_fail(MM_ERR_NAME_TOO_LONG, err_out);
    }
    row->start = start;
    row->end = end;
    row->kind = kind;
    row->uncached = uncached ? 1U : 0U;
    out->row_count += 1U;
    return 1;
}

static mm_u32 mm_intersect_sorted(
    const struct mm_range *rows,
    mm_u32 row_count,
    mm_u64 start,
    mm_u64 end,
    struct mm_range *out,
    mm_u32 out_cap)
{
    mm_u32 n = 0U;
    for (mm_u32 i = 0U; i < row_count && n < out_cap; ++i) {
        if (rows[i].start < end && start < rows[i].end) {
            out[n].start = (rows[i].start > start) ? rows[i].start : start;
            out[n].end = (rows[i].end < end) ? rows[i].end : end;
            n += 1U;
        }
    }
    return n;
}

int mm_build_fd_plan_ex(
    const struct mm_memory_layout *layout,
    const struct mm_base_region *base_regions,
    mm_u32 base_count,
    mm_u64 ramoops_start,
    mm_u64 ramoops_end,
    mm_u32 max_rows,
    struct mm_fd_plan *out,
    enum mm_status *err_out)
{
    if (err_out != NULL) {
        *err_out = MM_OK;
    }
    if (out == NULL) {
        return mm_fail(MM_ERR_INVALID_ARG, err_out);
    }
    mm_zero(out, sizeof(*out));
    if (layout == NULL || (base_count > 0U && base_regions == NULL) ||
        ramoops_start >= ramoops_end || max_rows == 0U || max_rows > MM_MAX_FD_ROWS ||
        layout->outside_count > MM_MAX_OUTSIDE || layout->main_count > MM_MAX_MAIN) {
        return mm_fail(MM_ERR_INVALID_ARG, err_out);
    }
    if (layout->bank_count == 0U) {
        return mm_fail(MM_ERR_NO_BANKS, err_out);
    }

    struct mm_fd_scratch sc;
    mm_zero(&sc, sizeof(sc));
    enum mm_status status = MM_OK;
    int dxe_heap_mapped = 0;

    for (mm_u32 i = 0U; i < base_count; ++i) {
        const struct mm_base_region *reg = &base_regions[i];
        if (reg->name == NULL || reg->name[0] == '\0' || reg->start >= reg->end) {
            status = MM_ERR_INVALID_ARG;
            goto fail_cleanup;
        }
        if (reg->kind != MM_REGION_DXE_HEAP &&
            reg->kind != MM_REGION_SPLIT_BOOT &&
            reg->kind != MM_REGION_FIXED &&
            reg->kind != MM_REGION_USABLE) {
            status = MM_ERR_INVALID_REGION_KIND;
            goto fail_cleanup;
        }

        struct mm_range spans[MM_MAX_OUTSIDE];
        mm_u32 span_count = mm_intersect_sorted(
            layout->outside,
            layout->outside_count,
            reg->start,
            reg->end,
            spans,
            MM_MAX_OUTSIDE);

        if (span_count == 0U) {
            if (!mm_push_fd_row(
                    out, max_rows, reg->name, NULL, 0, 0U,
                    reg->start, reg->end, reg->kind, reg->uncached, &status)) {
                goto fail_cleanup;
            }
            continue;
        }

        if (span_count > MM_MAX_TEMP - sc.covered_count) {
            status = MM_ERR_CAP_OUTSIDE;
            goto fail_cleanup;
        }
        for (mm_u32 k = 0U; k < span_count; ++k) {
            sc.covered[sc.covered_count++] = spans[k];
        }

        if (reg->kind == MM_REGION_DXE_HEAP) {
            dxe_heap_mapped = 1;
            for (mm_u32 k = 0U; k < span_count; ++k) {
                if (!mm_push_fd_row(
                        out, max_rows, reg->name, NULL, k > 0U, k,
                        spans[k].start, spans[k].end, MM_REGION_USABLE, 0U, &status)) {
                    goto fail_cleanup;
                }
            }
        } else if (reg->kind == MM_REGION_SPLIT_BOOT) {
            struct mm_range base_one = { reg->start, reg->end };
            struct mm_range held[MM_MAX_OUTSIDE + 1U];
            mm_u32 held_count = 0U;
            if (!mm_subtract_sorted(&base_one, 1U, spans, span_count, held, MM_MAX_OUTSIDE + 1U, &held_count)) {
                status = MM_ERR_CAP_FD_ROWS;
                goto fail_cleanup;
            }
            for (mm_u32 k = 0U; k < held_count; ++k) {
                if (!mm_push_fd_row(
                        out, max_rows, reg->name, "Held", 1, k,
                        held[k].start, held[k].end, MM_REGION_FIXED, reg->uncached, &status)) {
                    goto fail_cleanup;
                }
            }
            for (mm_u32 k = 0U; k < span_count; ++k) {
                if (!mm_push_fd_row(
                        out, max_rows, reg->name, "Boot", 1, k,
                        spans[k].start, spans[k].end, MM_REGION_USABLE, 0U, &status)) {
                    goto fail_cleanup;
                }
            }
        } else {
            if (!mm_push_fd_row(
                    out, max_rows, reg->name, NULL, 0, 0U,
                    reg->start, reg->end, reg->kind, reg->uncached, &status)) {
                goto fail_cleanup;
            }
            if (reg->kind == MM_REGION_FIXED) {
                if (span_count > MM_MAX_TEMP - sc.fixed_count) {
                    status = MM_ERR_CAP_OUTSIDE;
                    goto fail_cleanup;
                }
                for (mm_u32 k = 0U; k < span_count; ++k) {
                    sc.fixed[sc.fixed_count++] = spans[k];
                }
            }
        }
    }

    if (!dxe_heap_mapped) {
        status = MM_ERR_NO_DXE_HEAP;
        goto fail_cleanup;
    }

    sc.covered_count = mm_merge_in_place(sc.covered, sc.covered_count);
    struct mm_range abl_boot[MM_MAX_OUTSIDE];
    mm_u32 abl_count = 0U;
    if (!mm_subtract_sorted(
            layout->outside,
            layout->outside_count,
            sc.covered,
            sc.covered_count,
            abl_boot,
            MM_MAX_OUTSIDE,
            &abl_count)) {
        status = MM_ERR_CAP_OUTSIDE;
        goto fail_cleanup;
    }
    for (mm_u32 i = 0U; i < abl_count; ++i) {
        if (!mm_push_fd_row(
                out, max_rows, "ABL_Boot", NULL, 1, i,
                abl_boot[i].start, abl_boot[i].end, MM_REGION_USABLE, 0U, &status)) {
            goto fail_cleanup;
        }
    }
    for (mm_u32 i = 0U; i < layout->main_count; ++i) {
        if (!mm_push_fd_row(
                out, max_rows, "XNU_RAM", NULL, i > 0U, i,
                layout->main[i].start, layout->main[i].end, MM_REGION_USABLE, 0U, &status)) {
            goto fail_cleanup;
        }
    }

    // Verify existing coverage (e.g. FD_Reserved) before appending Ramoops; fail closed on conflict.
    int ramoops_covered = 0;
    for (mm_u32 i = 0U; i < out->row_count; ++i) {
        mm_u64 ea = out->rows[i].start;
        mm_u64 eb = out->rows[i].end;
        if (ramoops_start < eb && ramoops_end > ea) {
            if (!(ramoops_start >= ea && ramoops_end <= eb &&
                  out->rows[i].kind == MM_REGION_FIXED && out->rows[i].uncached != 0U)) {
                status = MM_ERR_RAMOOPS_CONFLICT;
                goto fail_cleanup;
            }
            ramoops_covered = 1;
            break;
        }
    }
    if (!ramoops_covered) {
        if (!mm_push_fd_row(
                out, max_rows, "Ramoops", NULL, 0, 0U,
                ramoops_start, ramoops_end, MM_REGION_FIXED, 1U, &status)) {
            goto fail_cleanup;
        }
    }

    // Enforce non-overlap across all planned DDR rows (>= layout->dram_base).
    sc.ddr_count = 0U;
    for (mm_u32 i = 0U; i < out->row_count; ++i) {
        if (out->rows[i].start >= layout->dram_base) {
            sc.ddr_sorted[sc.ddr_count].start = out->rows[i].start;
            sc.ddr_sorted[sc.ddr_count].end = out->rows[i].end;
            sc.ddr_count += 1U;
        }
    }
    mm_sort_ranges(sc.ddr_sorted, sc.ddr_count);
    for (mm_u32 i = 1U; i < sc.ddr_count; ++i) {
        if (sc.ddr_sorted[i - 1U].end > sc.ddr_sorted[i].start) {
            status = MM_ERR_DDR_ROW_OVERLAP;
            goto fail_cleanup;
        }
    }

    sc.fixed_count = mm_merge_in_place(sc.fixed, sc.fixed_count);
    if (!mm_subtract_sorted(
            layout->outside,
            layout->outside_count,
            sc.fixed,
            sc.fixed_count,
            out->outside_eligible,
            MM_MAX_OUTSIDE,
            &out->eligible_count)) {
        status = MM_ERR_CAP_OUTSIDE;
        goto fail_cleanup;
    }
    return 1;

fail_cleanup:
    mm_zero(out, sizeof(*out));
    return mm_fail(status, err_out);
}

int mm_build_fd_plan(
    const struct mm_memory_layout *layout,
    const struct mm_base_region *base_regions,
    mm_u32 base_count,
    mm_u64 ramoops_start,
    mm_u64 ramoops_end,
    struct mm_fd_plan *out)
{
    return mm_build_fd_plan_ex(
        layout, base_regions, base_count, ramoops_start, ramoops_end, MM_MAX_FD_ROWS, out, NULL);
}

const char *mm_status_string(enum mm_status status)
{
    switch (status) {
    case MM_OK: return "ok";
    case MM_ERR_INVALID_ARG: return "invalid argument";
    case MM_ERR_HEADER_TRUNCATED: return "fdt header truncated";
    case MM_ERR_BAD_MAGIC: return "invalid fdt magic";
    case MM_ERR_BAD_TOTALSIZE: return "invalid fdt totalsize";
    case MM_ERR_BAD_VERSION: return "unsupported fdt version";
    case MM_ERR_MISALIGNED_HEADER: return "misaligned fdt header offset";
    case MM_ERR_BOUNDS: return "fdt block out of bounds";
    case MM_ERR_RSVMAP_TRUNCATED: return "truncated or unterminated memreserve block";
    case MM_ERR_RSVMAP_INVALID: return "invalid memreserve entry";
    case MM_ERR_STRUCT_TRUNCATED: return "truncated fdt structure block";
    case MM_ERR_DEPTH_OVERFLOW: return "fdt nesting exceeds max walk depth";
    case MM_ERR_BAD_STRING: return "invalid or unterminated fdt string";
    case MM_ERR_BAD_ROOT: return "fdt root node name must be empty";
    case MM_ERR_UNBALANCED_NODE: return "unbalanced fdt node nesting";
    case MM_ERR_PROP_MALFORMED: return "malformed fdt property header";
    case MM_ERR_PROP_BOUNDS: return "fdt property value out of bounds";
    case MM_ERR_BAD_TOKEN: return "invalid fdt structure token";
    case MM_ERR_MISSING_END: return "missing FDT_END token";
    case MM_ERR_MISSING_ROOT: return "missing fdt root node";
    case MM_ERR_MISSING_DDR: return "missing /ddr-regions node";
    case MM_ERR_MISSING_RESV: return "missing /reserved-memory node";
    case MM_ERR_BAD_CELLS: return "expected #address-cells == 2 and #size-cells == 2";
    case MM_ERR_DDR_SHORT: return "/ddr-regions property shorter than 16 bytes";
    case MM_ERR_MEMORY_MISSING_REG: return "enabled memory node missing reg property";
    case MM_ERR_REG_MISALIGNED: return "reg property length not multiple of 16";
    case MM_ERR_U64_OVERFLOW: return "uint64 interval overflow";
    case MM_ERR_RESERVED_CONFLICT: return "/reserved-memory node sets both no-map and reusable";
    case MM_ERR_RESERVED_OVERLAP: return "overlapping static /reserved-memory regions";
    case MM_ERR_RESERVED_UNKNOWN: return "unrecognized /reserved-memory node without reg or size";
    case MM_ERR_UNALIGNED_RESERVED: return "page-unaligned reservation";
    case MM_ERR_NO_BANKS: return "missing DDR banks";
    case MM_ERR_OVERLAPPING_BANKS: return "overlapping DDR banks";
    case MM_ERR_NO_HLOS: return "missing ABL HLOS memory grants";
    case MM_ERR_HLOS_OUTSIDE_BANKS: return "HLOS grant extends outside DDR banks";
    case MM_ERR_STRADDLES_4GIB: return "free RAM interval straddles 4 GiB boundary";
    case MM_ERR_NO_HIGH_DDR: return "no usable high DDR (>= 4 GiB)";
    case MM_ERR_MAIN_UNALIGNED: return "first high grant is not 2 MiB aligned";
    case MM_ERR_BOARD_RSV_LEAK: return "board-fixed reservation leaked into usable RAM";
    case MM_ERR_CAP_BANKS: return "DDR bank count exceeds capacity";
    case MM_ERR_CAP_HLOS: return "HLOS entry count exceeds capacity";
    case MM_ERR_CAP_RETAINED: return "retained reservation count exceeds capacity";
    case MM_ERR_CAP_RESERVED: return "reserved range count exceeds capacity";
    case MM_ERR_CAP_MAIN: return "main run count exceeds capacity";
    case MM_ERR_CAP_EXCLUDED: return "excluded hole count exceeds capacity";
    case MM_ERR_CAP_OUTSIDE: return "outside run count exceeds capacity";
    case MM_ERR_CAP_FD_ROWS: return "planned FD row count exceeds capacity";
    case MM_ERR_NO_DXE_HEAP: return "DXE_Heap has no overlap with low RAM";
    case MM_ERR_RAMOOPS_CONFLICT: return "ramoops conflicts with existing FD row";
    case MM_ERR_DDR_ROW_OVERLAP: return "DDR row overlap in FD plan";
    case MM_ERR_NAME_TOO_LONG: return "FD row name too long";
    case MM_ERR_INVALID_REGION_KIND: return "invalid base region kind";
    case MM_ERR_SKU_TOP_RESERVE_MISMATCH: return "sku top reserve 12g geometry mismatch";
    default: return "unknown error";
    }
}
