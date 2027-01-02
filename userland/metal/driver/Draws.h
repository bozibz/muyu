// SPDX-License-Identifier: BSD-2-Clause-Patent
// The draws of one encoder, of either Metal: the state they are drawn with, and what they read and write for the pass they are part of.
#pragma once
#import "Arguments.h"
#import "RenderPass.h"

#include <array>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoDepthStencil, AdrenoIndirectCommands;

class Draws {
public:
    // UPKEEP is the recording's own, or the part's.
    Draws(Recording &recording, RenderPass &pass, PassPart &part, Upkeep &upkeep);
    Draws(const Draws &) = delete;
    void rebind(RenderPass &pass, PassPart &part);     // reuses pooled Draws across encoders in the same CB
    void end();

    // ---- state
    void setPipeline(AdrenoRenderPipeline *_Nullable pipeline);
    void setDepthStencil(AdrenoDepthStencil *_Nullable state);
    void setViewports(const MTLViewport *viewports, NSUInteger count);
    void setScissors(const MTLScissorRect *rects, NSUInteger count);
    void setCullMode(MTLCullMode mode);
    void setFrontFacing(MTLWinding winding);
    void setFillMode(MTLTriangleFillMode mode);
    void setDepthClipMode(MTLDepthClipMode mode);
    void setDepthBias(float bias, float slope, float clamp);
    void setDepthBounds(float min, float max);
    void setBlendColor(float red, float green, float blue, float alpha);
    void setStencilReferences(uint32_t front, uint32_t back);
    void setLineWidth(float width);
    void setTessellationFactors(uint64_t address, AdrenoMemory *_Nullable memory, NSUInteger instanceStride);
    void setTessellationFactorScale(float scale);
    void setControlPointIndices(uint64_t address);
    void setVisibilityResult(MTLVisibilityResultMode mode, NSUInteger offset);
    void setColorMap(MTLLogicalToPhysicalColorAttachmentMap *_Nullable map);
    void setViews(NSUInteger count, const MTLVertexAmplificationViewMapping *_Nullable mappings);
    void setThreadgroupMemory(NSUInteger bytes, NSUInteger offset, NSUInteger index);       // in what each tile keeps

    // The tables that Metal 3 sets one by one, until others are set.
    StageArguments vertex, fragment;
    MeshStages &meshStages();
    KernelStage &tileStage();
    void setTable(const StageArguments &table, MTLRenderStages stages);

    // ---- draws
    void draw(MTLPrimitiveType type, NSUInteger start, NSUInteger count, NSUInteger instances, NSUInteger baseInstance);
    void drawIndexed(MTLPrimitiveType type, const adreno::Memory &indices, MTLIndexType indexType, NSUInteger count, NSUInteger instances,
                     NSInteger baseVertex, NSUInteger baseInstance);
    void drawIndirect(MTLPrimitiveType type, uint64_t arguments);
    void drawIndexedIndirect(MTLPrimitiveType type, const adreno::Memory &indices, MTLIndexType indexType, uint64_t arguments);
    void drawPatches(NSUInteger start, NSUInteger count, const adreno::Memory &indices, NSUInteger instances, NSUInteger baseInstance);
    void drawPatchesIndirect(const adreno::Memory &indices, uint64_t arguments);
    // In MeshDraws.mm. The grid is of object threadgroups if there are any, else of mesh threadgroups.
    void drawMeshThreadgroups(MTLSize grid, MTLSize object, MTLSize mesh);
    void drawMeshThreads(MTLSize grid, MTLSize object, MTLSize mesh);
    void drawMeshIndirect(uint64_t threadgroups, MTLSize object, MTLSize mesh);
    void dispatchThreadsPerTile(MTLSize threads);
    // False for commands that cannot be executed. The second takes their range from memory.
    bool execute(AdrenoIndirectCommands *commands, NSRange range);
    bool execute(AdrenoIndirectCommands *commands, uint64_t range);

    // ---- what draws reach without being given it, and in which order
    void use(AdrenoMemory *__unsafe_unretained memory, Units readUnits, Units writeUnits);
    void use(AdrenoMemory *__unsafe_unretained memory, Units units, bool written) { use(memory, units, written ? units : Units(0)); }
    void barrier(MTLRenderStages after, MTLRenderStages before, bool attachments, Units more = 0);          // MORE on both sides

    Upkeep &upkeep;

private:
    struct Topology {
        VkPrimitiveTopology vulkan;
        bool restarts;                                 // at an index of all ones
    };
    static const Topology topologies[], patches;

    void applyScissors();
    void endQuery();
    void bindVertexBuffers(const VertexBuffers &wanted);
    void bindIndices(const adreno::Memory &indices, VkIndexType type);
    void push(uint32_t offset, const auto &constants);
    void writeArguments(BoundArguments &bound, const StageInterface &function, shader::Stage stage, const void *_Nullable draw);
    bool prepare(MTLPrimitiveType type);
    bool prepare(const Topology &topology, bool meshed = false);
    bool prepare(KernelStage &stage, const KernelFunction &function, MTLSize threads, const void *_Nullable draw, MeshDraw::Run &run);
    void drawMeshes(const adreno::Dispatch &first, uint64_t threadgroups, MTLSize object, MTLSize mesh);
    void readArguments();
    bool prepareToExecute(AdrenoIndirectCommands *commands, AdrenoRenderPipeline *_Nullable pipeline, bool any);
    void expectPipelines(AdrenoIndirectCommands *commands);
    AdrenoRenderPipeline *_Nullable anyPipelineOf(AdrenoIndirectCommands *commands);
    uint64_t tiles();                                  // the address of the shader::Tiles for the pipeline's functions, or zero if they cannot run

    Recording &_recording;
    RenderPass *_pass;
    PassPart *_part;
    VkCommandBuffer _commands;

    AdrenoRenderPipeline *__unsafe_unretained _Nullable _pipeline = nil;
    bool _pipelineChanged = false, _colorMapChanged = false;
    VkPipeline _bound = VK_NULL_HANDLE;
    VkPrimitiveTopology _topology = VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
    struct BoundIndices {
        uint64_t address = 0;
        uint64_t bytes = 0;
        VkIndexType type = VK_INDEX_TYPE_MAX_ENUM;
        bool operator==(const BoundIndices &) const = default;
    } _boundIndices = {};
    BoundArguments _vertex{vertex}, _fragment{fragment};
    uint32_t _viewports = 0, _scissorsSet = 0;
    VkRect2D _scissors[16] = {}, _scissor = {};        // and all of them together
    shader::TessellationFactors _factors = {.scale = 1};
    AdrenoMemory *__unsafe_unretained _Nullable _factorMemory = nil;

    using EachColor = std::array<uint32_t, 8>;
    static constexpr EachColor alike = {0, 1, 2, 3, 4, 5, 6, 7};
    EachColor _colorMap = alike;                       // the attachment of each colour of a pipeline that maps them
    EachColor _placed = alike;                         // the colour of the bound pipeline that each attachment is
    void placeColors();
    void placeColors(const EachColor &placed);

    uint32_t _views = shader::viewPlace(0, 0, 0);
    bool _viewsChanged = true;                         // since a pipeline was told

    VkQueryPool _queries = VK_NULL_HANDLE;
    uint32_t _queriesUsed = 0;
    bool _counting = false;
    Units _beforeArguments = 0;                        // as in HazardTracker, within the pass
    std::unique_ptr<MeshStages> _meshStages;           // for encoders that have mesh draws
    std::unique_ptr<KernelStage> _tileStage;           // and tile functions
    uint32_t _tileMemory[31] = {};                     // the offset of each index in the threadgroup memory of a tile
    bool _orderedWrites = false;                       // by fragments of ordered pipelines, that no barrier has shown to others yet
    bool _meshesWait = false;                          // the next mesh draw, for the functions of the last
    bool _drawsBeforeMeshes = false;                   // that functions would have to wait for, which run before the whole pass
    bool _tileHeapBound = false;                       // compute descriptor heap lazily bound on secondary CB for tile functions
    bool _directBound = false, _directTexSampDirty = true;
    uint64_t _directTexSampVersion = 0;
    uint8_t _boundDirectTexMask = 0, _boundDirectSampMask = 0;
    uint32_t _boundDirectSlots[shader::directDescriptorCount] = {};
};

NS_ASSUME_NONNULL_END
