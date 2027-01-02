// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "CounterSamples.h"

NSArray<id<MTLCounterSet>> *counterSets() {
    static NSArray<id<MTLCounterSet>> *const sets = @[[[MTLCounterSetInternal alloc]
        initWithName:MTLCommonCounterSetTimestamp
         description:@"Timestamps"
            counters:@[[[MTLCounterInternal alloc] initWithName:MTLCommonCounterTimestamp description:@"A timestamp in nanoseconds on the GPU."]]]];
    return sets;
}

@implementation AdrenoCounterSampleBuffer {
    AdrenoDevice *__unsafe_unretained _device;
    MTLStorageMode _storageMode;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLCounterSampleBufferDescriptor *)descriptor {
    if (!(self = [super init])) return nil;
    _device = device;
    _storageMode = descriptor.storageMode;
    self.label = descriptor.label;
    MTL4CounterHeapDescriptor *heap = [MTL4CounterHeapDescriptor new];
    heap.type = MTL4CounterHeapTypeTimestamp;
    heap.count = descriptor.sampleCount;
    _heap = [[AdrenoCounterHeap alloc] initWithDevice:device descriptor:heap];
    if (!_heap) return nil;
    static_assert(MTLCounterErrorValue == ~0ull);      // which stays so in nanoseconds
    memset(_heap->_entries.contents, 0xff, _heap->_entries.length);
    return self;
}

- (id<MTLDevice>)device { return _device; }
- (NSUInteger)sampleCount { return _heap.count; }
- (NSData *)resolveCounterRange:(NSRange)range {
    return _storageMode == MTLStorageModeShared ? [_heap resolveCounterRange:range] : nil;
}

@end

namespace {

constexpr NSUInteger passSampleBuffers = 4;            // _sampleDescriptors[4] in MTL*PassSampleBufferAttachmentDescriptorArrayInternal

template <typename Attachments, typename Visit> void forEachAttachment(Attachments *attachments, Visit visit) {
    for (NSUInteger i = 0; i < passSampleBuffers; i++)
        if (auto *one = [attachments _descriptorAtIndex:i]; one.sampleBuffer) visit(one);
}

}  // namespace

PassSamples::PassSamples(Recording &recording, MTLBlitPassDescriptor *descriptor) {
    forEachAttachment(descriptor.sampleBufferAttachments, [&](MTLBlitPassSampleBufferAttachmentDescriptor *one) {
        add(recording, _starts, one.sampleBuffer, one.startOfEncoderSampleIndex);
        add(recording, _ends, one.sampleBuffer, one.endOfEncoderSampleIndex);
    });
}
PassSamples::PassSamples(Recording &recording, MTLComputePassDescriptor *descriptor) {
    forEachAttachment(descriptor.sampleBufferAttachments, [&](MTLComputePassSampleBufferAttachmentDescriptor *one) {
        add(recording, _starts, one.sampleBuffer, one.startOfEncoderSampleIndex);
        add(recording, _ends, one.sampleBuffer, one.endOfEncoderSampleIndex);
    });
}
PassSamples::PassSamples(Recording &recording, MTLResourceStatePassDescriptor *descriptor) {
    forEachAttachment(descriptor.sampleBufferAttachments, [&](MTLResourceStatePassSampleBufferAttachmentDescriptor *one) {
        add(recording, _starts, one.sampleBuffer, one.startOfEncoderSampleIndex);
        add(recording, _ends, one.sampleBuffer, one.endOfEncoderSampleIndex);
    });
}
// The GPU goes through the vertices again for each tile it draws, so both stages take as long as the pass.
PassSamples::PassSamples(Recording &recording, MTLRenderPassDescriptor *descriptor) {
    forEachAttachment(descriptor.sampleBufferAttachments, [&](MTLRenderPassSampleBufferAttachmentDescriptor *one) {
        add(recording, _starts, one.sampleBuffer, one.startOfVertexSampleIndex);
        add(recording, _starts, one.sampleBuffer, one.startOfFragmentSampleIndex);
        add(recording, _ends, one.sampleBuffer, one.endOfVertexSampleIndex);
        add(recording, _ends, one.sampleBuffer, one.endOfFragmentSampleIndex);
    });
}

void PassSamples::add(Recording &recording, std::vector<Sample> &samples, id<MTLCounterSampleBuffer> buffer, NSUInteger index) {
    if (index == MTLCounterDontSample) return;
    AdrenoCounterHeap *heap = ((AdrenoCounterSampleBuffer *)buffer)->_heap;
    if (![heap has:NSMakeRange(index, 1)]) return recording.fail(@"a counter sample beyond the end of its buffer");
    samples.push_back({heap, index});
}

void PassSamples::write(Recording &recording, const std::vector<Sample> &samples) {
    for (const Sample &sample : samples) {
        recording.upkeep.retain(sample.heap->_entries);
        adreno::writeTimestamp(recording.commands(), [sample.heap addressOf:sample.index], true);
    }
}
