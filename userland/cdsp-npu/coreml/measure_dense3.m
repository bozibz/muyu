// SPDX-License-Identifier: BSD-2-Clause-Patent
// Isolated arithmetic comparison, independent of the application's planner.
// Timed region includes the public prediction, transport and host verifier.
#import "MuyuMIL.h"
#include "muyu_dense3.h"
#include "muyu_cdsprpc.h"
#include <stdio.h>
#include <time.h>
#ifdef MUYU_CDSP_HOST_MOCK
#include "dense3_mock.h"
#endif

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

static NSData *readFile(NSString *root, NSString *name, NSUInteger limit) {
    NSString *file = [root stringByAppendingPathComponent:name];
    NSDictionary *a = [[NSFileManager defaultManager] attributesOfItemAtPath:file error:NULL];
    if (![a.fileType isEqual:NSFileTypeRegular] || !a.fileSize || a.fileSize > limit) return nil;
    NSData *data = [NSData dataWithContentsOfFile:file];
    return data.length == a.fileSize ? data : nil;
}

static int idleStats(MuyuCdspStats *stats) {
    MuyuCdspStatus s = {};
    return !muyu_cdsp_query_status(NULL, &s, stats) && !s.active_invokes && !s.mapped_bytes &&
           !s.active_buffers && !stats->fault_count;
}

static int compare(NSString *model, BOOL compact, NSString *module, int n, char **folders) {
    NSString *x = nil, *y = nil;
    NSArray<NSData *> *params = MuyuMILReadDense3(
        readFile(model, @"model.mil", 65536), readFile(model, @"weights/weight.bin", 8 * 1024 * 1024), &x, &y);
    if (params.count != 6) return 66;
    MuyuDense3Layer layers[3];
    for (unsigned i = 0; i < 3; ++i) {
        NSData *w = params[2 * i], *b = params[2 * i + 1];
        layers[i] = (MuyuDense3Layer){w.bytes, b.bytes, w.length / 2, b.length / 2};
    }
    MuyuCdspStats a = {}, b = {};
    if (!idleStats(&a)) return 68;
    MuyuDense3Plan *plan = muyu_dense3_prepare(layers);
    if (!plan) return 66;
    MuyuNpuBatch *batch = NULL;
    int rc = 0;
    const char *file = module.fileSystemRepresentation;
    uint64_t first = muyu_npu_clean_batch_exits(), initial = muyu_npu_batch_rpcs();
    uint64_t start = now();
    for (int i = 0; i < n; ++i)
        @autoreleasepool {
            NSString *folder = @(folders[i]);
            NSData *input = readFile(folder, @"input.bin", 32768);
            if (input.length != 32768) {
                rc = 4;
                break;
            }
            uint16_t out[MuyuDense3Outputs];
            uint64_t tiles = 0, before = muyu_npu_batch_rpcs(), prev = muyu_npu_clean_batch_exits();
            memset(out, 0xff, sizeof(out));
            BOOL open = batch != NULL;
            uint64_t t = now();
            int err = (compact ? muyu_dense3_predict_compact : muyu_dense3_predict_ordered)(
                &batch, file, plan, input.bytes, MuyuDense3Inputs, out, MuyuDense3Outputs, &tiles);
            uint64_t elapsed = now() - t;
            if (err || !tiles || (compact && tiles != 48) || before + 1 != muyu_npu_batch_rpcs()) {
                fprintf(stderr, "prediction %d failed (%d)\n", i, err);
                rc = 7;
                break;
            }
            // No result from a reference file is ever submitted to a device.
            NSData *ref = readFile(folder, @"step.bin", sizeof(out));
            if (ref.length != sizeof(out) || memcmp(out, ref.bytes, sizeof(out))) {
                rc = 8;
                break;
            }
            printf("frame=%d phase=%s tiles=%llu rpc=1 matched=8192 ns=%llu\n", i,
                   open && prev == muyu_npu_clean_batch_exits() ? "warm" : "cold", tiles, elapsed);
        }
    uint64_t release = now();
    if (muyu_npu_end_batch(&batch)) rc = 10;
    uint64_t end = now();
    muyu_dense3_free(plan);
    if (rc) return rc;
    uint64_t exits = muyu_npu_clean_batch_exits() - first, rpc = muyu_npu_batch_rpcs() - initial;
    uint64_t listener = 0, remote = 0;
    muyu_cdsp_retry_counts(&listener, &remote);
    if (!idleStats(&b) || listener || remote || !exits || exits > rpc || rpc != (uint64_t)n ||
        b.mmap_total - a.mmap_total != 3 * exits || b.munmap_total - a.munmap_total != 3 * exits ||
        b.boot_successes != a.boot_successes || b.boot_attempts != a.boot_attempts)
        return 10;
#ifndef MUYU_CDSP_HOST_MOCK
    if (b.invoke_err - a.invoke_err != exits || b.invoke_ok - a.invoke_ok != rpc + 12 * exits ||
        b.invoke_total - a.invoke_total != rpc + 13 * exits)
        return 11;
#endif
    printf("profile=%s frames=%d rpc=%llu exits=%llu maps=%llu release_ns=%llu wall_ns=%llu\n",
           compact ? "compact" : "step", n, rpc, exits, b.mmap_total - a.mmap_total, end - release,
           end - start);
    return 0;
}
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 4 || argc > 35) return 64;
        BOOL compact = !strcmp(argv[1], "compact");
        if (!compact && strcmp(argv[1], "step")) return 64;
#ifdef MUYU_CDSP_HOST_MOCK
        const char *fixture = getenv("MUYU_CDSP_SHELL_PATH");
        if (!fixture) return 64;
        dense3_mock_begin();
        NSString *module = @(fixture);
        puts("transport=host-simulation");
#else
        NSString *root = NSBundle.mainBundle.executablePath.stringByDeletingLastPathComponent;
        NSString *module = [root
            stringByAppendingPathComponent:compact ? @MUYU_DENSE3_COMPACT_MODULE : @MUYU_DENSE3_STEP_MODULE];
        if (!module.isAbsolutePath || ![[NSFileManager defaultManager] isReadableFileAtPath:module]) return 66;
        puts("transport=direct-cdsp");
#endif
        int rc = compare(@(argv[2]), compact, module, argc - 3, argv + 3);
#ifdef MUYU_CDSP_HOST_MOCK
        dense3_mock_end();
#endif
        return rc;
    }
}
