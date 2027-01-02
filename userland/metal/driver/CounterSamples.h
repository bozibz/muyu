// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metal 3's timestamps: of when a pass begins and ends.
#pragma once
#import "metal4/CounterHeap.h"

NS_ASSUME_NONNULL_BEGIN

NSArray<id<MTLCounterSet>> *counterSets();

// A sample that the GPU has not taken is MTLCounterErrorValue.
@interface AdrenoCounterSampleBuffer : _MTLObjectWithLabel <MTLCounterSampleBuffer> {
@public
    AdrenoCounterHeap *_heap;
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLCounterSampleBufferDescriptor *)descriptor;
@end

// The samples that a pass's descriptor asks for, as it was when the encoder was made.
class PassSamples {
public:
    PassSamples() = default;
    PassSamples(Recording &recording, MTLBlitPassDescriptor *descriptor);
    PassSamples(Recording &recording, MTLComputePassDescriptor *descriptor);
    PassSamples(Recording &recording, MTLResourceStatePassDescriptor *descriptor);
    PassSamples(Recording &recording, MTLRenderPassDescriptor *descriptor);

    // Outside the render pass, where each tile would write them again. The start waits for the work before the pass, or that would count
    // as the pass's own, and a resolve could still be reading the entry.
    void start(Recording &recording) const { write(recording, _starts); }
    void end(Recording &recording) const { write(recording, _ends); }
    bool empty() const { return _starts.empty() && _ends.empty(); }

private:
    struct Sample {
        AdrenoCounterHeap *heap;
        NSUInteger index;
    };
    static void add(Recording &recording, std::vector<Sample> &samples, id<MTLCounterSampleBuffer> buffer, NSUInteger index);
    static void write(Recording &recording, const std::vector<Sample> &samples);

    std::vector<Sample> _starts, _ends;
};

NS_ASSUME_NONNULL_END
