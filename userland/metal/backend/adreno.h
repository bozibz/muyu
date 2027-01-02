// SPDX-License-Identifier: BSD-2-Clause-Patent
// The GPU as the Metal driver sees it. Recording is plain Vulkan, called straight into Turnip in this image; this header has the
// parts Vulkan has no word for. Nothing here takes a lock the caller can see, and every function may be called on any thread.
#pragma once
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <span>
#include <vector>
#include "../shader_abi.h"
#include "coherent_policy.h"
#include "steps.h"

namespace adreno {

struct Limits {
    uint64_t workingSetBytes, maxBufferBytes;
    uint32_t cores;
    uint32_t linearTextureAlignment;                   // bytes, of address and row
    bool cachedMemory;                                 // Storage::Cached exists
    bool rayTracing;                                   // the intersection unit is there: structures may be built, shaders may ask for rays
    bool sparse;                                       // kernel supports GpuBoSparse + GpuMethodBind (SMMU PRR)
};

struct Device {
    VkPhysicalDevice physical;
    VkDevice handle;
    VkPipelineLayout layout;                           // of every pipeline: the heap and the push constants of shader_abi.h
    Limits limits;
};

// The process's device, opened on the first call; null when the kernel has none.
Device *open(io_service_t accelerator);

// ---- memory

// Shared is write-combined for the CPU, Cached is not. Sparse is addresses, whose pages get memory from bindPages().
enum class Storage : uint8_t { Private, Shared, Cached, Memoryless, Sparse };

struct Block;                                          // memory that small allocations share

struct Allocation {
    VkDeviceMemory memory;
    VkDeviceSize offset, bytes;
    uint64_t address;
    void *contents;                                    // only of Shared, Cached and importPages
    Block *block;                                      // null for an allocation with its own memory
    uint8_t cacheTag = 0;                              // non-zero only for BoCache-eligible whole allocations
    bool recycled = false;                             // true only when reused from BoCache without CPU zero-init
};

// Zeroed when zeroed==true. Small requests share memory; large ones have their own. free may be called while the GPU still uses the memory.
bool allocate(Device *, VkDeviceSize bytes, VkDeviceSize alignment, Storage, Allocation *, bool zeroed = true);
// Drops cached whole BOs immediately (called under OOM or OS memory pressure); returns freed count.
size_t drainBoCache(Device *);
// Prunes TTL-expired cached whole BOs; sets *stillNonEmpty if entries remain. Returns freed count.
size_t pruneBoCache(Device *, bool *stillNonEmpty = nullptr);
// Remaining nanoseconds until the oldest cached whole BO expires.
uint64_t boCacheNextTrimNs(Device *);
// KERN_SUCCESS, or why the kernel refused.
kern_return_t importSurface(Device *, uint32_t surfaceID, Allocation *);
kern_return_t importPages(Device *, void *pages, VkDeviceSize bytes, Allocation *);
void free(Device *, const Allocation &);
enum class Purgeable : uint8_t { Keep, Volatile, Empty };
// The state it was in: always Keep for an allocation that shares its memory. Empty, and still so, when there is no memory for it to Keep.
// Not for imports.
Purgeable setPurgeable(Device *, const Allocation &, Purgeable);
bool givePages(Device *, const Allocation &);          // to Memoryless, for what is no attachment; false without memory for them

// ---- the heap of shader_abi.h

// No slot is ever zero: it reads as an unbound texture, and is the answer when there is no memory. A texture is written at up to
// maxLevels levels, each through a slot of its own (shader::writableSlot). One that may not be written has a slot that writes are lost
// in, since a shader may try. The heap keeps no view.
constexpr uint32_t maxLevels = 15;
uint32_t reserveTexture(Device *, uint32_t writableLevels);
// As many textures of maxLevels as COUNT, whose slots lie COUNT apart: the first of them at the slot returned, the second right behind it.
constexpr uint32_t mostPooled = 1 << 22;
uint32_t reservePool(Device *, uint32_t count);
uint32_t reserveSampler(Device *, const shader::SamplerState &);        // equal samplers share a slot
void writeTexture(Device *, uint32_t slot, VkImageView sampled, std::span<const VkImageView> writable);
void writeTexelBuffer(Device *, uint32_t slot, uint64_t address, VkDeviceSize bytes, VkFormat);      // with one level to write
struct TextureSlots { uint32_t first, apart; };        // of one texture, see shader::writableSlot
void copyTexture(Device *, TextureSlots from, TextureSlots to, uint32_t writableLevels);
void copyDescriptors(Device *, std::span<const uint32_t> slots, void *dst);
void releaseSlot(Device *, uint32_t slot);             // or a pool

// ---- shaders

struct ShaderCode;
ShaderCode *loadShader(Device *, std::span<const uint8_t> code);        // one hardware stage of a CompiledStage
void freeShader(Device *, ShaderCode *);
// Chain it to a VkPipelineShaderStageCreateInfo whose module is null.
struct ShaderLink { VkStructureType sType; const void *pNext; void *shader; };
ShaderLink link(ShaderCode *);

// ---- recording

// A command buffer with the heap bound, ready for vkCmd calls. When the GPU has no memory for it, what is recorded goes nowhere and
// vkEndCommandBuffer fails; it is null only when the process has none either. It is submitted once.
VkCommandBuffer begin(Device *, VkCommandBufferLevel, const VkCommandBufferInheritanceInfo *);
void bindComputeHeap(Device *, VkCommandBuffer);       // lazy bind on secondary render CBs when tile functions run
void bindDirectDescriptors(Device *, VkCommandBuffer, uint64_t directAddress);
void recycle(Device *, VkCommandBuffer);               // once its submission is done or abandoned
void drainCommandPools(Device *);                      // drops pooled command buffers under OS memory pressure

struct Dispatch {
    uint32_t threadsPerThreadgroup[3];
    uint32_t threadgroups[3];                          // or, when indirect is set, read from there
    uint32_t threadsPerGrid[3];                        // when not zero: a grid that need not be whole threadgroups
    uint64_t indirect;
    uint32_t threadgroupBytes;                         // all threadgroup memory, the function's own included
};
void dispatch(VkCommandBuffer, const Dispatch &);

// The pass that begins next has tile functions, which find a shader::Tiles of it at one of these addresses. A tile measures 16 or 32 pixels
// either way. The list has to stay until the pass ends.
void expectTileFunctions(VkCommandBuffer, std::span<const uint64_t> tiles, VkExtent2D tile);
// Runs the bound one for every tile, behind the draws before it and in front of those after it. Push constants from 0 on are like dispatch's.
void dispatchTiles(VkCommandBuffer, uint64_t tiles, const uint32_t (&threadsPerTile)[2], uint32_t threadgroupBytes);

// Commands on memory by its address, for which Vulkan wants a VkBuffer. VK_KHR_device_address_commands has them; Turnip has not got it yet.
struct Memory { uint64_t address, bytes; };            // at address zero: none
void bindVertexBuffers(VkCommandBuffer, uint32_t first, std::span<const Memory>, const VkDeviceSize *strides);
constexpr VkPrimitiveTopology lineLoop = VkPrimitiveTopology(11);        // which Vulkan has no name for
void bindIndices(VkCommandBuffer, const Memory &, VkIndexType);
void drawIndirect(VkCommandBuffer, uint64_t arguments);
void drawIndexedIndirect(VkCommandBuffer, uint64_t arguments);
// Has the command processor copy COUNT words, before what follows reads them as arguments. In tile memory it does so for every tile.
void copyArguments(VkCommandBuffer, uint64_t from, uint64_t to, uint32_t count);
void copy(VkCommandBuffer, uint64_t from, uint64_t to, uint64_t bytes);
void copy(VkCommandBuffer, uint64_t from, VkImage to, const VkBufferImageCopy &);
void copy(VkCommandBuffer, VkImage from, uint64_t to, const VkBufferImageCopy &);
void fill(VkCommandBuffer, const Memory &, uint32_t word);
void copyResult(VkCommandBuffer, VkQueryPool, uint32_t query, uint64_t to);         // 64 bits, once there is one
// Adds it to the 64 bits that the command processor finds at TO, by way of as many at SCRATCH.
void addResult(VkCommandBuffer, VkQueryPool, uint32_t query, uint64_t scratch, uint64_t to);
// The time when the GPU gets here, or when everything before is done; see hostTime. A pass in tile memory has the time of its last tile.
void writeTimestamp(VkCommandBuffer, uint64_t to, bool afterWork);
void waitForTimestamps(VkCommandBuffer);               // before commands that read them

// ---- commands in memory, see shader::Commands

struct CommandDraw {
    uint32_t type;                                     // MTLPrimitiveType, but for patches
    uint32_t count, instances, baseVertex, baseInstance;           // without indices the base is the first vertex
    uint32_t indexBytes;                               // two, four, or none for no indices
    uint64_t indices;
};
// Writes what COMMANDS says of itself to CONTENTS, which the GPU has at ADDRESS, and then that many commands that do nothing.
void clear(const shader::Commands &commands, void *contents, uint64_t address);
void reset(const shader::Commands &, void *command);
void clearWork(const shader::Commands &, uint32_t *words);              // the words from Commands::work on that a reset leaves
// Each writes a part of one command. An address of zero is no buffer. THIRD is the word behind it: a kernel's buffer has its stride there.
void setBuffer(void *command, uint32_t table, uint32_t index, uint64_t address, uint32_t third = 0);
void setVertexBuffer(const shader::Commands &, void *command, uint32_t index, uint64_t address, uint64_t stride);
void setDraw(const shader::Commands &, void *command, const CommandDraw &);
void setPatches(const shader::Commands &, void *command, const CommandDraw &, const shader::PatchConstants &);
void setPipeline(const shader::Commands &, void *command, const shader::RenderPipeline &);
void offerPipeline(const shader::Commands &, void *command, uint64_t address);                // for shaders to set, in a copy
bool hasPipeline(const shader::Commands &, const void *command);
void setPipeline(shader::DispatchCommand &, const shader::KernelPipeline &);
void setThreadgroupMemory(shader::DispatchCommand &, uint32_t index, uint32_t bytes);
void setBarrier(shader::DispatchCommand &, bool waits);
void setDispatch(shader::DispatchCommand &, const uint32_t (&threads)[3], const uint32_t (&threadsPerThreadgroup)[3]);

// Makes what commands choose PIPELINE by: a shader::KernelPipeline, whose address is that of MEMORY. The function declares DECLAREDBYTES of
// threadgroup memory and may have more BOUND, and finds RECORD by its first push constant.
bool makeKernelPipeline(Device *, VkPipeline pipeline, uint32_t declaredBytes, bool bound, std::span<const uint32_t> record, Allocation *memory);

// The same for a render pipeline, and a shader::RenderPipeline.
struct ChosenPipeline {
    VkPipeline pipeline;
    std::span<const uint32_t> vertexRecord, fragmentRecord;
    const uint32_t *strides;                           // of the vertex buffers, and which of them it says: others are the encoder's or commands'
    uint32_t ownStrides;
    bool onlyStencil;                                  // the pass has a stencil attachment without depth
};
bool makeRenderPipeline(Device *, const ChosenPipeline &, Allocation *memory);
// The next draws of commands bring their pipelines. The one that is bound counts for no more than its samples, and is bound no longer.
void expectPipelines(VkCommandBuffer);
// The next commands may draw patches, with the pipeline that is bound.
void expectPatches(VkCommandBuffer);

// Runs the commands of the shader::Commands at COMMANDS, with what is bound. The GPU reads them when it gets there, as it does the arguments
// of an indirect draw. PIPELINE is what dispatches inherit, or null. The command buffer has another compute pipeline afterwards.
struct CommandRange {
    uint64_t commands;
    uint32_t stride, first, count;
};
void draw(VkCommandBuffer, const CommandRange &);
void dispatch(VkCommandBuffer, const CommandRange &, const shader::KernelPipeline *pipeline);
// The first and the count are the two words at RANGE, of COUNT commands. SCRATCH has as many zeroes as for these, and is this call's alone.
size_t rangeScratchBytes(uint32_t stride, uint32_t count);
struct CommandRangeInMemory {
    uint64_t commands;
    uint32_t stride;
    uint64_t range;
    struct { void *contents; uint64_t address; } scratch;
    uint32_t count;
};
void draw(VkCommandBuffer, const CommandRangeInMemory &);
// Runs the works of DrawCommands that the shader::Jump at that address leads to, once the GPU gets there. They bring their own topology.
void drawAt(VkCommandBuffer, uint64_t jump);
void dispatch(VkCommandBuffer, const CommandRangeInMemory &, const shader::KernelPipeline *pipeline);

// The command buffer has another compute pipeline and other push constants afterwards. False without memory for the step's pipeline.
bool step(Device *, VkCommandBuffer, Step, uint64_t record, Dispatch grid);

// ---- acceleration structures

// One is memory that a build or a copy writes, at a multiple of structureAlignment. Its address is what shaders and instances know it by.
constexpr uint32_t structureAlignment = 256;
struct Build {
    std::span<const VkAccelerationStructureGeometryKHR> geometries;     // all triangles, all boxes, or one of instances
    const uint32_t *primitives;                        // of each geometry
    VkBuildAccelerationStructureFlagsKHR flags;
    uint64_t userBytes;                                // of the structure for the caller to fill, from userBytesOffset on; not with instances
    bool refits = false;                               // a structure that such a build made: its primitives have moved; not with instances
};
constexpr uint32_t userBytesOffset = 128;
struct BuildSizes { uint64_t structure, scratch, refitScratch; };
BuildSizes sizes(Device *, const Build &);
uint32_t positionBytes(VkFormat);                      // of a vertex; zero for a format that no triangle can have
// Both compute, and leave what is bound as it was. For barriers a copy also reads the arguments of an indirect dispatch, in FROM.
// False without memory for the pipelines.
bool build(Device *, VkCommandBuffer, const Build &, uint64_t structure, uint64_t scratch);
bool copyStructure(Device *, VkCommandBuffer, uint64_t from, uint64_t to);         // as small as it can be
constexpr uint32_t compactedSizeOffset = 48;           // in a structure, of the 64 bits that say how many bytes copyStructure writes

// ---- running

struct Queue;
Queue *makeQueue(Device *);
void freeQueue(Device *, Queue *);

struct Event;                                          // a timeline; other processes may share it
Event *makeEvent(Device *, uint64_t value);
Event *openEvent(Device *, mach_port_t);
mach_port_t exportEvent(Device *, Event *);
uint64_t value(const Event *);
void signal(Device *, Event *, uint64_t value);
void freeEvent(Device *, Event *);

struct EventPoint { Event *event; uint64_t value; };
struct SurfaceUse { VkDeviceMemory surface; bool written; };

// Submits on the calling thread and returns the queue's value once this work is done, or zero when the kernel refused it. Without
// command buffers the work is done as soon as its waits are.
uint64_t submit(Device *, Queue *, std::span<const VkCommandBuffer>, std::span<const SurfaceUse>, std::span<const EventPoint> waits,
                std::span<const EventPoint> signals);
// Tracks the async texture upload queue and newest in-flight upload fence so:
//   - uploads on uploadQueue wait on the GPU for prior in-flight work on other queues;
//   - subsequent submissions on other queues wait on the GPU for the newest upload fence.
void setUploadQueue(Device *, Queue *uploadQueue);
void setPendingUpload(Device *, const Queue *uploadQueue, EventPoint);
void clearPendingUpload(Device *, const Queue *uploadQueue);

uint64_t completed(const Queue *);                     // read from memory, no system call
uint64_t newestFault(const Queue *);                   // the newest value whose work hung or faulted
bool wait(Device *, const Queue *, uint64_t value, uint64_t deadline);  // mach_absolute_time; false when it passes or the GPU is lost
bool wait(Device *, const Event *, uint64_t value, uint64_t deadline);  // the same
constexpr size_t mostWaitPoints = 255;                 // that one call to the kernel can name
bool waitAny(Device *, std::span<const EventPoint>);   // sleeps at once, until one is reached; false when the GPU is lost
bool waitAny(Device *, const Queue *, uint64_t value, const EventPoint &);                          // the same, for either
uint64_t hostTime(const Device *, uint64_t timestamp);                  // as mach_absolute_time
uint64_t nanoseconds(uint64_t timestamp);              // since the GPU's counter was 0; all ones stay so, for a timestamp there is none of
uint64_t gpuTime(const Device *, uint64_t hostTime);                    // the nanoseconds of then
bool lost(const Device *);

// ---- memory for Sparse addresses. What has none reads as zeros, and loses what is written to it

constexpr uint32_t pageBytes = 4096;
struct PageBinding { uint32_t page, memory; };         // a page of the addresses, and the one of the memory that it gets

// Submits a job as submit does: it gives those pages of ADDRESSES memory, or takes away what they have when MEMORY is null. No page twice.
uint64_t bindPages(Device *, Queue *, const Allocation &addresses, const Allocation *memory, std::vector<PageBinding>);

// An image that gets its memory tile by tile is made with VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT and bound to the start of Sparse addresses.
// Memory has the same texels in tiles of the same shape, whichever image and level they are of.
struct TileShape { uint32_t width, height; };          // in blocks of the format
TileShape tileShape(uint32_t blockBytes, uint32_t tileBytes);            // BLOCKBYTES has all the samples
// The levels from the first that is smaller than a tile lie together in each slice, in tiles of their own.
struct Tail { uint32_t firstLevel, tiles; };
Tail tailOf(VkImage, uint32_t tileBytes);
struct Tile { uint32_t level, slice, x, y; };          // a plane of a 3D image is a slice; x counts a tail's tiles, all at its first level
// Adds the pages that the image has of the tile, with those of memory from the page MEMORY on.
void addPages(Device *, VkImage, uint32_t tileBytes, const Tile &, uint32_t memory, std::vector<PageBinding> *);

// ---- windows of OpenGL, which the window server's library opens in this process: GpuWindow in gpu_abi.h

struct Window { uint32_t id, mode, width, height; };
bool findWindow(Device *, uint32_t id, Window *);
// HELD becomes the image INDEX, 0 or 1, that the window has: SURFACE unless that is zero. False when the window is gone or has another
// size than WINDOW says.
bool windowImage(Device *, const Window &window, uint32_t index, uint32_t surfaceID, uint32_t *held);

}  // namespace adreno
