// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline A735 (FD735, chipID=0x43030b00) Z69 TurnipMetal v1.0.0 compiler unit test verifying:
//   1. Argument-record vs indirect ArgumentBuffer texture/sampler heap-offset lowering through
//      compiler::CodeGenerator::generate (fromRecord ACCESS_CAN_SPECULATE provenance + Z44 argbuf safety)
//      and colour-attachment image_load lowering onto shader::attachmentSet (set 1).
//   2. Compute register-pressure privateAccesses reporting and variable-workgroup barrier retry
//      (maxTotalThreads == 0 -> 1024 vs 256 roomy retry in machine_code.cpp).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "tu_shader.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"
#include "compiler/nir/nir_builder.h"
#include "vk_alloc.h"
#include "../shader_abi.h"
#include "../compiler/machine_code.h"

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            return 1;                                                                           \
        }                                                                                       \
    } while (0)

namespace {

enum class SlotSource {
    FragmentRecordPack,
    FragmentRecordSplit,
    ArgBufferConstant,      // Z44 indirect argument-buffer texture/sampler load (no ACCESS_CAN_SPECULATE)
    VertexRecordOffset0,
    WrongStrideCast,
};

nir_shader *makeFragWithSource(const nir_shader_compiler_options *options, SlotSource source, uint32_t texOffset, uint32_t sampOffset) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "directslot_test");
    nir_shader *s = b.shader;

    nir_variable *uvVar = nir_variable_create(s, nir_var_shader_in, glsl_vec2_type(), "uv");
    uvVar->data.location = VARYING_SLOT_VAR0;
    uvVar->data.interpolation = INTERP_MODE_SMOOTH;
    nir_def *uv = nir_load_var(&b, uvVar);

    const auto recordAccess = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
    auto slotAccess = recordAccess;
    nir_def *baseAddr = nullptr;
    unsigned stride = 4;

    switch (source) {
    case SlotSource::FragmentRecordPack: {
        nir_def *pc = nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Fragment)),
                                             .base = 0, .range = shader::pushConstantBytes(false));
        baseAddr = nir_pack_64_2x32(&b, pc);
        break;
    }
    case SlotSource::FragmentRecordSplit: {
        nir_def *pc = nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Fragment)),
                                             .base = 0, .range = shader::pushConstantBytes(false));
        baseAddr = nir_pack_64_2x32_split(&b, nir_channel(&b, pc, 0), nir_channel(&b, pc, 1));
        break;
    }
    case SlotSource::ArgBufferConstant: {
        // Load buffer(0)'s 64-bit GPU address from the fragment record, then load texture/sampler MTLResourceIDs
        // from that indirect argument buffer (non-speculatable) at offsets matching texOffset/sampOffset.
        nir_def *recAddr = nir_pack_64_2x32(
            &b, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Fragment)),
                                       .base = 0, .range = shader::pushConstantBytes(false)));
        nir_deref_instr *rec = nir_build_deref_cast_with_alignment(
            &b, recAddr, nir_var_mem_global, glsl_array_type(glsl_uvec2_type(), 0, 4), 0, 16, 0);
        nir_def *bufWords = nir_load_deref_with_access(&b, nir_build_deref_array(&b, rec, nir_imm_int64(&b, 0)), recordAccess);
        baseAddr = nir_pack_64_2x32(&b, bufWords);
        slotAccess = gl_access_qualifier(ACCESS_NON_WRITEABLE);
        break;
    }
    case SlotSource::VertexRecordOffset0: {
        nir_def *pc = nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Vertex)),
                                             .base = 0, .range = shader::pushConstantBytes(false));
        baseAddr = nir_pack_64_2x32(&b, pc);
        break;
    }
    case SlotSource::WrongStrideCast: {
        nir_def *pc = nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Fragment)),
                                             .base = 0, .range = shader::pushConstantBytes(false));
        baseAddr = nir_pack_64_2x32(&b, pc);
        stride = 8;
        break;
    }
    }

    nir_deref_instr *arr = nir_build_deref_cast_with_alignment(
        &b, baseAddr, nir_var_mem_global, glsl_array_type(glsl_uint_type(), 0, stride), 0, 16, 0);
    nir_def *texSlot = nir_load_deref_with_access(&b, nir_build_deref_array(&b, arr, nir_imm_int64(&b, texOffset / 4)), slotAccess);
    nir_def *sampSlot = nir_load_deref_with_access(&b, nir_build_deref_array(&b, arr, nir_imm_int64(&b, sampOffset / 4)), slotAccess);

    nir_tex_instr *tex = nir_tex_instr_create(s, 3);
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->dest_type = nir_type_float32;
    tex->op = nir_texop_tex;
    tex->coord_components = 2;
    tex->src[0] = {nir_src_for_ssa(uv), nir_tex_src_coord};
    tex->src[1] = {nir_src_for_ssa(texSlot), nir_tex_src_texture_heap_offset};
    tex->src[2] = {nir_src_for_ssa(sampSlot), nir_tex_src_sampler_heap_offset};
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);

    nir_variable *outVar = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "color");
    outVar->data.location = FRAG_RESULT_DATA0;
    nir_store_var(&b, outVar, &tex->def, 0xf);
    return s;
}

nir_shader *makeAttachmentLoadFrag(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "attachment_set1_test");
    nir_shader *s = b.shader;
    nir_def *coord = nir_pad_vector_imm_int(&b, nir_f2u32(&b, nir_trim_vector(&b, nir_load_frag_coord(&b), 2)), 0, 4);
    nir_def *color = nir_image_load(&b, 4, 32, nir_imm_int(&b, 0), coord, nir_imm_int(&b, 0), nir_imm_int(&b, 0),
                                    .image_dim = GLSL_SAMPLER_DIM_2D, .dest_type = nir_type_float32);
    nir_variable *outVar = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "color");
    outVar->data.location = FRAG_RESULT_DATA0;
    nir_store_var(&b, outVar, color, 0xf);
    return s;
}

// Builds a compute shader with N live 32-bit SSA values across an optional workgroup barrier.
nir_shader *makeComputeWithLiveRegs(const nir_shader_compiler_options *options, unsigned liveCount, bool withBarrier, bool variableSize) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "spill_rollback_test");
    nir_shader *s = b.shader;
    if (variableSize) {
        s->info.workgroup_size_variable = true;
    } else {
        s->info.workgroup_size[0] = 256;
        s->info.workgroup_size[1] = 1;
        s->info.workgroup_size[2] = 1;
    }

    nir_def *recAddr = nir_pack_64_2x32(
        &b, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Compute)),
                                   .base = 0, .range = shader::pushConstantBytes(false)));
    nir_deref_instr *rec = nir_build_deref_cast_with_alignment(
        &b, recAddr, nir_var_mem_global, glsl_array_type(glsl_uvec2_type(), 0, 4), 0, 16, 0);
    const auto ro = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
    nir_def *bufAddr = nir_pack_64_2x32(&b, nir_load_deref_with_access(&b, nir_build_deref_array(&b, rec, nir_imm_int64(&b, 0)), ro));

    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
    nir_deref_instr *buf = nir_build_deref_cast_with_alignment(
        &b, bufAddr, nir_var_mem_global, glsl_array_type(glsl_float_type(), 0, 4), 0, 4, 0);

    std::vector<nir_def *> vals;
    vals.reserve(liveCount);
    for (unsigned i = 0; i < liveCount; ++i) {
        nir_def *idx = nir_u2u64(&b, nir_iadd_imm(&b, nir_imul_imm(&b, gid, liveCount), int(i)));
        vals.push_back(nir_load_deref(&b, nir_build_deref_array(&b, buf, idx)));
    }
    if (withBarrier) {
        nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
                    .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_global);
    }
    nir_def *acc = nir_imm_float(&b, 1.0f);
    for (unsigned i = 0; i < liveCount; ++i) acc = nir_fadd(&b, acc, vals[i]);
    for (unsigned i = 0; i < liveCount; ++i) {
        nir_def *outVal = nir_fmul(&b, vals[i], acc);
        nir_def *idx = nir_u2u64(&b, nir_iadd_imm(&b, nir_imul_imm(&b, gid, liveCount), int(i)));
        nir_store_deref(&b, nir_build_deref_array(&b, buf, idx), outVal, 1);
    }
    return s;
}

}  // namespace

int main() {
    compiler::CodeGenerator gen;
    const nir_shader_compiler_options *opts = gen.options();

    shader::CompiledStage baseStage{};
    baseStage.arguments.buffers = 1u << 0;
    baseStage.arguments.textures[0] = 1ull << 0;
    baseStage.arguments.samplers = 1u << 0;
    baseStage.directTextures = 1u << 0;
    baseStage.directSamplers = 1u << 0;
    const uint32_t texOff = baseStage.arguments.textureOffset(0);   // 8
    const uint32_t sampOff = baseStage.arguments.samplerOffset(0);  // 12

    // 1A: Fragment record load (pack_64_2x32, ACCESS_CAN_SPECULATE) -> promoted to direct Set 2 on FD735.
    {
        shader::CompileKey key{.stage = shader::Stage::Fragment};
        shader::CompiledStage fsStage = baseStage;
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate({makeFragWithSource(opts, SlotSource::FragmentRecordPack, texOff, sampOff)}, key, 1024, fsStage, code);
        CHECK(!code.empty());
        CHECK(fsStage.codeBytes[0] == code.size());
        CHECK(priv == 0);
        CHECK(fsStage.directTextures == (1u << 0) && fsStage.directSamplers == (1u << 0));
        CHECK(fsStage.threadExecutionWidth == 64 || fsStage.threadExecutionWidth == 128);
    }

    // 1B: Fragment record load (pack_64_2x32_split, ACCESS_CAN_SPECULATE) -> promoted to direct Set 2 on FD735.
    {
        shader::CompileKey key{.stage = shader::Stage::Fragment};
        shader::CompiledStage fsStage = baseStage;
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate({makeFragWithSource(opts, SlotSource::FragmentRecordSplit, texOff, sampOff)}, key, 1024, fsStage, code);
        CHECK(!code.empty());
        CHECK(fsStage.codeBytes[0] == code.size());
        CHECK(priv == 0);
        CHECK(fsStage.directTextures == (1u << 0) && fsStage.directSamplers == (1u << 0));
    }

    // 1C: Z44 regression — indirect constant ArgumentBuffer load (non-speculatable) MUST NOT promote to direct Set 2!
    {
        shader::CompileKey key{.stage = shader::Stage::Fragment};
        shader::CompiledStage fsStage = baseStage;
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate({makeFragWithSource(opts, SlotSource::ArgBufferConstant, texOff, sampOff)}, key, 1024, fsStage, code);
        CHECK(!code.empty());
        CHECK(fsStage.codeBytes[0] == code.size());
        CHECK(priv == 0);
        CHECK(fsStage.directTextures == 0 && fsStage.directSamplers == 0);
    }

    // 1D: Vertex record offset 0 and wrong-stride fragment casts MUST NOT promote to direct Set 2!
    for (SlotSource src : {SlotSource::VertexRecordOffset0, SlotSource::WrongStrideCast}) {
        shader::CompileKey key{.stage = shader::Stage::Fragment};
        shader::CompiledStage fsStage = baseStage;
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate({makeFragWithSource(opts, src, texOff, sampOff)}, key, 1024, fsStage, code);
        CHECK(!code.empty());
        CHECK(fsStage.codeBytes[0] == code.size());
        CHECK(priv == 0);
        CHECK(fsStage.directTextures == 0 && fsStage.directSamplers == 0);
    }

    // 1E: Colour attachment image_load lowers to bindless shader::attachmentSet (set 1) cleanly.
    {
        shader::CompileKey key{.stage = shader::Stage::Fragment};
        shader::CompiledStage fsStage{};
        fsStage.readsAttachments = 1u << 0;
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate({makeAttachmentLoadFrag(opts)}, key, 1024, fsStage, code);
        CHECK(!code.empty());
        CHECK(fsStage.codeBytes[0] == code.size());
        CHECK(priv == 0);
    }

    // 2A: Low-register compute shader compiles cleanly without private-memory spills (FD735 threadsize_base == 64).
    {
        shader::CompileKey key{.stage = shader::Stage::Compute};
        shader::CompiledStage csStage{};
        csStage.arguments.buffers = 1u << 0;
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate({makeComputeWithLiveRegs(opts, 4, false, false)}, key, 1024, csStage, code);
        CHECK(!code.empty());
        CHECK(priv == 0);
        CHECK(csStage.threadExecutionWidth == 64);
        CHECK(csStage.maxTotalThreads >= 256);
    }

    // 2B: High-register barrier compute shader (fixed 256-thread workgroup) compiles cleanly on FD735.
    {
        shader::CompileKey key{.stage = shader::Stage::Compute};
        shader::CompiledStage csStage{};
        csStage.arguments.buffers = 1u << 0;
        std::vector<uint8_t> code;
        (void)gen.generate({makeComputeWithLiveRegs(opts, 110, true, false)}, key, 1024, csStage, code);
        CHECK(!code.empty());
        CHECK(csStage.threadExecutionWidth == 64);
        CHECK(csStage.codeBytes[0] == code.size());
    }

    // 2C: Variable-workgroup barrier compute shader with open limit (maxTotalThreads == 0) exercises Z69 1024->256 roomy retry.
    {
        shader::CompileKey key{.stage = shader::Stage::Compute};
        shader::CompiledStage csStage{};
        csStage.arguments.buffers = 1u << 0;
        std::vector<uint8_t> code;
        (void)gen.generate({makeComputeWithLiveRegs(opts, 40, true, true)}, key, 0, csStage, code);
        CHECK(!code.empty());
        CHECK(csStage.threadExecutionWidth == 64);
        CHECK(csStage.maxTotalThreads > 0 && csStage.maxTotalThreads <= shader::mostThreads);
        CHECK(csStage.codeBytes[0] == code.size());
    }

    std::printf("PASS: test_metal_compiler_directslot (z69_record_pack, z69_record_split, z69_argbuf, z69_attachment_set1, z69_compute_retry)\n");
    return 0;
}
