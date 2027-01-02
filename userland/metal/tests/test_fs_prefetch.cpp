// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline A735 (FD735, chipID=0x43030b00) AIR -> NIR -> IR3 compiler test verifying SP_FS_PREFETCH emission
// on direct descriptor Set 2 (shader::directPrefetchSet == 2), with 0 collisions with Set 1 (shader::attachmentSet)
// and input attachments (Set 7), plus coded-texture / dynamic-Set-0 fallback checks.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SourceMgr.h>

#include "tu_shader.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"
#include "compiler/nir/nir_builder.h"
#include "vk_alloc.h"
#include "../compiler/air.h"
#include "../compiler/machine_code.h"
#include "../compiler/translator.h"
#include "../shader_abi.h"

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            return 1;                                                                           \
        }                                                                                       \
    } while (0)

#define CHECK_VOID(cond)                                                                        \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            std::exit(1);                                                                       \
        }                                                                                       \
    } while (0)

namespace {

std::unique_ptr<llvm::Module> parseIR(llvm::LLVMContext &ctx, const char *ir) {
    llvm::SMDiagnostic err;
    auto mod = llvm::parseAssemblyString(ir, err, ctx);
    if (!mod) {
        std::fprintf(stderr, "IR parse error at line %d: %s\n", err.getLineNo(), err.getMessage().str().c_str());
        std::exit(1);
    }
    if (llvm::verifyModule(*mod, &llvm::errs())) {
        std::fprintf(stderr, "IR verification failed\n");
        std::exit(1);
    }
    return mod;
}

nir_shader *makeTexturedFs(const nir_shader_compiler_options *options, bool useDirectSet2, uint32_t texSlot, uint32_t sampSlot) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "fs_prefetch_test");
    nir_shader *s = b.shader;

    // Varying float2 UV at VARYING_SLOT_VAR0.
    nir_variable *uvVar = nir_variable_create(s, nir_var_shader_in, glsl_vec2_type(), "uv");
    uvVar->data.location = VARYING_SLOT_VAR0;
    uvVar->data.interpolation = INTERP_MODE_SMOOTH;
    nir_def *uv = nir_load_var(&b, uvVar);

    nir_def *texDef = nullptr;
    nir_def *sampDef = nullptr;
    if (useDirectSet2) {
        texDef = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, int(texSlot)),
                                           .desc_set = shader::directPrefetchSet, .access = ACCESS_CAN_SPECULATE);
        sampDef = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, int(sampSlot)),
                                            .desc_set = shader::directPrefetchSet, .access = ACCESS_CAN_SPECULATE);
    } else {
        nir_def *recAddr = nir_pack_64_2x32(&b, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, 8),
                                                                       .base = 0, .range = shader::pushConstantBytes(false)));
        nir_deref_instr *rec = nir_build_deref_cast_with_alignment(
            &b, recAddr, nir_var_mem_global, glsl_array_type(glsl_uint_type(), 0, 4), 0, 16, 0);
        auto access = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
        nir_def *dynTex = nir_load_deref_with_access(&b, nir_build_deref_array(&b, rec, nir_imm_int64(&b, 0)), access);
        nir_def *dynSamp = nir_load_deref_with_access(&b, nir_build_deref_array(&b, rec, nir_imm_int64(&b, 1)), access);
        texDef = nir_bindless_resource_ir3(&b, 32, dynTex, .desc_set = 0, .access = ACCESS_CAN_SPECULATE);
        sampDef = nir_bindless_resource_ir3(&b, 32, dynSamp, .desc_set = 0, .access = ACCESS_CAN_SPECULATE);
    }

    nir_tex_instr *tex = nir_tex_instr_create(s, 3);
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->dest_type = nir_type_float32;
    tex->op = nir_texop_tex;
    tex->coord_components = 2;
    tex->src[0] = {nir_src_for_ssa(uv), nir_tex_src_coord};
    tex->src[1] = {nir_src_for_ssa(texDef), nir_tex_src_texture_handle};
    tex->src[2] = {nir_src_for_ssa(sampDef), nir_tex_src_sampler_handle};
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);

    nir_variable *outVar = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "color");
    outVar->data.location = FRAG_RESULT_DATA0;
    nir_store_var(&b, outVar, &tex->def, 0xf);

    return s;
}

const struct ir3_shader_variant *compileFs(tu_compiler *compiler, nir_shader *fs, tu_shader **outShader) {
    nir_shader *nir[MESA_SHADER_STAGES]{};
    tu_shader_key keys[MESA_SHADER_STAGES]{};
    nir[MESA_SHADER_FRAGMENT] = fs;
    keys[MESA_SHADER_FRAGMENT].dynamic_renderpass = true;
    keys[MESA_SHADER_FRAGMENT].read_only_input_attachments = uint16_t(~BITFIELD_MASK(TU_DYN_INPUT_ATT_OFFSET + MAX_RTS));
    tu_shader_key_subgroup_size(&keys[MESA_SHADER_FRAGMENT], false, false, nullptr, compiler);
    const unsigned width = compiler->ir3->info->threadsize_base * (keys[MESA_SHADER_FRAGMENT].real_wavesize == IR3_DOUBLE_ONLY ? 2 : 1);
    fs->info.api_subgroup_size = fs->info.min_subgroup_size = fs->info.max_subgroup_size = width;
    tu_preprocess_nir(compiler, fs, &keys[MESA_SHADER_FRAGMENT]);

    tu_pipeline_layout layout{};
    layout.push_constant_size = shader::pushConstantBytes(false);
    tu_shader *compiled[MESA_SHADER_STAGES]{};
    VkPipelineCreationFeedback feedback[MESA_SHADER_STAGES]{};
    const VkResult res = tu_compile_nir(compiler, nir, keys, &layout, nullptr, false, compiled, nullptr, feedback);
    CHECK_VOID(res == VK_SUCCESS);
    CHECK_VOID(compiled[MESA_SHADER_FRAGMENT] != nullptr);
    *outShader = compiled[MESA_SHADER_FRAGMENT];
    return (*outShader)->variant;
}

// Real Metal AIR fragment shader sampling texture(0) + sampler(0) at varying UV.
constexpr const char *kAirFragTextured = R"IR(
declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float)

define <4 x float> @fs_main(<2 x float> %uv, ptr addrspace(1) %tex0, ptr addrspace(2) %samp0) {
entry:
  %c = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0)
  ret <4 x float> %c
}

!air.fragment = !{!0}
!0 = !{ptr @fs_main, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5, !6}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float>"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler"}
)IR";

// Real Metal AIR fragment shader sampling texture(0) + sampler(0) AND reading colour input attachment 0.
constexpr const char *kAirFragTexturedWithInputAtt = R"IR(
declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float)

define <4 x float> @fs_blend(<2 x float> %uv, ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, <4 x float> %dst) {
entry:
  %c = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0)
  %out = fadd <4 x float> %c, %dst
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @fs_blend, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5, !6, !7}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float>"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler"}
!7 = !{i32 3, !"air.render_target", i32 0, !"air.arg_type_name", !"float4"}
)IR";

}  // namespace

int main() {
    static_assert(shader::attachmentSet == 1);
    static_assert(shader::directPrefetchSet == 2);
    static_assert(shader::directPrefetchSet != shader::attachmentSet);
    static_assert(shader::directTextureCount == 8);
    static_assert(shader::directDescriptorCount == 16);
    static_assert(shader::directDescriptorBytes == 1024);

    fd_dev_id id{};
    id.chip_id = shader::chipID;  // 0x43030b00 (Adreno 735 / FD735)
    struct fd_dev_info info = fd_dev_info(&id);
    CHECK(info.props.has_fs_tex_prefetch);
    CHECK(shader::directPrefetchSet < info.props.max_sets - 1);

    tu_compiler_options options{};
    options.no_multi_pos = true;
    tu_compiler compiler{};
    const VkResult initRes = tu_compiler_init(
        &compiler, &id, &info, &options, info.props.max_sets - 1,
        info.props.supports_double_threadsize, shader::ucheTrapBase, vk_default_allocator());
    CHECK(initRes == VK_SUCCESS);
    const nir_shader_compiler_options *nirOpts = ir3_get_compiler_options(compiler.ir3);

    // Case 1: Dynamic Set 0 arg-record slot -> 0 prefetches (baseline without Set 2).
    {
        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, makeTexturedFs(nirOpts, false, 0, 0), &sh);
        CHECK(v->num_sampler_prefetch == 0);
        tu_shader_free(sh, compiler.alloc);
    }

    // Case 2: Constant Set 2 direct descriptor slot (texture(0)=0, sampler(0)=4) -> SP_FS_PREFETCH emitted on Set 2!
    {
        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, makeTexturedFs(nirOpts, true, 0, shader::directSamplerBase + 0), &sh);
        CHECK(v->num_sampler_prefetch == 1);
        const auto &p = v->sampler_prefetch[0];
        CHECK(p.bindless);
        CHECK(p.tex_id == shader::directPrefetchSet && p.samp_id == shader::directPrefetchSet);
        CHECK(p.tex_bindless_id == 0 && p.samp_bindless_id == shader::directSamplerBase);
        tu_shader_free(sh, compiler.alloc);
    }

    // Case 3: Constant Set 2 direct descriptor slot with constexpr sampler (texture(2)=2, constSampler[1]=9).
    {
        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, makeTexturedFs(nirOpts, true, 2, shader::directConstSamplerBase + 1), &sh);
        CHECK(v->num_sampler_prefetch == 1);
        const auto &p = v->sampler_prefetch[0];
        CHECK(p.bindless);
        CHECK(p.tex_id == shader::directPrefetchSet && p.samp_id == shader::directPrefetchSet);
        CHECK(p.tex_bindless_id == 2 && p.samp_bindless_id == shader::directConstSamplerBase + 1);
        tu_shader_free(sh, compiler.alloc);
    }

    // Case 4: Real AIR -> Translator -> promoteDescriptors (Set 2) -> FD735 IR3 -> SP_FS_PREFETCH emitted!
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirFragTextured);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(tr.stages.size() == 1);
        CHECK(tr.stage.directTextures == (1u << 0));
        CHECK(tr.stage.directSamplers == (1u << 0));

        uint8_t usedTex = 0, usedSamp = 0;
        compiler::promoteDescriptors(tr.stages[0], tr.stage, true, usedTex, usedSamp);
        CHECK(usedTex == (1u << 0));
        CHECK(usedSamp == (1u << 0));

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh);
        CHECK(v->num_sampler_prefetch == 1);
        const auto &p = v->sampler_prefetch[0];
        CHECK(p.bindless);
        CHECK(p.tex_id == shader::directPrefetchSet && p.samp_id == shader::directPrefetchSet);
        CHECK(p.tex_bindless_id == 0 && p.samp_bindless_id == shader::directSamplerBase);
        tu_shader_free(sh, compiler.alloc);

        // Also run full CodeGenerator::generate end-to-end.
        auto mod2 = parseIR(ctx, kAirFragTextured);
        const compiler::EntryPoint entry2 = compiler::readEntryPoint(*mod2);
        compiler::CodeGenerator gen;
        auto tr2 = compiler::Translator(entry2, *mod2, key, gen.options()).run();
        std::vector<uint8_t> code;
        gen.generate(std::move(tr2.stages), key, 0, tr2.stage, code);
        CHECK(!code.empty());
        CHECK(tr2.stage.directTextures == (1u << 0));
        CHECK(tr2.stage.directSamplers == (1u << 0));
    }

    // Case 5: Real AIR combining texture(0)+sampler(0) AND input attachment render_target(0):
    // SP_FS_PREFETCH fires on Set 2 with 0 collisions with Set 1 (attachmentSet) or dynamic input attachment Set 7.
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirFragTexturedWithInputAtt);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(tr.stages.size() == 1);
        CHECK(tr.stage.readsAttachments == (1u << 0));
        CHECK(tr.stage.directTextures == (1u << 0));
        CHECK(tr.stage.directSamplers == (1u << 0));

        uint8_t usedTex = 0, usedSamp = 0;
        compiler::promoteDescriptors(tr.stages[0], tr.stage, true, usedTex, usedSamp);
        CHECK(usedTex == (1u << 0));
        CHECK(usedSamp == (1u << 0));

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh);
        CHECK(v->num_sampler_prefetch == 1);
        const auto &p = v->sampler_prefetch[0];
        CHECK(p.bindless);
        CHECK(p.tex_id == shader::directPrefetchSet && p.samp_id == shader::directPrefetchSet);
        CHECK(p.tex_bindless_id == 0 && p.samp_bindless_id == shader::directSamplerBase);
        tu_shader_free(sh, compiler.alloc);
    }

    // Case 6: Coded texture (YUV/BGR10_XR) skips direct Set 2 promotion -> directTextures == 0, 0 prefetches.
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirFragTextured);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment, .codedTextures = 1ull << 0};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(tr.stage.directTextures == 0);
        uint8_t usedTex = 0, usedSamp = 0;
        compiler::promoteDescriptors(tr.stages[0], tr.stage, true, usedTex, usedSamp);
        CHECK(usedTex == 0 && usedSamp == 0);
        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh);
        CHECK(v->num_sampler_prefetch == 0);
        tu_shader_free(sh, compiler.alloc);
    }

    tu_compiler_finish(&compiler);
    std::printf("PASS: test_fs_prefetch (FD735 dynamic=0, set2_tex0_samp0=1, set2_tex2_const1=1, air_e2e_set2=1, air_input_att_set2=1, coded_skip=0)\n");
    return 0;
}
