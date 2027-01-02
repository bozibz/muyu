// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MuyuImagePorts.h"
#import "MuyuAneCache.h"
#include <mach/mach.h>

static BOOL releaseRight(uint32_t *right) {
    mach_port_t port = *right;
    *right = MACH_PORT_NULL;
    return !port || mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS;
}

MuyuAneResult MuyuConsumeImageJob(MuyuAneImageJob *job, uint64_t program, MuyuImageGraph *graph,
                                  NSData *metadata, struct MuyuNpuBatch **batch, NSError **error, BOOL (^beginWrite)(void)) {
    if (!job)
        return (MuyuAneResult){0};
    MuyuAneResult result = {.sequence = job->sequence};
    IOSurface *input = nil;
    NSMutableArray<IOSurface *> *outputs = [NSMutableArray array];
    if (muyu_ane_image_job_valid(job, program, (unsigned)graph.outputs.count)) {
        input = (__bridge_transfer IOSurface *)IOSurfaceLookupFromMachPort(job->input);
        for (unsigned i = 0; input && i < job->outputCount; ++i) {
            IOSurface *s = (__bridge_transfer IOSurface *)IOSurfaceLookupFromMachPort(job->outputs[i]);
            if (!s) break;
            [outputs addObject:s];
        }
    }
    // The retained surfaces now own their own references. Drop every
    // received right before starting compute, including unused tail slots.
    BOOL released = releaseRight(&job->input);
    for (unsigned i = 0; i < MuyuAneImageOutputs; ++i)
        if (!releaseRight(&job->outputs[i]))
            released = NO;
    if (released && input && outputs.count == job->outputCount) {
        uint64_t before = MuyuDensePair.hmxCalls;
        if (MuyuEvaluateImageSurfaces(graph, metadata, input, outputs, batch, error, beginWrite))
            result.calls = MuyuDensePair.hmxCalls - before;
    }
    return result;
}

BOOL MuyuDescribeImage(MuyuImageGraph *graph, NSData *metadata, MuyuAneImageLayout *layout) {
    if (!layout || ![graph matchesHWXLayout:metadata] || !graph.outputs.count ||
        graph.outputs.count > MuyuAneImageOutputs)
        return NO;
    MuyuAneImageLayout spec = {.procedure = "main_ane", .outputs = (uint32_t)graph.outputs.count};
    spec.input.height = graph.height;
    spec.input.width = graph.width;
    spec.input.channels = 4;
    if (![graph.inputName getCString:spec.input.name maxLength:MuyuAneNameBytes encoding:NSASCIIStringEncoding])
        return NO;
    for (unsigned i = 0; i < spec.outputs; ++i) {
        NSString *name = [graph.outputs[i] stringByAppendingString:@"@output"];
        MuyuAneImageTensor *t = &spec.output[i];
        if (![name getCString:t->name maxLength:MuyuAneNameBytes encoding:NSASCIIStringEncoding])
            return NO;
        NSArray *shape = graph.outputShapes[i];
        t->height = [shape[0] unsignedIntValue];
        t->width = [shape[1] unsignedIntValue];
        t->channels = [shape[2] unsignedIntValue];
    }
    if (!muyu_ane_image_layout_valid(&spec))
        return NO;
    *layout = spec;
    return YES;
}

MuyuImageGraph *MuyuLoadCachedImage(const MuyuAneAutoJob *request, NSData **metadata, NSError **error) {
    NSData *asset = nil, *mil = nil, *weights = nil;
    if (!metadata || !MuyuSystemImageFiles(request, &asset, &mil, &weights)) return nil;
    MuyuImageGraph *graph = [MuyuImageGraph graphWithMIL:mil weights:weights error:error];
    if (graph.outputs.count < 2 || graph.outputs.count > MuyuAneImageOutputs ||
        ![graph matchesHWXCoefficients:asset]) return nil;
    *metadata = [asset subdataWithRange:NSMakeRange(0, MIN(asset.length, 128*1024u))];
    return [graph matchesHWXLayout:*metadata] ? graph : nil;
}
