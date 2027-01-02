// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "MuyuAneProgram.h"

// Read only by the current privileged observing worker. Aggregates never
// contain task, surface or program identifiers. Stages are counters of
// native calls, not claims about who caused a particular request.
enum {
    MuyuAneReadTraffic = 0x110,
    MuyuAneStageOpen = 0, MuyuAneStageCreate, MuyuAneStagePopulate, MuyuAneStagePrepare,
    MuyuAneStageMap, MuyuAneStageExecute, MuyuAneStageOther, MuyuAneStageCount
};
typedef struct {
    uint64_t started, finished, failed;
    uint32_t lastFailure, reserved;
} MuyuAneStage;
typedef struct {
    uint64_t generation;
    MuyuAneStage stages[MuyuAneStageCount];
} MuyuAneTraffic;

static inline unsigned muyu_ane_stage(unsigned role, unsigned selector) {
    if (role == 1) {
        switch (selector) {
        case MuyuAneOpen: return MuyuAneStageOpen;
        case MuyuAneMapRequest: return MuyuAneStageMap;
        case MuyuAneExecute: return MuyuAneStageExecute;
        case MuyuAneUnmapRequest:
        case MuyuAneClose: return MuyuAneStageCount;
        default: return MuyuAneStageOther;
        }
    }
    if (role == MuyuAneController) {
        switch (selector) {
        case MuyuAneProgramCreate: return MuyuAneStageCreate;
        case MuyuAnePopulate: return MuyuAneStagePopulate;
        case MuyuAnePrepare: return MuyuAneStagePrepare;
        case MuyuAneUnprepare:
        case MuyuAneDestroy:
        case MuyuAneOpen:
        case MuyuAneClose: return MuyuAneStageCount;
        default: return MuyuAneStageOther;
        }
    }
    return MuyuAneStageCount;
}

// Protected by the service gate. The generation prevents an outstanding
// completion from being counted on behalf of a new worker.
static inline void muyu_ane_traffic_reset(MuyuAneTraffic *t) {
    uint64_t generation=t->generation+1;
    memset(t,0,sizeof(*t));
    t->generation=generation ? generation : 1;
}
static inline uint64_t muyu_ane_traffic_start(MuyuAneTraffic *t,unsigned stage) {
    if (!t->generation || stage>=MuyuAneStageCount || t->stages[stage].started==UINT64_MAX) return 0;
    ++t->stages[stage].started;
    return t->generation;
}
static inline void muyu_ane_traffic_end(MuyuAneTraffic *t,unsigned stage,uint64_t generation,uint32_t rc) {
    if (!generation || generation!=t->generation || stage>=MuyuAneStageCount) return;
    MuyuAneStage *r=&t->stages[stage];
    if (r->finished>=r->started) return;
    ++r->finished;
    if (rc) {
        ++r->failed;
        r->lastFailure=rc;
    }
}
static inline int muyu_ane_traffic_idle(const MuyuAneTraffic *t) {
    if (!t || !t->generation) return 0;
    for (unsigned i=0;i<MuyuAneStageCount;++i) {
        const MuyuAneStage *s=&t->stages[i];
        if (s->started!=s->finished || s->failed>s->finished ||
            !!s->failed!=!!s->lastFailure || s->reserved) return 0;
    }
    return 1;
}
