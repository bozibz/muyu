// SPDX-License-Identifier: BSD-2-Clause-Patent
// A render pass. The draws are recorded on their own while the client encodes them, and the pass around them only when it ends: by then
// it is known what they touch and what they wait for, how the client wants the attachments stored, and which part of them is drawn to.
#pragma once
#import "Buffer.h"
#import "MeshDraws.h"
#import "States.h"
#import "Texture.h"

#include <algorithm>
#include <span>

NS_ASSUME_NONNULL_BEGIN

struct Attachment {
    AdrenoTexture *_Nullable texture, *_Nullable resolveTexture;        // null: nothing is attached
    NSUInteger level, slice, resolveLevel, resolveSlice;
    MTLLoadAction load;
    MTLStoreAction store;
    VkClearValue clear;
    VkResolveModeFlagBits resolveMode;                 // with MIN or MAX the resolved sample is that of the least or greatest depth
};

// The draws of one encoder and what they need.
struct PassPart {
    VkCommandBuffer commands = VK_NULL_HANDLE;
    Upkeep upkeep;                                     // when it is encoded apart from the rest; else its encoder uses the recording's
    Accesses accesses;
    Copies copies;                                     // that the shaders use
    struct FenceUse {
        AdrenoFence *fence;
        Units units;
    };
    std::vector<FenceUse> waits, updates;
    Barrier before, after;                             // between the pass and all that comes before it, or after
    struct Query {
        VkQueryPool pool;
        uint32_t index;
        VkDeviceSize offset;                           // in the visibility result buffer
    };
    std::vector<Query> queries;
    std::vector<MeshDraw> meshes;                      // the draws that have functions to run first
    bool draws = false, readsArguments = false;        // from memory, or whole commands
    bool hasIndirectWrites = false;
    bool hasRenderTargetBarrier = false;
    VkRect2D drawn = {};                               // the scissors of every draw together
    uint8_t usedColors = 0;                            // the colour attachments that a draw may have written or read
    Slice tiles = {};                                  // a shader::Tiles, for functions that reach into them if there are any
    uint32_t pixelBytes = 0, tileBytes = 0;            // that these need in it, at least
    bool commandsMatter() const { return draws || !queries.empty(); }
    void reset() {                                     // releases all strong refs while keeping HazardTable & vector capacities warm
        commands = VK_NULL_HANDLE;
        upkeep.release();
        accesses.clear();
        copies.clear();
        waits.clear();
        updates.clear();
        before = {};
        after = {};
        queries.clear();
        meshes.clear();
        draws = false;
        readsArguments = false;
        hasIndirectWrites = false;
        hasRenderTargetBarrier = false;
        drawn = {};
        usedColors = 0;
        tiles = {};
        pixelBytes = 0;
        tileBytes = 0;
    }
};

VkRect2D join(const VkRect2D &, const VkRect2D &);

class RenderPass {
public:
    // False, with the reason, for a descriptor that cannot be a pass; drawing in what it makes then is harmless.
    bool make(MTLRenderPassDescriptor *descriptor, NSString *_Nullable *_Nonnull problem);

    // The command buffer an encoder records its draws in.
    VkCommandBuffer beginPart(adreno::Device *) const;
    void setStoreAction(MTLStoreAction, unsigned color);
    void setDepthStoreAction(MTLStoreAction action) { _depth.store = action; }
    void setStencilStoreAction(MTLStoreAction action) { _stencil.store = action; }
    void storeAs(const RenderPass &last);              // the pass that goes on with this one
    void reset() { *this = {}; }                       // releases all strong refs before pooling on AdrenoQueue

    bool canMergeWith(const RenderPass &next, std::span<const std::unique_ptr<PassPart>> ownParts,
                      std::span<const std::unique_ptr<PassPart>> nextParts, bool cbHasIndirectWrites) const;
    void mergeWith(const RenderPass &next);
    void record(Recording &recording, std::span<PassPart *const> parts);

    uint32_t width() const { return _width; }
    uint32_t height() const { return _height; }
    uint32_t colors() const { return _colors; }
    uint32_t samples() const { return _samples; }
    uint32_t layers() const { return _layers; }
    VkExtent2D tile() const { return _tile; }          // as its tile functions see it: the GPU's own are larger
    shader::SamplePositions samplePositions(id<MTLDevice> device) const;
    bool hasVisibilityBuffer() const { return _visibility != nil; }
    AdrenoTexture *_Nullable rates() const;            // of its map's, if any, see AdrenoRateMap

private:
    template <typename Visit> void forEachAttachment(Visit visit) {
        for (uint32_t i = 0; i < _colors; i++) visit(_color[i]);
        visit(_depth);
        visit(_stencil);
    }
    template <typename Visit> void forEachAttachment(Visit visit) const {
        for (uint32_t i = 0; i < _colors; i++) visit(_color[i]);
        visit(_depth);
        visit(_stencil);
    }
    NSString *_Nullable describe(MTLRenderPassDescriptor *descriptor);  // or why it cannot be a pass
    void leaveOutUnused(uint8_t usedColors);
    VkRect2D inWholeBlocks(VkRect2D area, const adreno::Device *gpu) const;
    bool onlyLoads() const;                            // drawing nothing in this pass changes nothing
    void resolvePicked(Recording &recording) const;    // what the attachments of this GPU cannot resolve themselves
    bool describeTiles(Recording &recording, std::span<PassPart *const> parts) const;

    Attachment _color[8] = {}, _depth = {}, _stencil = {};
    uint32_t _colors = 0, _width = 0, _height = 0, _layers = 1;
    VkExtent2D _tile = {32, 32};
    VkSampleCountFlagBits _samples = VK_SAMPLE_COUNT_1_BIT;
    MTLSamplePosition _positions[8];                   // of the samples in a pixel, when the client chose them
    bool _hasPositions = false;
    AdrenoRateMap *_Nullable _rateMap = nil;
    AdrenoBuffer *_Nullable _visibility = nil;
    bool _accumulates = false;                         // adds its visibility results to those in the buffer
};

NS_ASSUME_NONNULL_END
