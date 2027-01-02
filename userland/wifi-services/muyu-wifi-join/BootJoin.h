// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang; adapted for muyu (SM8635).
// One boot transaction. Transport readiness may repeat; an association never does.
#pragma once

#include <stdint.h>

struct muyu_boot_join_transport {
    void *context;
    int (*ready)(void *);
    uint32_t (*receipt)(void *);
    int (*associate)(void *);
    void (*pause)(void *);
};

enum {
    MuyuBootJoinOk            = 0,
    MuyuBootJoinNotReady      = 1,
    MuyuBootJoinAssociateFail = 2,
    MuyuBootJoinNoReceipt     = 3,
    MuyuBootJoinSkipped       = 4,
};

static inline int muyu_boot_join(struct muyu_boot_join_transport *t, unsigned limit)
{
    if (!t || !t->ready || !t->receipt || !t->associate || !t->pause)
        return MuyuBootJoinNotReady;
    int ready = 0;
    for (unsigned n = 0; n < limit; ++n) {
        ready = t->ready(t->context);
        if (ready)
            break;
        t->pause(t->context);
    }
    if (ready < 0)
        return MuyuBootJoinSkipped;
    if (!ready)
        return MuyuBootJoinNotReady;
    const uint32_t before = t->receipt(t->context);
    const int joined = t->associate(t->context);
    if (joined < 0)
        return MuyuBootJoinSkipped;
    if (!joined)
        return MuyuBootJoinAssociateFail;
    // A successful Apple API return alone is insufficient: require a new SET20.
    for (unsigned n = 0; n < 30; ++n) {
        const uint32_t after = t->receipt(t->context);
        if (after && after != before)
            return MuyuBootJoinOk;
        t->pause(t->context);
    }
    return MuyuBootJoinNoReceipt;
}
