// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test harness CLI for boot/darwin/muyu/MuyuMemoryFdt.{h,c}.
// Uses libc only in this host test driver; MuyuMemoryFdt.c stays freestanding.
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../boot/darwin/muyu/MuyuMemoryFdt.h"

#define MAX_TEST_FILE_BYTES (32U * 1024U * 1024U)
#define MAX_CLI_BOARD_RSV   64U
#define MAX_CLI_BASE_REG    64U

static int read_file_all(const char *path, mm_u8 **buf_out, mm_size *len_out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "fopen failed: %s: %s\n", path, strerror(errno));
        return 0;
    }
    mm_size cap = 65536U;
    mm_size len = 0U;
    mm_u8 *buf = (mm_u8 *)malloc(cap);
    if (!buf) {
        fclose(fp);
        return 0;
    }
    for (;;) {
        if (len == cap) {
            if (cap >= MAX_TEST_FILE_BYTES) {
                fprintf(stderr, "input file exceeds test cap\n");
                free(buf);
                fclose(fp);
                return 0;
            }
            mm_size new_cap = cap * 2U;
            if (new_cap > MAX_TEST_FILE_BYTES) {
                new_cap = MAX_TEST_FILE_BYTES;
            }
            mm_u8 *tmp = (mm_u8 *)realloc(buf, new_cap);
            if (!tmp) {
                free(buf);
                fclose(fp);
                return 0;
            }
            buf = tmp;
            cap = new_cap;
        }
        mm_size got = fread(buf + len, 1U, cap - len, fp);
        len += got;
        if (got == 0U) {
            if (ferror(fp)) {
                free(buf);
                fclose(fp);
                return 0;
            }
            break;
        }
    }
    fclose(fp);
    *buf_out = buf;
    *len_out = len;
    return 1;
}

static int parse_u64_token(const char *s, mm_u64 *out)
{
    if (!s || s[0] == '\0' || s[0] == '-') {
        return 0;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || end == s || *end != '\0') {
        return 0;
    }
    *out = (mm_u64)v;
    return 1;
}

static int parse_range_token(const char *tok, struct mm_range *out)
{
    const char *colon = strchr(tok, ':');
    if (!colon || strchr(colon + 1, ':') != NULL) {
        return 0;
    }
    mm_size left_len = (mm_size)(colon - tok);
    if (left_len == 0U || left_len >= 64U) {
        return 0;
    }
    char left[64];
    memcpy(left, tok, left_len);
    left[left_len] = '\0';
    return parse_u64_token(left, &out->start) && parse_u64_token(colon + 1, &out->end);
}

static int parse_board_reserved_list(const char *arg, struct mm_range *out, mm_u32 *count_out)
{
    *count_out = 0U;
    if (!arg || arg[0] == '\0') {
        return 1;
    }
    char *copy = (char *)malloc(strlen(arg) + 1U);
    if (!copy) {
        return 0;
    }
    strcpy(copy, arg);
    char *cur = copy;
    while (cur != NULL) {
        char *comma = strchr(cur, ',');
        if (comma) {
            *comma = '\0';
        }
        if (*count_out >= MAX_CLI_BOARD_RSV) {
            free(copy);
            return 0;
        }
        if (!parse_range_token(cur, &out[*count_out])) {
            free(copy);
            return 0;
        }
        *count_out += 1U;
        cur = comma ? (comma + 1) : NULL;
    }
    free(copy);
    return 1;
}

static int parse_kind_token(const char *s, enum mm_region_kind *out)
{
    if (strcmp(s, "DXE_Heap") == 0) {
        *out = MM_REGION_DXE_HEAP;
        return 1;
    }
    if (strcmp(s, "SplitBoot") == 0) {
        *out = MM_REGION_SPLIT_BOOT;
        return 1;
    }
    if (strcmp(s, "Fixed") == 0) {
        *out = MM_REGION_FIXED;
        return 1;
    }
    if (strcmp(s, "Usable") == 0) {
        *out = MM_REGION_USABLE;
        return 1;
    }
    return 0;
}

static const char *kind_name(enum mm_region_kind kind)
{
    switch (kind) {
    case MM_REGION_DXE_HEAP: return "DXE_Heap";
    case MM_REGION_SPLIT_BOOT: return "SplitBoot";
    case MM_REGION_FIXED: return "Fixed";
    case MM_REGION_USABLE: return "Usable";
    default: return "Unknown";
    }
}

// Each entry: name:start:end:kind:uncached (0 or 1), comma-separated.
static int parse_base_regions_list(
    const char *arg,
    char **backing_out,
    struct mm_base_region *out,
    mm_u32 *count_out)
{
    *count_out = 0U;
    *backing_out = NULL;
    if (!arg || arg[0] == '\0') {
        return 1;
    }
    char *copy = (char *)malloc(strlen(arg) + 1U);
    if (!copy) {
        return 0;
    }
    strcpy(copy, arg);
    char *cur = copy;
    while (cur != NULL) {
        char *comma = strchr(cur, ',');
        if (comma) {
            *comma = '\0';
        }
        if (*count_out >= MAX_CLI_BASE_REG) {
            free(copy);
            return 0;
        }
        char *parts[5];
        char *p = cur;
        for (int i = 0; i < 4; ++i) {
            char *colon = strchr(p, ':');
            if (!colon) {
                free(copy);
                return 0;
            }
            *colon = '\0';
            parts[i] = p;
            p = colon + 1;
        }
        if (strchr(p, ':') != NULL) {
            free(copy);
            return 0;
        }
        parts[4] = p;

        mm_u64 unc = 0U;
        if (!parse_u64_token(parts[1], &out[*count_out].start) ||
            !parse_u64_token(parts[2], &out[*count_out].end) ||
            !parse_kind_token(parts[3], &out[*count_out].kind) ||
            !parse_u64_token(parts[4], &unc) ||
            unc > 1U) {
            free(copy);
            return 0;
        }
        out[*count_out].name = parts[0];
        out[*count_out].uncached = (mm_u8)unc;
        *count_out += 1U;
        cur = comma ? (comma + 1) : NULL;
    }
    *backing_out = copy;
    return 1;
}

static void print_json_escaped(const char *s)
{
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; ++p) {
        if (*p == '"' || *p == '\\') {
            putchar('\\');
            putchar((int)*p);
        } else if (*p < 0x20U) {
            printf("\\u%04x", (unsigned)*p);
        } else {
            putchar((int)*p);
        }
    }
    putchar('"');
}

static void print_ranges(const struct mm_range *rows, mm_u32 count)
{
    putchar('[');
    for (mm_u32 i = 0U; i < count; ++i) {
        if (i > 0U) {
            putchar(',');
        }
        printf("[%" PRIu64 ",%" PRIu64 "]", rows[i].start, rows[i].end);
    }
    putchar(']');
}

static mm_u64 sum_ranges(const struct mm_range *rows, mm_u32 count)
{
    mm_u64 total = 0U;
    for (mm_u32 i = 0U; i < count; ++i) {
        total += rows[i].end - rows[i].start;
    }
    return total;
}

static void print_info(const struct mm_parse_info *info)
{
    printf(
        "{\"fdt_totalsize\":%" PRIu32
        ",\"fdt_version\":%" PRIu32
        ",\"fdt_last_comp_version\":%" PRIu32
        ",\"memreserve_count\":%" PRIu32
        ",\"reserved_static_counts\":{\"no-map\":%" PRIu32
        ",\"reusable\":%" PRIu32
        ",\"static-other\":%" PRIu32
        "},\"reserved_dynamic_count\":%" PRIu32
        ",\"reserved_disabled_count\":%" PRIu32
        ",\"reserved_unknown_count\":%" PRIu32
        ",\"reserved_overlap_count\":%" PRIu32
        ",\"zero_len_entries\":{\"ddr_regions\":%" PRIu32
        ",\"memory\":%" PRIu32
        ",\"reserved_static\":%" PRIu32 "}"
        ",\"sku_top_reserved_count\":%" PRIu32 "}",
        info->fdt_totalsize,
        info->fdt_version,
        info->fdt_last_comp_version,
        info->memreserve_count,
        info->reserved_no_map_count,
        info->reserved_reusable_count,
        info->reserved_static_other_count,
        info->reserved_dynamic_count,
        info->reserved_disabled_count,
        info->reserved_unknown_count,
        info->reserved_overlap_count,
        info->zero_len_ddr,
        info->zero_len_memory,
        info->zero_len_reserved_static,
        info->sku_top_reserved_count);
}

static int run_self_test(void)
{
    struct mm_memory_layout *layout = (struct mm_memory_layout *)malloc(sizeof(*layout));
    struct mm_fd_plan *plan = (struct mm_fd_plan *)malloc(sizeof(*plan));
    if (!layout || !plan) {
        free(layout);
        free(plan);
        return 1;
    }

    // Poison layout to verify failure zeroes *out cleanly.
    memset(layout, 0xA5, sizeof(*layout));
    enum mm_status err = MM_OK;
    if (mm_parse_fdt(NULL, 0U, NULL, 0U, layout) != 0) {
        fprintf(stderr, "self-test: NULL fdt accepted\n");
        goto fail;
    }
    if (layout->bank_count != 0U || layout->dram_size != 0U) {
        fprintf(stderr, "self-test: out not zeroed on failure\n");
        goto fail;
    }
    if (mm_parse_fdt_ex(NULL, 16U, NULL, 0U, 0U, layout, NULL, &err) != 0 || err != MM_ERR_HEADER_TRUNCATED) {
        fprintf(stderr, "self-test: bad error for truncated header\n");
        goto fail;
    }
    if (mm_parse_fdt_ex(NULL, 0U, NULL, 0U, 0U, NULL, NULL, &err) != 0 || err != MM_ERR_INVALID_ARG) {
        fprintf(stderr, "self-test: bad error for NULL out\n");
        goto fail;
    }

    // Poison plan to verify failure zeroes *out cleanly.
    memset(plan, 0x5A, sizeof(*plan));
    if (mm_build_fd_plan(NULL, NULL, 0U, 0x1000ULL, 0x2000ULL, plan) != 0 || plan->row_count != 0U) {
        fprintf(stderr, "self-test: NULL layout accepted in mm_build_fd_plan\n");
        goto fail;
    }

    struct mm_memory_layout zero_layout;
    memset(&zero_layout, 0, sizeof(zero_layout));
    if (mm_build_fd_plan_ex(&zero_layout, NULL, 0U, 0x1000ULL, 0x2000ULL, 0U, plan, &err) != 0 ||
        err != MM_ERR_INVALID_ARG) {
        fprintf(stderr, "self-test: max_rows=0 accepted\n");
        goto fail;
    }
    if (mm_build_fd_plan_ex(&zero_layout, NULL, 0U, 0x1000ULL, 0x2000ULL, 16U, plan, &err) != 0 ||
        err != MM_ERR_NO_BANKS) {
        fprintf(stderr, "self-test: empty layout accepted\n");
        goto fail;
    }
    // Reversed ramoops interval rejected.
    zero_layout.bank_count = 1U;
    zero_layout.banks[0].start = 0x80000000ULL;
    zero_layout.banks[0].end = 0x100000000ULL;
    zero_layout.dram_base = 0x80000000ULL;
    if (mm_build_fd_plan_ex(&zero_layout, NULL, 0U, 0x2000ULL, 0x1000ULL, 16U, plan, &err) != 0 ||
        err != MM_ERR_INVALID_ARG) {
        fprintf(stderr, "self-test: inverted ramoops accepted\n");
        goto fail;
    }
    if (strcmp(mm_status_string(MM_OK), "ok") != 0 ||
        strcmp(mm_status_string(MM_ERR_MISSING_DDR), "missing /ddr-regions node") != 0 ||
        strcmp(mm_status_string(MM_ERR_SKU_TOP_RESERVE_MISMATCH), "sku top reserve 12g geometry mismatch") != 0) {
        fprintf(stderr, "self-test: mm_status_string mismatch\n");
        goto fail;
    }

    // Mutually exclusive sku_top_reserve flags rejected.
    if (mm_parse_fdt_ex(NULL, 0U, NULL, 0U,
                        MM_FLAG_SKU_TOP_RESERVE_NONE | MM_FLAG_SKU_TOP_RESERVE_12G,
                        layout, NULL, &err) != 0 ||
        err != MM_ERR_INVALID_ARG) {
        fprintf(stderr, "self-test: conflicting sku_top_reserve flags accepted\n");
        goto fail;
    }
    if (MM_MUYU_12G_DRAM_SIZE != 12ULL * 1024ULL * 1024ULL * 1024ULL ||
        MM_MUYU_12G_TOP_RESERVE_START != 0xAFFF00000ULL ||
        MM_MUYU_12G_TOP_RESERVE_END != 0xB00000000ULL) {
        fprintf(stderr, "self-test: 12g top reserve constants mismatch\n");
        goto fail;
    }

    // Invalid base region kind rejected.
    struct mm_base_region bad_reg = { "Bad", 0x80000000ULL, 0x80100000ULL, (enum mm_region_kind)99, 0U };
    if (mm_build_fd_plan_ex(&zero_layout, &bad_reg, 1U, 0x90000000ULL, 0x90100000ULL, 16U, plan, &err) != 0 ||
        err != MM_ERR_INVALID_REGION_KIND) {
        fprintf(stderr, "self-test: invalid region kind accepted\n");
        goto fail;
    }

    free(layout);
    free(plan);
    printf("{\"ok\":true,\"self_test\":\"passed\"}\n");
    return 0;

fail:
    free(layout);
    free(plan);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0) {
        return run_self_test();
    }
    if (argc < 3) {
        fprintf(stderr,
                "usage: %s --self-test | (--parse|--fd-plan) <fdt> [options]\n",
                argv[0]);
        return 2;
    }

    int mode_fd_plan = 0;
    if (strcmp(argv[1], "--parse") == 0) {
        mode_fd_plan = 0;
    } else if (strcmp(argv[1], "--fd-plan") == 0) {
        mode_fd_plan = 1;
    } else {
        fprintf(stderr, "unknown mode: %s\n", argv[1]);
        return 2;
    }

    const char *fdt_path = argv[2];
    const char *board_arg = NULL;
    const char *base_arg = NULL;
    const char *ramoops_arg = NULL;
    mm_u32 flags = 0U;
    mm_u32 max_rows = MM_MAX_FD_ROWS;
    int summary_only = 0;
    int unaligned_ptr_test = 0;

    for (int i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--board-reserved") == 0 && i + 1 < argc) {
            board_arg = argv[++i];
        } else if (strcmp(argv[i], "--base-regions") == 0 && i + 1 < argc) {
            base_arg = argv[++i];
        } else if (strcmp(argv[i], "--ramoops") == 0 && i + 1 < argc) {
            ramoops_arg = argv[++i];
        } else if (strcmp(argv[i], "--max-rows") == 0 && i + 1 < argc) {
            mm_u64 v = 0U;
            if (!parse_u64_token(argv[++i], &v) || v > MM_MAX_FD_ROWS) {
                fprintf(stderr, "invalid --max-rows\n");
                return 2;
            }
            max_rows = (mm_u32)v;
        } else if (strcmp(argv[i], "--reject-overlap") == 0) {
            flags |= MM_FLAG_REJECT_RESERVED_OVERLAP;
        } else if (strcmp(argv[i], "--reject-unknown") == 0) {
            flags |= MM_FLAG_REJECT_UNKNOWN_RESERVED;
        } else if (strcmp(argv[i], "--reject-unaligned") == 0) {
            flags |= MM_FLAG_REJECT_UNALIGNED_RESERVED;
        } else if (strcmp(argv[i], "--sku-top-reserve") == 0 && i + 1 < argc) {
            const char *mode = argv[++i];
            if (strcmp(mode, "auto") == 0) {
                flags &= ~(MM_FLAG_SKU_TOP_RESERVE_NONE | MM_FLAG_SKU_TOP_RESERVE_12G);
            } else if (strcmp(mode, "none") == 0) {
                flags = (flags & ~MM_FLAG_SKU_TOP_RESERVE_12G) | MM_FLAG_SKU_TOP_RESERVE_NONE;
            } else if (strcmp(mode, "12g") == 0) {
                flags = (flags & ~MM_FLAG_SKU_TOP_RESERVE_NONE) | MM_FLAG_SKU_TOP_RESERVE_12G;
            } else {
                fprintf(stderr, "invalid --sku-top-reserve mode: %s\n", mode);
                return 2;
            }
        } else if (strcmp(argv[i], "--summary") == 0) {
            summary_only = 1;
        } else if (strcmp(argv[i], "--unaligned-fdt") == 0) {
            unaligned_ptr_test = 1;
        } else {
            fprintf(stderr, "unknown or incomplete flag: %s\n", argv[i]);
            return 2;
        }
    }

    struct mm_range board_rsv[MAX_CLI_BOARD_RSV];
    mm_u32 board_rsv_count = 0U;
    if (!parse_board_reserved_list(board_arg, board_rsv, &board_rsv_count)) {
        fprintf(stderr, "invalid --board-reserved\n");
        return 2;
    }

    mm_u8 *raw_fdt = NULL;
    mm_size fdt_len = 0U;
    if (!read_file_all(fdt_path, &raw_fdt, &fdt_len)) {
        return 2;
    }

    mm_u8 *unaligned_copy = NULL;
    const void *fdt_ptr = raw_fdt;
    if (unaligned_ptr_test) {
        unaligned_copy = (mm_u8 *)malloc(fdt_len + 1U);
        if (!unaligned_copy) {
            free(raw_fdt);
            return 2;
        }
        unaligned_copy[0] = 0xEEU;
        if (fdt_len > 0U) {
            memcpy(unaligned_copy + 1U, raw_fdt, fdt_len);
        }
        fdt_ptr = unaligned_copy + 1U;
    }

    struct mm_memory_layout *layout = (struct mm_memory_layout *)malloc(sizeof(*layout));
    if (!layout) {
        free(unaligned_copy);
        free(raw_fdt);
        return 2;
    }
    struct mm_parse_info info;
    enum mm_status err = MM_OK;
    int ok = mm_parse_fdt_ex(
        fdt_ptr,
        fdt_len,
        board_rsv_count ? board_rsv : NULL,
        board_rsv_count,
        flags,
        layout,
        &info,
        &err);

    if (!ok) {
        printf("{\"ok\":false,\"status\":");
        print_json_escaped(mm_status_string(err));
        printf(",\"status_code\":%d,\"info\":", (int)err);
        print_info(&info);
        puts("}");
        free(layout);
        free(unaligned_copy);
        free(raw_fdt);
        return 1;
    }

    if (!mode_fd_plan) {
        if (summary_only) {
            printf(
                "{\"ok\":true,\"bank_count\":%" PRIu32
                ",\"dram_total_bytes\":%" PRIu64
                ",\"granted_count\":%" PRIu32
                ",\"granted_bytes\":%" PRIu64
                ",\"reserved_count\":%" PRIu32
                ",\"reserved_bytes\":%" PRIu64
                ",\"main_count\":%" PRIu32
                ",\"main_base\":\"0x%" PRIx64 "\""
                ",\"main_top\":\"0x%" PRIx64 "\""
                ",\"main_span_bytes\":%" PRIu64
                ",\"main_usable_bytes\":%" PRIu64
                ",\"excluded_count\":%" PRIu32
                ",\"excluded_bytes\":%" PRIu64
                ",\"outside_count\":%" PRIu32
                ",\"outside_bytes\":%" PRIu64
                ",\"info\":",
                layout->bank_count,
                layout->dram_size,
                layout->granted_count,
                sum_ranges(layout->granted, layout->granted_count),
                layout->reserved_count,
                sum_ranges(layout->reserved, layout->reserved_count),
                layout->main_count,
                layout->main_base,
                layout->main_base + layout->main_span,
                layout->main_span,
                layout->main_usable,
                layout->excluded_count,
                sum_ranges(layout->excluded, layout->excluded_count),
                layout->outside_count,
                sum_ranges(layout->outside, layout->outside_count));
            print_info(&info);
            puts("}");
        } else {
            printf("{\"ok\":true,\"status\":\"ok\",\"banks\":");
            print_ranges(layout->banks, layout->bank_count);
            printf(",\"granted\":");
            print_ranges(layout->granted, layout->granted_count);
            printf(",\"reserved\":");
            print_ranges(layout->reserved, layout->reserved_count);
            printf(",\"main\":");
            print_ranges(layout->main, layout->main_count);
            printf(",\"excluded\":");
            print_ranges(layout->excluded, layout->excluded_count);
            printf(",\"outside\":");
            print_ranges(layout->outside, layout->outside_count);
            printf(
                ",\"dram_base\":%" PRIu64
                ",\"dram_size\":%" PRIu64
                ",\"main_base\":%" PRIu64
                ",\"main_span\":%" PRIu64
                ",\"main_usable\":%" PRIu64
                ",\"info\":",
                layout->dram_base,
                layout->dram_size,
                layout->main_base,
                layout->main_span,
                layout->main_usable);
            print_info(&info);
            puts("}");
        }
        free(layout);
        free(unaligned_copy);
        free(raw_fdt);
        return 0;
    }

    if (!ramoops_arg) {
        fprintf(stderr, "--fd-plan requires --ramoops\n");
        free(layout);
        free(unaligned_copy);
        free(raw_fdt);
        return 2;
    }
    struct mm_range ramoops;
    if (!parse_range_token(ramoops_arg, &ramoops)) {
        fprintf(stderr, "invalid --ramoops\n");
        free(layout);
        free(unaligned_copy);
        free(raw_fdt);
        return 2;
    }
    char *base_backing = NULL;
    struct mm_base_region base_regs[MAX_CLI_BASE_REG];
    mm_u32 base_count = 0U;
    if (!parse_base_regions_list(base_arg, &base_backing, base_regs, &base_count)) {
        fprintf(stderr, "invalid --base-regions\n");
        free(layout);
        free(unaligned_copy);
        free(raw_fdt);
        return 2;
    }

    struct mm_fd_plan *plan = (struct mm_fd_plan *)malloc(sizeof(*plan));
    if (!plan) {
        free(base_backing);
        free(layout);
        free(unaligned_copy);
        free(raw_fdt);
        return 2;
    }
    ok = mm_build_fd_plan_ex(
        layout,
        base_count ? base_regs : NULL,
        base_count,
        ramoops.start,
        ramoops.end,
        max_rows,
        plan,
        &err);
    if (!ok) {
        printf("{\"ok\":false,\"status\":");
        print_json_escaped(mm_status_string(err));
        printf(",\"status_code\":%d}\n", (int)err);
        free(plan);
        free(base_backing);
        free(layout);
        free(unaligned_copy);
        free(raw_fdt);
        return 1;
    }

    printf("{\"ok\":true,\"status\":\"ok\",\"rows\":[");
    for (mm_u32 i = 0U; i < plan->row_count; ++i) {
        if (i > 0U) {
            putchar(',');
        }
        printf("{\"name\":");
        print_json_escaped(plan->rows[i].name);
        printf(
            ",\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"kind\":",
            plan->rows[i].start,
            plan->rows[i].end);
        print_json_escaped(kind_name(plan->rows[i].kind));
        printf(",\"uncached\":%s}", plan->rows[i].uncached ? "true" : "false");
    }
    printf("],\"outside_eligible\":");
    print_ranges(plan->outside_eligible, plan->eligible_count);
    puts("}");

    free(plan);
    free(base_backing);
    free(layout);
    free(unaligned_copy);
    free(raw_fdt);
    return 0;
}
