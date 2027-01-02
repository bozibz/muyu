// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuOrientation.h"
#import "MuyuAneCache.h"
#include "muyu_npu_graph.h"

// Cross-check the generated driver descriptors against the compiler's
// records, independently of the model's own layout validation.
static BOOL checkDescriptors(NSData *hwx, unsigned classes) {
    BOOL cj = classes == MuyuAneCJChannels;
    unsigned total = cj ? 122 : 66;
    NSMutableData *table = [NSMutableData dataWithLength:cj ? muyu_ane_cj_table_size() : muyu_ane_orient_table_size()];
    if (!(cj ? muyu_ane_cj_table(table.mutableBytes,table.length) : muyu_ane_orient_table(table.mutableBytes,table.length,classes)) || hwx.length < 32) return NO;
    const uint8_t *base = table.bytes, *cmd = (const uint8_t *)hwx.bytes + 32;
    size_t left = hwx.length - 32;
    unsigned count = 0;
    uint32_t h[8];
    memcpy(h,hwx.bytes,sizeof(h));
    for (unsigned i=0; i<h[4]; ++i) {
        uint32_t t[34];
        if (left < 8) return NO;
        memcpy(t,cmd,8);
        if (t[1] < 8 || t[1] > left) return NO;
        if (t[0] == 4) {
            if (t[1] < sizeof(t)) return NO;
            memcpy(t,cmd,sizeof(t));
            if (t[2] == 3) {
                if (count >= total || t[8] >= t[1] || !memchr(cmd+t[8],0,t[1]-t[8])) return NO;
                unsigned j = count%3, n = j == 2 ? 22 : 44;
                unsigned idx = j == 2 ? count/3 : (count/3)*2+j;
                const uint8_t *group = base + (j == 2 ? 44*660 : 0);
                if (cj) {
                    n = MuyuAneCJCount;
                    idx = count/2;
                    group = base + (count%2)*n*sizeof(MuyuAneBufferInfo);
                    const MuyuAneProcedureInfo *procs = (const void *)(base+total*sizeof(MuyuAneBufferInfo));
                    if (t[6] >= t[1] || !memchr(cmd+t[6],0,t[1]-t[6]) ||
                        strcmp(procs[idx].name,(const char *)cmd+t[6])) return NO;
                }
                if (memcmp(group+4*idx,cmd+128,4) ||
                    strncmp((const char *)group+n*44+idx*512,(const char *)cmd+t[8],512) ||
                    memcmp(group+n*556+idx*104,cmd+36,84)) return NO;
                ++count;
            }
        }
        cmd += t[1];
        left -= t[1];
    }
    return count == total;
}

#ifdef MUYU_CDSP_HOST_MOCK
#import <IOSurface/IOSurface.h>
#import <IOSurface/IOSurfaceObjC.h>

static IOSurface *surface(unsigned width, unsigned height, unsigned pitch, NSData *data) {
    unsigned element = height == 1 ? 1 : 2;
    IOSurface *s = [[IOSurface alloc] initWithProperties:@{
        (id)kIOSurfaceWidth:@(width), (id)kIOSurfaceHeight:@(height),
        (id)kIOSurfaceBytesPerRow:@(pitch), (id)kIOSurfaceBytesPerElement:@(element),
        (id)kIOSurfacePixelFormat:@(element == 1 ? 'L008' : 'L00h')}];
    assert(s && s.allocationSize >= pitch*height && ![s lockWithOptions:0 seed:NULL]);
    if (data) {
        assert(data.length == pitch*height);
        memcpy(s.baseAddress,data.bytes,data.length);
    } else memset(s.baseAddress,0xa5,pitch*height);
    assert(![s unlockWithOptions:0 seed:NULL]);
    return s;
}

static NSData *viaSurfaces(MuyuOrientation *model, unsigned proc, NSData *input, NSData *pe) {
    BOOL cj = model.classes == MuyuAneCJChannels;
    unsigned w = model.widths[proc].unsignedIntValue;
    unsigned bytes = muyu_ane_orient_bytes(proc,cj ? 1 : 2,model.classes);
    unsigned rows = cj ? 4*((w+3)/4) : w;
    BOOL flat = w==9 || w==128;
    IOSurface *src = flat ? surface(input.length,1,input.length,input) : surface(w,128,input.length/128,input);
    IOSurface *pos = cj ? nil : surface(128,5000,256,pe);
    IOSurface *dst = flat ? surface(bytes,1,bytes,nil) : surface(model.classes,rows,bytes/rows,nil);
    unsigned last = w==9 ? 3 : 2;
    for (unsigned attempt=0; attempt<=last; ++attempt) {
        MuyuAneImageJob job = {1,2,3,cj ? 1u : 2u,0,{}};
        job.input = IOSurfaceCreateMachPort((__bridge IOSurfaceRef)src);
        if (pos) job.outputs[0] = IOSurfaceCreateMachPort((__bridge IOSurfaceRef)pos);
        if (attempt) job.outputs[job.outputCount-1] = IOSurfaceCreateMachPort((__bridge IOSurfaceRef)dst);
        assert(job.input && (!pos || job.outputs[0]) && (!attempt || job.outputs[job.outputCount-1]));
        __block unsigned checks = 0;
        uint64_t calls = MuyuConsumeSequenceJob(model,&job,attempt==1 ? 3 : 2,proc,NULL,^BOOL{
            ++checks;
            return attempt == last;
        });
        assert(checks == (attempt>=2));
        assert(!job.input && !job.outputs[0] && !job.outputs[1]);
        if (attempt<2) assert(!calls && !MuyuDensePair.hmxCalls);
        else if (attempt == last) assert(calls);
        else {
            assert(!calls && MuyuDensePair.hmxCalls);
            assert(![dst lockWithOptions:kIOSurfaceLockReadOnly seed:NULL]);
            for (unsigned i=0; i<bytes; ++i) assert(((const uint8_t *)dst.baseAddress)[i]==0xa5);
            assert(![dst unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL]);
            puts("stale sequence left output unchanged");
        }
    }
    assert(![dst lockWithOptions:kIOSurfaceLockReadOnly seed:NULL]);
    NSData *out = [NSData dataWithBytes:dst.baseAddress length:bytes];
    assert(![dst unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL]);
    return out;
}
#endif

int main(int argc, char **argv) {
    if (argc != 5 && argc != 6) return 64;
    @autoreleasepool {
        NSData *hwx = nil, *mil = nil, *blob = nil;
        if (argc == 5) {
            if (strcmp(argv[1], "--asset")) return 64;
            MuyuAneAutoJob request = {};
            uint8_t create[MuyuAneCreateBytes] = {};
            if (strlcpy(request.asset, argv[2], sizeof(request.asset)) >= sizeof(request.asset)) return 64;
            memcpy(create + MuyuAneCreatePath, request.asset, sizeof(request.asset));
            if (!muyu_ane_model_key(create, sizeof(create), request.key) ||
                !MuyuOrientationFiles(&request, &hwx, &mil, &blob)) return 1;
        } else {
            hwx = [NSData dataWithContentsOfFile:@(argv[1])];
            mil = [NSData dataWithContentsOfFile:@(argv[2])];
            blob = [NSData dataWithContentsOfFile:@(argv[3])];
        }
        MuyuOrientation *model = [MuyuOrientation modelWithAsset:hwx mil:mil weights:blob];
        if (!model || !checkDescriptors(hwx,model.classes)) return 2;
        NSData *input = [NSData dataWithContentsOfFile:@(argv[argc-2])];
        NSData *pe = [NSData dataWithContentsOfFile:@(argv[argc-1])];
        NSUInteger proc = [model.widths indexOfObject:@(input.length / 256)];
        if (proc == NSNotFound) return 3;
        if (model.classes == MuyuAneCJChannels) {
            unsigned w = muyu_ane_cj_width((unsigned)proc);
            if (input.length != 256*w) return 3;
            NSMutableData *padded = [NSMutableData dataWithLength:muyu_ane_cj_bytes((unsigned)proc,0)];
            for (unsigned i=0; i<128; ++i)
                memcpy((uint8_t *)padded.mutableBytes+i*padded.length/128,(const uint8_t *)input.bytes+i*2*w,2*w);
            input = padded;
            pe = nil;
        }
        [MuyuDensePair configureModule:[NSFileManager.defaultManager.currentDirectoryPath
            stringByAppendingPathComponent:@"libmuyu_vector.so"]];
        NSError *error = nil;
#ifdef MUYU_CDSP_HOST_MOCK
        MuyuNpuBatch **slot = NULL;
        NSMutableData *changed = [blob mutableCopy];
        ((uint8_t *)changed.mutableBytes)[128] ^= 1;
        if ([MuyuOrientation modelWithAsset:hwx mil:mil weights:changed] ||
            [MuyuOrientation modelWithAsset:[hwx subdataWithRange:NSMakeRange(0,131072)] mil:mil weights:blob] ||
            [model evaluateImages:input positions:pe procedure:(unsigned)model.widths.count batch:slot error:&error] ||
            [model evaluateImages:input positions:input procedure:(unsigned)proc batch:slot error:&error] ||
            [model evaluateImages:input positions:pe procedure:(unsigned)(proc ? 0 : 1) batch:slot error:&error] ||
            MuyuDensePair.hmxCalls) return 4;
#else
        MuyuNpuBatch *batch = NULL, **slot = &batch;
#endif
#ifdef MUYU_CDSP_HOST_MOCK
        NSData *out = viaSurfaces(model,(unsigned)proc,input,pe);
#else
        NSData *out = [model evaluateImages:input positions:pe procedure:(unsigned)proc batch:slot error:&error];
        if (muyu_npu_end_batch(slot)) return 5;
#endif
        printf("procedure=%lu products=%llu evaluations=%llu bytes=%lu\n", proc, MuyuDensePair.hmxCalls,
               MuyuDensePair.completedEvaluations, out.length);
        if (!out || !MuyuDensePair.hmxCalls) {
            fprintf(stderr, "orientation failed: %s\n", error.description.UTF8String ?: "layout");
            return 6;
        }
        return [out writeToFile:@"orientation.bin" atomically:YES] ? 0 : 7;
    }
}
