// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <utility>
#include "device.h"
#include "tu_cmd_buffer.h"

namespace adreno {

static void bindHeap(Device *d, VkCommandBuffer commands, bool secondary) {
    const VkDescriptorBufferBindingInfoEXT heap = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
        .address = heapAddress(d),
        .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT,
    };
    vkCmdBindDescriptorBuffersEXT(commands, 1, &heap);
    const uint32_t buffer = 0;
    const VkDeviceSize offset = 0;
    vkCmdSetDescriptorBufferOffsetsEXT(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, d->layout, 0, 1, &buffer, &offset);
    if (!secondary)
        vkCmdSetDescriptorBufferOffsetsEXT(commands, VK_PIPELINE_BIND_POINT_COMPUTE, d->layout, 0, 1, &buffer, &offset);
}

void bindComputeHeap(Device *d, VkCommandBuffer commands) {
    const uint32_t buffer = 0;
    const VkDeviceSize offset = 0;
    vkCmdSetDescriptorBufferOffsetsEXT(commands, VK_PIPELINE_BIND_POINT_COMPUTE, d->layout, 0, 1, &buffer, &offset);
}

void bindDirectDescriptors(Device *d, VkCommandBuffer commands, uint64_t directAddress) {
    const VkDescriptorBufferBindingInfoEXT buffers[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
            .address = heapAddress(d),
            .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT,
        },
        {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
            .address = directAddress,
            .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT,
        },
    };
    vkCmdBindDescriptorBuffersEXT(commands, 2, buffers);
    const uint32_t heapBuf = 0, directBuf = 1;
    const VkDeviceSize zero = 0;
    // Refresh Set 0 (heap) and bind Set 2 (SP_FS_PREFETCH direct table) without touching Set 1 (TU_ATTACHMENTS_SET).
    vkCmdSetDescriptorBufferOffsetsEXT(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, d->layout, 0, 1, &heapBuf, &zero);
    vkCmdSetDescriptorBufferOffsetsEXT(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, d->layout, shader::directPrefetchSet, 1, &directBuf, &zero);
}

VkCommandBuffer begin(Device *d, VkCommandBufferLevel level, const VkCommandBufferInheritanceInfo *inheritance) {
    const bool secondary = level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    VkCommandBuffer commands = state(d).commandPool.acquire(secondary, [&]() -> VkCommandBuffer {
        const VkCommandBufferAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = state(d).commands,
                                                  .level = level, .commandBufferCount = 1};
        VkCommandBuffer allocated = VK_NULL_HANDLE;
        std::lock_guard lock(state(d).commandsMutex);
        if (vkAllocateCommandBuffers(d->handle, &info, &allocated) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        return allocated;
    });
    if (commands == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;
    VkCommandBufferUsageFlags usage = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (inheritance && vk_find_struct_const(inheritance->pNext, COMMAND_BUFFER_INHERITANCE_RENDERING_INFO))
        usage |= VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = usage, .pInheritanceInfo = inheritance};
    vkBeginCommandBuffer(commands, &begin);            // Turnip keeps a failure until the end
    bindHeap(d, commands, secondary);
    return commands;
}

void recycle(Device *d, VkCommandBuffer commands) {
    if (!commands) return;
    const bool secondary = vk_command_buffer_from_handle(commands)->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    const unsigned poolLevel = secondary ? 1u : 0u;
    state(d).commandPool.recycle(
        poolLevel, commands,
        [](VkCommandBuffer cmd) { return vkResetCommandBuffer(cmd, 0) == VK_SUCCESS; },
        [d](VkCommandBuffer cmd) {
            std::lock_guard lock(state(d).commandsMutex);
            vkFreeCommandBuffers(d->handle, state(d).commands, 1, &cmd);
        });
}

void drainCommandPools(Device *d) {
    state(d).commandPool.drain([d](VkCommandBuffer cmd) {
        std::lock_guard lock(state(d).commandsMutex);
        vkFreeCommandBuffers(d->handle, state(d).commands, 1, &cmd);
    });
}

void dispatch(VkCommandBuffer commands, const Dispatch &work) {
    tu_cmd_buffer *cmd = tu_cmd_buffer_from_handle(commands);
    tu_dispatch_info info = {.unaligned = work.threadsPerGrid[0] != 0, .indirect = work.indirect, .shared_size = work.threadgroupBytes};
    for (int i = 0; i < 3; i++) {
        info.blocks[i] = info.unaligned ? work.threadsPerGrid[i] : work.threadgroups[i];
        info.local_size[i] = work.threadsPerThreadgroup[i];
    }
    TU_CALLX(cmd->device, tu_dispatch)(cmd, &info);
}

static_assert(sizeof(tu_pass_blocks) == offsetof(shader::Tiles, size) && offsetof(tu_pass_blocks, first) == offsetof(shader::Tiles, first));
static_assert(shader::attachmentSet == TU_ATTACHMENTS_SET);
static_assert(shader::directPrefetchSet == 2 && shader::directPrefetchSet != TU_ATTACHMENTS_SET);

void expectTileFunctions(VkCommandBuffer commands, std::span<const uint64_t> tiles, VkExtent2D tile) {
    tu_set_pass_blocks(commands, uint32_t(tiles.size()), tiles.data(), tile);
}

void dispatchTiles(VkCommandBuffer commands, uint64_t tiles, const uint32_t (&threads)[2], uint32_t threadgroupBytes) {
    tu_cmd_buffer *cmd = tu_cmd_buffer_from_handle(commands);
    const tu_dispatch_info info = {.indirect = tiles, .local_size = {uint16_t(threads[0]), uint16_t(threads[1]), 1}, .shared_size = threadgroupBytes};
    TU_CALLX(cmd->device, tu_dispatch_pass_blocks)(cmd, &info);
}

// ---- commands on memory by its address

void bindVertexBuffers(VkCommandBuffer commands, uint32_t first, std::span<const Memory> memory, const VkDeviceSize *strides) {
    BufferAt buffers[MAX_VBS];
    VkBuffer handles[MAX_VBS] = {};
    const VkDeviceSize offsets[MAX_VBS] = {};
    for (size_t i = 0; i < memory.size(); i++)
        if (memory[i].address) handles[i] = *new (&buffers[i]) BufferAt(memory[i].address, std::min<uint64_t>(memory[i].bytes, UINT32_MAX));
    vkCmdBindVertexBuffers2(commands, first, uint32_t(memory.size()), handles, offsets, nullptr, strides);
}
void bindIndices(VkCommandBuffer commands, const Memory &indices, VkIndexType type) {
    vkCmdBindIndexBuffer(commands, BufferAt(indices.address, indices.bytes), 0, type);
}
void drawIndirect(VkCommandBuffer commands, uint64_t arguments) {
    vkCmdDrawIndirect(commands, BufferAt(arguments, sizeof(VkDrawIndirectCommand)), 0, 1, 0);
}
void drawIndexedIndirect(VkCommandBuffer commands, uint64_t arguments) {
    vkCmdDrawIndexedIndirect(commands, BufferAt(arguments, sizeof(VkDrawIndexedIndirectCommand)), 0, 1, 0);
}
void copyArguments(VkCommandBuffer commands, uint64_t from, uint64_t to, uint32_t count) {
    tu_cmd_buffer *cmd = tu_cmd_buffer_from_handle(commands);
    tu_cs *cs = cmd->state.pass ? &cmd->draw_cs : &cmd->cs;
    if (cmd->state.pass) TU_CALLX(cmd->device, tu_emit_cache_flush_renderpass)(cmd);
    else TU_CALLX(cmd->device, tu_emit_cache_flush)(cmd);
    for (uint32_t i = 0; i < count; i++) {
        tu_cs_emit_pkt7(cs, CP_MEM_TO_MEM, 5);
        tu_cs_emit(cs, 0);
        tu_cs_emit_qw(cs, to + 4 * i);
        tu_cs_emit_qw(cs, from + 4 * i);
    }
    tu_cs_emit_pkt7(cs, CP_WAIT_MEM_WRITES, 0);
    tu_cs_emit_pkt7(cs, CP_WAIT_FOR_ME, 0);
}
void copy(VkCommandBuffer commands, uint64_t from, uint64_t to, uint64_t bytes) {
    const VkBufferCopy region = {0, 0, bytes};
    vkCmdCopyBuffer(commands, BufferAt(from, bytes), BufferAt(to, bytes), 1, &region);
}
void copy(VkCommandBuffer commands, uint64_t from, VkImage to, const VkBufferImageCopy &region) {
    vkCmdCopyBufferToImage(commands, BufferAt(from, UINT64_MAX), to, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}
void copy(VkCommandBuffer commands, VkImage from, uint64_t to, const VkBufferImageCopy &region) {
    vkCmdCopyImageToBuffer(commands, from, VK_IMAGE_LAYOUT_GENERAL, BufferAt(to, UINT64_MAX), 1, &region);
}
void fill(VkCommandBuffer commands, const Memory &memory, uint32_t word) {
    vkCmdFillBuffer(commands, BufferAt(memory.address, memory.bytes), 0, memory.bytes, word);
}
void copyResult(VkCommandBuffer commands, VkQueryPool pool, uint32_t query, uint64_t to) {
    vkCmdCopyQueryPoolResults(commands, pool, query, 1, BufferAt(to, sizeof(uint64_t)), 0, sizeof(uint64_t),
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
}

void addResult(VkCommandBuffer commands, VkQueryPool pool, uint32_t query, uint64_t scratch, uint64_t to) {
    copyResult(commands, pool, query, scratch);
    tu_cs *cs = &tu_cmd_buffer_from_handle(commands)->cs;
    tu_cs_emit_pkt7(cs, CP_MEM_TO_MEM, 7);
    tu_cs_emit(cs, CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_WAIT_FOR_MEM_WRITES);
    tu_cs_emit_qw(cs, to);
    tu_cs_emit_qw(cs, to);
    tu_cs_emit_qw(cs, scratch);
}

// As tu_CmdWriteTimestamp2 does it on A7XX (CP_ALWAYS_ON_COUNTER = 0x0980; CP_BARRIER is A8XX-only).
// When outside a render pass with pending cache flushes (e.g. end-of-CB closing barrier), coalesce
// TU_CMD_FLAG_WAIT_FOR_IDLE into tu_emit_cache_flush() so we emit a single WFI instead of two.
void writeTimestamp(VkCommandBuffer commands, uint64_t to, bool afterWork) {
    tu_cmd_buffer *cmd = tu_cmd_buffer_from_handle(commands);
    tu_cs *cs = cmd->state.pass ? &cmd->draw_cs : &cmd->cs;
    if (afterWork) {
        if (!cmd->state.pass && cmd->state.cache.flush_bits) {
            cmd->state.cache.flush_bits |= TU_CMD_FLAG_WAIT_FOR_IDLE;
            TU_CALLX(cmd->device, tu_emit_cache_flush)(cmd);
        } else {
            tu_cs_emit_wfi(cs);
        }
    }
    cs->reg_to_mem(to, CP_ALWAYS_ON_COUNTER(A7XX));
}
void waitForTimestamps(VkCommandBuffer commands) { tu_cs_emit_pkt7(&tu_cmd_buffer_from_handle(commands)->cs, CP_WAIT_MEM_WRITES, 0); }

// ---- commands in memory, see shader::Commands (A7XX / Adreno 735 gen7_11_0)

using shader::Commands, shader::DrawCommand, shader::DispatchCommand, shader::PatchCommand, shader::KernelPipeline;

static_assert(shader::CP_NOP == ::CP_NOP && shader::CP_DRAW_INDX_OFFSET == ::CP_DRAW_INDX_OFFSET);
static_assert(shader::CP_INDIRECT_BUFFER == ::CP_INDIRECT_BUFFER && shader::CP_INDIRECT_BUFFER_CHAIN == ::CP_INDIRECT_BUFFER_CHAIN);
static_assert(shader::CP_WAIT_FOR_ME == ::CP_WAIT_FOR_ME && shader::CP_WAIT_FOR_IDLE == ::CP_WAIT_FOR_IDLE && shader::CP_EXEC_CS == ::CP_EXEC_CS);
static_assert(shader::CP_CCHE_INVALIDATE == ::CP_CCHE_INVALIDATE);
static_assert(shader::PC_CNTL == REG_A6XX_PC_CNTL && shader::VPC_PC_CNTL == REG_A7XX_VPC_PC_CNTL && shader::PC_RESTART_INDEX == REG_A6XX_PC_RESTART_INDEX);
static_assert(shader::VFD_INDEX_OFFSET == REG_A6XX_VFD_INDEX_OFFSET && shader::VFD_INDEX_OFFSET + 1 == REG_A6XX_VFD_INSTANCE_START_OFFSET);
static_assert(shader::VFD_VERTEX_BUFFER == REG_A6XX_VFD_VERTEX_BUFFER_BASE(0) && shader::VFD_VERTEX_BUFFER + 4 == REG_A6XX_VFD_VERTEX_BUFFER_BASE(1));
static_assert(shader::SP_SHARED_CONSTANT_GFX == REG_A7XX_SP_SHARED_CONSTANT_GFX(0));
static_assert(DrawCommand::plain == (CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY) | CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX)));
static_assert(DrawCommand::indices8 == (CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY) | CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(INDEX4_SIZE_8_BIT)));
static_assert(DrawCommand::indices16 == (CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY) | CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(INDEX4_SIZE_16_BIT)));
static_assert(DrawCommand::indices32 == (CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY) | CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(INDEX4_SIZE_32_BIT)));
static_assert(DrawCommand::primitives == (DI_PT_POINTLIST | DI_PT_LINELIST << 4 | DI_PT_LINESTRIP << 8 | DI_PT_TRILIST << 12 | DI_PT_TRISTRIP << 16 |
                                       DI_PT_LINELOOP << 20 | DI_PT_TRIFAN << 24));
static_assert(lineLoop == TU_PRIMITIVE_TOPOLOGY_LINE_LOOP);
constexpr uint32_t ofPatches(a6xx_patch_type type) {
    return DI_PT_PATCHES0 + 1 | CP_DRAW_INDX_OFFSET_0_PATCH_TYPE(type) | CP_DRAW_INDX_OFFSET_0_TESS_ENABLE;
}
static_assert(PatchCommand::primitives[0] == ofPatches(TESS_TRIANGLES) && PatchCommand::primitives[1] == ofPatches(TESS_QUADS));
static_assert(shader::CP_COND_REG_EXEC == ::CP_COND_REG_EXEC && PatchCommand::predicates[0] > TU_PREDICATE_NON_SUBSAMPLED_NO_FAST_STORE);
static_assert(PatchCommand::condition(1) == (CP_COND_REG_EXEC_0_MODE(PRED_TEST) | CP_COND_REG_EXEC_0_PRED_BIT(PatchCommand::predicates[1]) |
                                             CP_COND_REG_EXEC_0_SKIP_WAIT_FOR_ME));

static tu_cmd_buffer *recorded(VkCommandBuffer commands) { return tu_cmd_buffer_from_handle(commands); }

// Calls RUN(address, bytes, count) for the parts of RANGE that one jump reaches.
template <typename Run> static void forEachJump(const CommandRange &range, Run run) {
    constexpr uint32_t most = 1 << 20;                 // bytes, of a length with 20 bits of words
    for (uint32_t done = 0; done < range.count;) {
        const uint32_t some = std::min(range.count - done, most / range.stride);
        run(range.commands + sizeof(Commands) + uint64_t(range.first + done) * range.stride, some * range.stride, some);
        done += some;
    }
}

// The command processor works out the jumps to the range, in memory. It can add, so it multiplies bit by bit. In tile memory two processors
// run this at once: every place gets one value ever, so each finds what the other wrote or what it would write.
struct RangeWork {
    uint64_t zero, one, start;
    uint64_t firsts[12], counts[12];                   // the first and the count, and what comes of multiplying them
};
// What one jump reaches of the range. All but the last take as much as a jump can, or nothing once there is less than that.
struct RangePart {
    shader::Jump jump;
    uint64_t left;                                     // words of the range from here on
    uint64_t taken, middle;                            // words, and half the way to the next part
};
static uint32_t commandsInJump(uint32_t stride) { return (shader::Jump::most - 1) / (stride / 4); }
static uint32_t partsOf(uint32_t stride, uint32_t count) { return std::max(1u, (count + commandsInJump(stride) - 1) / commandsInJump(stride)); }
size_t rangeScratchBytes(uint32_t stride, uint32_t count) { return sizeof(RangePart) * partsOf(stride, count) + sizeof(RangeWork); }

static void workOutJumps(tu_cs *cs, const CommandRangeInMemory &range) {
    const uint32_t parts = partsOf(range.stride, range.count), most = commandsInJump(range.stride) * (range.stride / 4);
    auto *const part = static_cast<RangePart *>(range.scratch.contents);
    for (uint32_t i = 0; i < parts; i++) part[i].jump = shader::Jump::to(0, 1);
    auto *work = reinterpret_cast<RangeWork *>(part + parts);
    work->one = 1;
    work->start = range.commands + offsetof(Commands, last);

    auto at = [&](size_t offset) { return range.scratch.address + sizeof(RangePart) * parts + offset; };
    auto add = [&](uint64_t to, uint64_t a, uint64_t b, uint64_t c, uint32_t flags) {
        tu_cs_emit_pkt7(cs, CP_MEM_TO_MEM, 9);
        tu_cs_emit(cs, flags | CP_MEM_TO_MEM_0_WAIT_FOR_MEM_WRITES);
        for (uint64_t address : {to, a, b, c}) tu_cs_emit_qw(cs, address);
    };
    const uint64_t zero = at(offsetof(RangeWork, zero));
    auto multiply = [&](uint64_t values, uint32_t factor) {
        uint64_t product = values;
        for (int bit = std::bit_width(factor) - 2; bit >= 0; bit--) {
            const uint64_t next = product + sizeof(uint64_t);
            add(next, product, product, factor >> bit & 1 ? values : zero, CP_MEM_TO_MEM_0_DOUBLE);
            product = next;
        }
        return product;
    };
    const uint64_t firsts = at(offsetof(RangeWork, firsts)), counts = at(offsetof(RangeWork, counts));
    add(firsts, range.range, zero, zero, 0);
    add(counts, range.range + 4, zero, zero, 0);
    constexpr size_t address = offsetof(RangePart, jump.words[2]), length = offsetof(RangePart, jump.words[4]);
    uint64_t left = multiply(counts, range.stride / 4), own = range.scratch.address;
    // One word early, since a jump may not be of no length.
    add(own + address, multiply(firsts, range.stride), at(offsetof(RangeWork, start)), zero, CP_MEM_TO_MEM_0_DOUBLE);
    for (uint32_t i = 1; i < parts; i++) {
        const uint64_t next = own + sizeof(RangePart), taken = own + offsetof(RangePart, taken), middle = own + offsetof(RangePart, middle);
        tu_cs_emit_pkt7(cs, CP_WAIT_MEM_WRITES, 0);
        cs->cond_write(tu_gpuva(taken), tu_gpuva(left), {.function = WRITE_GE, .ref = most, .write_data = most});
        add(own + length, taken, at(offsetof(RangeWork, one)), zero, 0);
        add(middle, own + address, taken, taken, CP_MEM_TO_MEM_0_DOUBLE);
        add(next + address, middle, taken, taken, CP_MEM_TO_MEM_0_DOUBLE);
        add(next + offsetof(RangePart, left), left, zero, taken, CP_MEM_TO_MEM_0_NEG_C);
        left = next + offsetof(RangePart, left);
        own = next;
    }
    add(own + length, left, at(offsetof(RangeWork, one)), zero, 0);
    tu_cs_emit_pkt7(cs, CP_WAIT_MEM_WRITES, 0);
    tu_cs_emit_pkt7(cs, CP_WAIT_FOR_ME, 0);
}

// Says which of its two draws a PatchCommand makes with the pipeline that is bound.
void expectPatches(VkCommandBuffer commands) {
    tu_cmd_buffer *cmd = recorded(commands);
    const ir3_shader_variant *evaluation = cmd->state.shaders[MESA_SHADER_TESS_EVAL]->variant;
    const uint32_t domain = evaluation ? evaluation->key.tessellation : IR3_TESS_NONE;
    const uint32_t triangles = 1u << PatchCommand::predicates[0], quads = 1u << PatchCommand::predicates[1];
    tu7_set_pred_mask(&cmd->draw_cs, triangles | quads, domain == IR3_TESS_TRIANGLES ? triangles : domain == IR3_TESS_QUADS ? quads : 0);
}

void draw(VkCommandBuffer commands, const CommandRange &range) {
    tu_cmd_buffer *cmd = recorded(commands);
    forEachJump(range, [&](uint64_t packets, uint32_t bytes, uint32_t count) { TU_CALLX(cmd->device, tu_draw_memory)(cmd, packets, bytes, count); });
}
void draw(VkCommandBuffer commands, const CommandRangeInMemory &range) {
    if (!range.scratch.address) return;                // the process has no memory for the GPU, and its command buffer will say so
    tu_cmd_buffer *cmd = recorded(commands);
    TU_CALLX(cmd->device, tu_emit_cache_flush_renderpass)(cmd);
    workOutJumps(&cmd->draw_cs, range);
    for (uint32_t i = 0; i < partsOf(range.stride, range.count); i++) drawAt(commands, range.scratch.address + i * sizeof(RangePart));
}
void expectPipelines(VkCommandBuffer commands) {
    tu_cmd_buffer *cmd = recorded(commands);
    // What the depth test may skip ahead of the shaders depends on all pipelines before.
    TU_CALLX(cmd->device, tu_lrz_disable_during_renderpass)(cmd, "pipelines that shaders choose");
    cmd->state.pipeline_disable_fs = true;             // so that no draw decides it
    if (std::exchange(cmd->state.disable_fs, false)) cmd->state.dirty |= TU_CMD_DIRTY_RAST | TU_CMD_DIRTY_LRZ;
    // Whatever the hardware has run of these pipelines, the bound one comes in between.
    tu_disable_draw_states(cmd, &cmd->draw_cs);
}

void drawAt(VkCommandBuffer commands, uint64_t jump) {
    tu_cmd_buffer *cmd = recorded(commands);
    if (jump) TU_CALLX(cmd->device, tu_draw_memory)(cmd, jump, sizeof(shader::Jump::words), 1);
}

// Dispatches with the packets at PACKETS. They jump to a pipeline's, and three levels of buffers is all there is: so they go on where a
// buffer of the second level ends, which sets what they do not.
static void dispatchFrom(tu_cmd_buffer *cmd, const KernelPipeline *pipeline, uint64_t packets, uint32_t bytes) {
    constexpr uint32_t constants = shader::mostPushConstantBytes / 4, jump = std::size(KernelPipeline{}.jump);
    tu_cs cs;
    if (const VkResult result = tu_cs_begin_sub_stream(&cmd->sub_cs, jump + 1 + constants + 4, &cs); result != VK_SUCCESS) {
        vk_command_buffer_set_error(&cmd->vk, result);
        return;
    }
    if (pipeline) tu_cs_emit_array(&cs, pipeline->jump, jump);
    tu_cs_emit(&cs, shader::registerPacket(shader::SP_SHARED_CONSTANT_GFX, constants));
    tu_cs_emit_array(&cs, cmd->push_constants, constants);
    tu_cs_emit_pkt7(&cs, CP_INDIRECT_BUFFER_CHAIN, 3);
    tu_cs_emit_qw(&cs, packets);
    tu_cs_emit(&cs, bytes / 4);
    const tu_cs_entry entry = tu_cs_end_sub_stream(&cmd->sub_cs, &cs);
    TU_CALLX(cmd->device, tu_dispatch_memory)(cmd, &entry);
}

void dispatch(VkCommandBuffer commands, const CommandRange &range, const KernelPipeline *pipeline) {
    forEachJump(range, [&](uint64_t packets, uint32_t bytes, uint32_t) { dispatchFrom(recorded(commands), pipeline, packets, bytes); });
}
void dispatch(VkCommandBuffer commands, const CommandRangeInMemory &range, const KernelPipeline *pipeline) {
    if (!range.scratch.address) return;
    tu_cmd_buffer *cmd = recorded(commands);
    TU_CALLX(cmd->device, tu_emit_cache_flush)(cmd);
    workOutJumps(&cmd->cs, range);
    for (uint32_t i = 0; i < partsOf(range.stride, range.count); i++)
        dispatchFrom(cmd, pipeline, range.scratch.address + i * sizeof(RangePart), sizeof(shader::Jump::words));
}

}  // namespace adreno
