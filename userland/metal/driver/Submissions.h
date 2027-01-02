// SPDX-License-Identifier: BSD-2-Clause-Patent
// The way of a queue's work to the GPU and back, for the queues of both Metals.
#pragma once
#import "Recording.h"

#include <memory>

NS_ASSUME_NONNULL_BEGIN

class SparseTiles;

// What fails or finishes as one: a command buffer of Metal 3, or all the command buffers of one commit of Metal 4.
@protocol AdrenoWork <NSObject>
- (void)closeForSubmission;                            // flushes any pending merged render pass before Recording::close()
- (void)forEachRecording:(NS_NOESCAPE void (^)(Recording &recording))visit;            // the same ones each time, in order
- (void)wasSubmittedAs:(uint64_t)value since:(uint64_t)start error:(nullable NSError *)refusal;           // the queue's value once it is done
- (void)finishWithError:(nullable NSError *)error;     // once the GPU is done with it
@end

class Submissions {
public:
    static std::shared_ptr<Submissions> make(AdrenoDevice *device);         // null when the kernel has no queue for it
    ~Submissions();

    void submit(const id<AdrenoWork> _Nonnull __unsafe_unretained *_Nonnull works, NSUInteger count);           // by one thread at a time
    void wait(uint64_t value);                         // and finishes the work up to it, unless another thread does
    uint64_t newestUsing(AdrenoMemory *memory);        // the value of unfinished work, or zero
    bool hasResidencySets() const;
    void bind(SparseTiles &tiles);                     // between what is submitted before and after; by one thread at a time, as submit

    void add(const id<MTLResidencySet> _Nonnull __unsafe_unretained *_Nonnull sets, NSUInteger count);
    void remove(const id<MTLResidencySet> _Nonnull __unsafe_unretained *_Nonnull sets, NSUInteger count);

private:
    struct Batch;
    struct Calls;
    struct State;
    explicit Submissions(std::unique_ptr<State> state);
    NSError *_Nullable submit(Batch &batch, uint64_t start);
    void nameSurfaces(Recording &recording, std::vector<adreno::SurfaceUse> &uses);
    adreno::EventPoint makeCall(QueueCall call, id<AdrenoWork> work);

    std::unique_ptr<State> _state;
};

NS_ASSUME_NONNULL_END
