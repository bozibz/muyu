// SPDX-License-Identifier: BSD-2-Clause-Patent
// What compiled shaders and the code that runs them agree on. The compiler plug-in and the driver build this one file, and its
// digest is part of Metal's cache identity, so a change here empties every shader cache.
#pragma once
#include <bit>
#include <stddef.h>
#include <stdint.h>
#include <string_view>
#include <type_traits>
#include <vulkan/vulkan_core.h>

namespace shader {

// The GPU that shaders are compiled for. The backend opens no other.
constexpr uint32_t chipID = 0x43030b00u;               // SM8635's Adreno 735 (FD735)
constexpr uint64_t ucheTrapBase = 0x0001fffffffff000ull;

// What Metal's compiler service hands the plug-in: serialized bitcode (bit 8) of this version, in which it has already written the
// fetch of tessellation control points (3 and 4) and of a compute function's stage-in (unless 6) as buffer reads. The hardware fetches
// vertex attributes, so bit 2 is off; so is bit 5, for vertex outputs that the fragment function does not read to be left out.
constexpr int bitcodeVersion = 32023;
constexpr uint64_t serviceFlags = 1 << 3 | 1 << 4 | 1 << 8;
// OpenGL's translator calls every integer output of a vertex function unsigned, which the service then finds unlike the fragment function's
// input. With bit 5 it does not compare or number them, so the driver connects the stages, as Apple's do.
constexpr uint64_t openGLServiceFlags = serviceFlags | 1 << 5;

enum class Stage : uint8_t { Vertex, Fragment, Compute, Object, Mesh };
constexpr bool computes(Stage stage) { return stage >= Stage::Compute; }        // or runs as a compute function, see MeshDraw

struct Tessellation {
    uint8_t vertices;              // of the domain: 3 triangle, 4 quad, 0 no tessellation
    uint8_t partition;             // MTLTessellationPartitionMode
    uint8_t clockwise;
    uint8_t controlPoints;
    bool operator==(const Tessellation &) const = default;
};

// How a colour attachment holds what the function writes, if that needs to know. AIR has no sign for the integers of an attachment. Srgb is for
// tile functions, as the hardware knows the curve for a fragment's colours only. Coded is BGR10_XR: r * 510 / 1023 + 384 / 1023, and its
// inverse where the function reads the attachment. The hardware blends the codes, so blending decides what becomes of the added constant.
enum class ColorCode : uint8_t { Plain, Signed, Srgb, Coded, CodedTimesAlpha, CodedWithoutConstant };

// A fragment function with barycentric coordinates names its last two varyings this. The vertex function then puts a number of the vertex
// there, twice: read from the first vertex, and at each corner the rasterizer has.
constexpr uint32_t vertexNumbers = 1;
constexpr unsigned vertexNumberVarying = 30;
// And one that asks for the primitive_id that a mesh function gave names the varying before those this.
constexpr uint32_t primitiveNumbers = 2;
constexpr unsigned primitiveNumberVarying = 29;

// Everything outside the function itself that its machine code depends on.
struct CompileKey {                                    // and after it the files of dynamic libraries, a uint32_t with its size before each
    Stage stage;
    uint8_t samples : 4;           // fragment, and a compute function that is a tile function: the raster sample count
    uint8_t amplification : 2;     // vertex, fragment: the most views one vertex may go to, see viewPlace
    uint8_t meshed : 1;            // fragment: of what a mesh function makes; mesh: of what an object function launches
    uint8_t flipsPointCoord : 1;   // fragment: a point's coordinate goes up, not down
    uint16_t threads[3];           // compute: the threadgroup size the pipeline requires, or zero
    uint32_t takesCommands : 1;    // indirect command buffers may use the pipeline
    uint32_t deeperCalls : 6;      // how many calls through a table there may be inside of one, one behind the other
    uint32_t strictMath : 1;       // previously unused top bit of deeperCalls, included in the Metal cache key
    uint32_t colorCodes : 24;      // fragment, tile function: a ColorCode of three bits per colour attachment
    Tessellation tessellation;     // vertex
    uint64_t codedTextures;        // fragment, compute: the textures of index 0 to 63 that TextureCodes describes
    uint32_t varyings[32];         // vertex, mesh: CompiledStage::varyings of the fragment function

    constexpr ColorCode colorCode(unsigned attachment) const { return ColorCode(colorCodes >> 3 * attachment & 7); }
    constexpr void setColorCode(unsigned attachment, ColorCode code) { colorCodes |= unsigned(code) << 3 * attachment; }
    bool operator==(const CompileKey &) const = default;
};
static_assert(std::has_unique_object_representations_v<CompileKey>);
static_assert(sizeof(CompileKey) == 152 && offsetof(CompileKey, codedTextures) == 16);

// A texture that holds codes, not colours: a video frame or an extended range. The function samples or reads it as it lies, four codes, and
// a second plane at the same normalized coordinates through a linear filter: its red is the fourth code when it holds alpha, else its red
// and green are the second and third. Then red, green and blue are matrix * (first three codes, 1), through sRGB's curve if that is asked
// for, which goes on below zero as its mirror image; and alpha is the fourth code * alpha[0] + alpha[1].
struct TextureCodes {
    float matrix[3][4];
    float alpha[2];
    uint32_t plane;                // the heap slot of the second plane, or zero
    uint32_t planeIsAlpha;
    uint32_t srgb;
};

// The half precision factors MTL{Triangle,Quad}TessellationFactorsHalf of patch p of instance i, to be multiplied by scale, are at
// address + i * instanceStride + p * patchStride. A patch is drawn as one vertex whose index is p. A pipeline that takes commands has the
// addresses and the stride from the PatchConstants of each draw, and here a mask for that stride.
struct TessellationFactors {
    uint64_t address;
    uint32_t instanceStride, patchStride;
    float scale;
    float most;                    // where Metal clamps the scaled factors: maxTessellationFactor
    uint64_t controlPointIndices;  // of drawIndexedPatches: an address
};
struct PatchConstants {
    uint64_t factors, controlPointIndices;
    uint32_t instanceStride, unused;
};

// Sample n is at x + 16 * y sixteenths of a pixel from the pixel's corner. A shader has them from here since the GPU's instruction for them
// does not know those that a render pass sets.
struct SamplePositions {
    uint8_t of[8];
};

// What the resource ID of a tensor is the address of, and an index of a buffer has in the record. It never changes. Dimension zero is the
// one whose elements lie side by side: groupBytes hold 1 << groupLog2 of them.
constexpr uint32_t mostDimensions = 16;
struct Tensor {
    uint64_t address;
    uint32_t groupBytes, groupLog2;
    uint32_t extent[mostDimensions], stride[mostDimensions];               // in elements
    uint32_t pitch[mostDimensions];                                        // the stride in bytes, but for dimension zero
};

struct Region {                    // of stage-in; a size of zero bounds nothing
    uint32_t origin[3], size[3];
};

// What a compute function asks about its dispatch. One that takes commands finds a CommandGrid instead.
struct Grid {
    uint32_t threads[3];           // zero for a grid of whole threadgroups
    Region region;
};

// A render pass has one of these if functions reach into its tiles. Each tile is a threadgroup of its tile functions. The GPU renders some at
// a time, and keeps the first part up to date: an indirect dispatch for those, and the place of the first one in the pass. What fragment and
// tile functions share is in memory for all tiles at once: imageblocks with an explicit layout, row by row, and each tile's threadgroup memory.
struct Tiles {
    uint32_t threadgroups[3], unused;
    uint32_t first[2];
    uint32_t size[2];              // of a tile, in pixels
    uint32_t count[2];             // in the whole pass
    uint32_t pixelBytes, tileBytes;                    // of the two
    uint64_t imageblocks, threadgroupMemory;
};
struct PassArguments {
    uint64_t tiles;                // the address of the pass's Tiles
    uint32_t threads[2];           // tile functions: in each tile
    SamplePositions positions;     // fragment functions
};
// The descriptor set of the pass's colour attachments, by their numbers: images that tile functions load from and store to.
constexpr uint32_t attachmentSet = 1;
// Direct descriptor set for constant-index fragment texture/sampler prefetch (SP_FS_PREFETCH on A735).
// Set 0 = global heap, Set 1 = TU_ATTACHMENTS_SET (tile functions), Set 2 = direct fragment prefetch table.
// Slots 0..7: fragment texture(0..7); slots 8..11: fragment sampler(0..3); slots 12..15: fragment constantSampler[0..3].
constexpr uint32_t directPrefetchSet = 2;
constexpr uint32_t directTextureCount = 8;
constexpr uint32_t directSamplerBase = directTextureCount;
constexpr uint32_t directSamplerCount = 4;
constexpr uint32_t directConstSamplerBase = directSamplerBase + directSamplerCount;
constexpr uint32_t directConstSamplerCount = 4;
constexpr uint32_t directDescriptorCount = directConstSamplerBase + directConstSamplerCount;

constexpr uint32_t bufferTableStride = 16;             // address n of a table lies n times this in

// The arguments of a stage, as the shader finds them: a record whose address is the stage's push constant. Bit n of a mask is the
// Metal index n. The record holds, for used indices only and in this order, a GPU address per buffer (uint64_t), then a heap slot
// per texture and per sampler and a byte offset per threadgroup buffer (uint32_t each), then the coded textures, and last the grid, the
// tessellation factors or what is known of the pass.
struct Arguments {
    uint32_t buffers, writtenBuffers;
    uint64_t textures[2], writtenTextures[2];
    uint32_t samplers;             // bits 0-15 the API's, bits 16-31 the function's own constant samplers
    uint32_t threadgroupBuffers;
    uint16_t readsGrid;            // compute: the record has a Grid
    uint8_t readsPositions, readsTiles;                // fragment, and compute: the record has PassArguments, with that
    uint32_t tessellated;          // vertex: the record has TessellationFactors
    uint64_t codedTextures;        // a TextureCodes each
    uint32_t strides;              // vertex, compute: of the buffers that the encoder or the command says it for
    uint32_t buffersApart;         // the buffers are not in the record but in a table, see Commands

    constexpr uint32_t bufferOffset(unsigned n) const { return buffersApart ? bufferTableStride * n : 8 * below(buffers, n); }
    constexpr uint32_t strideOffset(unsigned n) const { return buffersApart ? bufferOffset(n) + 8 : threadgroupOffset(32) + 4 * below(strides, n); }
    constexpr uint32_t textureOffset(unsigned n) const {
        return 8 * (buffersApart ? 0 : std::popcount(buffers)) + 4 * (n < 64 ? below(textures[0], n) : std::popcount(textures[0]) + below(textures[1], n - 64));
    }
    constexpr uint32_t samplerOffset(unsigned n) const { return textureOffset(128) + 4 * below(samplers, n); }
    constexpr uint32_t threadgroupOffset(unsigned n) const { return samplerOffset(32) + 4 * below(threadgroupBuffers, n); }
    constexpr uint32_t codesOffset(unsigned n) const {
        return threadgroupOffset(32) + (buffersApart ? 0 : 4 * std::popcount(strides)) + sizeof(TextureCodes) * below(codedTextures, n);
    }
    constexpr uint32_t gridOffset() const { return codesOffset(64); }
    constexpr uint32_t drawOffset() const { return (codesOffset(64) + 7) & ~7u; }              // of what follows
    constexpr uint32_t drawBytes() const {
        return tessellated ? sizeof(TessellationFactors) : readsPositions || readsTiles ? sizeof(PassArguments) : 0;
    }
    // Those of the same kernel when it takes commands, which have its grid and its threadgroup memory.
    constexpr Arguments ofCommands() const {
        Arguments arguments = *this;
        arguments.threadgroupBuffers = arguments.readsGrid = 0;
        arguments.buffersApart = 1;
        return arguments;
    }
    constexpr uint32_t bytes() const { return drawBytes() ? drawOffset() + drawBytes() : gridOffset() + (readsGrid ? sizeof(Grid) : 0); }

private:
    static constexpr int below(uint64_t mask, unsigned n) { return std::popcount(n < 64 ? mask & ((uint64_t(1) << n) - 1) : mask); }
};

constexpr unsigned mostThreads = 1024, singleWaveThreads = 64, mostThreadgroupBytes = 32768;    // of a threadgroup; the latter is Mesa's cs_shared_mem_size

// The imageblock with an explicit layout of a compute function outside of render passes is threadgroup memory behind that which an encoder
// sets, with CompiledStage::imageblockBytes for each pixel, row by row. In the record its size is beside its offset, a multiple of 16.
constexpr unsigned imageblockMemory = 31;
constexpr uint32_t imageblockPlace(uint32_t offset, uint32_t width, uint32_t height) { return offset >> 4 | (width - 1) << 11 | (height - 1) << 21; }

// Push constants: one record address per stage, so a graphics pipeline's stages never share one. The functions of a pipeline that takes
// commands have more: the addresses of their tables of buffers and of a kernel's CommandGrid, what to add to the first vertex and instance
// they are told, and the PatchConstants. So do those of an amplifying pipeline, which has no patches, see viewPlace.
constexpr uint32_t recordAddressOffset(Stage stage) { return stage == Stage::Fragment ? 8 : 0; }
constexpr uint32_t bufferTableOffset(Stage stage) { return stage == Stage::Vertex ? 24 : 16; }
constexpr uint32_t commandGridOffset = 8, baseVertexOffset = 32, baseInstanceOffset = 36, patchOffset = 40;
constexpr uint32_t meshDrawOffset = 8;                 // object, mesh: the address of the MeshDraw
constexpr uint32_t mostPushConstantBytes = patchOffset + sizeof(PatchConstants);
constexpr uint32_t pushConstantBytes(bool all) { return all ? mostPushConstantBytes : 16; }

// Amplified vertices are of two views, for each of which the vertex function runs. Behind the record of a pipeline that has them stands where
// they go, from what the function says on: 11 bits for the layer and 4 for the viewport. The last bit is there if the view is.
constexpr uint32_t viewsOffset = patchOffset;
constexpr uint32_t viewPlace(unsigned view, uint32_t layer, uint32_t viewport) { return (1u << 15 | viewport << 11 | layer) << 16 * view; }

// One heap of 64-byte descriptors holds every texture and sampler of the process, and the lower half of an MTLResourceID is a slot. A
// texture is a slot to sample or read, and one to write each of the levels it was made to be written at. Those show a cube as an array of
// its faces. They all lie as far apart as the upper half of the ID says (24 bits of it): side by side, as every slot in a record of
// arguments has them; or, in a pool of views, whose IDs have to count up, in rows as long as the pool.
constexpr uint32_t heapSlotBytes = 64;
constexpr uint32_t directDescriptorBytes = directDescriptorCount * heapSlotBytes;
constexpr uint32_t writableSlot(uint32_t texture, uint32_t level = 0, uint32_t apart = 1) { return texture + apart * (1 + level); }
constexpr uint64_t textureID(uint32_t slot, uint32_t apart = 1) { return uint64_t(apart) << 32 | slot; }

constexpr uint8_t filterCubic = 2;                     // VK_FILTER_CUBIC_EXT does not fit

// ---- functions as values

// A function that can be called through a table, or that is linked in to be, goes by this number: a hash of its name, which no other function
// linked into the same stage may have. It is the MTLResourceID of a function handle, and what a table holds; zero is no function. The low
// words of a stage's functions differ, so that is all a shader keeps of one.
constexpr uint64_t opaqueTriangle = 1, opaqueCurve = 2;                 // the intersection functions that accept whatever the ray meets
constexpr uint64_t functionHandle(std::string_view name) {
    uint64_t hash = 0xcbf29ce484222325;                // FNV-1a
    for (char c : name) hash = (hash ^ uint8_t(c)) * 0x100000001b3;
    hash ^= hash >> 32;
    return uint32_t(hash) > opaqueCurve ? hash : hash + 3;
}

constexpr uint8_t endlessCalls = 63;                   // CompileKey::deeperCalls: as many as there may be, or more than fit into a program

// A table of visible or of intersection functions, whose MTLResourceID is its address. Its functions' handles follow, a uint64_t each.
struct FunctionTable {
    uint64_t buffers[31];                              // the addresses of what the application gives the functions along with the table
    uint64_t count;
};

// An acceleration structure of primitives has one of these for each geometry at its address + geometryRecords. The data of primitive n is
// n * dataStride past the address + dataOffset, and there is none if dataOffset is zero.
constexpr uint32_t geometryRecords = 128;              // where Turnip leaves room for its user
struct GeometryRecord {
    uint64_t dataOffset;
    uint32_t dataStride;
    uint32_t functionOffset;       // what the geometry adds to the index of its intersection function
};
static_assert(sizeof(GeometryRecord) == 16);

// A sampler from either source, MTLSamplerDescriptor or a constexpr in the shader.
struct SamplerState {
    uint8_t minFilter, magFilter;                      // VkFilter, or filterCubic
    uint8_t mipmapMode;                                // VkSamplerMipmapMode
    uint8_t addressU, addressV, addressW;              // VkSamplerAddressMode
    uint8_t borderColor;                               // VkBorderColor
    uint8_t compareOp;                                 // VkCompareOp; VK_COMPARE_OP_NEVER compares nothing
    uint8_t maxAnisotropy;
    uint8_t unnormalized;
    uint8_t reduction;                                 // VkSamplerReductionMode
    uint8_t mipmapped;                                 // zero: only the first level
    float lodMin, lodMax, lodBias;
    bool operator==(const SamplerState &) const = default;
};

// ---- indirect command buffers

// The packets of the command processor that a command is made of, by the names of Mesa's registers and opcodes.
constexpr uint32_t oddParity(uint32_t value) { return ~std::popcount(value) & 1; }
constexpr uint32_t registerPacket(uint32_t first, uint32_t count) { return 4u << 28 | count | oddParity(count) << 7 | first << 8 | oddParity(first) << 27; }
constexpr uint32_t packet(uint32_t opcode, uint32_t words) { return 7u << 28 | words | oddParity(words) << 15 | opcode << 16 | oddParity(opcode) << 23; }
constexpr uint32_t CP_NOP = 0x10, CP_WAIT_FOR_ME = 0x13, CP_WAIT_FOR_IDLE = 0x26, CP_EXEC_CS = 0x33, CP_DRAW_INDX_OFFSET = 0x38,
                   CP_CCHE_INVALIDATE = 0x3a, CP_INDIRECT_BUFFER = 0x3f, CP_COND_REG_EXEC = 0x47, CP_INDIRECT_BUFFER_CHAIN = 0x57;
// A7XX register offsets verified against Mesa 410402205e a6xx.xml (adapted from A8XX: 0x9b01/0x930f/0x9b15/0xab30):
//   PC_CNTL=0x9b00 (A6XX-A7XX), VPC_PC_CNTL=0x9109 (A7XX), PC_RESTART_INDEX=0x9803 (A6XX-A7XX),
//   SP_SHARED_CONSTANT_GFX=0xab40 (A7XX); VFD_INDEX_OFFSET=0xa00e, VFD_VERTEX_BUFFER=0xa010,
//   SP_CS_CNTL_1=0xa9b1, SP_CS_NDRANGE=0xa9d4, SP_CS_NDRANGE_7=0xa9df match A7XX/A8XX.
constexpr uint32_t PC_CNTL = 0x9b00, VPC_PC_CNTL = 0x9109, PC_RESTART_INDEX = 0x9803, VFD_INDEX_OFFSET = 0xa00e, VFD_VERTEX_BUFFER = 0xa010,
                   SP_CS_CNTL_1 = 0xa9b1, SP_CS_NDRANGE = 0xa9d4, SP_CS_NDRANGE_7 = 0xa9df, SP_SHARED_CONSTANT_GFX = 0xab40;
constexpr uint32_t nothing = packet(CP_NOP, 0);

// An MTLResourceID is the address of this, and the commands follow it, which all draw or all dispatch. A command is packets, which the CPU
// and shaders write alike and the command processor runs where they lie. The tables of buffers are the packets' own words, an address in
// every fourth, and in a kernel's the stride behind it.
struct Commands {
    uint32_t count, stride;                            // of the commands, in bytes
    uint32_t copied;                                   // where in a command what a copy of it takes along starts: after its own addresses
    uint32_t work, workWords;                          // what a reset undoes
    uint32_t vertexBuffers, fragmentBuffers, kernelBuffers, threadgroupBuffers;    // how many a command has of each
    uint32_t fragmentTable, kernelTable;               // where they lie in a command
    uint32_t grid;                                     // where the CommandGrid lies in a command that dispatches; zero in one that draws
    uint32_t strides, draw;                            // where the strides of the vertex buffers lie, if commands have them, and the draw
    uint32_t patches;                                  // whether there is room for a PatchCommand in place of the draw
    uint32_t last;                                     // nothing, as the last word of every command that draws: a range starts one word early

    constexpr bool isLike(const Commands &other) const {
        return stride == other.stride && work == other.work && grid == other.grid && fragmentTable == other.fragmentTable &&
               kernelTable == other.kernelTable && strides == other.strides && draw == other.draw && patches == other.patches;
    }
};
static_assert(sizeof(Commands) == 64);

// What the MTLResourceID of a render pipeline that takes commands is the address of.
struct RenderPipeline {
    uint32_t bind[8];                                  // the packets that make the draws behind them this pipeline's
    // The first of them where no shader chose one. The CPU keeps to itself which it chose, but the address of that follows, or zero, for
    // shaders that copy the command.
    static constexpr uint32_t none = packet(CP_NOP, 7);
};

// A command that draws sets the addresses of its two tables and the vertex buffers to fetch from, unless it inherits its buffers. Its work is
// RenderPipeline::bind, unless it inherits the pipeline, then two words for the stride of each vertex buffer, if it may set them, and the draw.
struct DrawCommand {
    static constexpr uint32_t vertexTable = 24;
    // A vertex buffer is a VFD_VERTEX_BUFFER packet of an address and a size.
    static constexpr uint32_t tablesPacket = registerPacket(SP_SHARED_CONSTANT_GFX + bufferTableOffset(Stage::Fragment) / 4, 4);
    static constexpr uint32_t vertexPacket(uint32_t n) { return registerPacket(VFD_VERTEX_BUFFER + 4 * n, 3); }
    static constexpr uint32_t strideRegister(uint32_t n) { return VFD_VERTEX_BUFFER + 4 * n + 3; }
    static constexpr uint64_t pipelineStride = ~uint64_t(0);            // MTLAttributeStrideStatic: the command sets none

    static constexpr uint32_t words = 20;
    enum Word : uint32_t {                             // those that differ between draws
        Restarts = 1, RestartsVertices = 3, RestartIndex = 5, BaseVertex = 7, BaseInstance = 8, VertexAdded = 10, InstanceAdded = 11,
        Initiator = 13, Instances = 14, Count = 15, Indices = 17, MostIndices = 19,
    };
    static constexpr uint32_t packets[words] = {
        registerPacket(PC_CNTL, 1), 0, registerPacket(VPC_PC_CNTL, 1), 0, registerPacket(PC_RESTART_INDEX, 1), 0, registerPacket(VFD_INDEX_OFFSET, 2), 0, 0,
        registerPacket(SP_SHARED_CONSTANT_GFX + baseVertexOffset / 4, 2), 0, 0, packet(CP_DRAW_INDX_OFFSET, 7),
    };
    // Without indices the draw is shorter, and what is left of it does nothing.
    static constexpr uint32_t plainDraw = packet(CP_DRAW_INDX_OFFSET, 3), plainRest = packet(CP_NOP, 3), drawAt = 12, restAt = 16;

    // The initiator for MTLPrimitiveType TYPE is primitives >> 4 * TYPE & 15, with one of these. After Metal's come OpenGL's line loop
    // and triangle fan.
    static constexpr uint32_t primitives = 0x5764329;
    static constexpr uint32_t plain = 1 << 8 | 2 << 6, indices8 = 1 << 8, indices16 = 1 << 8 | 1 << 10, indices32 = 1 << 8 | 2 << 10;
    static constexpr uint32_t strips = 0b1110100;      // the types that an index of all ones starts again

    static constexpr Commands layout(uint32_t count, bool inheritsPipeline, bool inheritsBuffers, uint32_t vertexBuffers, uint32_t fragmentBuffers,
                                     bool setsStrides, bool drawsPatches) {
        Commands commands = {.count = count, .patches = drawsPatches, .last = nothing};
        if (!inheritsBuffers) {
            commands.copied = vertexTable - 4;
            commands.vertexBuffers = vertexBuffers;
            commands.fragmentBuffers = fragmentBuffers;
            commands.fragmentTable = vertexTable + bufferTableStride * vertexBuffers;
            commands.work = commands.fragmentTable + bufferTableStride * fragmentBuffers;
        }
        commands.strides = commands.work + (inheritsPipeline ? 0 : sizeof(RenderPipeline::bind));
        commands.draw = commands.strides + (setsStrides ? 8 * commands.vertexBuffers : 0);
        commands.workWords = (commands.draw - commands.work) / 4 + (drawsPatches ? patchWords : words);
        commands.stride = commands.work + 4 * (commands.workWords + 2);
        return commands;
    }
    static constexpr uint32_t patchWords = words + 2 * (3 + words);     // of a PatchCommand
};

// The draw of a command that draws patches. It does not know whether its pipeline has triangles or quads, so it has a draw of either kind, and
// the command processor passes over one whose predicate is not set. With a pipeline of neither both are off, so a command that draws vertices
// again may leave them where they are.
struct PatchCommand {
    uint32_t constants[1 + sizeof(PatchConstants) / 4];
    uint32_t rest[DrawCommand::words - sizeof constants / 4];           // nothing
    struct Draw {
        uint32_t condition[3];
        uint32_t draw[DrawCommand::words];
    } draws[2];                                        // of triangles, of quads

    static constexpr uint32_t constantsPacket = registerPacket(SP_SHARED_CONSTANT_GFX + patchOffset / 4, sizeof(PatchConstants) / 4);
    static constexpr uint32_t predicates[2] = {10, 11};                 // Turnip has those below
    static constexpr uint32_t condition(uint32_t n) { return 1 << 28 | 1 << 23 | predicates[n] << 18; }
    // What the initiators begin with: patches of one vertex.
    static constexpr uint32_t primitives[2] = {1 << 17 | 1 << 12 | 32, 1 << 17 | 32};
};
static_assert(sizeof(PatchCommand) == 4 * DrawCommand::patchWords && offsetof(PatchCommand, draws) == 4 * DrawCommand::words);

// What a kernel that takes commands finds at the address in its push constant commandGridOffset. The lengths of the threadgroup memory
// bound for it follow, a word each: buffer n starts after what the function declares and those below n.
struct CommandGrid {
    uint32_t threads[3];
    Region region;
    uint32_t threadsPerThreadgroup[3], threadgroups[3];
    uint32_t bound;                                    // the sum of the lengths, each rounded up to 16
    uint32_t pipeline;                                 // KernelPipeline::memory, or zero for the encoder's
};

// What the MTLResourceID of a compute pipeline that takes commands is the address of.
struct KernelPipeline {
    uint32_t jump[4];                                  // the packet that runs the packets that bind it
    uint32_t memory;                                   // never zero: see memoryOf
    uint32_t unused[3];                                // a record follows, which holds what the function finds instead of an encoder's

    // Its SP_CS_CNTL_1 but for the size, and the threadgroup memory it declares itself, in units of 16 bytes.
    static constexpr uint32_t registerMask = 0x60, declaredShift = 7;
    static constexpr uint32_t memoryOf(uint32_t constants, uint32_t declaredBytes) {
        return 1 | (constants & registerMask) | (declaredBytes + 15) / 16 << declaredShift;
    }
    // The register with BOUND bytes more. The size is one less than the kilobytes, of which there are at least two.
    static constexpr uint32_t memoryRegister(uint32_t memory, uint32_t bound) {
        const uint32_t kilobytes = ((memory >> declaredShift << 4) + bound + 1023) / 1024;
        return (memory & registerMask) | (kilobytes < 2 ? 1 : kilobytes - 1);
    }
};

// A command that dispatches.
struct DispatchCommand {
    uint32_t constants[5];                             // the push constants for its grid and its table of buffers
    uint32_t barrier[3];
    uint32_t pipeline[4];                              // KernelPipeline::jump, unless it is the encoder's
    uint32_t memory[2];                                // SP_CS_CNTL_1, with the pipeline
    uint32_t dispatch[15];
    uint32_t rest;                                     // CP_NOP: the grid, the lengths and the table are no packets
    CommandGrid grid;

    static constexpr uint32_t constantsPacket(bool hasTable) {
        static_assert(commandGridOffset + 8 == bufferTableOffset(Stage::Compute));
        return registerPacket(SP_SHARED_CONSTANT_GFX + commandGridOffset / 4, hasTable ? 4 : 2);
    }
    static constexpr uint32_t waits[3] = {packet(CP_WAIT_FOR_IDLE, 0), packet(CP_CCHE_INVALIDATE, 0), packet(CP_WAIT_FOR_ME, 0)};
    static constexpr uint32_t memoryPacket = registerPacket(SP_CS_CNTL_1, 1);
    // Of the threads per threadgroup, the threads of the grid, those of its last threadgroup and the threadgroups. Sizes are three fields of
    // ten bits, each one less.
    static constexpr uint32_t sizePacket = registerPacket(SP_CS_NDRANGE, 7), lastSizePacket = registerPacket(SP_CS_NDRANGE_7, 1),
                              runPacket = packet(CP_EXEC_CS, 4);
    static constexpr uint32_t dimensions = 3, sizeShift[3] = {2, 12, 22};

    static constexpr Commands layout(uint32_t count, bool inheritsBuffers, uint32_t kernelBuffers, uint32_t threadgroupBuffers) {
        Commands commands = {.count = count, .copied = sizeof constants, .work = sizeof constants, .threadgroupBuffers = threadgroupBuffers,
                             .grid = offsetof(DispatchCommand, grid), .last = nothing};
        commands.stride = (sizeof(DispatchCommand) + 4 * threadgroupBuffers + 4 + 15) & ~15u;
        commands.workWords = (commands.stride - commands.work) / 4;
        if (!inheritsBuffers) {
            commands.kernelBuffers = kernelBuffers;
            commands.kernelTable = commands.stride;
            commands.stride += bufferTableStride * kernelBuffers;
        }
        return commands;
    }
};
static_assert(std::has_unique_object_representations_v<DispatchCommand>);

// ---- mesh pipelines

// Object and mesh functions run before the render pass, as compute functions. A mesh threadgroup puts what it made into the heap and leaves a
// Meshlet. For the pass to have few draws to read, there is one for so many threadgroups in a row, with a list of all their corners in
// order: which meshlet of the draw, in the upper half of an index, and which of its vertices. If primitives have data of their own, no two
// have a vertex in common and the lower half counts the corners. The vertex function comes with the mesh function. It takes the address of
// the MeshDraw for its record's, and the push constant at baseVertexOffset is the number of the draw's first meshlet. A primitive in the
// heap is a byte for each corner, the number of a vertex, and then its own data.
constexpr uint32_t meshUnitBytes = 16;

// Memory that the GPU takes pieces of as it finds out how much it needs. When more was used than there is, not all has been drawn.
struct MeshHeap {
    uint64_t memory;
    uint32_t units, used;
};

struct MeshThreadgroups {                              // of one of the two functions
    uint64_t memory;                                   // a MeshGrid and then a payload for each object threadgroup; or what Meshlet says
    uint32_t count;
    uint32_t grid[3];                                  // as they are dispatched
};
struct MeshGrid {
    uint32_t threadgroups[3];                          // that an object threadgroup launches
    uint32_t first;                                    // the number of those before them
};

// What a mesh threadgroup made. Behind all of a MeshDraw's lie the DrawCommands.
struct Meshlet {
    uint32_t vertices, primitives;                     // so many units into the heap
    uint32_t count;                                    // of the primitives, zero if there was no room
    uint32_t unused;
    static constexpr uint32_t perDraw = 256;
    static constexpr uint32_t indexBits(bool shared) { return shared ? 16 : 32; }
};
static_assert(sizeof(Meshlet) == meshUnitBytes);

// Nothing, then CP_INDIRECT_BUFFER_CHAIN, whose address is aligned. A jump to no commands is nothing throughout.
struct alignas(16) Jump {
    uint32_t words[5];
    static constexpr uint32_t most = (1 << 20) - 1;    // words that it gets to
    static constexpr Jump to(uint64_t address, uint32_t count) {
        return {{nothing, packet(CP_INDIRECT_BUFFER_CHAIN, 3), uint32_t(address), uint32_t(address >> 32), count}};
    }
};

struct MeshDraw {
    MeshThreadgroups objects, meshes;
    uint64_t heap;                                     // a MeshHeap's address
    uint64_t memory;                                   // which is its own
    uint32_t payloadBytes;                             // of an object threadgroup, a multiple of 16
    uint32_t corners, shared;                          // of a primitive, and whether primitives share vertices
    uint32_t draws[3];                                 // a grid of as many threadgroups
    Jump jump;                                         // to the draws
    static constexpr uint32_t mostMeshes = Jump::most / DrawCommand::words * Meshlet::perDraw;
};

// Threadgroups that the GPU has counted get their memory from the heap, between the functions. The memory holds this for it.
struct MeshRoom {
    uint64_t draw;                                     // a MeshDraw's address
    uint32_t meshes;                                   // whether for those of the mesh function, not the object function's
    uint32_t launched;                                 // whether object threadgroups say how many there are, or the grid that is there
    static constexpr uint32_t most = 65534;            // threadgroups; the products of larger grids would not fit in 32 bits
};

// What the compiler returns for a function: this, then the code of each hardware stage in turn.
struct CompiledStage {
    CompileKey key;                                    // the one it was compiled for
    Arguments arguments;
    uint32_t constantSamplers;
    SamplerState constantSampler[16];
    uint32_t threadgroupBytes;                         // compute: threadgroup memory the function itself declares
    uint32_t imageblockBytes;                          // compute, fragment: a pixel of its imageblock, if that has an explicit layout
    uint16_t threads[3];                               // compute: the size the function or the key requires, or zero
    uint16_t threadExecutionWidth, maxTotalThreads;
    uint8_t readsAttachments;                          // fragment: colour attachments it reads
    uint8_t writesAttachments;
    uint8_t directTextures;                            // fragment: bitmask of texture(0..7) mirrored in descriptor set 2
    uint8_t directSamplers;                            // fragment: bits 0..3 sampler(0..3), bits 4..7 constantSampler[0..3] in set 2
    bool ordered;                                      // fragment: overlapping ones take turns, for memory in a raster order group
    bool testsFirst;                                   // fragment: only those that pass the depth and stencil tests may write memory
    uint8_t corners;                                   // mesh: of a primitive
    bool sharesVertices;                               // mesh: see MeshDraw
    bool copiesDraws;                                  // compute: in indirect command buffers
    bool doubleThreadsize;                             // compute: compiled for 128-lane waves (THREAD128)
    uint32_t meshBytes;                                // object: of the payload it declares; mesh: the most that a threadgroup makes
    uint32_t vertexAttributes, floatAttributes;        // vertex: attribute indices it fetches, and those of floating point
    uint32_t varyings[32];                             // fragment, of OpenGL: hashes of its inputs' names, by location; and vertexNumbers
    // Vertex, then tessellation control and evaluation. Of a kernel, its code; and if the key says so, that which takes commands. Of a mesh
    // function, its code and that of the vertex function that draws what it makes.
    uint32_t codeBytes[3];
};

}  // namespace shader
