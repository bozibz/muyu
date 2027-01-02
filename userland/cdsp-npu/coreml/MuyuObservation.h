// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "MuyuExecutionStats.h"
#import "MuyuAneProgram.h"
#import "MuyuAneTraffic.h"

// Enabled only for the temporary ordered worker. Keep bounded aggregate
// counts, including runs longer than the ordinary receipt window. Never
// store the process ID, task pointer, path, activations or raw coefficients.
enum { MuyuObservedLimit = 8 };
typedef struct {
    char tag[65];
    uint64_t frames, callbacks, products, sequence;
} MuyuObservedRun;
typedef struct {
    uint64_t dropped, latest;
    unsigned count;
    BOOL compact;
    MuyuObservedRun run[MuyuObservedLimit];
} MuyuObservation;

static inline BOOL MuyuObserveFinish(MuyuObservation *history, MuyuFrameReceipt r, MuyuAneOrigin origin,
                                     const char *tag) {
    if (!r.kind || strcmp(r.kind, history->compact ? "compact" : "ordered") ||
        (history->compact && r.products != 48) || r.write != MuyuWriteGranted || r.receipt || !r.products ||
        r.products != r.staged || r.products != r.submitted || r.rpcs != 1 || r.slot >= MuyuAneSlots ||
        !r.loadSequence || r.loadSequence >= r.sequence)
        return NO;
    if (!tag || strlen(tag) != 64 || strspn(tag, "0123456789abcdef") != 64 || !origin.pid ||
        origin.pid > INT32_MAX || origin.sequence != r.sequence || origin.callback > 1 ||
        r.sequence <= history->latest) {
        ++history->dropped;
        return NO;
    }
    unsigned i = 0;
    while (i < history->count && strcmp(tag, history->run[i].tag))
        ++i;
    if (i == history->count) {
        if (history->count == MuyuObservedLimit) {
            // New processes must not permanently exhaust the diagnostic
            // table. Only the oldest completed stream can be displaced.
            i = 0;
            for (unsigned j = 1; j < MuyuObservedLimit; ++j)
                if (history->run[j].sequence < history->run[i].sequence) i = j;
            history->run[i] = (MuyuObservedRun){0};
        } else
            ++history->count;
        memcpy(history->run[i].tag, tag, 65);
    }
    MuyuObservedRun *row = &history->run[i];
    if (r.sequence <= row->sequence || row->products > UINT64_MAX - r.products) {
        ++history->dropped;
        return NO;
    }
    ++row->frames;
    row->callbacks += origin.callback;
    row->products += r.products;
    row->sequence = r.sequence;
    history->latest = r.sequence;
    return YES;
}
static inline NSString *MuyuObservationSnapshot(const MuyuObservation *h, const MuyuExecutionStats *stats,
                                                int pid) {
    NSMutableString *s =
        [NSMutableString stringWithFormat:@"o%d %d %016llx %llu %llu %llu %u\n", h->compact ? 2 : 1, pid, stats->epoch,
                                          stats->revision, stats->attempts, h->dropped, h->count];
    for (unsigned i = 0; i < h->count; ++i) {
        const MuyuObservedRun *r = &h->run[i];
        [s appendFormat:@"o %s %llu %llu %llu %llu\n", r->tag, r->frames, r->callbacks, r->products,
                        r->sequence];
    }
    return s;
}

static inline NSString *MuyuTrafficSnapshot(const MuyuAneTraffic *t, const MuyuExecutionStats *stats, int pid) {
    if (!muyu_ane_traffic_idle(t)) return nil;
    static const char *const names[]={"open","create","populate","prepare","map","execute","other"};
    _Static_assert(sizeof(names)/sizeof(names[0]) == MuyuAneStageCount, "native stage table");
    NSMutableString *s = [NSMutableString stringWithFormat:@"t1 %d %016llx %llu %llu %llu\n",
        pid, stats->epoch, stats->revision, stats->attempts, t->generation];
    for (unsigned i=0; i<MuyuAneStageCount; ++i) {
        const MuyuAneStage *stage=t->stages+i;
        [s appendFormat:@"s %s %llu %llu %llu %08x\n",names[i],stage->started,stage->finished,
            stage->failed,stage->lastFailure];
    }
    return s;
}
