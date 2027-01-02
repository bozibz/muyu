// SPDX-License-Identifier: BSD-2-Clause-Patent
// The complete tree has already passed AdtNode's length and nesting checks.
static UINT8 *chosen_property(UINT8 *tree, UINTN *pos, UINTN depth, CONST CHAR8 *key, UINTN *length)
{
    UINTN props = U32(tree + *pos), children = U32(tree + *pos + 4);
    *pos += 8;
    BOOLEAN chosen = FALSE;
    UINT8 *value = NULL;
    UINTN bytes = 0;
    for (UINTN i = 0; i < props; ++i) {
        CHAR8 *name = (CHAR8 *)(tree + *pos);
        UINTN n = U32(tree + *pos + 32);
        UINT8 *data = tree + *pos + 36;
        if (depth == 1 && !AsciiStrCmp(name, "name") && n == 7 && !CompareMem(data, "chosen", 7)) chosen = TRUE;
        if (!AsciiStrCmp(name, key)) { value = data; bytes = n; }
        *pos += 36 + ALIGN_VALUE(n, 4);
    }
    if (chosen && value) { *length = bytes; return value; }
    for (UINTN i = 0; i < children; ++i) {
        UINT8 *found = chosen_property(tree, pos, depth + 1, key, length);
        if (found) return found;
    }
    return NULL;
}

static UINT8 *chosen_child_property(
    UINT8 *tree, UINTN *pos, UINTN depth, BOOLEAN in_chosen,
    CONST CHAR8 *child, CONST CHAR8 *key, UINTN *length)
{
    UINTN props = U32(tree + *pos), children = U32(tree + *pos + 4);
    *pos += 8;
    BOOLEAN is_chosen = FALSE;
    BOOLEAN is_target = FALSE;
    UINT8 *value = NULL;
    UINTN bytes = 0;
    UINTN child_size = AsciiStrLen(child) + 1;
    for (UINTN i = 0; i < props; ++i) {
        CHAR8 *name = (CHAR8 *)(tree + *pos);
        UINTN n = U32(tree + *pos + 32);
        UINT8 *data = tree + *pos + 36;
        if (depth == 1 && !AsciiStrCmp(name, "name") && n == 7 && !CompareMem(data, "chosen", 7)) is_chosen = TRUE;
        if (depth == 2 && in_chosen && !AsciiStrCmp(name, "name") && n == child_size && !CompareMem(data, child, child_size))
            is_target = TRUE;
        if (!AsciiStrCmp(name, key)) { value = data; bytes = n; }
        *pos += 36 + ALIGN_VALUE(n, 4);
    }
    if (is_target && value) { *length = bytes; return value; }
    for (UINTN i = 0; i < children; ++i) {
        UINT8 *found = chosen_child_property(tree, pos, depth + 1, is_chosen, child, key, length);
        if (found) return found;
    }
    return NULL;
}

static UINT8 *match_chosen(UINT8 *tree, CONST CHAR8 *name, CONST VOID *values, UINTN used, UINTN size)
{
    UINTN pos = 0, bytes = 0;
    UINT8 *data = chosen_property(tree, &pos, 0, name, &bytes);
    if (!data || bytes != size || used > size || CompareMem(data, values, used)) return NULL;
    for (UINTN i = used; i < size; ++i) if (data[i]) return NULL;
    return data;
}

static BOOLEAN reclaimable(CONST EFI_MEMORY_DESCRIPTOR *entry)
{
    if (entry->Attribute & EFI_MEMORY_RUNTIME) return FALSE;
    switch (entry->Type) {
    case EfiConventionalMemory:
    case EfiBootServicesCode:
    case EfiBootServicesData:
    case EfiLoaderCode:
    case EfiLoaderData:
        return TRUE;
    default:
        return FALSE;
    }
}

// Computes the contiguous mapped RAM byte span starting at fdt_addr in the
// live UEFI memory map (clamped to max_cap), admitting only non-runtime
// mapped system memory descriptors (same set as reclaimable()). Returns 0 if
// fdt_addr lies in an unmapped gap (such as adsp_mhi_region 0x81F00000), a
// reserved/MMIO range, is misaligned, or has fewer than 40 contiguous bytes.
static UINTN mapped_fdt_cap_from_efi_map(
    UINT64 fdt_addr,
    CONST EFI_MEMORY_DESCRIPTOR *map,
    UINTN bytes,
    UINTN stride,
    UINTN max_cap)
{
    if (fdt_addr == 0ULL || (fdt_addr & 3ULL) != 0ULL || !map || bytes == 0 || max_cap < 40U) {
        return 0U;
    }
    if (stride < sizeof(*map) || (bytes % stride) != 0) {
        return 0U;
    }
    UINT64 cursor = fdt_addr;
    UINT64 limit = (fdt_addr <= MAX_UINT64 - (UINT64)max_cap)
        ? (fdt_addr + (UINT64)max_cap)
        : MAX_UINT64;
    for (;;) {
        UINT64 best_end = cursor;
        for (UINTN off = 0; off < bytes; off += stride) {
            CONST EFI_MEMORY_DESCRIPTOR *d = (CONST VOID *)((CONST UINT8 *)map + off);
            if (!d->NumberOfPages || !reclaimable(d)) {
                continue;
            }
            UINT64 start = d->PhysicalStart;
            if (d->NumberOfPages > ((MAX_UINT64 - start) >> EFI_PAGE_SHIFT)) {
                return 0U;
            }
            UINT64 end = start + (d->NumberOfPages << EFI_PAGE_SHIFT);
            if (start <= cursor && end > best_end) {
                best_end = end;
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
    UINT64 span = cursor - fdt_addr;
    return (span >= 40ULL) ? (UINTN)span : 0U;
}

static BOOLEAN in_reclaim_ranges(
    UINT64 start,
    CONST struct mm_range *reclaim,
    UINTN reclaim_count,
    UINT64 *next_bound)
{
    for (UINTN i = 0; i < reclaim_count; ++i) {
        UINT64 rs = reclaim[i].start, re = reclaim[i].end;
        if (rs >= re) continue;
        if (rs > start) {
            *next_bound = MIN(*next_bound, rs);
            continue;
        }
        if (start < re) {
            *next_bound = MIN(*next_bound, re);
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN reclaimable_for_outside(
    CONST EFI_MEMORY_DESCRIPTOR *entry,
    BOOLEAN inside_reclaim)
{
    if (entry->Attribute & EFI_MEMORY_RUNTIME) return FALSE;
    if (reclaimable(entry)) return TRUE;
    return inside_reclaim && entry->Type == EfiReservedMemoryType;
}

// Only pages which the board, ABL and final EFI map all grant can enter VM.
// Opt-in reclaim ranges (splash tail / unused CDSP+camera PIL, default empty)
// additionally allow non-runtime EfiReservedMemoryType pages inside those
// already-validated ranges, while clamping strictly at every range boundary.
static BOOLEAN finalize_outside_ex(
    UINT8 *out,
    CONST struct mm_range *eligible,
    UINTN eligible_count,
    CONST struct mm_range *reclaim,
    UINTN reclaim_count,
    EFI_MEMORY_DESCRIPTOR *map,
    UINTN bytes,
    UINTN stride)
{
    struct memory_run runs[128];
    UINTN count = 0;
    if (!out || (!eligible && eligible_count) || (!reclaim && reclaim_count) || (!map && bytes)) return FALSE;
    if (eligible_count > ARRAY_SIZE(runs)) return FALSE;
    if (stride < sizeof(*map) || (bytes % stride)) return FALSE;
    for (UINTN i = 0; i < eligible_count; ++i) {
        UINT64 cursor = eligible[i].start, limit = eligible[i].end;
        if (cursor >= limit || limit > MM_LOW_LIMIT) return FALSE;
        while (cursor < limit) {
            BOOLEAN present = FALSE, held = FALSE;
            UINT64 next = limit;
            BOOLEAN in_reclaim = in_reclaim_ranges(cursor, reclaim, reclaim_count, &next);
            for (UINTN off = 0; off < bytes; off += stride) {
                CONST EFI_MEMORY_DESCRIPTOR *d = (CONST VOID *)((UINT8 *)map + off);
                UINT64 start = d->PhysicalStart;
                if (!d->NumberOfPages) continue;
                if (d->NumberOfPages > ((MAX_UINT64 - start) >> EFI_PAGE_SHIFT)) return FALSE;
                UINT64 end = start + (d->NumberOfPages << EFI_PAGE_SHIFT);
                if (start > cursor) { next = MIN(next, start); continue; }
                if (cursor >= end) continue;
                present = TRUE;
                held |= !reclaimable_for_outside(d, in_reclaim);
                next = MIN(next, end);
            }
            if (present && !held) {
                if (count && runs[count-1].base + runs[count-1].size == cursor) {
                    runs[count-1].size += next - cursor;
                } else {
                    if (count == ARRAY_SIZE(runs)) return FALSE;
                    runs[count++] = (struct memory_run){cursor, next - cursor};
                }
            }
            cursor = next;
        }
    }
    ZeroMem(out, sizeof(runs));
    CopyMem(out, runs, count * sizeof(*runs));
    return TRUE;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static BOOLEAN finalize_outside(
    UINT8 *out,
    CONST struct mm_range *eligible,
    UINTN eligible_count,
    EFI_MEMORY_DESCRIPTOR *map,
    UINTN bytes,
    UINTN stride)
{
    return finalize_outside_ex(out, eligible, eligible_count, NULL, 0, map, bytes, stride);
}
