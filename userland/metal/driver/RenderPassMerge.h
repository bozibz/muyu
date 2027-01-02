// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ intra-CB render pass merge eligibility checks (shared by RenderPass.mm and host unit tests).
#pragma once
#include <algorithm>
#include <cstdlib>
#include <stdint.h>

namespace renderpass {

inline bool aggressiveMergeEnabled() {
    static const bool enabled = [] {
        const char *env = std::getenv("TURNIP_METAL_AGGRESSIVE_MERGE");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    return enabled;
}

struct Rect {
    int32_t x = 0, y = 0;
    uint32_t width = 0, height = 0;
};

inline constexpr uint64_t rectArea(const Rect &r) { return uint64_t(r.width) * r.height; }

inline constexpr Rect joinRect(const Rect &a, const Rect &b) {
    if (!a.width || !a.height) return b;
    if (!b.width || !b.height) return a;
    const int64_t left = std::min<int64_t>(a.x, b.x), top = std::min<int64_t>(a.y, b.y);
    const int64_t right = std::max<int64_t>(int64_t(a.x) + a.width, int64_t(b.x) + b.width);
    const int64_t bottom = std::max<int64_t>(int64_t(a.y) + a.height, int64_t(b.y) + b.height);
    return {int32_t(left), int32_t(top), uint32_t(right - left), uint32_t(bottom - top)};
}

enum class LoadOp : uint8_t { DontCare = 0, Load = 1, Clear = 2 };
enum class StoreOp : uint8_t {
    DontCare = 0,
    Store = 1,
    MultisampleResolve = 2,
    StoreAndMultisampleResolve = 3,
    Unknown = 4,
    CustomSampleDepthStore = 5,
};

inline constexpr bool resolvesOp(StoreOp action) {
    return action == StoreOp::MultisampleResolve || action == StoreOp::StoreAndMultisampleResolve;
}
inline constexpr bool storesOp(StoreOp action) {
    return action == StoreOp::Store || action == StoreOp::StoreAndMultisampleResolve ||
           action == StoreOp::CustomSampleDepthStore;
}

struct MergeAttachment {
    const void *texture = nullptr;
    const void *resolveTexture = nullptr;
    uint64_t level = 0, slice = 0;
    uint64_t resolveLevel = 0, resolveSlice = 0;
    LoadOp load = LoadOp::DontCare;
    StoreOp store = StoreOp::DontCare;
    bool copied = false;
    bool memoryless = false;
};

struct MergePassInfo {
    uint32_t width = 0, height = 0, layers = 1, samples = 1, colors = 0;
    uint32_t tileWidth = 32, tileHeight = 32;
    bool promotesDepth16 = false;
    bool hasResolveProblem = false;
    bool hasSamplePositions = false;
    const void *rateMap = nullptr;
    const void *visibilityBuffer = nullptr;
    bool accumulates = false;
    bool hasQueries = false;
    bool hasMeshes = false;
    bool hasTileFunctions = false;
    bool hasFenceUpdates = false;
    bool hasFenceWaits = false;
    bool hasCopies = false;
    bool hasIndirectWrites = false;
    bool hasRenderTargetBarrier = false;
    bool onlyLoads = false;
    Rect drawn = {};
    MergeAttachment color[8] = {};
    MergeAttachment depth = {};
    MergeAttachment stencil = {};
};

inline bool attachmentMergeable(const MergeAttachment &a1, const MergeAttachment &a2) {
    if (a1.texture != a2.texture || a1.level != a2.level || a1.slice != a2.slice) return false;
    if (!a1.texture) return true;
    if (a1.copied || a2.copied) return false;
    // Memoryless DontCare attachments are zero-cleared at pass start (leaveOutUnused); merging would leak P1 pixels into P2.
    if ((a1.memoryless || a2.memoryless) && a2.load == LoadOp::DontCare) return false;
    // Never merge if P1 already resolved or P2 clears the attachment.
    if (resolvesOp(a1.store) || a2.load == LoadOp::Clear) return false;
    if (a1.resolveTexture && a2.resolveTexture &&
        (a1.resolveTexture != a2.resolveTexture || a1.resolveLevel != a2.resolveLevel || a1.resolveSlice != a2.resolveSlice))
        return false;
    if (storesOp(a1.store) && a2.load == LoadOp::Load) return true;
    if (a1.store == StoreOp::DontCare && a2.load == LoadOp::DontCare) return true;
    if (storesOp(a1.store) && a2.load == LoadOp::DontCare && storesOp(a2.store)) return true;
    return false;
}

template <typename AttachmentAccessCheck, typename CrossPassHazardCheck>
inline bool canMergePasses(const MergePassInfo &p1, const MergePassInfo &p2,
                           AttachmentAccessCheck &&p2ReadsAttachment,
                           CrossPassHazardCheck &&hasCrossPassResourceHazard) {
    if (p1.width != p2.width || p1.height != p2.height || p1.layers != p2.layers ||
        p1.samples != p2.samples || p1.colors != p2.colors || p1.colors > 8)
        return false;
    if (p1.tileWidth != p2.tileWidth || p1.tileHeight != p2.tileHeight) return false;
    if (p1.hasSamplePositions != p2.hasSamplePositions || p1.rateMap != p2.rateMap) return false;
    if (p1.promotesDepth16 || p2.promotesDepth16) return false;
    if (p1.hasResolveProblem || p2.hasResolveProblem) return false;
    if (p1.hasQueries || p2.hasQueries || p1.visibilityBuffer != p2.visibilityBuffer || p1.accumulates != p2.accumulates)
        return false;
    if (p1.hasMeshes || p2.hasMeshes || p1.hasTileFunctions || p2.hasTileFunctions) return false;
    if (p1.hasFenceUpdates || p2.hasFenceWaits) return false;
    if (p1.hasCopies || p2.hasCopies) return false;
    if (p1.hasIndirectWrites || p2.hasIndirectWrites) return false;
    if (p1.hasRenderTargetBarrier || p2.hasRenderTargetBarrier) return false;
    // Preserve Mesa 0008 tile-skip: reject merging two partial-update (onlyLoads) passes whose union bounding box
    // expands drawn area by more than 25% (e.g. disjoint corners of a 3200x2136 desktop).
    if (p1.onlyLoads && p2.onlyLoads) {
        const uint64_t a1 = rectArea(p1.drawn), a2 = rectArea(p2.drawn);
        if (a1 > 0 && a2 > 0) {
            const uint64_t u = rectArea(joinRect(p1.drawn, p2.drawn));
            if (u * 4 > (a1 + a2) * 5) return false;
        }
    }
    if (hasCrossPassResourceHazard()) return false;

    auto check = [&](const MergeAttachment &a1, const MergeAttachment &a2) {
        if (!attachmentMergeable(a1, a2)) return false;
        if (a1.texture && p2ReadsAttachment(a1.texture)) return false;
        return true;
    };
    for (uint32_t i = 0; i < p1.colors; i++)
        if (!check(p1.color[i], p2.color[i])) return false;
    if (!check(p1.depth, p2.depth)) return false;
    if (!check(p1.stencil, p2.stencil)) return false;
    return true;
}

}  // namespace renderpass
