// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ lazy GPU zero-initialization helpers for recycled GpuBoNoCpu Private BOs
// (shared by Recording.mm, RenderPass.mm, Submissions.mm, and host unit tests).
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace zeroinit {

inline bool strictZeroInitEnabled() {
    static const bool enabled = [] {
        const char *env = std::getenv("TURNIP_METAL_STRICT_ZERO_INIT");
        return env && env[0] == '1' && env[1] == '\0';
    }();
    return enabled;
}

inline bool skipZeroInitDontCareEnabled() {
    static const bool enabled = [] {
        const char *env = std::getenv("TURNIP_METAL_ZERO_INIT_SKIP_DONTCARE");
        return env && env[0] == '1' && env[1] == '\0';
    }();
    return enabled;
}

struct Rect {
    int32_t x = 0, y = 0;
    uint32_t width = 0, height = 0;
};

struct AttachmentSkipInfo {
    bool isClear = false;
    bool stores = false;
    bool isDepthStencilCombined = false;
    bool companionClearsAndStores = false;
    uint32_t rootWidth = 0, rootHeight = 0;
    uint32_t rootLevels = 1;
    uint32_t rootSlices = 1;                           // depth for 3D textures, arrayLength * faces otherwise
    uint32_t firstLevel = 0, level = 0;
    uint32_t firstSlice = 0, slice = 0;
    uint32_t passLayers = 1;
    Rect renderArea = {};
    bool alsoShaderAccessed = false;
    bool isDontCare = false;
    bool allowSkipDontCare = false;                    // opt-in only via TURNIP_METAL_ZERO_INIT_SKIP_DONTCARE=1
};

// Fast-path skip: a full-extent, all-mip, all-slice, all-aspect MTLLoadActionClear render pass that
// stores back to DRAM (full renderArea, no partial shrink, not also shader-accessed) completely
// overwrites both pixels and UBWC 4.0 metadata without reading stale BO contents.
// MTLLoadActionDontCare skip stays default OFF unless explicitly enabled via allowSkipDontCare.
inline constexpr bool canSkipZeroInitOnAttachment(const AttachmentSkipInfo &info) {
    const bool loadAllowsSkip = info.isClear || (info.allowSkipDontCare && info.isDontCare);
    if (!loadAllowsSkip || !info.stores || info.alsoShaderAccessed)
        return false;
    if (info.isDepthStencilCombined && !info.companionClearsAndStores)
        return false;
    if (info.rootLevels != 1 || info.firstLevel != 0 || info.level != 0)
        return false;
    if (info.firstSlice != 0 || info.slice != 0 || info.passLayers != info.rootSlices)
        return false;
    if (info.renderArea.x != 0 || info.renderArea.y != 0 ||
        info.renderArea.width != info.rootWidth || info.renderArea.height != info.rootHeight)
        return false;
    return true;
}

// Rounds byte size up to the 4-byte multiple required by vkCmdFillBuffer (BoCache buckets are >=32 KiB powers of 2).
inline constexpr uint64_t alignedFillBytes(uint64_t bytes) {
    return (bytes + 3u) & ~uint64_t(3u);
}

// Atomically consumes a pending zero-init flag so lazy GPU zero-init runs at most once across threads/views.
inline bool consumeNeedsZeroInit(std::atomic<bool> &needsZeroInit) {
    if (!needsZeroInit.load(std::memory_order_acquire))
        return false;
    return needsZeroInit.exchange(false, std::memory_order_acq_rel);
}

// Per-Recording encode-time intent tracker resolved atomically at submit time (Submissions.mm).
// Keeping _needsZeroInit intact during encoding prevents:
//   - a later CB (or immediate Blit/Compute while CB1's _pendingPass is buffered) from stealing
//     _needsZeroInit and wiping CB1's rendered output when committed in order;
//   - out-of-order parallel CB encoding from wiping an earlier-submitted CB's output;
//   - uncommitted or failed CBs from permanently dropping zero-init for subsequent CBs.
template <typename Memory>
class RecordingTracker {
public:
    // Record that MEMORY must be zero-initialized before this recording executes on the GPU.
    // Ignored if MEMORY was already full-extent cleared earlier in this same recording.
    void noteNeeded(Memory *memory) {
        if (!memory || !memory->_needsZeroInit.load(std::memory_order_acquire))
            return;
        if (contains(_skipped, memory) || contains(_needed, memory))
            return;
        _needed.push_back(memory);
    }

    // Record that MEMORY's first use in this recording is a full-extent Clear+Store pass.
    // Ignored if an earlier encoder/access in this same recording already needs MEMORY zeroed.
    void noteSkipped(Memory *memory) {
        if (!memory || !memory->_needsZeroInit.load(std::memory_order_acquire))
            return;
        if (contains(_needed, memory) || contains(_skipped, memory))
            return;
        _skipped.push_back(memory);
    }

    bool empty() const { return _needed.empty() && _skipped.empty(); }
    bool isSkipped(const Memory *memory) const { return contains(_skipped, memory); }
    const std::vector<Memory *> &needed() const { return _needed; }
    const std::vector<Memory *> &skipped() const { return _skipped; }

    // Submit-time step 1: consume _needsZeroInit for attachments full-cleared by this recording
    // (0 GPU fills; prevents residency sets or subsequent CBs from redundantly zeroing them).
    void consumeSkipped() const {
        for (Memory *memory : _skipped)
            consumeNeedsZeroInit(memory->_needsZeroInit);
    }

    // Submit-time peek: true if any needed memory still awaits zero-init.
    bool hasPendingNeeded() const {
        for (Memory *memory : _needed)
            if (memory->_needsZeroInit.load(std::memory_order_acquire))
                return true;
        return false;
    }

    // Submit-time step 2: atomically claim all needed memories that still await zero-init.
    void takePendingNeeded(std::vector<Memory *> &out) const {
        for (Memory *memory : _needed)
            if (consumeNeedsZeroInit(memory->_needsZeroInit))
                out.push_back(memory);
    }

    void clear() {
        _needed.clear();
        _skipped.clear();
    }

private:
    static bool contains(const std::vector<Memory *> &list, const Memory *memory) {
        for (const Memory *one : list)
            if (one == memory) return true;
        return false;
    }

    std::vector<Memory *> _needed;
    std::vector<Memory *> _skipped;
};

}  // namespace zeroinit
