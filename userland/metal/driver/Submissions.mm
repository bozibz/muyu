// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Submissions.h"
#import "ResidencySet.h"
#import "Sparse.h"
#include "Retirement.h"
#include "ZeroInit.h"

#include <algorithm>
#include <mach/mach_time.h>
#include <unordered_map>

namespace {

NSError *gpuIsGone() { return commandBufferError(MTLCommandBufferErrorDeviceRemoved, @"The GPU is gone"); }

struct QueueTimeline {
    adreno::Device *gpu;
    adreno::Queue *queue;
    adreno::Event *alarm;
    uint64_t completed() const { return adreno::completed(queue); }
    bool lost() const { return adreno::lost(gpu); }
    void wait(uint64_t value) const { adreno::wait(gpu, queue, value, UINT64_MAX); }
    void sleep(uint64_t value) const { adreno::waitAny(gpu, queue, value, {alarm, 1}); }
    void ring() const { adreno::signal(gpu, alarm, 1); }
};

struct Submitted {
    uint64_t first, value;                             // the queue's values of its first and its last job
    id<AdrenoWork> work;
    NSError *_Nullable refusal;                        // of the kernel's

    void finish(const QueueTimeline &timeline) {
        @autoreleasepool {
            NSError *error = refusal;
            const uint64_t fault = adreno::newestFault(timeline.queue);
            if (!error && timeline.completed() < value) error = gpuIsGone();
            else if (!error && fault >= first && fault <= value)
                error = commandBufferError(MTLCommandBufferErrorInternal, @"The GPU hung or faulted in this command buffer");
            [work finishWithError:error];
        }
    }
};
using QueueRetirement = Retirement<QueueTimeline, Submitted>;

}  // namespace

// Where the calls of a queue run, and what they give jobs to. The event counts them.
struct Submissions::Calls {
    explicit Calls(adreno::Device *gpu) : gpu(gpu), queue(adreno::makeQueue(gpu)), done(adreno::makeEvent(gpu, 0)) {}
    ~Calls() {
        if (queue) adreno::freeQueue(gpu, queue);
        if (done) adreno::freeEvent(gpu, done);
    }
    adreno::Device *const gpu;
    adreno::Queue *const queue;
    adreno::Event *const done;
    dispatch_queue_t const thread = dispatch_queue_create("Metal queue calls", DISPATCH_QUEUE_SERIAL);
    uint64_t made = 0;
};

struct Submissions::State {
    AdrenoDevice *__unsafe_unretained device;
    adreno::Queue *queue;
    std::shared_ptr<QueueRetirement> retirement;
    uint64_t submitted;                                // the value of the last job
    NSMutableSet<AdrenoResidencySet *> *residencySets;
    std::shared_ptr<Calls> calls;                      // null until there is one
};

struct Submissions::Batch {
    std::vector<VkCommandBuffer> commands;
    std::vector<adreno::SurfaceUse> surfaces;
    std::vector<adreno::EventPoint> waits, signals;
    std::vector<Submitted> finished;                   // work whose last commands these are
};

Submissions::Submissions(std::unique_ptr<State> state) : _state(std::move(state)) {}

std::shared_ptr<Submissions> Submissions::make(AdrenoDevice *device) {
    adreno::Queue *queue = adreno::makeQueue(device->_gpu);
    adreno::Event *alarm = queue ? adreno::makeEvent(device->_gpu, 0) : nullptr;
    if (!alarm) {
        if (queue) adreno::freeQueue(device->_gpu, queue);
        return nullptr;
    }
    const QueueTimeline timeline = {device->_gpu, queue, alarm};
    auto retirement = std::make_shared<QueueRetirement>(timeline);
    // Handlers run on this thread, or on one that waits for a command buffer.
    startThread("Metal completion", [retirement, timeline] {
        retirement->run();
        adreno::freeQueue(timeline.gpu, timeline.queue);
        adreno::freeEvent(timeline.gpu, timeline.alarm);
    });
    std::shared_ptr<Submissions> made(new Submissions(std::make_unique<State>(State{device, queue, retirement, 0, [NSMutableSet set]})));
    [device add:made];
    return made;
}

Submissions::~Submissions() { _state->retirement->stop(); }

// Each surface once (O(N) lookup via hash map when uses.size() > 16).
void Submissions::nameSurfaces(Recording &recording, std::vector<adreno::SurfaceUse> &uses) {
    std::unordered_map<VkDeviceMemory, size_t> index;
    const auto ensureIndex = [&] {
        if (!index.empty() || uses.size() <= 16) return;
        index.reserve(uses.size() * 2);
        for (size_t i = 0; i < uses.size(); i++) index[uses[i].surface] = i;
    };
    const auto name = [&](AdrenoMemory *memory, bool written) {
        if (!memory->_surface) return;
        const VkDeviceMemory handle = memory->_allocation.memory;
        if (!index.empty()) {
            const auto [it, inserted] = index.try_emplace(handle, uses.size());
            if (inserted) uses.push_back({handle, written});
            else uses[it->second].written |= written;
            return;
        }
        const auto known = std::ranges::find(uses, handle, &adreno::SurfaceUse::surface);
        if (known == uses.end()) {
            uses.push_back({handle, written});
            ensureIndex();
        } else {
            known->written |= written;
        }
    };
    recording.hazards.forEach(name);
    const auto nameResident = [&](AdrenoMemory *memory) { name(memory, false); };
    for (AdrenoResidencySet *set : recording.residencySets()) [set forEachSurface:nameResident];
    @synchronized(_state->residencySets) {
        for (AdrenoResidencySet *set in _state->residencySets) [set forEachSurface:nameResident];
    }
}

NSError *Submissions::submit(Batch &batch, uint64_t start) {
    State &state = *_state;
    adreno::Device *gpu = state.device->_gpu;
    const uint64_t first = state.submitted + 1;
    const uint64_t value = adreno::submit(gpu, state.queue, batch.commands, batch.surfaces, batch.waits, batch.signals);
    NSError *refusal = nil;
    if (!value) {
        refusal = adreno::lost(gpu) ? gpuIsGone() : commandBufferError(MTLCommandBufferErrorNotPermitted, @"The GPU did not take the work");
        logRefusal(refusal.localizedDescription);
        for (const adreno::EventPoint &point : batch.signals) adreno::signal(gpu, point.event, point.value);
    }
    for (Submitted &one : batch.finished) {
        if (!one.first) one.first = first;
        // If an earlier segment of this command buffer was accepted by the kernel, keep its live
        // command buffers alive until state.submitted finishes even when a later segment is refused.
        const uint64_t doneValue = value ? value : (one.first && state.submitted >= one.first ? state.submitted : 0);
        one.value = doneValue;
        one.refusal = refusal;
        [one.work wasSubmittedAs:doneValue since:start error:refusal];
    }
    state.retirement->push(std::move(batch.finished));
    if (!value)                                        // which no completed value will tell anyone of
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), [retirement = state.retirement] { retirement->finishDone(); });
    batch = {};
    if (value) state.submitted = value;
    return refusal;
}

// After the last job, and before all that wait for the point it returns. WORK keeps the queue.
adreno::EventPoint Submissions::makeCall(QueueCall call, id<AdrenoWork> work) {
    State &state = *_state;
    if (!state.calls) state.calls = std::make_shared<Calls>(state.device->_gpu);
    const auto calls = state.calls;
    const adreno::EventPoint done = {calls->done, ++calls->made};
    dispatch_async(calls->thread, [=, queue = state.queue, before = state.submitted] {
        adreno::wait(calls->gpu, queue, before, UINT64_MAX);
        call(calls->queue);
        if (!adreno::submit(calls->gpu, calls->queue, {}, {}, {}, {&done, 1})) adreno::signal(calls->gpu, done.event, done.value);
        (void)work;
    });
    return done;
}

void Submissions::bind(SparseTiles &tiles) { tiles.bind(_state->queue); }

void Submissions::submit(const id<AdrenoWork> __unsafe_unretained *works, NSUInteger count) {
    struct Part {
        Recording *recording;
        const Segment *segment;
    };
    const uint64_t start = mach_absolute_time();
    const bool hasQueueResidency = hasResidencySets();
    Batch batch;
    std::vector<Part> parts;
    std::vector<AdrenoMemory *> pending;
    std::vector<AdrenoMemory *> batchSkipped;
    std::vector<Recording *> batchOwners;
    bool checkedQueueZeroInit = !hasQueueResidency;
    const auto isSkippedInBatch = [&](const AdrenoMemory *memory) {
        return std::ranges::find(batchSkipped, memory) != batchSkipped.end();
    };
    const auto restoreBatchZeroInit = [&] {
        for (AdrenoMemory *memory : pending)
            memory->_needsZeroInit.store(true, std::memory_order_release);
        for (AdrenoMemory *memory : batchSkipped)
            memory->_needsZeroInit.store(true, std::memory_order_release);
    };
    const auto resetBatchZeroInit = [&] {
        pending.clear();
        batchSkipped.clear();
        batchOwners.clear();
        checkedQueueZeroInit = !hasQueueResidency;
    };
    // Emit a single primary initCmd covering all pending lazy zero-init fills in this batch.
    const auto finalizeBatchInit = [&]() -> bool {
        if (pending.empty()) {
            resetBatchZeroInit();
            return true;
        }
        VkCommandBuffer initCmd = adreno::begin(_state->device->_gpu, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
        if (!initCmd) {
            restoreBatchZeroInit();
            for (Recording *owner : batchOwners) owner->failWithoutMemoryFor(@"commands");
            resetBatchZeroInit();
            return false;
        }
        for (AdrenoMemory *memory : pending) {
            const uint64_t bytes = zeroinit::alignedFillBytes(memory->_allocation.bytes);
            if (memory->_allocation.address && bytes)
                adreno::fill(initCmd, {memory->_allocation.address, bytes}, 0);
        }
        Barrier barrier;
        barrier.add(bit(UnitTransfer), everyUnit);
        record(initCmd, barrier);
        if (vkEndCommandBuffer(initCmd) != VK_SUCCESS) {
            restoreBatchZeroInit();
            adreno::recycle(_state->device->_gpu, initCmd);
            for (Recording *owner : batchOwners) owner->failWithoutMemoryFor(@"commands");
            resetBatchZeroInit();
            return false;
        }
        Recording *retainer = batchOwners.front();
        retainer->upkeep.retain(initCmd);
        for (AdrenoMemory *memory : pending) retainer->upkeep.retain(memory);
        batch.commands.insert(batch.commands.begin(), initCmd);
        resetBatchZeroInit();
        return true;
    };
    const auto failBatchInit = [&](uint64_t submitStart) {
        adreno::Device *gpu = _state->device->_gpu;
        NSError *refusal = commandBufferError(MTLCommandBufferErrorOutOfMemory, @"out of memory for commands");
        for (const adreno::EventPoint &point : batch.signals) adreno::signal(gpu, point.event, point.value);
        for (Submitted &one : batch.finished) {
            const uint64_t doneValue = one.first && _state->submitted >= one.first ? _state->submitted : 0;
            one.value = doneValue;
            one.refusal = refusal;
            [one.work wasSubmittedAs:doneValue since:submitStart error:refusal];
        }
        _state->retirement->push(std::move(batch.finished));
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0),
                       [retirement = _state->retirement] { retirement->finishDone(); });
        batch = {};
    };
    for (NSUInteger i = 0; i < count; i++) {
        id<AdrenoWork> work = works[i];
        NSError *failure = nil;
        parts.clear();
        [work closeForSubmission];
        [work forEachRecording:[&](Recording &recording) {
            if (hasQueueResidency) recording.markIndirectWrites(bit(UnitVertex) | bit(UnitFragment) | bit(UnitCompute));
            recording.close();
        }];
        [work forEachRecording:[&](Recording &recording) { failure = failure ?: recording.failure(); }];
        [work forEachRecording:[&](Recording &recording) {
            for (const Segment &segment : recording.segments()) parts.push_back({&recording, &segment});
        }];
        uint64_t first = 0;                            // the value of its first job, when it takes several submissions
        const Recording *named = nullptr;              // the last whose surfaces the batch has
        const auto submitPart = [&] {
            if (!first) first = _state->submitted + 1;
            if (!finalizeBatchInit()) {
                failBatchInit(start);
                failure = commandBufferError(MTLCommandBufferErrorOutOfMemory, @"out of memory for commands");
                named = nullptr;
                return;
            }
            if (NSError *refusal = submit(batch, start)) {
                parts.front().recording->failWith(refusal);
                failure = refusal;
            }
            named = nullptr;
        };
        const Recording *zeroInitedRecording = nullptr;
        for (size_t p = 0; p < parts.size(); p++) {
            const auto &[recording, segment] = parts[p];
            // What came before a wait does not wait, not even to be called done.
            const bool earlier = !batch.commands.empty() || !batch.finished.empty();
            if ((earlier && !segment->waits.empty()) || (segment->call && (earlier || !batch.waits.empty()))) {
                if (p) submitPart();
                else if (finalizeBatchInit()) submit(batch, start);
                else {
                    failBatchInit(start);
                    failure = commandBufferError(MTLCommandBufferErrorOutOfMemory, @"out of memory for commands");
                    recording->failWith(failure);
                    named = nullptr;
                }
            }
            if (segment->call && !failure) batch.waits.push_back(makeCall(segment->call, work));
            if (named != recording) nameSurfaces(*recording, batch.surfaces);
            named = recording;
            if (zeroInitedRecording != recording && segment->commands && !failure) {
                zeroInitedRecording = recording;
                Recording *recPtr = recording;
                const size_t beforeCount = pending.size();
                recording->zeroInit.takePendingNeeded(pending);
                std::vector<AdrenoMemory *> *pendingPtr = &pending;
                for (AdrenoResidencySet *set : recording->residencySets()) {
                    [set forEachPendingZeroInit:^(AdrenoMemory *memory) {
                        if (!recPtr->zeroInit.isSkipped(memory) && !isSkippedInBatch(memory) &&
                            zeroinit::consumeNeedsZeroInit(memory->_needsZeroInit))
                            pendingPtr->push_back(memory);
                    }];
                }
                if (!checkedQueueZeroInit) {
                    checkedQueueZeroInit = true;
                    @synchronized(_state->residencySets) {
                        for (AdrenoResidencySet *set in _state->residencySets) {
                            [set forEachPendingZeroInit:^(AdrenoMemory *memory) {
                                if (!recPtr->zeroInit.isSkipped(memory) && !isSkippedInBatch(memory) &&
                                    zeroinit::consumeNeedsZeroInit(memory->_needsZeroInit))
                                    pendingPtr->push_back(memory);
                            }];
                        }
                    }
                }
                const size_t skippedBefore = batchSkipped.size();
                for (AdrenoMemory *memory : recording->zeroInit.skipped()) {
                    if (memory && memory->_needsZeroInit.load(std::memory_order_acquire) && !isSkippedInBatch(memory))
                        batchSkipped.push_back(memory);
                }
                recording->zeroInit.consumeSkipped();
                if (pending.size() != beforeCount || batchSkipped.size() != skippedBefore)
                    batchOwners.push_back(recording);
            }
            if (segment->commands && !failure) batch.commands.push_back(segment->commands);
            batch.waits.insert(batch.waits.end(), segment->waits.begin(), segment->waits.end());
            batch.signals.insert(batch.signals.end(), segment->signals.begin(), segment->signals.end());
            const bool last = p + 1 == parts.size();
            if (last) batch.finished.push_back({.first = first, .work = work});
            if (segment->signals.empty()) continue;
            if (last) {
                if (finalizeBatchInit()) submit(batch, start);
                else {
                    failBatchInit(start);
                    named = nullptr;
                }
            } else {
                submitPart();
            }
        }
    }
    if (!batch.finished.empty()) {
        if (finalizeBatchInit()) submit(batch, start);
        else failBatchInit(start);
    }
}

void Submissions::wait(uint64_t value) { _state->retirement->wait(value); }

bool Submissions::hasResidencySets() const {
    @synchronized(_state->residencySets) { return _state->residencySets.count != 0; }
}

uint64_t Submissions::newestUsing(AdrenoMemory *memory) {
    return _state->retirement->newest([&](const Submitted &one) {
        bool uses = false;
        [one.work forEachRecording:[&](Recording &recording) { uses |= recording.hazards.accessed(memory); }];
        return uses;
    });
}

// A CAMetalLayer has a null set on a device that is not of the family Apple6, and programs pass it on.
void Submissions::add(const id<MTLResidencySet> __unsafe_unretained *sets, NSUInteger count) {
    @synchronized(_state->residencySets) {
        for (NSUInteger i = 0; i < count; i++)
            if (sets[i]) [_state->residencySets addObject:(AdrenoResidencySet *)sets[i]];
    }
}
void Submissions::remove(const id<MTLResidencySet> __unsafe_unretained *sets, NSUInteger count) {
    @synchronized(_state->residencySets) {
        for (NSUInteger i = 0; i < count; i++)
            if (sets[i]) [_state->residencySets removeObject:(AdrenoResidencySet *)sets[i]];
    }
}
