// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the CPU writes of the commands of shader::Commands.
#include "device.h"

namespace adreno {

using shader::Commands, shader::DrawCommand, shader::DispatchCommand, shader::PatchCommand, shader::KernelPipeline, shader::RenderPipeline;

static uint32_t *wordsAt(void *command, uint32_t offset) { return reinterpret_cast<uint32_t *>(static_cast<char *>(command) + offset); }

static void writeAddress(uint32_t *words, uint64_t address) {
    words[0] = uint32_t(address);
    words[1] = uint32_t(address >> 32);
}

// The addresses that a command which draws has of itself, and its empty tables.
static void clearBuffers(const Commands &commands, uint32_t *command, uint64_t address) {
    if (!commands.work) return;                        // it inherits its buffers
    command[0] = DrawCommand::tablesPacket;
    writeAddress(command + 1, address + commands.fragmentTable);
    writeAddress(command + 3, address + DrawCommand::vertexTable);
    for (uint32_t n = 0; n < commands.vertexBuffers; n++) {
        command[5 + 4 * n] = DrawCommand::vertexPacket(n);
        setVertexBuffer(commands, command, n, 0, DrawCommand::pipelineStride);
    }
    if (!commands.fragmentBuffers) return;
    uint32_t *table = command + commands.fragmentTable / 4;
    table[-1] = shader::packet(CP_NOP, 4 * commands.fragmentBuffers);
    std::fill_n(table, 4 * commands.fragmentBuffers, 0u);
}

void clear(const Commands &commands, void *contents, uint64_t address) {
    memcpy(contents, &commands, sizeof commands);
    for (uint32_t i = 0; i < commands.count; i++) {
        const uint32_t offset = sizeof commands + i * commands.stride;
        uint32_t *command = wordsAt(contents, offset);
        std::fill_n(command, commands.stride / 4, shader::nothing);
        if (commands.grid) {
            command[0] = DispatchCommand::constantsPacket(commands.kernelTable);
            writeAddress(command + 1, address + offset + commands.grid);
            if (commands.kernelTable) writeAddress(command + 3, address + offset + commands.kernelTable);
        } else {
            clearBuffers(commands, command, address + offset);
        }
        reset(commands, command);
    }
}

static void offerPipeline(uint32_t *words, uint64_t address) {
    words[0] = RenderPipeline::none;
    writeAddress(words + 1, address);
}

void clearWork(const Commands &commands, uint32_t *words) {
    std::fill_n(words, commands.workWords, shader::nothing);
    if (!commands.grid) {
        if (commands.strides != commands.work) offerPipeline(words, 0);
        return;
    }
    const uint32_t rest = (offsetof(DispatchCommand, rest) - commands.work) / 4, left = commands.stride / 4 - offsetof(DispatchCommand, grid) / 4 - 1;
    words[rest] = shader::packet(CP_NOP, left);
    std::fill_n(words + rest + 1, sizeof(shader::CommandGrid) / 4 + commands.threadgroupBuffers, 0u);
}

void reset(const Commands &commands, void *command) { clearWork(commands, wordsAt(command, commands.work)); }

void setBuffer(void *command, uint32_t table, uint32_t index, uint64_t address, uint32_t third) {
    uint32_t *words = wordsAt(command, table + index * shader::bufferTableStride);
    writeAddress(words, address);
    words[2] = third;
}

// ---- draws

void setVertexBuffer(const Commands &commands, void *command, uint32_t index, uint64_t address, uint64_t stride) {
    setBuffer(command, DrawCommand::vertexTable, index, address, address ? ~0u : 0);           // its size
    if (commands.strides == commands.draw) return;
    const bool given = stride != DrawCommand::pipelineStride;
    uint32_t *words = wordsAt(command, commands.strides) + 2 * index;
    words[0] = given ? shader::registerPacket(DrawCommand::strideRegister(index), 1) : shader::nothing;
    words[1] = given ? uint32_t(stride) : shader::nothing;
}

// The initiator begins with PRIMITIVE. RESTARTS is whether an index of all ones starts another one.
static void writeDraw(uint32_t (&words)[DrawCommand::words], uint32_t primitive, bool restarts, const CommandDraw &draw) {
    std::ranges::copy(DrawCommand::packets, words);
    words[DrawCommand::BaseVertex] = words[DrawCommand::VertexAdded] = draw.baseVertex;
    words[DrawCommand::BaseInstance] = words[DrawCommand::InstanceAdded] = draw.baseInstance;
    words[DrawCommand::Initiator] = primitive;
    words[DrawCommand::Instances] = draw.instances;
    words[DrawCommand::Count] = draw.count;
    if (draw.indexBytes) {
        words[DrawCommand::Restarts] = words[DrawCommand::RestartsVertices] = restarts;
        words[DrawCommand::RestartIndex] = draw.indexBytes == 2 ? 0xffff : ~0u;
        words[DrawCommand::Initiator] |= draw.indexBytes == 2 ? DrawCommand::indices16 : DrawCommand::indices32;
        writeAddress(words + DrawCommand::Indices, draw.indices);
        words[DrawCommand::MostIndices] = draw.count;
    } else {
        words[DrawCommand::Initiator] |= DrawCommand::plain;
        words[DrawCommand::drawAt] = DrawCommand::plainDraw;
        words[DrawCommand::restAt] = DrawCommand::plainRest;
    }
}
void setDraw(const Commands &commands, void *command, const CommandDraw &draw) {
    uint32_t words[DrawCommand::words];
    writeDraw(words, DrawCommand::primitives >> 4 * draw.type & 15, DrawCommand::strips >> draw.type & 1, draw);
    memcpy(wordsAt(command, commands.draw), words, sizeof words);
}
void setPatches(const Commands &commands, void *command, const CommandDraw &draw, const shader::PatchConstants &constants) {
    PatchCommand patches = {.constants = {PatchCommand::constantsPacket}};
    memcpy(patches.constants + 1, &constants, sizeof constants);
    std::ranges::fill(patches.rest, shader::nothing);
    for (uint32_t n = 0; n < 2; n++) {
        const uint32_t condition[] = {shader::packet(CP_COND_REG_EXEC, 2), PatchCommand::condition(n), DrawCommand::words};
        std::ranges::copy(condition, patches.draws[n].condition);
        writeDraw(patches.draws[n].draw, PatchCommand::primitives[n], false, draw);
    }
    memcpy(wordsAt(command, commands.draw), &patches, sizeof patches);
}

void setPipeline(const Commands &commands, void *command, const RenderPipeline &pipeline) {
    memcpy(wordsAt(command, commands.work), pipeline.bind, sizeof pipeline.bind);
}
void offerPipeline(const Commands &commands, void *command, uint64_t address) { offerPipeline(wordsAt(command, commands.work), address); }
bool hasPipeline(const Commands &commands, const void *command) {
    return *wordsAt(const_cast<void *>(command), commands.work) != RenderPipeline::none;
}

// ---- dispatches

// The register for the threadgroup memory, which the pipeline and what is bound decide together, in any order.
static void writeMemory(DispatchCommand &command) {
    if (!command.grid.pipeline) return;                // the encoder's, whose commands have as much as there is
    command.memory[0] = DispatchCommand::memoryPacket;
    command.memory[1] = KernelPipeline::memoryRegister(command.grid.pipeline, command.grid.bound);
}

void setPipeline(DispatchCommand &command, const KernelPipeline &pipeline) {
    memcpy(command.pipeline, pipeline.jump, sizeof command.pipeline);
    command.grid.pipeline = pipeline.memory;
    writeMemory(command);
}

void setThreadgroupMemory(DispatchCommand &command, uint32_t index, uint32_t bytes) {
    const auto rounded = [](uint32_t length) { return (length + 15) & ~15u; };
    uint32_t &length = reinterpret_cast<uint32_t *>(&command + 1)[index];
    command.grid.bound += rounded(bytes) - rounded(length);
    length = bytes;
    writeMemory(command);
}

void setBarrier(DispatchCommand &command, bool waits) {
    if (waits) memcpy(command.barrier, DispatchCommand::waits, sizeof command.barrier);
    else std::ranges::fill(command.barrier, shader::nothing);
}

void setDispatch(DispatchCommand &command, const uint32_t (&threads)[3], const uint32_t (&size)[3]) {
    std::ranges::fill(command.dispatch, shader::nothing);
    if (!threads[0] || !threads[1] || !threads[2]) return;
    uint32_t sizes = DispatchCommand::dimensions, last = 0, *groups = command.grid.threadgroups;
    for (int i = 0; i < 3; i++) {
        groups[i] = (threads[i] - 1) / size[i] + 1;
        sizes |= (size[i] - 1) << DispatchCommand::sizeShift[i];
        last |= (threads[i] - 1) % size[i] << DispatchCommand::sizeShift[i];
    }
    const uint32_t words[] = {DispatchCommand::sizePacket, sizes, threads[0], 0, threads[1], 0, threads[2], 0, DispatchCommand::lastSizePacket, last,
                              DispatchCommand::runPacket, 0, groups[0], groups[1], groups[2]};
    static_assert(sizeof words == sizeof command.dispatch);
    memcpy(command.dispatch, words, sizeof words);
    memcpy(command.grid.threads, threads, sizeof threads);
    memcpy(command.grid.threadsPerThreadgroup, size, sizeof size);
}

}  // namespace adreno
