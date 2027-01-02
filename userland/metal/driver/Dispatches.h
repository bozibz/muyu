// SPDX-License-Identifier: BSD-2-Clause-Patent
// The dispatches of one encoder, of either Metal: the state they run with, and their order.
#pragma once
#import "Arguments.h"

NS_ASSUME_NONNULL_BEGIN

@class AdrenoIndirectCommands;

class Dispatches {
public:
    // COPIES are the encoder's, which writes them back when it ends. A serial encoder's dispatches wait for each other where they have to.
    Dispatches(Recording &recording, Copies &copies, bool serial);
    Dispatches(const Dispatches &) = delete;
    void rebind(Copies &copies, bool serial);          // reuses pooled Dispatches across compute encoders in the same CB

    void setPipeline(AdrenoComputePipeline *_Nullable pipeline);
    void setBuffer(AdrenoBuffer *_Nullable buffer, NSUInteger offset, NSUInteger index);
    void setThreadgroupMemory(NSUInteger bytes, NSUInteger index);
    void setImageblock(NSUInteger width, NSUInteger height) { _imageblockSize = {uint32_t(width), uint32_t(height)}; }
    void setStageInRegion(const MTLRegion &region);
    void setStageInRegion(uint64_t address, AdrenoMemory *_Nullable memory);        // which a dispatch reads when the GPU gets to it
    StageArguments arguments;                          // that Metal 3 sets one by one, until a table is set
    void setTable(const StageArguments &table);

    void dispatchThreadgroups(MTLSize threadgroups, MTLSize threads);
    void dispatchThreads(MTLSize grid, MTLSize threads);
    void dispatchIndirect(uint64_t threadgroups, AdrenoMemory *_Nullable memory, MTLSize threads);
    void dispatchThreadsIndirect(uint64_t arguments);  // MTLDispatchThreadsIndirectArguments
    // False for commands that cannot be executed. The second takes their range from memory.
    bool execute(AdrenoIndirectCommands *commands, NSRange range);
    bool execute(AdrenoIndirectCommands *commands, uint64_t range, AdrenoMemory *_Nullable memory);

    void use(AdrenoMemory *memory, bool read, bool written);            // that dispatches reach without being given it
    void use(AdrenoMemory *memory, bool written) { use(memory, true, written); }
    void refresh(AdrenoTexture *texture, bool written);                 // such a copy
    void wait(Units units, Units work = bit(UnitCommand) | bit(UnitCompute));       // WORK from here on for what UNITS did before

private:
    void dispatch(const adreno::Dispatch &asked, AdrenoMemory *_Nullable indirect);
    bool placeImageblock(AdrenoComputePipeline *pipeline, const uint32_t *threads);
    void refreshCopies(const shader::Arguments &used);
    void zeroInitUsed(const shader::Arguments &used);
    void copyRegion(uint64_t to);
    void order(const shader::Arguments &used, bool fromMemory, AdrenoMemory *_Nullable indirect);
    void bindForCommands(const StageInterface &kernel, bool inheritsPipeline);
    bool prepareToExecute(AdrenoIndirectCommands *commands, AdrenoMemory *_Nullable range,
                          const shader::KernelPipeline *_Nullable *_Nonnull pipeline);
    void push(uint32_t offset, uint64_t address);

    Recording &_recording;
    Copies *_copies;
    bool _serial;
    AdrenoComputePipeline *__unsafe_unretained _Nullable _pipeline = nil;
    AdrenoComputePipeline *__unsafe_unretained _Nullable _coded = nil;  // the pipeline for the coded textures of the last dispatch
    AdrenoComputePipeline *__unsafe_unretained _Nullable _bound = nil;  // and for the size of its threadgroups
    uint32_t _steps = 0;                               // of the recording, when it was bound
    BoundArguments _arguments{arguments};
    uint32_t _threadgroupBytes[shader::imageblockMemory + 1] = {};
    using Size = std::array<uint32_t, 2>;
    Size _imageblockSize = {}, _imageblock = {};       // that the client set, or zero; and that the last record holds
    shader::Grid _grid = {};                           // that the last record holds
    uint64_t _region = 0;                              // where its region is instead, or zero
    AdrenoMemory *__unsafe_unretained _Nullable _regionMemory = nil;
    Accesses _indirect;                                // what the client says its dispatches use
};

NS_ASSUME_NONNULL_END
