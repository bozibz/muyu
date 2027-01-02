// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C helpers for Darwin/XNU ABI and IOKit vtable/class-chain checks
// shared by muyu-abi-probe.c and ASan/UBSan host unit tests.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    const char *serviceClass;
    const char *expectedSuperclass;
    uint32_t    vtableSlots;
    uint32_t    minRequiredSlots;
} MuyuAbiVtableSpec;

static inline bool muyu_abi_slot_in_bounds(uint32_t slot, uint32_t total_slots)
{
    return total_slots > 0u && slot < total_slots;
}

static inline bool muyu_abi_vtable_budget_ok(const MuyuAbiVtableSpec *spec, uint32_t observed_slots)
{
    if (!spec || !spec->serviceClass || !spec->expectedSuperclass)
        return false;
    if (spec->minRequiredSlots == 0u || spec->vtableSlots < spec->minRequiredSlots)
        return false;
    return observed_slots >= spec->minRequiredSlots && observed_slots <= spec->vtableSlots;
}

// Verify that `expectedSuperclass` appears in an ordered class-hierarchy chain
// [leafClass, parent1, parent2, ..., OSObject].
static inline bool muyu_abi_chain_inherits(const char *const *chain, size_t count,
                                           const char *expectedSuperclass)
{
    if (!chain || count == 0u || !expectedSuperclass || !expectedSuperclass[0])
        return false;
    for (size_t i = 1; i < count; ++i) {
        if (chain[i] && strcmp(chain[i], expectedSuperclass) == 0)
            return true;
    }
    return false;
}

// Missing services are expected on other boards. No matches give no evidence.
static inline int muyu_abi_result(unsigned present, unsigned mismatches)
{
    if (mismatches) return 1;
    return present ? 0 : 3;
}
