// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "test_image_ipc.h"
#include "muyu_npu_graph.h"
#include <stdio.h>
#include <mach/mach.h>

// Keep one extra reference per port so the send-right count can be
// checked after a rejected delivery, even when two slots alias.
static BOOL rejectedRights(MuyuImageGraph *graph, NSData *header, IOSurface *input, NSArray *outputs) {
    for (unsigned mode = 0; mode < 4; ++mode) {
        MuyuAneImageJob job = {.sequence = 9, .program = 1, .outputCount = (unsigned)outputs.count};
        mach_port_t ports[1 + MuyuAneImageOutputs] = {0};
        mach_port_urefs_t expected[1 + MuyuAneImageOutputs] = {0};
        for (unsigned i = 0; i <= job.outputCount; ++i) {
            if (mode == 0 && i == job.outputCount) break;
            if (mode == 1 && i == 2) {
                job.outputs[1] = job.outputs[0];
                if (mach_port_mod_refs(mach_task_self(), job.outputs[1], MACH_PORT_RIGHT_SEND, 1))
                    return NO;
                continue;
            }
            IOSurface *s = i ? outputs[i-1] : input;
            ports[i] = IOSurfaceCreateMachPort((__bridge IOSurfaceRef)s);
            if (!MACH_PORT_VALID(ports[i]) ||
                mach_port_get_refs(mach_task_self(), ports[i], MACH_PORT_RIGHT_SEND, &expected[i]) ||
                mach_port_mod_refs(mach_task_self(), ports[i], MACH_PORT_RIGHT_SEND, 1))
                return NO;
            if (i) job.outputs[i-1] = ports[i];
            else job.input = ports[i];
        }
        if (mode == 3) job.outputCount = UINT32_MAX;
        MuyuAneResult r = MuyuConsumeImageJob(&job, mode == 2 ? 2 : 1, graph, header, NULL, NULL, nil);
        if (r.calls || r.sequence != 9 || job.input) return NO;
        for (unsigned i = 0; i <= MuyuAneImageOutputs; ++i) {
            if (i && job.outputs[i-1]) return NO;
            if (!ports[i]) continue;
            mach_port_urefs_t refs = 0;
            if (mach_port_get_refs(mach_task_self(), ports[i], MACH_PORT_RIGHT_SEND, &refs) ||
                refs != expected[i] || mach_port_deallocate(mach_task_self(), ports[i]))
                return NO;
        }
    }
    puts("Rejected partial, duplicate, stale and oversized jobs with balanced send rights");
    return YES;
}

static IOSurface *makeSurface(const MuyuAneBufferInfo *buf) {
    uint32_t shape[6];
    uint64_t strides[5];
    memcpy(shape, buf->layout, sizeof(shape));
    memcpy(strides, buf->layout + 44, sizeof(strides));
    unsigned w = shape[4], h = shape[3] * (shape[0] == MuyuAneBGRA ? 1 : shape[2]);
    unsigned bpe = (unsigned)strides[3], row = (unsigned)strides[2];
    if (buf->bytes != h * row || strides[0] != buf->bytes || strides[4] != buf->bytes)
        return nil;
    return [[IOSurface alloc] initWithProperties:@{
        IOSurfacePropertyKeyWidth : @(w), IOSurfacePropertyKeyHeight : @(h),
        IOSurfacePropertyKeyBytesPerElement : @(bpe), IOSurfacePropertyKeyBytesPerRow : @(row),
        IOSurfacePropertyKeyPixelFormat : @(bpe == 4 ? 'BGRA' : 0)
    }];
}

static IOSurface *flatSurface(uint32_t length, uint32_t format) {
    return [[IOSurface alloc] initWithProperties:@{
        IOSurfacePropertyKeyWidth : @(length), IOSurfacePropertyKeyHeight : @1,
        IOSurfacePropertyKeyBytesPerElement : @1, IOSurfacePropertyKeyBytesPerRow : @(length),
        IOSurfacePropertyKeyAllocSize : @(length + 16384), IOSurfacePropertyKeyPixelFormat : @(format)
    }];
}

BOOL MuyuNativeImage(NSString *, NSString *, IOSurface *, NSArray<IOSurface *> *, NSError **);

int main(int argc, char **argv) {
    BOOL native = argc == 6 && !strcmp(argv[4], "--native");
    BOOL checkSource = argc == 8 && !strcmp(argv[5], "--source");
    BOOL ipc = (argc == 5 || checkSource) && !strcmp(argv[4], "--ipc");
    if (argc != 4 && !ipc && !native)
        return 64;
    @autoreleasepool {
        NSError *error = nil;
        MuyuImageGraph *g = nil;
        NSData *header = nil;
        if (!strcmp(argv[1], "--asset")) {
            if (checkSource) return 64;
            uint8_t create[MuyuAneCreateBytes] = {};
            MuyuAneAutoJob request = {};
            if (strlcpy(request.asset, argv[2], sizeof(request.asset)) >= sizeof(request.asset)) return 64;
            memcpy(create+MuyuAneCreatePath, request.asset, sizeof(request.asset));
            if (!muyu_ane_model_key(create, sizeof(create), request.key)) return 13;
            g = MuyuLoadCachedImage(&request, &header, &error);
            if (!g) return 14;
            puts("Verified shared-system image asset");
        } else {
            NSData *mil = [NSData dataWithContentsOfFile:@(argv[1])];
            NSData *weights = [NSData dataWithContentsOfFile:@(argv[2])];
            if (checkSource) {
                NSData *source = [NSData dataWithContentsOfFile:@(argv[6])];
                NSData *original = [NSData dataWithContentsOfFile:@(argv[7])];
                if (!MuyuImageCoefficientsMatch(source, original, mil, weights)) {
                    fprintf(stderr, "Source coefficient check failed\n");
                    return 10;
                }
                if (!MuyuImageOperationsMatch(source, mil)) {
                    fprintf(stderr, "Source graph check failed\n");
                    return 11;
                }
                puts("Source convolution coefficients and operations verified");
            }
            g = [MuyuImageGraph graphWithMIL:mil weights:weights error:&error];
            header = [NSData dataWithContentsOfFile:@"metadata"];
            if (![g matchesHWXLayout:header] || g.outputs.count < 2)
                return 1;
            if (header.length > 128*1024) {
                if (![g matchesHWXCoefficients:header]) return 12;
                puts("Full HWX convolution records verified");
            }
        }
        [MuyuDensePair configureModule:[NSFileManager.defaultManager.currentDirectoryPath
                                           stringByAppendingPathComponent:@"libmuyu_vector.so"]];
        if (!strcmp(argv[3], "--worker"))
            return MuyuImageChild(g, header);
        NSData *pixels = [NSData dataWithContentsOfFile:@(argv[3])];
        if (pixels.length != 4ull * g.width * g.height) return 1;
        MuyuAneImageLayout layout;
        if (!MuyuDescribeImage(g, header, &layout)) return 9;
        size_t size = muyu_ane_image_table_size(layout.outputs);
        __attribute__((objc_precise_lifetime)) NSMutableData *table = [NSMutableData dataWithLength:size];
        MuyuAneBufferInfo *buffers = table.mutableBytes;
        if (!muyu_ane_image_table(buffers, size, &layout)) return 9;
        const MuyuAneProcedureInfo *proc = (const MuyuAneProcedureInfo *)(buffers + layout.outputs + 1);
        if (proc->inputs != 1 || proc->inputIndices[0] || proc->outputs != layout.outputs ||
            ![table writeToFile:@"descriptors.bin" atomically:YES]) return 9;
        IOSurface *input = makeSurface(&buffers[0]);
        if (!input || input.allocationSize < (NSInteger)pixels.length || [input lockWithOptions:0 seed:NULL])
            return 2;
        void *address = input.baseAddress;
        if (address)
            memcpy(address, pixels.bytes, pixels.length);
        if ([input unlockWithOptions:0 seed:NULL] || !address)
            return 2;
        NSMutableArray<IOSurface *> *outputs = [NSMutableArray array];
        for (unsigned i = 0; i < proc->outputs; ++i) {
            if (proc->outputIndices[i] != i) return 9;
            const uint8_t *out = (const uint8_t *)(buffers + 1);
            MuyuAneBufferInfo port = {0};
            memcpy(&port.bytes, out + i * sizeof(port.bytes), sizeof(port.bytes));
            memcpy(port.layout, out + proc->outputs * offsetof(MuyuAneBufferInfo, layout)
                                    + i * sizeof(port.layout), sizeof(port.layout));
            IOSurface *s = checkSource ? flatSurface(port.bytes, 'L008') : makeSurface(&port);
            if (!s)
                return 3;
            [outputs addObject:s];
        }
#ifdef MUYU_CDSP_HOST_MOCK
        MuyuNpuBatch **slot = NULL;
#else
        MuyuNpuBatch *batch = NULL, **slot = &batch;
#endif
        NSMutableArray *bad = [outputs mutableCopy];
        bad[1] = bad[0];
        if (MuyuEvaluateImageSurfaces(g, header, input, bad, slot, &error, nil))
            return 4;
        [bad removeLastObject];
        if (MuyuEvaluateImageSurfaces(g, header, input, bad, slot, &error, nil))
            return 4;
        bad = [outputs mutableCopy];
        bad[bad.count - 1] = input;
        if (MuyuEvaluateImageSurfaces(g, header, input, bad, slot, &error, nil) || MuyuDensePair.hmxCalls)
            return 4;
        if (checkSource) {
            IOSurface *first = outputs[0];
            uint32_t length = (uint32_t)first.bytesPerRow;
            for (IOSurface *wrong in @[flatSurface(length, 'BGRA'), flatSurface(length - 64, 'L008')]) {
                bad = [outputs mutableCopy];
                bad[0] = wrong;
                if (MuyuEvaluateImageSurfaces(g, header, input, bad, slot, &error, nil) || MuyuDensePair.hmxCalls)
                    return 4;
            }
        }
        if (ipc && !rejectedRights(g, header, input, outputs)) return 8;
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        uint64_t calls = 0;
        BOOL ok = native ? MuyuNativeImage(@(argv[2]), @(argv[5]), input, outputs, &error) : ipc ? MuyuImageParent(argv, input, outputs, &calls)
                      : MuyuEvaluateImageSurfaces(g, header, input, outputs, slot, &error, nil);
        if (!ipc) calls = MuyuDensePair.hmxCalls;
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
#ifndef MUYU_CDSP_HOST_MOCK
        if (muyu_npu_end_batch(slot))
            return 5;
#endif
        if (!ok) {
            fprintf(stderr, "surface evaluation failed: %s\n", error.description.UTF8String ?: "surface layout");
            return 6;
        }
        if (native) printf("ANE surfaces=%lu elapsed=%.3f s\n", outputs.count, elapsed / 1e9);
        else printf("surfaces=%lu products=%llu elapsed=%.3f s\n", outputs.count, calls, elapsed / 1e9);
        for (NSUInteger i = 0; i < outputs.count; ++i) {
            IOSurface *s = outputs[i];
            if ([s lockWithOptions:kIOSurfaceLockReadOnly seed:NULL])
                return 7;
            NSData *raw = s.baseAddress ? [NSData dataWithBytes:s.baseAddress length:s.bytesPerRow * s.height] : nil;
            if ([s unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL] ||
                ![raw writeToFile:[NSString stringWithFormat:@"surface%lu.bin", i] atomically:YES])
                return 7;
        }
    }
    return 0;
}
