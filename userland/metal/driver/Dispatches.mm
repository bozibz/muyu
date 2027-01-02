// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Dispatches.h"
#import "IndirectCommands.h"

#include <algorithm>

Dispatches::Dispatches(Recording &recording, Copies &copies, bool serial) : _recording(recording), _copies(&copies), _serial(serial) {}

void Dispatches::rebind(Copies &copies, bool serial) {
    _copies = &copies;
    _serial = serial;
    _pipeline = nil;
    _coded = nil;
    _bound = nil;
    _steps = 0;
    arguments.reset();
    _arguments.set(arguments);
    memset(_threadgroupBytes, 0, sizeof _threadgroupBytes);
    _imageblockSize = {};
    _imageblock = {};
    _grid = {};
    _region = 0;
    _regionMemory = nil;
    _indirect.clear();
}

void Dispatches::setPipeline(AdrenoComputePipeline *pipeline) {
    if (pipeline == _pipeline) return;
    _recording.upkeep.retain(pipeline);
    _pipeline = pipeline;
    _arguments.rewrite();
}
void Dispatches::setBuffer(AdrenoBuffer *buffer, NSUInteger offset, NSUInteger index) {
    _recording.upkeep.retain(buffer);
    arguments.setBuffer(buffer, offset, index);
    if (buffer && buffer->_writableArgumentBuffer) _recording.markIndirectWrites(bit(UnitCompute));
}
void Dispatches::setTable(const StageArguments &table) {
    _arguments.set(table);
    if (&table != &arguments) {
        // Metal 4 argument tables pass raw GPU addresses without AdrenoMemory*, so ensure end-of-CB cache flush.
        _recording.markIndirectWrites(bit(UnitCompute));
    }
}
void Dispatches::setThreadgroupMemory(NSUInteger bytes, NSUInteger index) {
    _threadgroupBytes[index] = uint32_t(bytes);
    _arguments.rewrite();
}
void Dispatches::setStageInRegion(const MTLRegion &region) {
    _grid.region = packed(region);
    _region = 0;
    _regionMemory = nil;
    _arguments.rewrite();
}
void Dispatches::setStageInRegion(uint64_t address, AdrenoMemory *memory) {
    static_assert(sizeof(MTLStageInRegionIndirectArguments) == sizeof(shader::Region));
    _region = address;
    _regionMemory = memory;
}

// Brings a copy up to date, once: nothing but a dispatch of this encoder that has the rows as a buffer could change them after that.
void Dispatches::refresh(AdrenoTexture *texture, bool written) {
    if (!_copies->add(texture, written)) return;
    [texture refreshIn:_recording];
    _recording.hazards.beginScope();
}
void Dispatches::refreshCopies(const shader::Arguments &used) {
    _arguments->forEachCopy(used, [&](AdrenoTexture *__unsafe_unretained texture, bool written) { refresh(texture, written); });
}

void Dispatches::zeroInitUsed(const shader::Arguments &used) {
    _arguments->forEachMemory(used, [&](AdrenoMemory *__unsafe_unretained memory, bool) {
        _recording.noteZeroInitNeeded(memory);
    });
    for (const auto &entry : _indirect.entries())
        _recording.noteZeroInitNeeded(entry.memory);
}

void Dispatches::push(uint32_t offset, uint64_t address) {
    vkCmdPushConstants(_recording.commands(), _recording.device->_gpu->layout, VK_SHADER_STAGE_ALL, offset, sizeof address, &address);
}

// Puts a dispatch that has USED of the arguments, and reads INDIRECT before that, after everything it depends on. FROMMEMORY says that the
// command processor reads something, whether or not a resource is known that has it.
void Dispatches::order(const shader::Arguments &used, bool fromMemory, AdrenoMemory *indirect) {
    Hazards &hazards = _recording.hazards;
    if (_serial) hazards.beginScope();
    _arguments->forEachMemory(used, [&](AdrenoMemory *__unsafe_unretained memory, bool written) {
        hazards.access(memory, bit(UnitCompute), written ? bit(UnitCompute) : 0);
    });
    hazards.access(_indirect);
    if (fromMemory || _region) hazards.readArguments();
    for (AdrenoMemory *__unsafe_unretained arguments : {indirect, _regionMemory})
        if (arguments) hazards.access(arguments, bit(UnitCommand), 0);
}

// A dispatch that comes next finds at TO the region that is in memory now.
void Dispatches::copyRegion(uint64_t to) {
    Barrier barrier;
    barrier.add(bit(UnitTransfer), bit(UnitCompute));
    adreno::copyArguments(_recording.commands(), _region, to, sizeof(shader::Region) / sizeof(uint32_t));
    record(_recording.commands(), barrier);
}

// It has the threadgroup's size if the client gave none. False when it does not fit.
bool Dispatches::placeImageblock(AdrenoComputePipeline *pipeline, const uint32_t *threads) {
    const Size size = _imageblockSize[0] && _imageblockSize[1] ? _imageblockSize : Size{threads[0], threads[1]};
    const uint32_t bytes = uint32_t([pipeline imageblockMemoryLengthForDimensions:MTLSizeMake(size[0], size[1], 1)]);
    if (size[0] > 1024 || size[1] > 1024 || bytes > shader::mostThreadgroupBytes) {
        _recording.fail([NSString stringWithFormat:@"an imageblock of %u by %u pixels", size[0], size[1]]);
        return false;
    }
    if (size != _imageblock || bytes != _threadgroupBytes[shader::imageblockMemory]) _arguments.rewrite();
    _imageblock = size;
    _threadgroupBytes[shader::imageblockMemory] = bytes;
    return true;
}

void Dispatches::dispatch(const adreno::Dispatch &asked, AdrenoMemory *indirect) {
    if (!_pipeline) return _recording.fail(@"a dispatch without a compute pipeline");
    if (_arguments.changed()) _coded = [_pipeline pipelineForCodedTextures:_arguments->coded(_pipeline->_kernel.arguments) in:_recording];
    const uint32_t *size = asked.threadsPerThreadgroup;
    AdrenoComputePipeline *fitting = [_coded pipelineForThreadgroup:MTLSizeMake(size[0], size[1], size[2]) in:_recording];
    if (!fitting) return;
    const shader::Arguments &used = fitting->_kernel.arguments;
    const bool hasImageblock = used.threadgroupBuffers >> shader::imageblockMemory;
    if (hasImageblock && !placeImageblock(fitting, size)) return;
    VkCommandBuffer commands = _recording.commands();

    refreshCopies(used);
    zeroInitUsed(used);
    if (!_recording.hasBoundComputePipeline(commands, fitting->_pipeline)) {
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, fitting->_pipeline);
        _recording.setBoundComputePipeline(commands, fitting->_pipeline);
    }
    if (fitting != _bound || _steps != _recording.steps) _arguments.rewrite();
    _bound = fitting;
    _steps = _recording.steps;
    order(used, asked.indirect, indirect);
    _recording.recordBarrier();

    if (used.readsGrid && memcmp(asked.threadsPerGrid, _grid.threads, sizeof _grid.threads)) {
        memcpy(_grid.threads, asked.threadsPerGrid, sizeof _grid.threads);
        _arguments.rewrite();
    }
    uint32_t places[std::extent_v<decltype(_threadgroupBytes)>];
    adreno::Dispatch dispatch = asked;
    dispatch.threadgroupBytes = placeThreadgroupMemory(used, _bound->_threadgroupBytes, _threadgroupBytes, places);
    const bool copiesRegion = used.readsGrid && _region;
    if (_arguments.changed() || copiesRegion) {
        if (hasImageblock) places[shader::imageblockMemory] = shader::imageblockPlace(places[shader::imageblockMemory], _imageblock[0], _imageblock[1]);
        const uint64_t written = _arguments->write(_recording.upkeep, _bound->_kernel, {.grid = &_grid, .threadgroup = places});
        if (copiesRegion) copyRegion(written + used.gridOffset() + offsetof(shader::Grid, region));
        push(shader::recordAddressOffset(shader::Stage::Compute), written);
        _arguments.written();
    }
    adreno::dispatch(commands, dispatch);
}

void Dispatches::dispatchThreadgroups(MTLSize threadgroups, MTLSize threads) {
    dispatch({
        .threadsPerThreadgroup = {uint32_t(threads.width), uint32_t(threads.height), uint32_t(threads.depth)},
        .threadgroups = {uint32_t(threadgroups.width), uint32_t(threadgroups.height), uint32_t(threadgroups.depth)},
    }, nil);
}
void Dispatches::dispatchThreads(MTLSize grid, MTLSize threads) {
    if (grid.width % threads.width == 0 && grid.height % threads.height == 0 && grid.depth % threads.depth == 0)
        return dispatchThreadgroups({grid.width / threads.width, grid.height / threads.height, grid.depth / threads.depth}, threads);
    dispatch({
        .threadsPerThreadgroup = {uint32_t(threads.width), uint32_t(threads.height), uint32_t(threads.depth)},
        .threadsPerGrid = {uint32_t(grid.width), uint32_t(grid.height), uint32_t(grid.depth)},
    }, nil);
}
void Dispatches::dispatchIndirect(uint64_t threadgroups, AdrenoMemory *memory, MTLSize threads) {
    dispatch({
        .threadsPerThreadgroup = {uint32_t(threads.width), uint32_t(threads.height), uint32_t(threads.depth)},
        .indirect = threadgroups,
    }, memory);
}

// ---- dispatches from memory

// What they find of the encoder's: its arguments, as far as KERNEL uses them.
void Dispatches::bindForCommands(const StageInterface &kernel, bool inheritsPipeline) {
    if (inheritsPipeline) push(shader::recordAddressOffset(shader::Stage::Compute), _arguments->write(_recording.upkeep, kernel, {}));
    push(shader::bufferTableOffset(shader::Stage::Compute), _arguments->writeBuffers(_recording.upkeep, kernel.arguments));
    _bound = nil;                                      // the push constants are not a dispatch's either
    _recording.invalidateComputePipeline();
}

// The command processor cannot divide a grid into threadgroups, so the GPU first writes a command from the arguments.
void Dispatches::dispatchThreadsIndirect(uint64_t arguments) {
    if (!_pipeline) return _recording.fail(@"a dispatch without a compute pipeline");
    AdrenoComputePipeline *fitting = [_pipeline pipelineForCodedTextures:_arguments->coded(_pipeline->_kernel.arguments) in:_recording];
    if (!(fitting = [fitting pipelineForCommandsIn:_recording])) return;

    constexpr shader::Commands layout = shader::DispatchCommand::layout(1, true, 0, shader::imageblockMemory);
    alignas(shader::Commands) char written[sizeof layout + layout.stride];
    const Slice memory = _recording.upkeep.allocate(sizeof written), step = _recording.upkeep.allocate(sizeof(adreno::WrittenDispatch));
    const uint64_t at = memory.address + sizeof layout;
    adreno::clear(layout, written, memory.address);
    auto &command = *reinterpret_cast<shader::DispatchCommand *>(written + sizeof layout);
    command.grid.region = _grid.region;
    command.grid.pipeline = fitting->_forCommands->memory;               // which is bound already, but for the threadgroup memory
    forEachBit(fitting->_kernel.arguments.threadgroupBuffers, [&](unsigned i) { adreno::setThreadgroupMemory(command, i, _threadgroupBytes[i]); });
    memcpy(memory.contents, written, sizeof written);
    *static_cast<adreno::WrittenDispatch *>(step.contents) = {arguments, at};

    StageInterface kernel = fitting->_kernel;
    kernel.arguments = kernel.arguments.ofCommands();
    refreshCopies(kernel.arguments);
    zeroInitUsed(kernel.arguments);
    order(kernel.arguments, false, nil);
    _recording.step(adreno::Step::WriteDispatch, step.address, 1, 1);
    VkCommandBuffer commands = _recording.commands();
    Barrier barrier;
    barrier.add(bit(UnitCompute), bit(UnitCommand) | bit(UnitCompute));
    record(commands, barrier);
    if (_region) copyRegion(at + offsetof(shader::DispatchCommand, grid.region));
    bindForCommands(kernel, true);
    adreno::dispatch(commands, {memory.address, layout.stride, 0, 1}, fitting->_forCommands);
}

// Everything the dispatches of COMMANDS need besides themselves, and the encoder's PIPELINE when they inherit it; false when it is none of
// theirs. RANGE has their range.
bool Dispatches::prepareToExecute(AdrenoIndirectCommands *commands, AdrenoMemory *range, const shader::KernelPipeline **pipeline) {
    // A pipeline that a command brings may use any buffer of the encoder's.
    StageInterface kernel = {{.buffers = 0x7fffffff, .writtenBuffers = 0x7fffffff, .buffersApart = 1}};
    *pipeline = nullptr;
    if (commands->_inheritsPipeline) {
        AdrenoComputePipeline *fitting = [_pipeline pipelineForCodedTextures:_arguments->coded(_pipeline->_kernel.arguments) in:_recording];
        if (!fitting) return false;
        if (!(*pipeline = fitting->_forCommands)) {
            _recording.fail(@"a compute pipeline without supportIndirectCommandBuffers for an indirect command buffer");
            return false;
        }
        kernel = fitting->_kernel;
        kernel.arguments = kernel.arguments.ofCommands();
    }
    if (commands->_layout.kernelTable) kernel.arguments.buffers = kernel.arguments.writtenBuffers = 0;         // the commands have them
    refreshCopies(kernel.arguments);
    zeroInitUsed(kernel.arguments);
    order(kernel.arguments, true, range);
    _recording.upkeep.retain(commands);
    _recording.hazards.access(commands->_memory, bit(UnitCommand) | bit(UnitCompute), 0);
    _recording.markIndirectWrites(bit(UnitCompute));
    _recording.recordBarrier();
    bindForCommands(kernel, *pipeline);
    return true;
}
bool Dispatches::execute(AdrenoIndirectCommands *commands, NSRange range) {
    if (![commands dispatches:range] || (commands->_inheritsPipeline && !_pipeline)) return false;
    const adreno::CommandRange some = {commands->_buffer->_address, commands->_layout.stride, uint32_t(range.location), uint32_t(range.length)};
    const shader::KernelPipeline *pipeline;
    if (range.length && prepareToExecute(commands, nil, &pipeline)) adreno::dispatch(_recording.commands(), some, pipeline);
    return true;
}
bool Dispatches::execute(AdrenoIndirectCommands *commands, uint64_t range, AdrenoMemory *memory) {
    const NSRange all = NSMakeRange(0, commands.size);
    if (![commands dispatches:all] || (commands->_inheritsPipeline && !_pipeline)) return false;
    const shader::KernelPipeline *pipeline;
    if (!prepareToExecute(commands, memory, &pipeline)) return true;
    adreno::dispatch(_recording.commands(), rangeFromGPU(commands, range, _recording.upkeep), pipeline);
    return true;
}

// ---- order

void Dispatches::use(AdrenoMemory *memory, bool read, bool written) {
    Access &access = _indirect[memory];
    if (read) access.reads |= bit(UnitCompute);
    if (written) access.writes |= bit(UnitCompute);
}
void Dispatches::wait(Units units, Units work) {
    _recording.hazards.beginScope();
    _recording.hazards.wait(units, work);
}
