// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <algorithm>
#include <utility>
#include "device.h"
#include "tu_cmd_buffer.h"
#include "tu_pipeline.h"
#include "tu_shader.h"
#include "util/blob.h"

namespace adreno {

template <chip CHIP>
static size_t tessellationBytes() { return TU_TESS<CHIP>::BO_SIZE; }

// Turnip makes the tessellation buffer when a pipeline first needs it, with no way to say that it could not.
static bool makeTessellationBuffer(tu_device *tu) {
    mtx_lock(&tu->mutex);
    const bool made = tu->tess_bo || tu_bo_init_new(tu, nullptr, &tu->tess_bo, TU_CALLX(tu, tessellationBytes)(),
                                                    TU_BO_ALLOC_INTERNAL_RESOURCE, "tess") == VK_SUCCESS;
    mtx_unlock(&tu->mutex);
    return made;
}

ShaderCode *loadShader(Device *d, std::span<const uint8_t> code) {
    tu_device *tu = state(d).tu;
    blob_reader blob;
    blob_reader_init(&blob, code.data(), code.size());
    tu_shader *shader = tu_shader_read(tu, nullptr, 0, &blob);
    if (!shader)
        return nullptr;
    auto *loaded = reinterpret_cast<ShaderCode *>(shader);
    if (blob.overrun || blob.current != blob.end || (shader->variant->type == MESA_SHADER_TESS_CTRL && !makeTessellationBuffer(tu))) {
        freeShader(d, loaded);
        return nullptr;
    }
    return loaded;
}

void freeShader(Device *d, ShaderCode *code) { vk_pipeline_cache_object_unref(&state(d).tu->vk, &reinterpret_cast<tu_shader *>(code)->base); }

ShaderLink link(ShaderCode *code) {
    static_assert(sizeof(ShaderLink) == sizeof(tu_pipeline_shader_stage_shader_create_info) &&
                  offsetof(ShaderLink, shader) == offsetof(tu_pipeline_shader_stage_shader_create_info, shader));
    return {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_SHADER_CREATE_INFO_TU, nullptr, code};
}

// ---- pipelines that commands choose, see shader::KernelPipeline and shader::RenderPipeline

// What tu_dispatch sets for a shader besides its state. The tiles in which the hardware starts threadgroups suit those of eight rows.
template <chip CHIP> static void emitForAnyDispatch(tu_cs *cs, const ir3_shader_variant *v, uint32_t threadgroupBytes) {
    const uint16_t size[] = {8, 8, 1};
    const bool alongZ = ir3_cs_z_column_order(v, size, nullptr);
    // A GPU without double waves has the wave's size in the pipeline's state, and this always says double.
    const bool twice = v->info.double_threadsize || !cs->device->physical_device->info->props.supports_double_threadsize;
    tu_cs_emit_regs(cs, SP_CS_WGE_CNTL(CHIP, .linearlocalidregid = regid(63, 0), .threadsize = twice ? THREAD128 : THREAD64,
                                       .workgrouprastorderzfirsten = alongZ, .wgtilewidth = 4,
                                       .wgtileheight = ir3_cs_wg_tile_height(size[1], alongZ)));
    if (v->instrlen > cs->device->physical_device->info->props.instr_cache_size) {
        tu_emit_raw_event_write<CHIP>(nullptr, cs, DEBUG_LABEL, false);     // this must not reach the dispatch before
        tu_cs_emit_regs(cs, A6XX_SP_PS_INSTR_SIZE(v->instrlen));
        tu_emit_raw_event_write<CHIP>(nullptr, cs, DEBUG_LABEL, false);
    }
    with_crb (cs, 2) tu6_emit_cs_shared_size<CHIP>(crb, cs->device, v, threadgroupBytes);
}

bool makeKernelPipeline(Device *d, VkPipeline pipeline, uint32_t declaredBytes, bool bound, std::span<const uint32_t> record, Allocation *memory) {
    using shader::KernelPipeline;
    const tu_shader *shader = tu_pipeline_from_handle(pipeline)->shaders[MESA_SHADER_COMPUTE];
    constexpr uint32_t more = 16;                      // words of emitForAnyDispatch and for the record's address
    const uint32_t recordWords = align(record.size(), 4), words = shader->state.size + more;
    if (!allocate(d, sizeof(KernelPipeline) + 4 * (recordWords + words), 64, Storage::Shared, memory)) return false;

    auto *const made = static_cast<KernelPipeline *>(memory->contents);
    auto *const contents = reinterpret_cast<uint32_t *>(made + 1);
    std::ranges::copy(record, contents);
    const uint64_t recordAddress = memory->address + sizeof *made, packets = recordAddress + 4 * recordWords;
    tu_cs cs;
    tu_cs_init_external(&cs, state(d).tu, contents + recordWords, contents + recordWords + words, packets, false);
    tu_cs_begin(&cs);
    tu_cs_reserve_space(&cs, words);
    // A copy: these packets run at the last level, where no buffer can call another.
    const auto *code = static_cast<const uint32_t *>(tu_suballoc_bo_map(const_cast<tu_suballoc_bo *>(&shader->bo)));
    tu_cs_emit_array(&cs, code + (shader->state.iova - shader->bo.iova) / 4, shader->state.size);
    tu_cs_emit(&cs, shader::registerPacket(shader::SP_SHARED_CONSTANT_GFX, 2));
    tu_cs_emit_qw(&cs, recordAddress);
    // A command that inherits the pipeline cannot tell how much memory it needs, so that has all there is.
    TU_CALLX(state(d).tu, emitForAnyDispatch)(&cs, shader->variant, bound ? shader::mostThreadgroupBytes : declaredBytes);
    const uint32_t length = cs.cur - cs.start, memoryRegister = cs.cur[-1];
    tu_cs_end(&cs);
    *made = {.jump = {shader::packet(CP_INDIRECT_BUFFER, 3), uint32_t(packets), uint32_t(packets >> 32), length},
             .memory = KernelPipeline::memoryOf(memoryRegister, declaredBytes)};
    return true;
}

// Where the CPU finds the packets of a draw state of PIPELINE's.
static const uint32_t *packetsOf(const tu_pipeline *pipeline, const tu_draw_state &state) {
    const auto in = [&](const tu_suballoc_bo &bo) { return bo.bo && state.iova >= bo.iova && state.iova < bo.iova + bo.size; };
    const tu_suballoc_bo *found = in(pipeline->bo) ? &pipeline->bo : nullptr;
    for (const tu_shader *shader : pipeline->shaders)
        if (!found && shader && in(shader->bo)) found = &shader->bo;
    assert(found);
    return static_cast<const uint32_t *>(tu_suballoc_bo_map(const_cast<tu_suballoc_bo *>(found))) + (state.iova - found->iova) / 4;
}

static void loadUniforms(tu_cs *cs, uint32_t opcode, a6xx_state_block block, const ir3_driver_ubo &ubo, uint64_t address) {
    if (ubo.idx < 0) return;
    tu_cs_emit_pkt7(cs, opcode, 5);
    tu_cs_emit(cs, CP_LOAD_STATE6_0_DST_OFF(ubo.idx) | CP_LOAD_STATE6_0_STATE_TYPE(ST6_UBO) | CP_LOAD_STATE6_0_STATE_SRC(SS6_DIRECT) |
                       CP_LOAD_STATE6_0_STATE_BLOCK(block) | CP_LOAD_STATE6_0_NUM_UNIT(1));
    tu_cs_emit_qw(cs, 0);
    tu_cs_emit_qw(cs, address | uint64_t(A6XX_UBO_1_SIZE(DIV_ROUND_UP(ubo.size, 4))) << 32);
}

// As a draw decides it, but for depth and stencil tests that are not known here.
static a6xx_ztest_mode depthMode(const tu_shader *fragment, bool alphaToCoverage, bool onlyStencil) {
    const ir3_shader_variant *v = fragment->variant;
    if (v->fs.early_fragment_tests) return A6XX_EARLY_Z;
    const bool late = v->has_kill || v->writes_smask || v->writes_pos || fragment->fs.lrz.force_late_z || alphaToCoverage || onlyStencil;
    return late ? A6XX_LATE_Z : A6XX_EARLY_Z;
}
template <chip CHIP> static void emitDepthMode(tu_cs *cs, a6xx_ztest_mode mode) {
    tu_cs_emit_regs(cs, GRAS_SU_DEPTH_PLANE_CNTL(CHIP, .z_mode = mode));
    tu_cs_emit_regs(cs, A6XX_RB_DEPTH_PLANE_CNTL(.z_mode = mode));
}

// Everything tu_CmdBindPipeline and a draw after it set for a pipeline goes into two draw states, one for the pass that bins and one for
// the others. They take the places of the last groups, so that what any other group has left there is overwritten, and the hardware does
// not run them again for the next draw with the same pipeline.
bool makeRenderPipeline(Device *d, const ChosenPipeline &chosen, Allocation *memory) {
    tu_pipeline *pipeline = tu_pipeline_from_handle(chosen.pipeline);
    const tu_program_state &program = pipeline->program;
    const tu_shader *vertex = pipeline->shaders[MESA_SHADER_VERTEX], *fragment = pipeline->shaders[MESA_SHADER_FRAGMENT];
    const auto &samples = tu_pipeline_to_graphics(pipeline)->dynamic_state.ms;
    const ir3_driver_params_vs vertexNumbers = {};     // a draw has its first vertex and instance in push constants
    const uint32_t shaded = fragment->fs.sample_shading ? samples.rasterization_samples : 1, fragmentNumbers[] = {shaded, samples.alpha_to_coverage_enable, 0, 0};

    struct Pass { uint32_t group, passes; std::vector<tu_draw_state> states; };
    Pass passes[] = {
        {TU_DRAW_STATE_COUNT - 2, CP_SET_DRAW_STATE__0_BINNING,
         {program.config_state, program.vs_binning_state, program.hs_state, program.ds_state, program.gs_binning_state}},
        {TU_DRAW_STATE_COUNT - 1, CP_SET_DRAW_STATE__0_GMEM | CP_SET_DRAW_STATE__0_SYSMEM,
         {program.config_state, program.vs_state, program.hs_state, program.ds_state, program.gs_state, program.vpc_state, program.fs_state,
          pipeline->load_state}},
    };
    constexpr uint32_t more = 32;                      // words for what comes from here, but for the strides
    uint32_t words = 0;
    for (Pass &pass : passes) {
        pass.states.push_back(pipeline->prim_order.state_gmem);
        u_foreach_bit (i, pipeline->set_state_mask) pass.states.push_back(pipeline->dynamic_state[i]);
        for (const tu_draw_state &state : pass.states) words += state.size;
        words += more + 2 * std::popcount(chosen.ownStrides);
    }
    const auto rounded = [](size_t count) { return align(count, 4); };
    const uint32_t data = rounded(chosen.vertexRecord.size()) + rounded(chosen.fragmentRecord.size()) + rounded(sizeof vertexNumbers / 4) +
                          rounded(std::size(fragmentNumbers));
    if (!allocate(d, sizeof(shader::RenderPipeline) + 4 * (data + words), 64, Storage::Shared, memory)) return false;

    auto *const made = static_cast<shader::RenderPipeline *>(memory->contents);
    uint32_t *next = reinterpret_cast<uint32_t *>(made + 1);
    const auto addressOf = [&](const uint32_t *at) { return memory->address + 4 * (at - static_cast<const uint32_t *>(memory->contents)); };
    const auto put = [&](std::span<const uint32_t> words) {
        uint32_t *at = std::exchange(next, next + rounded(words.size()));
        std::ranges::copy(words, at);
        return addressOf(at);
    };
    const uint64_t records[] = {put(chosen.vertexRecord), put(chosen.fragmentRecord)};
    const uint64_t vertexUniforms = put({reinterpret_cast<const uint32_t *>(&vertexNumbers), sizeof vertexNumbers / 4});
    const uint64_t fragmentUniforms = put(fragmentNumbers);

    uint32_t *bind = made->bind;
    *bind++ = shader::packet(CP_SET_DRAW_STATE, 3 * std::size(passes));
    for (const Pass &pass : passes) {
        tu_cs cs;
        tu_cs_init_external(&cs, state(d).tu, next, next + words, addressOf(next), false);
        tu_cs_begin(&cs);
        tu_cs_reserve_space(&cs, words);
        for (const tu_draw_state &state : pass.states)
            if (state.size) tu_cs_emit_array(&cs, packetsOf(pipeline, state), state.size);
        loadUniforms(&cs, CP_LOAD_STATE6_GEOM, SB6_VS_SHADER, vertex->variant->const_state->driver_params_ubo, vertexUniforms);
        if (pass.passes != CP_SET_DRAW_STATE__0_BINNING)
            loadUniforms(&cs, CP_LOAD_STATE6_FRAG, SB6_FS_SHADER, fragment->const_state.fdm_ubo, fragmentUniforms);
        TU_CALLX(state(d).tu, emitDepthMode)(&cs, depthMode(fragment, samples.alpha_to_coverage_enable, chosen.onlyStencil));
        u_foreach_bit (i, chosen.ownStrides) tu_cs_emit_regs(&cs, A6XX_VFD_VERTEX_BUFFER_STRIDE(i, chosen.strides[i]));
        static_assert(!shader::recordAddressOffset(shader::Stage::Vertex) && shader::recordAddressOffset(shader::Stage::Fragment) == sizeof *records);
        tu_cs_emit(&cs, shader::registerPacket(shader::SP_SHARED_CONSTANT_GFX, 2 * std::size(records)));
        for (uint64_t record : records) tu_cs_emit_qw(&cs, record);
        const uint32_t length = cs.cur - cs.start;
        tu_cs_end(&cs);
        *bind++ = CP_SET_DRAW_STATE__0_COUNT(length) | pass.passes | CP_SET_DRAW_STATE__0_GROUP_ID(pass.group);
        *bind++ = uint32_t(addressOf(next));
        *bind++ = uint32_t(addressOf(next) >> 32);
        next += length;
        words -= length;
    }
    *bind = shader::nothing;
    return true;
}

}  // namespace adreno
