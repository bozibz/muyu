// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <Foundation/Foundation.h>

// Retain only enough anonymous receipts to check one short, isolated
// prediction. No input, output, path, asset key or client identifier.
enum { MuyuReceiptLimit = 16 };
typedef enum {
    MuyuWriteNotRequested, MuyuWriteDenied, MuyuWriteGranted, MuyuWriteLegacy
} MuyuWriteState;

typedef struct {
    uint64_t sequence, products, staged, submitted, rpcs, loadSequence;
    const char *kind;
    unsigned procedure, slot, receipt;
    MuyuWriteState write;
} MuyuFrameReceipt;

typedef struct {
    uint64_t epoch, revision, attempts;
    MuyuFrameReceipt recent[MuyuReceiptLimit];
} MuyuExecutionStats;

static inline void MuyuRememberFrame(MuyuExecutionStats *stats, MuyuFrameReceipt receipt) {
    stats->recent[stats->attempts++ % MuyuReceiptLimit] = receipt;
}

// One atomic file per idle transition. Finish acknowledges the worker
// reply. The application must independently verify its final output.
static inline NSString *MuyuExecutionSnapshot(MuyuExecutionStats *stats, int pid,
    uint64_t completed, uint64_t total, uint64_t rpcs, uint64_t exits, uint64_t listener,
    uint64_t remote, uint64_t fp32Frames, uint64_t fp32Calls, uint64_t loaded, uint64_t rejected) {
    NSMutableString *text = [NSMutableString stringWithFormat:
        @"v1 %d %016llx %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
        pid,stats->epoch,++stats->revision,stats->attempts,completed,total,rpcs,exits,listener,
        remote,fp32Frames,fp32Calls,loaded,rejected];
    uint64_t first = stats->attempts > MuyuReceiptLimit ? stats->attempts-MuyuReceiptLimit : 0;
    for (uint64_t i=first; i<stats->attempts; ++i) {
        const MuyuFrameReceipt *r = &stats->recent[i % MuyuReceiptLimit];
        [text appendFormat:@"r %llu %llu %s %u %u %u %llu %llu %llu %llu %08x %llu\n",
            i+1,r->sequence,r->kind,r->procedure,r->slot,r->write,r->products,r->staged,
            r->submitted,r->rpcs,r->receipt,r->loadSequence];
    }
    return text;
}
