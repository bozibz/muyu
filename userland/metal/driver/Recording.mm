// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Recording.h"
#import "Events.h"
#import "MeshDraws.h"
#import "ResidencySet.h"

#include <algorithm>
#include <mach/mach_time.h>
#include <unordered_map>

namespace {

// Per-segment dirty-write snapshots keyed by Recording* so multi-segment CBs only flush
// units that actually wrote up to each segment boundary (keeps Recording.h/Hazards.h unchanged).
struct SegmentDirtyState {
    std::vector<Units> segDirty;
};

os_unfair_lock segDirtyLock = OS_UNFAIR_LOCK_INIT;
std::unordered_map<const Recording *, SegmentDirtyState> &segDirtyMap() {
    static auto *map = new std::unordered_map<const Recording *, SegmentDirtyState>;
    return *map;
}

void snapshotSegmentDirty(const Recording *recording, size_t segIndex, Units dirty) {
    os_unfair_lock_lock(&segDirtyLock);
    auto &vec = segDirtyMap()[recording].segDirty;
    if (vec.size() <= segIndex) vec.resize(segIndex + 1, 0);
    vec[segIndex] |= dirty;
    os_unfair_lock_unlock(&segDirtyLock);
}

SegmentDirtyState takeSegDirtyState(const Recording *recording) {
    SegmentDirtyState state;
    os_unfair_lock_lock(&segDirtyLock);
    if (auto it = segDirtyMap().find(recording); it != segDirtyMap().end()) {
        state = std::move(it->second);
        segDirtyMap().erase(it);
    }
    os_unfair_lock_unlock(&segDirtyLock);
    return state;
}

}  // namespace

NSError *commandBufferError(MTLCommandBufferError code, NSString *text) {
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:code userInfo:@{NSLocalizedDescriptionKey: text}];
}

Recording::Recording(AdrenoDevice *device) : device(device) { upkeep.begin(device); }
Recording::~Recording() { (void)takeSegDirtyState(this); }

VkCommandBuffer Recording::commands() {
    if (!_segments.empty() && !_segments.back().signals.empty()) {
        snapshotSegmentDirty(this, _segments.size() - 1, hazards.dirtyWrites() | indirectWriteUnits);
        _segments.emplace_back();
    } else if (_segments.empty()) {
        _segments.emplace_back();
    }
    VkCommandBuffer &commands = _segments.back().commands;
    if (commands) return commands;
    commands = adreno::begin(device->_gpu, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
    upkeep.retain(commands);
    if (!_times.contents) {
        _times = upkeep.allocate(sizeof(Times));
        adreno::writeTimestamp(commands, _times.address, false);
    }
    return commands;
}

void Recording::step(adreno::Step step, uint64_t record, uint32_t width, uint32_t height, std::initializer_list<AdrenoMemory *> read,
                     AdrenoMemory *written) {
    for (AdrenoMemory *memory : read)
        if (memory) hazards.access(memory, bit(UnitCompute), 0);
    if (written) hazards.access(written, 0, bit(UnitCompute));
    recordBarrier();
    this->step(step, record, {.threadsPerGrid = {width, height, 1}});
}
void Recording::step(adreno::Step step, uint64_t record, const adreno::Dispatch &grid) {
    steps++;
    invalidateComputePipeline();
    hazards.markIndirectWrites(bit(UnitCompute));
    if (!adreno::step(device->_gpu, commands(), step, record, grid)) failWithoutMemoryFor(@"a pipeline");
}

void Recording::failWith(NSError *error) {
    logRefusal(error.localizedDescription);
    os_unfair_lock_lock(&_lock);
    _failure = _failure ?: error;
    os_unfair_lock_unlock(&_lock);
}
void Recording::fail(NSString *reason) { failWith(commandBufferError(MTLCommandBufferErrorInvalidResource, reason)); }
void Recording::failWithoutMemoryFor(NSString *what) {
    const bool lost = adreno::lost(device->_gpu);      // which gives nobody memory
    failWith(commandBufferError(lost ? MTLCommandBufferErrorDeviceRemoved : MTLCommandBufferErrorOutOfMemory,
                                [@"out of memory for " stringByAppendingString:what]));
}

void Recording::use(AdrenoResidencySet *set) {
    if (!set) return;                                  // see Submissions::add
    os_unfair_lock_lock(&_lock);
    _residencySets.push_back(set);
    _hasResidencySets.store(true, std::memory_order_release);
    // Defer residency-set flush units to close(): empty residency sets need no Vertex|Fragment|Compute flush,
    // and populated residency sets still flush without disabling intra-CB pass merging or Clear+Store zero-init skips.
    os_unfair_lock_unlock(&_lock);
}

void Recording::waitForEvent(AdrenoEvent *event, uint64_t value) {
    if (!_segments.empty() && (_segments.back().commands || !_segments.back().signals.empty())) {
        snapshotSegmentDirty(this, _segments.size() - 1, hazards.dirtyWrites() | indirectWriteUnits);
        _segments.emplace_back();
    } else if (_segments.empty()) {
        _segments.emplace_back();
    }
    _segments.back().waits.push_back({event->_event, value});
    upkeep.retain(event);
}
void Recording::waitBeforeAll(AdrenoEvent *event, uint64_t value) {
    if (_segments.empty()) _segments.emplace_back();
    _segments.front().waits.push_back({event->_event, value});
    upkeep.retain(event);
}
void Recording::signalEvent(AdrenoEvent *event, uint64_t value) {
    if (_segments.empty()) _segments.emplace_back();
    _segments.back().signals.push_back({event->_event, value});
    upkeep.retain(event);
}

void Recording::call(QueueCall call) {
    if (!_segments.empty()) {
        const Segment &last = _segments.back();
        if (last.call || last.commands || !last.waits.empty() || !last.signals.empty()) {
            snapshotSegmentDirty(this, _segments.size() - 1, hazards.dirtyWrites() | indirectWriteUnits);
            _segments.emplace_back();
        }
    } else {
        _segments.emplace_back();
    }
    _segments.back().call = [call copy];
}

void Recording::updateFence(AdrenoFence *fence, Units after) {
    const auto known = std::ranges::find(_updatedFences, fence, &std::pair<AdrenoFence *, Units>::first);
    if (known == _updatedFences.end()) _updatedFences.push_back({fence, after});
    else known->second |= after;
}
void Recording::waitForFence(AdrenoFence *fence, Units before) {
    for (const auto &[updated, by] : _updatedFences)
        if (updated == fence) hazards.wait(by, before);
}

void Recording::close() {
    VkCommandBuffer last = VK_NULL_HANDLE;
    for (const Segment &segment : _segments)
        if (segment.commands) last = segment.commands;
    if (!last && _segments.empty()) _segments.emplace_back();
    // Flush only the units that actually wrote in this recording (tracked + exact indirect write units).
    // Empty residency sets hold no allocations and do not force Vertex|Fragment|Compute flushes.
    bool hasPopulatedResidency = false;
    {
        os_unfair_lock_lock(&_lock);
        for (AdrenoResidencySet *set : _residencySets) {
            if (set.allocatedSize) {
                hasPopulatedResidency = true;
                break;
            }
        }
        os_unfair_lock_unlock(&_lock);
    }
    const Units residencyUnits = hasPopulatedResidency ? Units(bit(UnitVertex) | bit(UnitFragment) | bit(UnitCompute)) : Units(0);
    Barrier ending;
    Units dirty = hazards.dirtyWrites() | indirectWriteUnits;
    if (hasIndirectWrites && !indirectWriteUnits) dirty |= bit(UnitVertex) | bit(UnitFragment) | bit(UnitCompute);
    dirty |= residencyUnits;
    if (dirty) ending.add(dirty, everyUnit);
    const SegmentDirtyState segState = takeSegDirtyState(this);
    const Units lastSnap = segState.segDirty.empty() ? Units(0) : segState.segDirty.back();
    const Units lateUnits = Units((indirectWriteUnits & ~lastSnap) | residencyUnits);
    for (size_t i = 0; i < _segments.size(); i++) {
        const Segment &segment = _segments[i];
        if (!segment.commands) continue;
        if (segment.commands == last || i >= segState.segDirty.size()) {
            if (!ending.empty()) record(segment.commands, ending);
            // Record the end-of-CB timestamp after ending barrier so writeTimestamp() merges
            // TU_CMD_FLAG_WAIT_FOR_IDLE into tu_emit_cache_flush (one WFI instead of two).
            if (segment.commands == last) adreno::writeTimestamp(last, _times.address + offsetof(Times, end), true);
        } else {
            const Units segDirty = Units(segState.segDirty[i] | lateUnits);
            if (segDirty) {
                Barrier segEnding;
                segEnding.add(segDirty, everyUnit);
                record(segment.commands, segEnding);
            }
        }
        if (vkEndCommandBuffer(segment.commands) != VK_SUCCESS) failWithoutMemoryFor(@"commands");
    }
    if (upkeep.lacksMemory()) failWithoutMemoryFor(@"arguments");
    hazards.forEach([&](AdrenoMemory *memory, bool) { if (memory->_givenUp) failWithoutMemoryFor(@"a resource that was purgeable"); });
    // From here until it is done, and no longer, or their owners would find no surface free for the next frame.
    hazards.forEach([](AdrenoMemory *memory, bool) { if (memory->_surface) IOSurfaceIncrementUseCount(memory->_surface); });
}

Recording::Times Recording::finish(bool ran) {
    const uint64_t now = mach_absolute_time();
    Times times = {now, now};
    if (ran && !_failure && _times.contents) {
        Times ticks;
        memcpy(&ticks, _times.contents, sizeof ticks);
        times = {adreno::hostTime(device->_gpu, ticks.start), adreno::hostTime(device->_gpu, ticks.end)};
    }
    if (meshMemory && ran && !_failure)
        if (NSString *shortage = meshMemory->shortage()) failWith(commandBufferError(MTLCommandBufferErrorOutOfMemory, shortage));
    meshMemory.reset();
    // A client may keep the command buffer long after; what it used is free from here on.
    hazards.forEach([](AdrenoMemory *memory, bool) { if (memory->_surface) IOSurfaceDecrementUseCount(memory->_surface); });
    upkeep.release();
    (void)takeSegDirtyState(this);
    zeroInit.clear();
    hazards.clear();
    _segments.clear();
    _updatedFences.clear();
    _residencySets.clear();
    _hasResidencySets.store(false, std::memory_order_relaxed);
    _times = {};
    hasIndirectWrites = false;
    indirectWriteUnits = 0;
    invalidateComputePipeline();
    return times;
}
