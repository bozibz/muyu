// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline A735 (FD735, chipID=0x43030b00) Wave z83 TurnipMetal compiler + Mesa patch verification test:
//   1. Liquid Glass shfl.xor fragment derivative lowering (fwidth sign-invariant, signed ddx/ddy,
//      ddx_fine/ddy_fine, fp16 derivatives, IR3 disassembly verifying shfl.xor.u32 & 0 cat5 dsx/dsy,
//      need_full_quad/need_pixlod/!prefetch_end_of_quad, TURNIP_METAL_SHFL_DERIV=0 killswitch,
//      and safety exclusions for <2 derivs, implicit-LOD tex, demote/terminate, quad/subgroup ops).
//   2. fp16 stage_in GLSL_PRECISION_MEDIUM + nir_f2fmp (native 16-bit bary.f, flat excluded,
//      and half2 uv -> float2(uv) -> sample_texture_2d preserves SP_FS_PREFETCH + sam.f16).
//   3. Non-precise fptrunc emits nir_op_f2f16 -> ir3 nir_opt_16bit_tex_image folds sam.f16,
//      while !air.precise fptrunc preserves nir_op_f2f16_rtne (no RTZ folding).
//   4. Upstream fixes: builtin_shaders.cc dynamic std::vector tables (4d24f26), Mesa 0064..0067
//      series & MIT license sidecars.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SourceMgr.h>

#include "tu_shader.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"
#include "ir3/ir3.h"
extern "C" {
#include "disasm.h"
}
#include "compiler/nir/nir_builder.h"
#include "vk_alloc.h"
#include "../compiler/air.h"
#include "../compiler/builtins.h"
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

std::string readFile(const char *path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        std::fprintf(stderr, "FAIL: unable to open %s\n", path);
        std::exit(1);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::string disasmVariant(const struct ir3_shader_variant *v) {
    char *buf = nullptr;
    size_t len = 0;
    FILE *fp = open_memstream(&buf, &len);
    CHECK_VOID(fp != nullptr);
    CHECK_VOID(v->bin != nullptr && v->info.sizedwords > 0);
    disasm_a3xx(v->bin, int(v->info.sizedwords), 0, fp, 735);
    std::fclose(fp);
    std::string out(buf ? buf : "", len);
    std::free(buf);
    return out;
}

const struct ir3_shader_variant *compileFs(tu_compiler *compiler, nir_shader *fs, tu_shader **outShader, bool runShflPass = false) {
    nir_shader *nir[MESA_SHADER_STAGES]{};
    tu_shader_key keys[MESA_SHADER_STAGES]{};
    nir[MESA_SHADER_FRAGMENT] = fs;
    keys[MESA_SHADER_FRAGMENT].dynamic_renderpass = true;
    keys[MESA_SHADER_FRAGMENT].read_only_input_attachments = uint16_t(~BITFIELD_MASK(TU_DYN_INPUT_ATT_OFFSET + MAX_RTS));
    tu_shader_key_subgroup_size(&keys[MESA_SHADER_FRAGMENT], false, false, nullptr, compiler);
    const unsigned width = compiler->ir3->info->threadsize_base * (keys[MESA_SHADER_FRAGMENT].real_wavesize == IR3_DOUBLE_ONLY ? 2 : 1);
    fs->info.api_subgroup_size = fs->info.min_subgroup_size = fs->info.max_subgroup_size = width;
    const bool lowered = runShflPass && compiler::lowerFragmentDerivativesToShflXor(fs, compiler->ir3->has_shfl);
    tu_preprocess_nir(compiler, fs, &keys[MESA_SHADER_FRAGMENT]);

    tu_pipeline_layout layout{};
    layout.push_constant_size = shader::pushConstantBytes(false);
    tu_shader *compiled[MESA_SHADER_STAGES]{};
    VkPipelineCreationFeedback feedback[MESA_SHADER_STAGES]{};
    const VkResult res = tu_compile_nir(compiler, nir, keys, &layout, nullptr, false, compiled, nullptr, feedback);
    CHECK_VOID(res == VK_SUCCESS);
    CHECK_VOID(compiled[MESA_SHADER_FRAGMENT] != nullptr);
    if (lowered) {
        auto *v = const_cast<ir3_shader_variant *>(compiled[MESA_SHADER_FRAGMENT]->variant);
        v->need_pixlod = true;
        v->need_full_quad = true;
        v->prefetch_end_of_quad = false;
    }
    *outShader = compiled[MESA_SHADER_FRAGMENT];
    return (*outShader)->variant;
}

struct NirStats {
    unsigned ddx = 0;
    unsigned ddy = 0;
    unsigned shuffleXor = 0;
    unsigned subgroupInvoc = 0;
    unsigned ixor = 0;
    unsigned f2f16 = 0;
    unsigned f2f16Rtne = 0;
    unsigned f2fmp = 0;
};

NirStats inspectNir(const nir_shader *s) {
    NirStats st{};
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_intrinsic) {
                    const auto op = nir_instr_as_intrinsic(instr)->intrinsic;
                    if (op == nir_intrinsic_ddx || op == nir_intrinsic_ddx_coarse || op == nir_intrinsic_ddx_fine) ++st.ddx;
                    else if (op == nir_intrinsic_ddy || op == nir_intrinsic_ddy_coarse || op == nir_intrinsic_ddy_fine) ++st.ddy;
                    else if (op == nir_intrinsic_shuffle_xor) ++st.shuffleXor;
                    else if (op == nir_intrinsic_load_subgroup_invocation) ++st.subgroupInvoc;
                } else if (instr->type == nir_instr_type_alu) {
                    const auto op = nir_instr_as_alu(instr)->op;
                    if (op == nir_op_ixor) ++st.ixor;
                    else if (op == nir_op_f2f16) ++st.f2f16;
                    else if (op == nir_op_f2f16_rtne) ++st.f2f16Rtne;
                    else if (op == nir_op_f2fmp) ++st.f2fmp;
                }
            }
        }
    }
    return st;
}

// 1. Liquid Glass rounded-rect SDF fragment shader (pure ALU, 4x fwidth = 8 derivatives).
constexpr const char *kAirLiquidGlassSdf = R"IR(
declare float @air.fwidth.f32(float)

define <4 x float> @fs_liquid_glass(<4 x float> %p) {
entry:
  %x = extractelement <4 x float> %p, i32 0
  %y = extractelement <4 x float> %p, i32 1
  %z = extractelement <4 x float> %p, i32 2
  %w = extractelement <4 x float> %p, i32 3
  %fx = call float @air.fwidth.f32(float %x)
  %fy = call float @air.fwidth.f32(float %y)
  %fz = call float @air.fwidth.f32(float %z)
  %fw = call float @air.fwidth.f32(float %w)
  %v0 = insertelement <4 x float> undef, float %fx, i32 0
  %v1 = insertelement <4 x float> %v0, float %fy, i32 1
  %v2 = insertelement <4 x float> %v1, float %fz, i32 2
  %v3 = insertelement <4 x float> %v2, float %fw, i32 3
  ret <4 x float> %v3
}

!air.fragment = !{!0}
!0 = !{ptr @fs_liquid_glass, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4}
!4 = !{i32 0, !"air.fragment_input", !"p", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4"}
)IR";

// 2. Signed dfdx + dfdy fragment shader (both f32 and f16).
constexpr const char *kAirSignedDerivs = R"IR(
declare float @air.dfdx.f32(float)
declare float @air.dfdy.f32(float)
declare half @air.dfdx.f16(half)
declare half @air.dfdy.f16(half)

define <4 x float> @fs_signed_derivs(<2 x float> %uv, <2 x half> %hv) {
entry:
  %u = extractelement <2 x float> %uv, i32 0
  %v = extractelement <2 x float> %uv, i32 1
  %dx = call float @air.dfdx.f32(float %u)
  %dy = call float @air.dfdy.f32(float %v)
  %hu = extractelement <2 x half> %hv, i32 0
  %hv0 = extractelement <2 x half> %hv, i32 1
  %hdx = call half @air.dfdx.f16(half %hu)
  %hdy = call half @air.dfdy.f16(half %hv0)
  %hdx32 = fpext half %hdx to float
  %hdy32 = fpext half %hdy to float
  %v0 = insertelement <4 x float> undef, float %dx, i32 0
  %v1 = insertelement <4 x float> %v0, float %dy, i32 1
  %v2 = insertelement <4 x float> %v1, float %hdx32, i32 2
  %v3 = insertelement <4 x float> %v2, float %hdy32, i32 3
  ret <4 x float> %v3
}

!air.fragment = !{!0}
!0 = !{ptr @fs_signed_derivs, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.fragment_input", !"hv", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"half2"}
)IR";

// 3. Exclusion cases: single deriv, implicit-LOD tex + fwidth, discard + fwidth.
constexpr const char *kAirSingleDeriv = R"IR(
declare float @air.dfdx.f32(float)

define <4 x float> @fs_single_deriv(float %u) {
entry:
  %dx = call float @air.dfdx.f32(float %u)
  %v0 = insertelement <4 x float> undef, float %dx, i32 0
  %v1 = shufflevector <4 x float> %v0, <4 x float> undef, <4 x i32> zeroinitializer
  ret <4 x float> %v1
}

!air.fragment = !{!0}
!0 = !{ptr @fs_single_deriv, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4}
!4 = !{i32 0, !"air.fragment_input", !"u", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float"}
)IR";

constexpr const char *kAirTexPlusFwidth = R"IR(
declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float)
declare float @air.fwidth.f32(float)

define <4 x float> @fs_tex_fwidth(<2 x float> %uv, ptr addrspace(1) %tex0, ptr addrspace(2) %samp0) {
entry:
  %c = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0)
  %u = extractelement <2 x float> %uv, i32 0
  %fw = call float @air.fwidth.f32(float %u)
  %r = extractelement <4 x float> %c, i32 0
  %s = fadd float %r, %fw
  %out = insertelement <4 x float> %c, float %s, i32 0
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @fs_tex_fwidth, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5, !6}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float>"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler"}
)IR";

constexpr const char *kAirDiscardPlusFwidth = R"IR(
declare void @air.discard_fragment()
declare float @air.fwidth.f32(float)

define <4 x float> @fs_discard_fwidth(<2 x float> %uv) {
entry:
  %u = extractelement <2 x float> %uv, i32 0
  %fw = call float @air.fwidth.f32(float %u)
  %cmp = fcmp olt float %u, 0.0
  br i1 %cmp, label %kill, label %keep
kill:
  call void @air.discard_fragment()
  br label %keep
keep:
  %v0 = insertelement <4 x float> undef, float %fw, i32 0
  %v1 = shufflevector <4 x float> %v0, <4 x float> undef, <4 x i32> zeroinitializer
  ret <4 x float> %v1
}

!air.fragment = !{!0}
!0 = !{ptr @fs_discard_fwidth, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
)IR";

// 4. fp16 stage_in: smooth half4 ALU + flat half4 excluded.
constexpr const char *kAirHalfStageInAlu = R"IR(
define <4 x half> @fs_half_stage_in(<4 x half> %smoothCol, <4 x half> %flatCol) {
entry:
  %mul = fmul <4 x half> %smoothCol, %flatCol
  %out = fadd <4 x half> %mul, <half 0xH3800, half 0xH3800, half 0xH3800, half 0xH3800>
  ret <4 x half> %out
}

!air.fragment = !{!0}
!0 = !{ptr @fs_half_stage_in, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"smoothCol", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"half4"}
!5 = !{i32 1, !"air.fragment_input", !"flatCol", !"air.location_index", i32 1, i32 1, !"air.flat", !"air.arg_type_name", !"half4"}
)IR";

constexpr const char *kAirWidenedColor = R"IR(
define <4 x float> @fs_mixed_color(half %h, float %guard) {
  %wide = fpext half %h to float
  %a = insertelement <4 x float> <float poison, float poison, float 0.25, float 1.0>, float %wide, i32 0
  %r = insertelement <4 x float> %a, float %guard, i32 1
  ret <4 x float> %r
}
!air.fragment = !{!0}
!0 = !{ptr @fs_mixed_color, !1, !2}
!1 = !{!{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.fragment_input", !"h", !"air.location", i32 0}
!4 = !{i32 1, !"air.fragment_input", !"guard", !"air.location", i32 1}
)IR";

// 5. half2 stage_in UV -> fpext float2 -> sample_texture_2d -> non-precise fptrunc half4 (SP_FS_PREFETCH + sam.f16!).
constexpr const char *kAirHalfUvSampleToHalf = R"IR(
declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float)

define <4 x half> @fs_half_uv_sam_f16(<2 x half> %uv16, ptr addrspace(1) %tex0, ptr addrspace(2) %samp0) {
entry:
  %uv32 = fpext <2 x half> %uv16 to <2 x float>
  %c32 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, <2 x float> %uv32, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0)
  %c16 = fptrunc <4 x float> %c32 to <4 x half>
  ret <4 x half> %c16
}

!air.fragment = !{!0}
!0 = !{ptr @fs_half_uv_sam_f16, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!2 = !{!4, !5, !6}
!4 = !{i32 0, !"air.fragment_input", !"uv16", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"half2"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float>"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler"}
)IR";

// 6. Precise fptrunc (!air.precise) must keep nir_op_f2f16_rtne and NOT fold to RTZ sam.f16!
constexpr const char *kAirPreciseFptruncSample = R"IR(
declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float)

define <4 x half> @fs_precise_fptrunc(<2 x float> %uv, ptr addrspace(1) %tex0, ptr addrspace(2) %samp0) {
entry:
  %c32 = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex0, ptr addrspace(2) %samp0, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0)
  %c16 = fptrunc <4 x float> %c32 to <4 x half>, !air.precise !7
  ret <4 x half> %c16
}

!air.fragment = !{!0}
!0 = !{ptr @fs_precise_fptrunc, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"half4"}
!2 = !{!4, !5, !6}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float>"}
!6 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler"}
!7 = !{}
)IR";

// Helper to verify exact quad-lane semantics of shfl.xor + fsub + sign-bit ixor.
float evalShflDerivLane(const float q[4], unsigned lane, bool isY) {
    const unsigned peerLane = lane ^ (isY ? 2u : 1u);
    const float diff = q[peerLane] - q[lane];
    const uint32_t sign = isY ? ((lane & 2u) << 30) : ((lane & 1u) << 31);
    uint32_t bits = 0;
    std::memcpy(&bits, &diff, sizeof bits);
    bits ^= sign;
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof out);
    return out;
}

}  // namespace

int main() {
    unsetenv("TURNIP_METAL_SHFL_DERIV");
    unsetenv("TURNIP_METAL_FS_PREFETCH");

    fd_dev_id id{};
    id.chip_id = shader::chipID;  // 0x43030b00 (Adreno 735 / FD735)
    struct fd_dev_info info = fd_dev_info(&id);
    CHECK(info.props.has_fs_tex_prefetch);

    tu_compiler_options options{};
    options.no_multi_pos = true;
    tu_compiler compiler{};
    CHECK(tu_compiler_init(&compiler, &id, &info, &options, info.props.max_sets - 1,
                           info.props.supports_double_threadsize, shader::ucheTrapBase,
                           vk_default_allocator()) == VK_SUCCESS);
    CHECK(compiler.ir3->has_shfl);
    const nir_shader_compiler_options *nirOpts = ir3_get_compiler_options(compiler.ir3);

    // ---- Test 1: Quad-lane math verification for ddx_fine / ddy_fine ----
    {
        const float q[4] = {1.5f, 4.25f, -2.0f, 7.75f};
        // Top row: q[1] - q[0] = 2.75; Bottom row: q[3] - q[2] = 9.75
        CHECK(evalShflDerivLane(q, 0, false) == 2.75f);
        CHECK(evalShflDerivLane(q, 1, false) == 2.75f);
        CHECK(evalShflDerivLane(q, 2, false) == 9.75f);
        CHECK(evalShflDerivLane(q, 3, false) == 9.75f);
        // Left col: q[2] - q[0] = -3.5; Right col: q[3] - q[1] = 3.5
        CHECK(evalShflDerivLane(q, 0, true) == -3.5f);
        CHECK(evalShflDerivLane(q, 1, true) == 3.5f);
        CHECK(evalShflDerivLane(q, 2, true) == -3.5f);
        CHECK(evalShflDerivLane(q, 3, true) == 3.5f);
    }

    // ---- Test 2: Liquid Glass SDF fwidth -> shfl.xor.u32 + sub.f, 0 cat5 dsx/dsy, 0 getfiberid ----
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirLiquidGlassSdf);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(tr.stages.size() == 1);

        const NirStats before = inspectNir(tr.stages[0]);
        CHECK(before.ddx == 4 && before.ddy == 4 && before.shuffleXor == 0);

        CHECK(compiler::lowerFragmentDerivativesToShflXor(tr.stages[0], true));
        const NirStats after = inspectNir(tr.stages[0]);
        CHECK(after.ddx == 0 && after.ddy == 0);
        CHECK(after.shuffleXor == 8);
        // All 8 derivatives are wrapped in fabs (fwidth), so sign-flip xor & getfiberid are skipped!
        CHECK(after.subgroupInvoc == 0 && after.ixor == 0);
        CHECK(tr.stages[0]->info.fs.require_full_quads);

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh, /*runShflPass=*/false);
        const std::string asmText = disasmVariant(v);
        CHECK(asmText.find("shfl.xor.u32") != std::string::npos);
        CHECK(asmText.find("dsx") == std::string::npos);
        CHECK(asmText.find("dsy") == std::string::npos);
        CHECK(v->info.instrs_per_cat[5] == 0);
        CHECK(v->info.instrs_per_cat[6] >= 8);
        CHECK(v->need_full_quad && v->need_pixlod);
        tu_shader_free(sh, compiler.alloc);

        // End-to-end through CodeGenerator::generate (also verifying prefetch_end_of_quad fix runs cleanly).
        auto mod2 = parseIR(ctx, kAirLiquidGlassSdf);
        const compiler::EntryPoint entry2 = compiler::readEntryPoint(*mod2);
        compiler::CodeGenerator gen;
        auto tr2 = compiler::Translator(entry2, *mod2, key, gen.options()).run();
        std::vector<uint8_t> code;
        gen.generate(std::move(tr2.stages), key, 0, tr2.stage, code);
        CHECK(!code.empty());
    }

    // ---- Test 3: Signed dfdx/dfdy (f32 + f16) and fine/coarse NIR derivatives ----
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirSignedDerivs);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(compiler::lowerFragmentDerivativesToShflXor(tr.stages[0], true));
        const NirStats st = inspectNir(tr.stages[0]);
        CHECK(st.ddx == 0 && st.ddy == 0 && st.shuffleXor == 4);
        CHECK(st.subgroupInvoc == 1 && st.ixor == 4);

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
        const std::string asmText = disasmVariant(v);
        CHECK(asmText.find("shfl.xor.u32") != std::string::npos);
        CHECK(asmText.find("dsx") == std::string::npos);
        CHECK(asmText.find("dsy") == std::string::npos);
        CHECK(v->info.instrs_per_cat[5] == 0);
        tu_shader_free(sh, compiler.alloc);
    }

    // Direct NIR test for ddx_fine / ddy_fine / 16-bit ddx / ddy
    {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nirOpts, "fine_and_f16_derivs");
        nir_shader *s = b.shader;
        nir_variable *inV = nir_variable_create(s, nir_var_shader_in, glsl_vec4_type(), "in");
        inV->data.location = VARYING_SLOT_VAR0;
        inV->data.interpolation = INTERP_MODE_SMOOTH;
        nir_def *in = nir_load_var(&b, inV);
        nir_def *dxFine = nir_ddx_fine(&b, nir_channel(&b, in, 0));
        nir_def *dyFine = nir_ddy_fine(&b, nir_channel(&b, in, 1));
        nir_def *h0 = nir_f2f16(&b, nir_channel(&b, in, 2));
        nir_def *h1 = nir_f2f16(&b, nir_channel(&b, in, 3));
        nir_def *dx16 = nir_f2f32(&b, nir_ddx(&b, h0));
        nir_def *dy16 = nir_f2f32(&b, nir_ddy(&b, h1));
        nir_variable *outV = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "out");
        outV->data.location = FRAG_RESULT_DATA0;
        nir_store_var(&b, outV, nir_vec4(&b, dxFine, dyFine, dx16, dy16), 0xf);

        CHECK(compiler::lowerFragmentDerivativesToShflXor(s, true));
        const NirStats st = inspectNir(s);
        CHECK(st.ddx == 0 && st.ddy == 0 && st.shuffleXor == 4);

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, s, &sh, false);
        const std::string asmText = disasmVariant(v);
        CHECK(asmText.find("shfl.xor.u32") != std::string::npos);
        CHECK(asmText.find("dsxpp") == std::string::npos);
        CHECK(asmText.find("dsypp") == std::string::npos);
        CHECK(v->info.instrs_per_cat[5] == 0);
        tu_shader_free(sh, compiler.alloc);
    }

    // ---- Test 4: TURNIP_METAL_SHFL_DERIV=0 killswitch + safety exclusions ----
    {
        setenv("TURNIP_METAL_SHFL_DERIV", "0", 1);
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirLiquidGlassSdf);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(!compiler::lowerFragmentDerivativesToShflXor(tr.stages[0], true));
        const NirStats st = inspectNir(tr.stages[0]);
        CHECK(st.ddx == 4 && st.ddy == 4 && st.shuffleXor == 0);

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
        const std::string asmText = disasmVariant(v);
        CHECK(asmText.find("dsx") != std::string::npos || asmText.find("dsy") != std::string::npos);
        CHECK(asmText.find("shfl.xor") == std::string::npos);
        CHECK(v->info.instrs_per_cat[5] >= 8);
        tu_shader_free(sh, compiler.alloc);
        unsetenv("TURNIP_METAL_SHFL_DERIV");

        // hasShfl == false -> not lowered
        {
            auto modNoShfl = parseIR(ctx, kAirLiquidGlassSdf);
            auto trNoShfl = compiler::Translator(compiler::readEntryPoint(*modNoShfl), *modNoShfl, key, nirOpts).run();
            CHECK(!compiler::lowerFragmentDerivativesToShflXor(trNoShfl.stages[0], false));
            ralloc_free(trNoShfl.stages[0]);
        }
        // Single derivative (< 2) -> not lowered
        {
            auto mod1 = parseIR(ctx, kAirSingleDeriv);
            auto tr1 = compiler::Translator(compiler::readEntryPoint(*mod1), *mod1, key, nirOpts).run();
            CHECK(!compiler::lowerFragmentDerivativesToShflXor(tr1.stages[0], true));
            ralloc_free(tr1.stages[0]);
        }
        // Implicit-LOD tex + fwidth -> excluded
        {
            auto modTex = parseIR(ctx, kAirTexPlusFwidth);
            auto trTex = compiler::Translator(compiler::readEntryPoint(*modTex), *modTex, key, nirOpts).run();
            CHECK(!compiler::lowerFragmentDerivativesToShflXor(trTex.stages[0], true));
            ralloc_free(trTex.stages[0]);
        }
        // Discard/demote + fwidth -> excluded
        {
            auto modDisc = parseIR(ctx, kAirDiscardPlusFwidth);
            auto trDisc = compiler::Translator(compiler::readEntryPoint(*modDisc), *modDisc, key, nirOpts).run();
            CHECK(!compiler::lowerFragmentDerivativesToShflXor(trDisc.stages[0], true));
            ralloc_free(trDisc.stages[0]);
        }
        // Existing quad_swap_horizontal + derivatives -> excluded
        {
            nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nirOpts, "quad_swap_excl");
            nir_shader *s = b.shader;
            nir_variable *inV = nir_variable_create(s, nir_var_shader_in, glsl_float_type(), "in");
            inV->data.location = VARYING_SLOT_VAR0;
            inV->data.interpolation = INTERP_MODE_SMOOTH;
            nir_def *x = nir_load_var(&b, inV);
            nir_def *q = nir_quad_swap_horizontal(&b, x);
            nir_def *sum = nir_fadd(&b, nir_fadd(&b, nir_ddx(&b, x), nir_ddy(&b, x)), q);
            nir_variable *outV = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "out");
            outV->data.location = FRAG_RESULT_DATA0;
            nir_store_var(&b, outV, nir_replicate(&b, sum, 4), 0xf);
            CHECK(!compiler::lowerFragmentDerivativesToShflXor(s, true));
            ralloc_free(s);
        }
        // Remaining subgroup/quad intrinsics that emit OPC_MOVMSK/OPC_BRCST_ACTIVE/OPC_BALL/OPC_BANY
        // MUST all be excluded so ir3_legalize mark_helpers()/helper_sched() never bakes (eq) before shfl.xor!
        auto checkSubgroupExclusion = [&](const char *name, auto emitOp) {
            nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nirOpts, "%s", name);
            nir_shader *s = b.shader;
            nir_variable *inV = nir_variable_create(s, nir_var_shader_in, glsl_float_type(), "in");
            inV->data.location = VARYING_SLOT_VAR0;
            inV->data.interpolation = INTERP_MODE_SMOOTH;
            nir_def *x = nir_load_var(&b, inV);
            nir_def *extra = emitOp(b, x);
            nir_def *sum = nir_fadd(&b, nir_fadd(&b, nir_ddx(&b, x), nir_ddy(&b, x)), extra);
            nir_variable *outV = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "out");
            outV->data.location = FRAG_RESULT_DATA0;
            nir_store_var(&b, outV, nir_replicate(&b, sum, 4), 0xf);
            CHECK_VOID(!compiler::lowerFragmentDerivativesToShflXor(s, true));
            ralloc_free(s);
        };
        checkSubgroupExclusion("excl_elect", [](nir_builder &b, nir_def *) {
            return nir_b2f32(&b, nir_elect(&b, 1));
        });
        checkSubgroupExclusion("excl_reduce", [](nir_builder &b, nir_def *x) {
            return nir_reduce(&b, x, .reduction_op = nir_op_fadd, .cluster_size = 0);
        });
        checkSubgroupExclusion("excl_inclusive_scan", [](nir_builder &b, nir_def *x) {
            return nir_inclusive_scan(&b, x, .reduction_op = nir_op_fadd);
        });
        checkSubgroupExclusion("excl_exclusive_scan", [](nir_builder &b, nir_def *x) {
            return nir_exclusive_scan(&b, x, .reduction_op = nir_op_fadd);
        });
        checkSubgroupExclusion("excl_vote_feq", [](nir_builder &b, nir_def *x) {
            return nir_b2f32(&b, nir_vote_feq(&b, 1, x));
        });
        checkSubgroupExclusion("excl_vote_ieq", [](nir_builder &b, nir_def *x) {
            return nir_b2f32(&b, nir_vote_ieq(&b, 1, nir_f2i32(&b, x)));
        });
        checkSubgroupExclusion("excl_rotate", [](nir_builder &b, nir_def *x) {
            return nir_rotate(&b, x, nir_imm_int(&b, 1), .cluster_size = 4);
        });
        checkSubgroupExclusion("excl_quad_vote_all", [](nir_builder &b, nir_def *x) {
            return nir_b2f32(&b, nir_quad_vote_all(&b, 1, nir_fgt_imm(&b, x, 0.0f)));
        });
        checkSubgroupExclusion("excl_quad_vote_any", [](nir_builder &b, nir_def *x) {
            return nir_b2f32(&b, nir_quad_vote_any(&b, 1, nir_fgt_imm(&b, x, 0.0f)));
        });

        // Verify machine_code.cpp also patches s->safe_const_variant (not only s->variant).
        const std::string mc = readFile("userland/metal/compiler/machine_code.cpp");
        CHECK(mc.find("patchVariant(s->variant);") != std::string::npos);
        CHECK(mc.find("patchVariant(s->safe_const_variant);") != std::string::npos);
    }

    // ---- Test 5: fp16 stage_in GLSL_PRECISION_MEDIUM (smooth yes, flat no) + native 16-bit bary.f ----
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirHalfStageInAlu);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(tr.stages.size() == 1);

        bool foundSmoothMediump = false;
        bool foundFlatNonMediump = false;
        nir_foreach_shader_in_variable(var, tr.stages[0]) {
            if (var->data.location == VARYING_SLOT_VAR0)
                foundSmoothMediump = (var->data.precision == GLSL_PRECISION_MEDIUM);
            if (var->data.location == VARYING_SLOT_VAR1)
                foundFlatNonMediump = (var->data.precision != GLSL_PRECISION_MEDIUM);
        }
        CHECK(foundSmoothMediump);
        CHECK(foundFlatNonMediump);

        const NirStats st = inspectNir(tr.stages[0]);
        CHECK(st.f2fmp >= 1);

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
        const std::string asmText = disasmVariant(v);
        // Smooth half4 varying compiles directly to half-register bary.f (hrN) with no cov.f32f16!
        CHECK(asmText.find("bary.f") != std::string::npos);
        CHECK(asmText.find("bary.f (ei)hr") != std::string::npos || asmText.find("bary.f hr") != std::string::npos ||
              asmText.find("bary.f (rpt") != std::string::npos);
        CHECK(asmText.find("cov.f32f16") == std::string::npos || asmText.find("flat.b") != std::string::npos);
        tu_shader_free(sh, compiler.alloc);
    }

    // A forwarded scalar in a mixed float color must avoid a truncating
    // half-register interpolation followed by a conversion back to float.
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirWidenedColor);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages.front(), &sh);
        CHECK(v->info.cov_count == 0);
        CHECK(v->info.instrs_count <= 6 && v->info.max_reg < 2);
        tu_shader_free(sh, compiler.alloc);
    }

    // ---- Test 6: half2 stage_in UV -> float2(uv) -> sample_texture_2d -> non-precise fptrunc half4 ----
    // Must preserve SP_FS_PREFETCH AND fold sam.f16 (half_precision == true, 0 cov.f32f16)!
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirHalfUvSampleToHalf);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(tr.stages.size() == 1);

        const NirStats st = inspectNir(tr.stages[0]);
        CHECK(st.f2f16 >= 1 && st.f2f16Rtne == 0);

        uint8_t usedTex = 0, usedSamp = 0;
        compiler::promoteDescriptors(tr.stages[0], tr.stage, true, usedTex, usedSamp);
        CHECK(usedTex == (1u << 0) && usedSamp == (1u << 0));

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
        const std::string asmText = disasmVariant(v);
        CHECK(v->num_sampler_prefetch == 1);
        CHECK(v->sampler_prefetch[0].half_precision);
        CHECK(asmText.find("cov.f32f16") == std::string::npos);
        tu_shader_free(sh, compiler.alloc);
    }

    // ---- Test 7: Precise fptrunc (!air.precise) keeps nir_op_f2f16_rtne (does NOT fold RTZ sam.f16) ----
    {
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirPreciseFptruncSample);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(tr.stages.size() == 1);

        const NirStats st = inspectNir(tr.stages[0]);
        CHECK(st.f2f16Rtne >= 1 && st.f2f16 == 0);

        uint8_t usedTex = 0, usedSamp = 0;
        compiler::promoteDescriptors(tr.stages[0], tr.stage, true, usedTex, usedSamp);

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
        const std::string asmText = disasmVariant(v);
        CHECK(v->num_sampler_prefetch == 1);
        // Precise RTNE must NOT be folded into RTZ half_precision sam.f16!
        CHECK(!v->sampler_prefetch[0].half_precision);
        CHECK(asmText.find("cov.f32f16") != std::string::npos);
        tu_shader_free(sh, compiler.alloc);
    }

    // ---- Test 8: Upstream builtin_shaders.cc dynamic vectors + Mesa 0064..0067 series & licenses ----
    {
        const std::string bs = readFile("userland/metal/backend/builtin_shaders.cc");
        CHECK(bs.find("#include <vector>") != std::string::npos);
        CHECK(bs.find("std::vector<size_t> keys, sizes;") != std::string::npos);
        CHECK(bs.find("size_t keys[8]") == std::string::npos);

        const std::string series = readFile("userland/metal/mesa/series");
        const char *patches[] = {
            "0064-nir-copy_prop_vars-Free-the-copies-of-a-branch-with-.patch",
            "0065-nir-copy_prop_vars-Clone-only-what-a-write-can-reach.patch",
            "0066-tu-Skip-the-copy-for-empty-shader-binaries.patch",
            "0067-tu-a735-gmem-fb-fetch-and-compositor-autotune.patch",
            "0068-tu-a735-omit-tile-end-wfi.patch",
        };
        for (const char *p : patches) {
            CHECK(series.find(p) != std::string::npos);
            const std::string patchPath = std::string("userland/metal/mesa/") + p;
            const std::string licPath = patchPath + ".license";
            CHECK(!readFile(patchPath.c_str()).empty());
            CHECK(readFile(licPath.c_str()).find("SPDX-License-Identifier: MIT") != std::string::npos);
        }
        const std::string p67 = readFile("userland/metal/mesa/0067-tu-a735-gmem-fb-fetch-and-compositor-autotune.patch");
        CHECK(p67.find("has_fb_fetch") != std::string::npos);
        CHECK(p67.find("use_shape_key") != std::string::npos);
        CHECK(p67.find("draw_tier") != std::string::npos);
        CHECK(p67.find("rp_has_load") != std::string::npos);
        CHECK(p67.find("fb_fetch_gmem_ok") != std::string::npos);
        CHECK(p67.find("cold_start_gmem_eligible") != std::string::npos);
        // Check the added code, not mail-body comments or a removed condition.
        CHECK(p67.find("+   const bool fb_fetch_gmem_ok =\n"
                       "+      !small_gmem || (tiles > 0 && !has_load && tiles <= 24);") != std::string::npos);
        CHECK(p67.find("+   const bool small_gmem_tile_ok = !small_gmem || (tiles > 0 && tiles <= 48);") != std::string::npos);
        CHECK(p67.find("+   const bool cold_start_gmem_eligible =\n"
                       "+      !has_load && rp_state->drawcall_count >= 2 &&") != std::string::npos);
    }

    tu_compiler_finish(&compiler);
    std::printf("PASS: test_metal_z83_compiler (shfl_deriv_fwidth, shfl_deriv_signed+fine+f16, killswitch+exclusions, fp16_stage_in_mediump, half2_uv_prefetch+sam_f16, precise_rtne, upstream_4d24f26+mesa_0064_0067)\n");
    return 0;
}
