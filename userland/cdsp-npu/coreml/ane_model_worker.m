// SPDX-License-Identifier: BSD-2-Clause-Patent
// Serve the system ANEDriverRoot. Foreground mode stops on stdin, launchd
// mode drains the current request on SIGTERM before closing the connection.
#import "MuyuAneCache.h"
#import "MuyuImagePorts.h"
#import "MuyuOrientation.h"
#import "MuyuExecutionStats.h"
#import "MuyuObservation.h"
#include "MuyuAnePlanes.h"
#import "MuyuAneProgram.h"
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <IOSurface/IOSurfaceObjC.h>
#include "muyu_npu_graph.h"
#include "MuyuAneBoot.h"
#include <sys/sysctl.h>
#include <unistd.h>
#include <dlfcn.h>
#include <stdio.h>
#include <poll.h>
#include <errno.h>
#include <signal.h>

static volatile sig_atomic_t stopping;
static void requestStop(int signo) {
    (void)signo;
    stopping = 1;
}

@protocol NativeModel
+ (id)modelAtURL:(NSURL *)url key:(id)key;
- (NSString *)cacheURLIdentifier;
- (NSDictionary *)modelAttributes;
@end
@protocol NativeClient
+ (id)sharedConnection;
- (BOOL)compileModel:(id)model options:(NSDictionary *)options qos:(unsigned)qos error:(NSError **)error;
@end

static BOOL vectorLayout(id list, unsigned channels) {
    if (![list isKindOfClass:NSArray.class] || [list count] != 1)
        return NO;
    NSDictionary *v = [list firstObject];
    if (![v isKindOfClass:NSDictionary.class] || ![v[@"Type"] isEqual:@"Float16"])
        return NO;
    for (NSString *k in @[@"Batches", @"Width", @"Height", @"Depth", @"Interleave"])
        if (![v[k] isEqual:@1])
            return NO;
    return [v[@"Channels"] isEqual:@(channels)] && [v[@"PlaneCount"] isEqual:@(channels)] &&
           [v[@"PlaneStride"] isEqual:@64] && [v[@"RowStride"] isEqual:@64] &&
           [v[@"BatchStride"] isEqual:@(channels * 64)] && [v[@"DepthStride"] isEqual:@(channels * 64)];
}

static BOOL identify(NSString *directory, MuyuAneRegistration *registration) {
    if (!dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine",
                RTLD_NOW))
        return NO;
    Class<NativeModel> type = (Class)NSClassFromString(@"_ANEModel");
    Class<NativeClient> clientType = (Class)NSClassFromString(@"_ANEClient");
    id<NativeModel> model = [type modelAtURL:[NSURL fileURLWithPath:directory] key:nil];
    id<NativeClient> client = [clientType sharedConnection];
    NSError *error = nil;
    if (!model || ![client compileModel:model options:@{} qos:21 error:&error]) {
        fprintf(stderr, "ANE compile: %s\n", error.localizedDescription.UTF8String ?: "unavailable");
        return NO;
    }
    NSArray *networks = model.modelAttributes[@"NetworkStatusList"];
    if (![networks isKindOfClass:NSArray.class] || networks.count != 1 ||
        ![networks.firstObject isKindOfClass:NSDictionary.class] ||
        !vectorLayout(networks.firstObject[@"LiveInputList"], registration->inputChannels) ||
        !vectorLayout(networks.firstObject[@"LiveOutputList"], registration->outputChannels)) {
        fprintf(stderr, "unsupported native tensor layout\n");
        return NO;
    }
    NSString *cache = model.cacheURLIdentifier;
    if (![cache isKindOfClass:NSString.class] || cache.length != 2 * MuyuAneKeyBytes + 1 ||
        ![cache canBeConvertedToEncoding:NSASCIIStringEncoding])
        return NO;
    const char *s = cache.UTF8String;
    if (!s || s[MuyuAneKeyBytes] != '_' || !muyu_ane_key_valid(s) ||
        !muyu_ane_key_valid(s + MuyuAneKeyBytes + 1))
        return NO;
    memcpy(registration->key, s, MuyuAneKeyBytes);
    return YES;
}

// Each planar FP16 row is aligned to 64 bytes. Ignore padding on both paths.
static BOOL transfer(IOSurface *surface, MLMultiArray *vector, BOOL readInput, BOOL rowVector) {
    const size_t width = rowVector ? (size_t)vector.count : vector.shape.lastObject.unsignedIntegerValue;
    const size_t row = width <= 64 ? muyu_ane_row_bytes((uint32_t)width) : 0;
    if (!surface || surface.planeCount || !row || vector.count <= 0 || vector.count % width ||
        (size_t)vector.count / width > (size_t)surface.allocationSize / row)
        return NO;
    const IOSurfaceLockOptions flags = readInput ? kIOSurfaceLockReadOnly : 0;
    if ([surface lockWithOptions:flags seed:NULL])
        return NO;
    uint8_t *bytes = surface.baseAddress;
    float *values = vector.dataPointer;
    if (bytes) {
        for (size_t i = 0; i < (size_t)vector.count; ++i) {
            size_t offset = row * (i / width) + 2 * (i % width);
            _Float16 value;
            if (readInput) {
                memcpy(&value, bytes + offset, sizeof(value));
                values[i] = value;
            } else {
                value = values[i];
                memcpy(bytes + offset, &value, sizeof(value));
            }
        }
    }
    return ![surface unlockWithOptions:flags seed:NULL] && bytes;
}

static MLMultiArray *array(unsigned channels, unsigned height, unsigned width) {
    return [[MLMultiArray alloc] initWithShape:@[ @1, @1, @(channels), @(height), @(width) ]
                                      dataType:MLMultiArrayDataTypeFloat32 error:NULL];
}

static uint64_t evaluate(MuyuDensePair *pair, IOSurface *input, IOSurface *output, MuyuNpuBatch **batch, BOOL (^beginWrite)(void)) {
    unsigned inChannels = pair.rowVector ? 1 : pair.inputCount;
    unsigned outChannels = pair.rowVector ? 1 : pair.outputCount;
    MuyuAneSpatial in = {pair.inputHeight, pair.rowVector ? pair.inputCount : pair.inputWidth};
    MuyuAneSpatial out = {pair.outputHeight, pair.rowVector ? pair.outputCount : pair.outputWidth};
    unsigned dtype = pair.fp32Surfaces ? MuyuAneFP32 : MuyuAneFP16;
    unsigned inBytes = muyu_ane_typed_plane_bytes(inChannels, in, dtype);
    unsigned outBytes = muyu_ane_typed_plane_bytes(outChannels, out, dtype);
    if (!input || !output || input.surfaceID == output.surfaceID || input.planeCount || output.planeCount ||
        !inBytes || !outBytes || input.allocationSize < inBytes || output.allocationSize < outBytes)
        return 0;
    NSMutableData *x = [NSMutableData dataWithLength:2ull*inChannels*in.height*in.width];
    if ([input lockWithOptions:kIOSurfaceLockReadOnly seed:NULL]) return 0;
    BOOL copied = muyu_ane_copy_typed_planes(x.mutableBytes, x.length, input.baseAddress, input.allocationSize,
                                       inChannels, in, dtype, true);
    if ([input unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL] || !copied) return 0;
    uint64_t before = MuyuDensePair.hmxCalls;
    NSError *error = nil;
    NSData *y = [pair evaluatePacked:x batch:batch error:&error];
    if (!y || MuyuDensePair.hmxCalls <= before) {
        fprintf(stderr, "HMX: %s\n", error.localizedDescription.UTF8String ?: "evaluation failed");
        return 0;
    }
    if ([output lockWithOptions:0 seed:NULL]) return 0;
    void *dst = output.baseAddress;
    copied = dst && (!beginWrite || beginWrite()) && muyu_ane_copy_typed_planes(dst, output.allocationSize, y.bytes, y.length,
                                  outChannels, out, dtype, false);
    if ([output unlockWithOptions:0 seed:NULL] || !copied) return 0;
    return MuyuDensePair.hmxCalls - before;
}

static IOSurface *planes(unsigned channels) {
    return [[IOSurface alloc] initWithProperties:@{
        IOSurfacePropertyKeyWidth : @1, IOSurfacePropertyKeyHeight : @(channels),
        IOSurfacePropertyKeyBytesPerElement : @2, IOSurfacePropertyKeyBytesPerRow : @64
    }];
}

static int checkPlanes(MuyuDensePair *pair) {
    NSData *data = [NSData dataWithContentsOfFile:@"digits.json"];
    NSArray *cases = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:NULL] : nil;
    if (cases.count != 100)
        return 6;
    IOSurface *input = planes(pair.inputCount), *output = planes(pair.outputCount);
    MLMultiArray *x = array(pair.inputCount, pair.inputHeight, pair.inputWidth);
    MLMultiArray *y = array(pair.outputCount, pair.outputHeight, pair.outputWidth);
    if (!input || !output || !x || !y)
        return 7;
    uint64_t total = 0;
    for (NSDictionary *item in cases) @autoreleasepool {
        NSArray *pixels = item[@"pixels"], *scores = item[@"scores"];
        if (pixels.count != pair.inputCount || scores.count != pair.outputCount)
            return 8;
        for (unsigned i = 0; i < pair.inputCount; ++i)
            x[i] = pixels[i];
        if (!transfer(input, x, NO, pair.rowVector))
            return 9;
        uint64_t calls = evaluate(pair, input, output, NULL, nil);
        if (!calls || !transfer(output, y, YES, pair.rowVector))
            return 10;
        for (unsigned i = 0; i < pair.outputCount; ++i)
            if (y[i].floatValue != [scores[i] floatValue])
                return 11;
        total += calls;
    }
    printf("direct planar FP16 scores=%lu HMX=%llu\n", (unsigned long)cases.count * pair.outputCount,
           (unsigned long long)total);
    return 0;
}

// The launchd job runs in a private directory. Preserve the legacy counters
// for earlier clients and publish one coherent snapshot for new checks.
static void publishStats(uint64_t completed, uint64_t total, const uint64_t *loads,
                         uint64_t fp32Frames, uint64_t fp32Calls, MuyuExecutionStats *stats) {
    uint64_t rpcs = muyu_npu_batch_rpcs(), exits = muyu_npu_clean_batch_exits();
    NSString *rpc = [NSString stringWithFormat:@"%d %llu\n", getpid(), rpcs];
    [rpc writeToFile:@"products.stats" atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    NSString *native = [NSString stringWithFormat:@"%d %llu %llu\n", getpid(), fp32Frames, fp32Calls];
    [native writeToFile:@"fp32.stats" atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    NSMutableString *counts = [NSMutableString stringWithFormat:@"%d", getpid()];
    for (unsigned i = 0; i < MuyuCacheCount; ++i)
        [counts appendFormat:@" %llu", loads[i]];
    [counts appendString:@"\n"];
    [counts writeToFile:@"loads.stats" atomically:YES encoding:NSUTF8StringEncoding error:NULL];

    uint64_t listener, remote;
    muyu_cdsp_retry_counts(&listener, &remote);
    NSString *line = [NSString stringWithFormat:@"%d %llu %llu %llu %llu %llu\n",
                      getpid(), completed, total, exits, listener, remote];
    [line writeToFile:@"idle.stats" atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    uint64_t rejected = 0;
    for (unsigned i=0; i<MuyuCacheCount; ++i)
        if (i != MuyuCacheLoaded) rejected += loads[i];
    NSString *snapshot = MuyuExecutionSnapshot(stats,getpid(),completed,total,rpcs,exits,
        listener,remote,fp32Frames,fp32Calls,loads[MuyuCacheLoaded],rejected);
    if (![snapshot writeToFile:@"execution.stats" atomically:YES encoding:NSUTF8StringEncoding error:NULL])
        fprintf(stderr,"execution snapshot unavailable\n");
}

static int serve(MuyuDensePair *pair, uint64_t program, io_connect_t worker, BOOL resident, BOOL boot,
                 BOOL observe, BOOL compact) {
    kern_return_t rc = 0;
    uint64_t completed = 0, total = 0, fp32Frames = 0, fp32Calls = 0;
    struct pollfd stop = {.fd = 0, .events = POLLIN};
    const BOOL automatic = pair == nil;
    BOOL announced = NO, dirty = boot, extended = automatic, multi = automatic, guarded = automatic;
    // Slots own immutable model objects, never ports or DMA mappings.
    // Only the active program can have an open UserPD batch.
    uint64_t ids[MuyuAneSlots] = {};
    uint64_t loadSequence[MuyuAneSlots] = {};
    MuyuDensePair *pairs[MuyuAneSlots] = {};
    MuyuImageGraph *images[MuyuAneSlots] = {};
    NSData *layouts[MuyuAneSlots] = {};
    MuyuOrientation *orientations[MuyuAneSlots] = {};
    MuyuOrientation *orientation = nil;
    MuyuImageGraph *image = nil;
    NSData *metadata = nil;
    uint64_t loads[MuyuCacheCount] = {};
    MuyuExecutionStats stats = {};
    MuyuObservation history = {.compact=compact};
    MuyuAneTraffic traffic = {};
    if (boot) arc4random_buf(&stats.epoch,sizeof(stats.epoch));
    MuyuNpuBatch *batch = NULL;
    if (!automatic)
        printf("registered Espresso input=%u output=%u\n", pair.inputCount, pair.outputCount);
    fflush(stdout);
    for (;;) @autoreleasepool {
        if (stopping)
            break;
        int ready = resident ? 0 : poll(&stop, 1, 0);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready != 0)
            break;
        MuyuAneObservedDelivery delivery = {};
        const size_t expected = observe ? sizeof(delivery) : extended ? sizeof(delivery.payload) :
            (automatic ? sizeof(delivery.payload.base) : sizeof(delivery.payload.base.job));
        size_t size = expected;
        unsigned take = observe ? MuyuAneObservedTake : guarded ? MuyuAneGuardedTake :
            multi ? MuyuAneMultiTake : extended ? MuyuAneImageTake : (automatic ? MuyuAneAutoTake : MuyuAneTake);
        rc = IOConnectCallStructMethod(worker, take, NULL, 0, &delivery, &size);
        if (!observe && !announced && extended && (rc == kIOReturnNotOpen || rc == kIOReturnUnsupported)) {
            if (guarded) guarded = NO;
            else if (multi) multi = NO;
            else extended = NO;
            continue;
        }
        // Only announce after the driver has granted exclusive ownership.
        if (automatic && !announced && (rc == kIOReturnTimeout || (!rc && size == expected))) {
            printf("automatic Espresso worker ready\n");
            fflush(stdout);
            announced = YES;
        }
        if (rc == kIOReturnTimeout || (stopping && rc == kIOReturnAborted)) {
            rc = 0;
            if (muyu_npu_end_batch(&batch)) {
                rc = kIOReturnIOError;
                break;
            }
            // Read only on the existing idle transition. An arriving
            // request takes priority over publication of this snapshot.
            if (compact && !stopping) {
                MuyuAneTraffic current = {};
                size_t bytes = sizeof(current);
                rc=IOConnectCallStructMethod(worker,MuyuAneReadTraffic,NULL,0,&current,&bytes);
                if (rc == kIOReturnBusy) {
                    rc=0;
                    continue;
                }
                if (rc || bytes!=sizeof(current) || !muyu_ane_traffic_idle(&current)) {
                    if (!rc) rc=kIOReturnBadArgument;
                    break;
                }
                if (memcmp(&traffic,&current,sizeof(current))) {
                    traffic=current;
                    dirty=YES;
                }
            }
            if (dirty) {
                publishStats(completed, total, loads, fp32Frames, fp32Calls, &stats);
                if (observe && ![MuyuObservationSnapshot(&history,&stats,getpid())
                        writeToFile:@"observation.stats" atomically:YES encoding:NSUTF8StringEncoding error:NULL])
                    fprintf(stderr,"observation snapshot unavailable\n");
                if (compact && !stopping && ![MuyuTrafficSnapshot(&traffic,&stats,getpid())
                        writeToFile:@"traffic.stats" atomically:YES encoding:NSUTF8StringEncoding error:NULL])
                    fprintf(stderr,"traffic snapshot unavailable\n");
                dirty = NO;
            }
            continue;
        }
        if (rc || size != expected) {
            if (!rc)
                rc = kIOReturnBadArgument;
            break;
        }
        MuyuAneImageDelivery packet = delivery.payload;
        MuyuAneJob job = packet.base.job;
        if (automatic && !job.program) {
            if (muyu_npu_end_batch(&batch)) {
                rc = kIOReturnIOError;
                break;
            }
            if (multi && job.transaction >= MuyuAneSlots) {
                rc = kIOReturnBadArgument;
                break;
            }
            unsigned slot = multi ? (unsigned)job.transaction : 0;
            loadSequence[slot] = job.sequence;
            ids[slot] = 0;
            pairs[slot] = nil;
            orientations[slot] = orientation = nil;
            images[slot] = nil;
            layouts[slot] = nil;
            MuyuAneLoadedInfo reply = {.sequence = job.sequence};
            NSError *error = nil;
            MuyuCacheStage stage;
            image = nil;
            metadata = nil;
            pair = MuyuLoadCachedGraph(&packet.base, &reply, &stage, &error);
            if (multi && !pair) {
                NSData *asset = nil, *mil = nil, *weights = nil;
                if (MuyuOrientationFiles(&packet.base,&asset,&mil,&weights))
                    orientation = [MuyuOrientation modelWithAsset:asset mil:mil weights:weights];
                BOOL cj = orientation.classes == MuyuAneCJChannels;
                unsigned count = cj ? MuyuAneCJCount : MuyuAneOrientCount;
                if (orientation && orientation.widths.count == count) {
                    BOOL valid = YES;
                    for (unsigned p = 0; p < count; ++p)
                        if (orientation.widths[p].unsignedIntValue != (cj ? muyu_ane_cj_width(p) : muyu_ane_orient_width(p))) valid = NO;
                    if (valid) {
                        MuyuAneOrientReply answer = {.sequence = job.sequence};
                        memcpy(answer.key,packet.base.key,sizeof(answer.key));
                        do { arc4random_buf(&answer.program,sizeof(answer.program)); } while (!answer.program);
                        rc = IOConnectCallStructMethod(worker,cj ? MuyuAneLoadedCJ : orientation.classes == 439 ? MuyuAneLoadedLatin : MuyuAneLoadedOrientation,&answer,sizeof(answer),NULL,NULL);
                        dirty = boot;
                        if (!rc) {
                            ids[slot] = program = answer.program;
                            orientations[slot] = orientation;
                            ++loads[MuyuCacheLoaded];
                            continue;
                        }
                        if (rc != kIOReturnNotFound && rc != kIOReturnBadArgument && rc != kIOReturnUnsupported) break;
                    }
                }
                orientation = nil;
            }
            if (extended && !pair) {
                MuyuAneImageReply answer = {.sequence = job.sequence};
                image = MuyuLoadCachedImage(&packet.base, &metadata, &error);
                if (image && MuyuDescribeImage(image, metadata, &answer.layout)) {
                    memcpy(answer.key, packet.base.key, sizeof(answer.key));
                    do { arc4random_buf(&answer.program, sizeof(answer.program)); } while (!answer.program);
                    rc = IOConnectCallStructMethod(worker, MuyuAneLoadedImage, &answer, sizeof(answer), NULL, NULL);
                    dirty = boot;
                    if (!rc) {
                        program = answer.program;
                        if (multi) {
                            ids[slot] = program;
                            images[slot] = image;
                            layouts[slot] = metadata;
                        }
                        ++loads[MuyuCacheLoaded];
                        printf("loaded image convolutions=%u outputs=%u\n", image.convolutions, answer.layout.outputs);
                        fflush(stdout);
                        continue;
                    }
                    ++loads[MuyuCacheDriver];
                    if (rc != kIOReturnNotFound && rc != kIOReturnBadArgument) break;
                }
                image = nil;
                metadata = nil;
                reply = (MuyuAneLoadedInfo){.sequence = job.sequence};
            }
            dirty = boot;
            program = reply.model.program;
            if (pair && (pair.fp32Surfaces || pair.rowVector || pair.inputHeight != 1 || pair.inputWidth != 1 ||
                         pair.outputHeight != 1 || pair.outputWidth != 1)) {
                MuyuAneSpatialReply spatial = {reply, {pair.inputHeight, pair.inputWidth},
                                               {pair.outputHeight, pair.outputWidth}};
                if (pair.rowVector) {
                    spatial.input.width = pair.inputCount;
                    spatial.output.width = pair.outputCount;
                }
                uint32_t selector = pair.fp32Surfaces ? MuyuAneLoadedSpatialFP32 : MuyuAneLoadedSpatial;
                rc = IOConnectCallStructMethod(worker, selector, &spatial, sizeof(spatial), NULL, NULL);
                if (rc == kIOReturnBadArgument || rc == kIOReturnUnsupported) {
                    pair = nil;
                    program = 0;
                    reply = (MuyuAneLoadedInfo){.sequence = job.sequence};
                    rc = IOConnectCallStructMethod(worker, MuyuAneLoaded, &reply, sizeof(reply), NULL, NULL);
                }
            } else {
                rc = IOConnectCallStructMethod(worker, MuyuAneLoaded, &reply, sizeof(reply), NULL, NULL);
            }
            if (stage == MuyuCacheLoaded && (!pair || rc))
                stage = MuyuCacheDriver;
            ++loads[stage];
            if (rc == kIOReturnNotFound || rc == kIOReturnBadArgument) {
                pair = nil;
                program = 0;
                rc = 0;
                continue;
            }
            if (rc)
                break;
            if (pair && multi) {
                ids[slot] = program;
                pairs[slot] = pair;
            }
            if (pair)
                printf("loaded input=%u output=%u after frames=%llu HMX=%llu\n", pair.inputCount,
                       pair.outputCount, (unsigned long long)completed, (unsigned long long)total);
            else
                printf("unsupported cache entry: %s\n", error.localizedDescription.UTF8String ?: "layout or files");
            fflush(stdout);
            continue;
        }
        dirty = boot;
        if (multi && program != job.program) {
            unsigned slot = muyu_ane_find_program(ids, job.program);
            int status = muyu_npu_end_batch(&batch);
            // On failure leave the job unbound. The standard completion
            // path must still dispose of every delivered surface right.
            BOOL found = !status && slot < MuyuAneSlots;
            program = found ? ids[slot] : 0;
            pair = found ? pairs[slot] : nil;
            orientation = found ? orientations[slot] : nil;
            image = found ? images[slot] : nil;
            metadata = found ? layouts[slot] : nil;
        }
        uint64_t sequence = job.sequence;
#ifdef MUYU_DENSE3
        uint64_t verifiedBefore = MuyuDensePair.dense3Verified, rejectedBefore = MuyuDensePair.dense3Rejected;
#endif
        uint64_t productsBefore = MuyuDensePair.hmxCalls, rpcsBefore = muyu_npu_batch_rpcs();
        MuyuFrameReceipt receipt = {.sequence=sequence, .kind="graph",
                                    .slot=multi ? muyu_ane_find_program(ids,job.program) : 0};
        if (receipt.slot < MuyuAneSlots) receipt.loadSequence = loadSequence[receipt.slot];
        __block MuyuWriteState writeState = guarded ? MuyuWriteNotRequested : MuyuWriteLegacy;
        BOOL (^beginWrite)(void) = ^BOOL{
            if (!guarded) return YES;
            BOOL granted = IOConnectCallStructMethod(worker, MuyuAneBeginWrite, &sequence,
                                                       sizeof(sequence), NULL, NULL) == KERN_SUCCESS;
            writeState = granted ? MuyuWriteGranted : MuyuWriteDenied;
            return granted;
        };
        MuyuAneResult result = {.sequence = job.sequence};
        if (extended && packet.image.outputCount) {
            BOOL bound = job.program == program && job.sequence == packet.image.sequence &&
                         job.transaction == packet.image.transaction;
            if (packet.base.key[0]) {
                receipt.kind = orientation.classes == MuyuAneCJChannels ? "cj" :
                               orientation.classes == 439 ? "latin" :
                               orientation.classes == 34 ? "orientation" : "unknown";
                receipt.procedure = (unsigned char)packet.base.key[0]-1;
                result.calls = MuyuConsumeSequenceJob(orientation,&packet.image,bound ? program : 0,
                                           receipt.procedure,&batch,beginWrite);
            } else {
                receipt.kind = "image";
                MuyuAneResult evaluated = MuyuConsumeImageJob(&packet.image, bound ? program : 0,
                                                              image, metadata, &batch, NULL, beginWrite);
                if (bound && evaluated.sequence == job.sequence) result.calls = evaluated.calls;
            }
            receipt.staged = result.calls;
            if (muyu_npu_end_batch(&batch)) result.calls = 0;
        } else if (pair && job.program == program && job.input && job.output && job.input != job.output) {
            IOSurface *input = (__bridge_transfer IOSurface *)IOSurfaceLookupFromMachPort(job.input);
            IOSurface *output = (__bridge_transfer IOSurface *)IOSurfaceLookupFromMachPort(job.output);
            result.calls = evaluate(pair, input, output, resident ? &batch : NULL, beginWrite);
#ifdef MUYU_DENSE3
            if (MuyuDensePair.dense3Verified > verifiedBefore)
                receipt.kind = pair.dense3Compact ? "compact" : pair.dense3Ordered ? "ordered" : "dense3";
            if (MuyuDensePair.dense3Rejected > rejectedBefore) receipt.kind = "rejected";
#endif
            receipt.staged = result.calls;
            if (!result.calls)
                fprintf(stderr, "native frame failed, input bytes=%ld output bytes=%ld\n",
                        (long)input.allocationSize, (long)output.allocationSize);
        }
        if (!result.calls && muyu_npu_end_batch(&batch))
            fprintf(stderr, "failed frame also failed UserPD cleanup\n");
        if (job.input)
            mach_port_deallocate(mach_task_self(), job.input);
        if (job.output)
            mach_port_deallocate(mach_task_self(), job.output);
        rc = IOConnectCallStructMethod(worker, MuyuAneFinish, &result, sizeof(result), NULL, NULL);
        if (boot) {
            receipt.write = writeState;
            receipt.products = MuyuDensePair.hmxCalls-productsBefore;
            receipt.rpcs = muyu_npu_batch_rpcs()-rpcsBefore;
            receipt.submitted = result.calls;
            receipt.receipt = (unsigned)rc;
            MuyuRememberFrame(&stats,receipt);
#ifdef MUYU_DENSE3
            // Correlate only after the worker has completed the calculation
            // and the driver has acknowledged Finish. This never gates work.
            if (observe && !strcmp(receipt.kind,compact ? "compact" : "ordered")) {
                char tag[65] = {};
                if (muyu_ane_origin_valid(delivery.origin,&job))
                    [pair orderedReceiptTag:tag epoch:stats.epoch submitter:delivery.origin.pid];
                MuyuObserveFinish(&history,receipt,delivery.origin,tag);
            }
#endif
        }
        if (extended && rc == kIOReturnNotFound) {
            rc = 0;
            continue;
        }
        if (rc)
            break;
        if (result.calls) {
            if (pair.fp32Surfaces) {
                ++fp32Frames;
                fp32Calls += result.calls;
            }
            ++completed;
            total += result.calls;
        }
    }
    if (muyu_npu_end_batch(&batch) && !rc)
        rc = kIOReturnIOError;
    printf("native frames=%llu HMX=%llu status=0x%x\n",
           (unsigned long long)completed, (unsigned long long)total, rc);
    return rc ? 14 : 0;
}

static bool isMuyuDriver(io_service_t root) {
    io_name_t name;
    if (IORegistryEntryGetName(root, name) || strcmp(name, "ANEDriverRoot"))
        return false;
    CFTypeRef backend = IORegistryEntryCreateCFProperty(root, CFSTR("muyu-ane-backend"),
                                                       kCFAllocatorDefault, 0);
    bool match = backend && CFEqual(backend, CFSTR("cdsp-hmx"));
    if (backend)
        CFRelease(backend);
    return match;
}

static int run(BOOL test, BOOL automatic, BOOL resident, BOOL boot, BOOL observe, BOOL compact) {
    if (boot) {
        char args[4096] = {};
        size_t size = sizeof(args) - 1;
        if (sysctlbyname("kern.bootargs", args, &size, NULL, 0))
            return 75;
        if (!muyu_ane_boot_enabled(args))
            return 0;
        muyu_cdsp_caps_t caps = {};
        if (muyu_cdsp_get_caps(NULL, &caps) || !muyu_ane_boot_ready(&caps))
            return 75; // launchd retries while early boot finishes
    }
    NSString *dir = NSFileManager.defaultManager.currentDirectoryPath;
    NSString *path = [dir stringByAppendingPathComponent:@"Standard.mlmodelc"];
    [MuyuDensePair configureModule:[dir stringByAppendingPathComponent:@"libmuyu_vector.so"]];
    MuyuDensePair *pair = nil;
    MuyuAneRegistration model = {};
    if (!automatic) {
        NSError *error = nil;
        pair = MuyuLoadEspresso(path, &error);
        if (!pair) {
            fprintf(stderr, "Espresso: %s\n", error.localizedDescription.UTF8String ?: "unsupported");
            return 1;
        }
        if (pair.inputHeight != 1 || pair.inputWidth != 1 ||
            pair.outputHeight != 1 || pair.outputWidth != 1)
            return 2; // Manual registration has a vector-only ABI.
        model.inputChannels = pair.inputCount;
        model.outputChannels = pair.outputCount;
        if (!identify(path, &model))
            return 2;
        if (test)
            return checkPlanes(pair);
        do {
            arc4random_buf(&model.program, sizeof(model.program));
        } while (!model.program);
    }
    io_service_t root = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ANEDriver"));
    if (!root)
        return 3;
    if (boot && !isMuyuDriver(root)) {
        IOObjectRelease(root);
        return 0;
    }
    io_connect_t control = 0;
    kern_return_t rc = IOServiceOpen(root, mach_task_self(), MuyuAneWorker, &control);
    IOObjectRelease(root);
    if (rc)
        return 4;
    if (!automatic)
        rc = IOConnectCallStructMethod(control, MuyuAneRegisterModel, &model, sizeof(model), NULL, NULL);
    int status = 5;
    if (!rc) {
        status = serve(pair, model.program, control, resident, boot, observe, compact);
    } else {
        fprintf(stderr, "registration failed 0x%x\n", rc);
    }
    IOServiceClose(control);
    return status;
}

int main(int argc, char **argv) {
    BOOL boot = argc == 2 && !strcmp(argv[1], "--boot");
    BOOL ordered = NO, compact = NO;
#ifdef MUYU_DENSE3
    compact = argc == 2 && !strcmp(argv[1], "--boot-compact");
    ordered = compact || (argc == 2 && !strcmp(argv[1], "--boot-ordered"));
    BOOL dense3 = ordered || (argc == 2 && !strcmp(argv[1], "--boot-dense3"));
    boot |= dense3;
#endif
    BOOL resident = boot || (argc == 2 && !strcmp(argv[1], "--daemon"));
    BOOL automatic = resident || (argc == 2 && !strcmp(argv[1], "--auto"));
    BOOL test = argc == 2 && !strcmp(argv[1], "--check-layout");
    if (argc != 1 && !automatic && !test)
        return 64;
    if (resident && signal(SIGTERM, requestStop) == SIG_ERR)
        return 65;
    @autoreleasepool {
#ifdef MUYU_DENSE3
        if (dense3) {
            NSString *path = [NSFileManager.defaultManager.currentDirectoryPath
                              stringByAppendingPathComponent:@"libmuyu_dense3.so"];
            if (![NSFileManager.defaultManager isReadableFileAtPath:path]) return 66;
            [MuyuDensePair configureDense3Module:path];
            if (ordered) {
                NSString *module = compact ? @"libmuyu_dense3_compact.so" : @"libmuyu_dense3_step.so";
                NSString *step = [NSFileManager.defaultManager.currentDirectoryPath
                                  stringByAppendingPathComponent:module];
                if (![NSFileManager.defaultManager isReadableFileAtPath:step]) return 66;
                [MuyuDensePair configureOrderedModule:step compact:compact];
            }
        }
#endif
        return run(test, automatic, resident, boot, ordered, compact);
    }
}
