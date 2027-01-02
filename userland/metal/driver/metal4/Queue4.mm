// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Queue4.h"
#import "../Events.h"
#import "../Heap.h"
#import "../Sparse.h"
#import "CommandBuffer4.h"

#include <algorithm>
#include <mutex>

namespace {

NSError *queueError(NSError *error) {
    static constexpr std::pair<MTLCommandBufferError, MTL4CommandQueueError> codes[] = {
        {MTLCommandBufferErrorTimeout, MTL4CommandQueueErrorTimeout},
        {MTLCommandBufferErrorNotPermitted, MTL4CommandQueueErrorNotPermitted},
        {MTLCommandBufferErrorOutOfMemory, MTL4CommandQueueErrorOutOfMemory},
        {MTLCommandBufferErrorDeviceRemoved, MTL4CommandQueueErrorDeviceRemoved},
        {MTLCommandBufferErrorAccessRevoked, MTL4CommandQueueErrorAccessRevoked},
    };
    if (!error) return nil;
    const auto known = std::ranges::find(codes, MTLCommandBufferError(error.code), &std::pair<MTLCommandBufferError, MTL4CommandQueueError>::first);
    const MTL4CommandQueueError code = known == std::end(codes) ? MTL4CommandQueueErrorInternal : known->second;
    return [NSError errorWithDomain:MTL4CommandQueueErrorDomain code:code userInfo:error.userInfo];
}

// Records each pass whose encoders are in several of the command buffers of a commit in the one where it begins.
void recordOpenPasses(std::vector<std::unique_ptr<Recorded>> &all) {
    Recorded *owner = nullptr;                         // of the pass that is still open
    const auto finish = [&] {
        if (owner) owner->tail.record(*owner->recording);
        owner = nullptr;
    };
    for (const auto &one : all) {
        if (one->head.pass && owner) owner->tail.join(std::move(one->head));
        else if (one->head.pass) one->recording->fail(@"a render encoder that resumes none");
        if (one->headSuspends) continue;
        finish();
        if (one->tail.pass) owner = one.get();
    }
    finish();
}

// Gives the tiles those of the heap from the one at OFFSET on, or takes away what they have.
void place(SparseTiles &tiles, const std::vector<adreno::Tile> &all, AdrenoHeap *heap, MTLSparseTextureMappingMode mode, NSUInteger offset) {
    const bool maps = mode == MTLSparseTextureMappingModeMap;
    const NSUInteger room = maps && heap ? heap->_memory->_allocation.bytes / tiles.tileBytes : 0;
    if (maps && (offset > room || all.size() > room - offset)) return logRefusal(@"tiles beyond the end of a heap");
    for (const adreno::Tile &tile : all) tiles.put(tile, maps ? TilePlace{heap->_memory, uint32_t(offset++)} : TilePlace{});
}
void copy(const SparseTiles &source, const std::vector<adreno::Tile> &from, SparseTiles &destination, const std::vector<adreno::Tile> &to) {
    if (from.size() != to.size() || source.tileBytes != destination.tileBytes) return logRefusal(@"a copy of tiles to others of another size");
    std::vector<TilePlace> places;                     // first, for the two may be one resource's and overlap
    for (const adreno::Tile &tile : from) places.push_back(source.placeOf(tile));
    for (size_t i = 0; i < to.size(); i++) destination.put(to[i], places[i]);
}
MTLRegion rowOf(NSRange range) { return MTLRegionMake2D(range.location, 0, range.length, 1); }

}  // namespace

// The command buffers of one commit, or what the queue does between two: signal an event, or call the program.
@interface AdrenoCommit : NSObject <AdrenoWork> {
@public
    std::vector<std::unique_ptr<Recording>> _recordings;                // at least one
    _MTL4CommitFeedback *_feedback;                    // null when nobody asked for it
    dispatch_queue_t _feedbackQueue;
    AdrenoQueue4 *_queue;                              // which lives until its work is done
    dispatch_block_t _whenSubmitted;
}
@end

@implementation AdrenoCommit

- (void)closeForSubmission {}
- (void)forEachRecording:(NS_NOESCAPE void (^)(Recording &))visit {
    for (const auto &one : _recordings) visit(*one);
}
- (void)wasSubmittedAs:(uint64_t)value since:(uint64_t)start error:(NSError *)refusal {
    if (_whenSubmitted) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), _whenSubmitted);
}
- (void)finishWithError:(NSError *)error {
    for (const auto &one : _recordings) error = one->failure() ?: error;
    const bool ran = !error;
    Recording::Times whole = {UINT64_MAX, 0};
    for (const auto &one : _recordings) {
        const auto [start, end] = one->finish(ran);
        whole = {std::min(whole.start, start), std::max(whole.end, end)};
        error = error ?: one->failure();
    }
    if (!_feedback) return;
    dispatch_async(_feedbackQueue, ^{
        [self->_feedback commandBufferComplete:whole.start completionTime:whole.end error:queueError(error) executeHandlers:YES];
    });
}

@end

static AdrenoMemory *memoryOf(id<MTLDrawable> drawable) {
    const id texture = [drawable respondsToSelector:@selector(texture)] ? [(id)drawable texture] : nil;
    return [texture isKindOfClass:AdrenoTexture.class] ? ((AdrenoTexture *)texture)->_memory : nil;
}

@implementation AdrenoQueue4 {
    AdrenoDevice *__unsafe_unretained _device;
    std::shared_ptr<Submissions> _submissions;
    dispatch_queue_t _feedbackQueue;
    NSUInteger _priority, _backgroundPriority;

    std::mutex _lock;                                  // of what follows, and of submitting
    struct Wait {
        AdrenoEvent *event;
        uint64_t value;
    };
    std::vector<Wait> _waits;                          // for the next work
    std::vector<AdrenoMemory *> _drawables;            // from waitForDrawable: to signalDrawable:
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTL4CommandQueueDescriptor *)descriptor {
    if (!(self = [super initWithDescriptor:descriptor device:device]) || !(_submissions = Submissions::make(device))) return nil;
    _device = device;
    _feedbackQueue = descriptor.feedbackQueue;
    if (!_feedbackQueue) {
        dispatch_queue_attr_t queueAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
        _feedbackQueue = dispatch_queue_create("Metal commit feedback", queueAttr);
    }
    _priority = 1;                                     // as an AdrenoQueue's
    _backgroundPriority = 2;
    return self;
}

- (void)refuse:(SEL)method { logRefusal(NSStringFromSelector(method)); }

// ---- submitting

// The caller has the lock.
- (void)submit:(AdrenoCommit *)commit __attribute__((objc_direct)) {
    commit->_queue = self;
    for (const Wait &one : _waits) commit->_recordings.front()->waitBeforeAll(one.event, one.value);
    _waits.clear();
    // Shaders are given a drawable by its slot, so nothing else says who writes it.
    for (AdrenoMemory *drawable : _drawables) commit->_recordings.front()->hazards.access(drawable, 0, bit(UnitAttachment));
    const id<AdrenoWork> __unsafe_unretained work = commit;
    _submissions->submit(&work, 1);
}

- (void)commit:(const id<MTL4CommandBuffer> __unsafe_unretained [])commandBuffers count:(NSUInteger)count {
    MTL4CommitOptions *none = nil;
    [self commit:commandBuffers count:count options:none];
}
- (void)commit:(const id<MTL4CommandBuffer> __unsafe_unretained [])commandBuffers count:(NSUInteger)count options:(MTL4CommitOptions *)options {
    AdrenoCommit *commit = [AdrenoCommit new];
    std::lock_guard lock(_lock);                       // Metal hands networks to its queue here, which has to keep this one's order
    commit->_feedback = [self preCommit:commandBuffers count:count options:options];
    commit->_feedbackQueue = _feedbackQueue;
    std::vector<std::unique_ptr<Recorded>> all;
    for (NSUInteger i = 0; i < count; i++) all.push_back(std::move(((AdrenoCommandBuffer4 *)commandBuffers[i])->_recorded));
    recordOpenPasses(all);
    for (const auto &one : all) commit->_recordings.push_back(std::move(one->recording));
    if (all.empty()) commit->_recordings.push_back(std::make_unique<Recording>(_device));      // whose end the feedback still tells
    [self submit:commit];
}

- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    std::lock_guard lock(_lock);
    _waits.push_back({(AdrenoEvent *)event, value});
}
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint16_t)timeout { [self waitForEvent:event value:value]; }
- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    AdrenoCommit *signal = [AdrenoCommit new];
    signal->_recordings.push_back(std::make_unique<Recording>(_device));
    signal->_recordings.front()->signalEvent((AdrenoEvent *)event, value);
    std::lock_guard lock(_lock);
    [self submit:signal];
}

// How a CAMetalLayer shows a drawable: once the work on it is on its way, for the display to wait for.
- (void)commitBlock:(dispatch_block_t)block {
    AdrenoCommit *call = [AdrenoCommit new];
    call->_recordings.push_back(std::make_unique<Recording>(_device));
    call->_whenSubmitted = block;
    std::lock_guard lock(_lock);
    [self submit:call];
}

- (void)waitForDrawable:(id<MTLDrawable>)drawable {
    [super waitForDrawable:drawable];
    std::lock_guard lock(_lock);
    if (AdrenoMemory *memory = memoryOf(drawable)) _drawables.push_back(memory);
}
- (void)signalDrawable:(id<MTLDrawable>)drawable {
    [super signalDrawable:drawable];
    std::lock_guard lock(_lock);
    std::erase(_drawables, memoryOf(drawable));
}

// ---- what a queue is asked besides

- (NSUInteger)getGPUPriority { return _priority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundPriority; }
// Kept, and nothing more: the GPU runs one job after the other.
- (BOOL)setGPUPriority:(NSUInteger)priority {
    _priority = priority;
    return YES;
}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {
    _backgroundPriority = priority;
    return YES;
}

- (void)addResidencySet:(id<MTLResidencySet>)set { _submissions->add(&set, 1); }
- (void)addResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count { _submissions->add(sets, count); }
- (void)removeResidencySet:(id<MTLResidencySet>)set { _submissions->remove(&set, 1); }
- (void)removeResidencySets:(const id<MTLResidencySet> __unsafe_unretained [])sets count:(NSUInteger)count { _submissions->remove(sets, count); }

// ---- memory for placement sparse resources, in the order of the queue's work

// CHANGE says where the tiles are from here on. The queue binds them after what it was told to wait for.
- (void)change:(SparseTiles *)tiles by:(void (NS_NOESCAPE ^)())change for:(SEL)method __attribute__((objc_direct)) {
    if (!tiles) return [self refuse:method];
    std::lock_guard lock(_lock);
    if (!_waits.empty()) {
        AdrenoCommit *nothing = [AdrenoCommit new];
        nothing->_recordings.push_back(std::make_unique<Recording>(_device));
        [self submit:nothing];
    }
    std::lock_guard changing(_device->_sparseLock);
    change();
    _submissions->bind(*tiles);
}

- (void)updateTextureMappings:(id<MTLTexture>)texture
                         heap:(id<MTLHeap>)heap
                   operations:(const MTL4UpdateSparseTextureMappingOperation [])operations
                        count:(NSUInteger)count {
    AdrenoTexture *one = (AdrenoTexture *)texture;
    [self change:one->_sparse.get() by:^{
        for (const auto &operation : std::span(operations, count))
            place(*one->_sparse, [one tilesOf:operation.textureRegion level:operation.textureLevel slice:operation.textureSlice],
                  (AdrenoHeap *)heap, operation.mode, operation.heapOffset);
    } for:_cmd];
}
- (void)updateBufferMappings:(id<MTLBuffer>)buffer
                        heap:(id<MTLHeap>)heap
                  operations:(const MTL4UpdateSparseBufferMappingOperation [])operations
                       count:(NSUInteger)count {
    SparseTiles *const tiles = ((AdrenoBuffer *)buffer)->_sparse.get();
    [self change:tiles by:^{
        for (const auto &operation : std::span(operations, count))
            place(*tiles, tiles->within(rowOf(operation.bufferRange), 0, 0), (AdrenoHeap *)heap, operation.mode, operation.heapOffset);
    } for:_cmd];
}
- (void)copyTextureMappingsFromTexture:(id<MTLTexture>)source
                             toTexture:(id<MTLTexture>)destination
                            operations:(const MTL4CopySparseTextureMappingOperation [])operations
                                 count:(NSUInteger)count {
    AdrenoTexture *from = (AdrenoTexture *)source, *to = (AdrenoTexture *)destination;
    if (!from->_sparse) return [self refuse:_cmd];
    [self change:to->_sparse.get() by:^{
        for (const auto &operation : std::span(operations, count))
            copy(*from->_sparse, [from tilesOf:operation.sourceRegion level:operation.sourceLevel slice:operation.sourceSlice], *to->_sparse,
                 [to tilesOf:{operation.destinationOrigin, operation.sourceRegion.size} level:operation.destinationLevel
                       slice:operation.destinationSlice]);
    } for:_cmd];
}
- (void)copyBufferMappingsFromBuffer:(id<MTLBuffer>)source
                            toBuffer:(id<MTLBuffer>)destination
                          operations:(const MTL4CopySparseBufferMappingOperation [])operations
                               count:(NSUInteger)count {
    SparseTiles *const from = ((AdrenoBuffer *)source)->_sparse.get(), *const to = ((AdrenoBuffer *)destination)->_sparse.get();
    if (!from) return [self refuse:_cmd];
    [self change:to by:^{
        for (const auto &[range, at] : std::span(operations, count))
            copy(*from, from->within(rowOf(range), 0, 0), *to, to->within(rowOf(NSMakeRange(at, range.length)), 0, 0));
    } for:_cmd];
}

@end
