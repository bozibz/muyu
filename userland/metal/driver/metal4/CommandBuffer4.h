// SPDX-License-Identifier: BSD-2-Clause-Patent
// A command buffer of Metal 4. What it records goes to the queue with the commit, and it begins another for the next.
#pragma once
#import "../RenderPass.h"
#import "../Submissions.h"

NS_ASSUME_NONNULL_BEGIN

// Encoders that suspend and resume draw parts of one pass, which is recorded once all of them are known.
struct OpenPass {
    std::unique_ptr<RenderPass> pass;                  // of the first; null: there is none
    std::vector<std::unique_ptr<PassPart>> parts;

    void join(OpenPass &&next);
    void record(Recording &recording);                 // which leaves none
};

struct Recorded {
    explicit Recorded(AdrenoDevice *device) : recording(std::make_unique<Recording>(device)) {}

    std::unique_ptr<Recording> recording;
    OpenPass head, tail;                               // what resumes an earlier command buffer's pass, and what a later one resumes
    bool headSuspends = false;                         // the pass is resumed again after this command buffer

    void add(OpenPass &&encoded, MTL4RenderEncoderOptions options);
};

@interface AdrenoCommandBuffer4 : _MTL4CommandBuffer <MTL4CommandBufferSPI> {
@public
    std::unique_ptr<Recorded> _recorded;               // null before it begins and once it is committed
}
@end

@interface AdrenoCommandAllocator : _MTL4CommandAllocator <MTL4CommandAllocatorSPI>
@end

NS_ASSUME_NONNULL_END
