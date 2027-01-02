// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang; adapted for muyu (SM8635).
#pragma once

#include <stdint.h>

struct muyu_wifi_desktop_gate {
    unsigned stable;
    uint32_t prior;
};

static inline int muyu_wifi_desktop_ready(struct muyu_wifi_desktop_gate *g, uint32_t uid,
                                          int desktop, int published, int on)
{
    if (!g)
        return 0;
    g->stable = (desktop && published && on)
        ? (uid == g->prior ? g->stable + 1u : 1u)
        : 0u;
    g->prior = uid;
    return g->stable >= 3u;
}
