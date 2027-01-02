// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline A735 (FD735, chipID=0x43030b00) Wave z83d TurnipMetal compiler unit test verifying:
//   1. Rank #4a — markSpeculatableGlobalConstLoads():
//      - Unconditional entry-block `constant T *` (without LLVM dereferenceable) gains ACCESS_CAN_SPECULATE
//        and unlocks FD735 `v->early_preamble == true` + preamble constant hoisting (verified in IR3 disasm).
//      - Branch-local `constant T *` loads inside non-uniform per-pixel `if (sdf < 0)` within proven
//        entry-block byte bounds gain ACCESS_CAN_SPECULATE and hoist into early_preamble.
//      - TURNIP_METAL_PREAMBLE_CONST=0 kill-switch cleanly reverts (no ACCESS_CAN_SPECULATE, no early_preamble).
//      - Strict memory-safety negatives (MUST NOT receive ACCESS_CAN_SPECULATE):
//        (a) variable-sized constant buffer tail field beyond entry-block proven bounds inside `if`,
//        (b) mutable `device T *` buffer in entry block,
//        (c) double-indirection pointer loaded from an argument buffer (`ab->maybeNull`),
//        (d) dynamically indexed constant array `u[dynIdx]`,
//        (e) constant load after `discard_fragment()` (`demote`) in entry block.
//   2. Rank #4b — peelGlobalConstOffset():
//      - Peels constant struct-field offsets out of `u2u64(ior(shl(idx, 4), 4/8/12))` and
//        `i2i64(iadd nuw/nsw (shl(idx, 4), 4/8/12))` for both `load_deref(nir_var_mem_global)` and
//        `load_global`, letting Mesa `nir_opt_load_store_vectorize` coalesce 4 scalar loads into
//        a single 128-bit `ldg.*.4` instruction on FD735.
//      - Safety negatives: non-disjoint `ior(dyn, 4)` and wrapping `iadd(dyn, 4)` without nuw/nsw
//        MUST NOT be peeled.
//   3. Rank #5a — rewritePrefetchableTxlZeroToTex() + directTextureCount == 8:
//      - Real Metal AIR fragment `sample_texture_2d(..., level=true, lod=0.0)` (float 0.0, half 0.0,
//        and half2 UV) with non-mipmapped constexpr sampler -> rewritten to `nir_texop_tex` ->
//        FD735 IR3 emits `v->num_sampler_prefetch == 1` on direct Set 2.
//      - `TURNIP_METAL_PREFETCH_TXL0=0` kill-switch keeps `nir_texop_txl` and 0 prefetches.
//      - Safety negatives (MUST stay `nir_texop_txl` with 0 prefetches):
//        non-zero `lod=1.0`, mipmapped linear sampler (`mip_filter::linear`), mismatched
//        `minFilter != magFilter`, anisotropic sampler (`maxAnisotropy > 1`), runtime API sampler,
//        divergent `if` branch, computed UV (`uv * 2.0`), non-zero texel offset, non-zero min_lod_clamp.
//      - `shader::directTextureCount == 8`: real AIR fragment sampling `texture(7)` + constexpr sampler
//        promotes to Set 2 slot 7 + slot 12 (`directConstSamplerBase`) and emits `SP_FS_PREFETCH`!
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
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

struct EnvGuard {
    const char *name;
    std::string prev;
    bool hadPrev = false;

    EnvGuard(const char *n, const char *val) : name(n) {
        if (const char *old = std::getenv(n)) {
            hadPrev = true;
            prev = old;
        }
        if (val) setenv(n, val, 1);
        else unsetenv(n);
    }
    ~EnvGuard() {
        if (hadPrev) setenv(name, prev.c_str(), 1);
        else unsetenv(name);
    }
};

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

unsigned countOccurrences(const std::string &haystack, const std::string &needle) {
    unsigned count = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

// Splits FD735 IR3 disassembly into preamble (before `shpe`) and main shader body (after `shpe`).
std::string mainBodyDisasm(const std::string &asmText) {
    const size_t shpe = asmText.find("shpe");
    if (shpe == std::string::npos) return asmText;
    return asmText.substr(shpe + 4);
}

const struct ir3_shader_variant *compileFs(tu_compiler *compiler, nir_shader *fs, tu_shader **outShader,
                                           bool runPreambleOpt = true) {
    nir_shader *nir[MESA_SHADER_STAGES]{};
    tu_shader_key keys[MESA_SHADER_STAGES]{};
    nir[MESA_SHADER_FRAGMENT] = fs;
    keys[MESA_SHADER_FRAGMENT].dynamic_renderpass = true;
    keys[MESA_SHADER_FRAGMENT].read_only_input_attachments = uint16_t(~BITFIELD_MASK(TU_DYN_INPUT_ATT_OFFSET + MAX_RTS));
    tu_shader_key_subgroup_size(&keys[MESA_SHADER_FRAGMENT], false, false, nullptr, compiler);
    const unsigned width = compiler->ir3->info->threadsize_base * (keys[MESA_SHADER_FRAGMENT].real_wavesize == IR3_DOUBLE_ONLY ? 2 : 1);
    fs->info.api_subgroup_size = fs->info.min_subgroup_size = fs->info.max_subgroup_size = width;
    if (runPreambleOpt) compiler::optimizePreambleConstLoads(fs);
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

// Counts global loads (load_deref(global) / load_global / load_global_offset) excluding record loads
// that are already speculatable before the pass, and reports how many carry ACCESS_CAN_SPECULATE.
struct GlobalLoadCounts {
    unsigned total = 0;
    unsigned speculatable = 0;
    unsigned nonSpeculatable = 0;
};

GlobalLoadCounts countGlobalLoads(const nir_shader *s) {
    GlobalLoadCounts c{};
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const auto *intr = nir_instr_as_intrinsic(instr);
                bool isGlobal = intr->intrinsic == nir_intrinsic_load_global ||
                                intr->intrinsic == nir_intrinsic_load_global_offset;
                if (intr->intrinsic == nir_intrinsic_load_deref) {
                    const nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
                    if (d && nir_deref_mode_is(d, nir_var_mem_global)) isGlobal = true;
                }
                if (!isGlobal) continue;
                ++c.total;
                if (nir_intrinsic_access(intr) & ACCESS_CAN_SPECULATE) ++c.speculatable;
                else ++c.nonSpeculatable;
            }
        }
    }
    return c;
}

struct TexOpCounts {
    unsigned tex = 0;
    unsigned txl = 0;
};

TexOpCounts countTexOps(const nir_shader *s) {
    TexOpCounts c{};
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                const auto op = nir_instr_as_tex(instr)->op;
                if (op == nir_texop_tex) ++c.tex;
                else if (op == nir_texop_txl) ++c.txl;
            }
        }
    }
    return c;
}

// Helper: packs a constexpr sampler state word for AIR metadata (matches air.cpp:samplerState).
// Low bits: addrU(0..2), addrV(3..5), addrW(6..8), mag(9..10), min(11..12), mip(13..14),
//           unnorm(15), cmp(16..19), aniso-1(20..23), lodMin_f16(24..39), lodMax_f16(40..55), border(56..57), red(58..59).
constexpr uint64_t packConstSampler(unsigned mag, unsigned minF, unsigned mip,
                                    unsigned anisoMinus1 = 0, uint16_t lodMinH = 0x0000, uint16_t lodMaxH = 0x7bff) {
    return (1ull << 0) | (1ull << 3) | (1ull << 6) |  // clamp_to_edge
           (uint64_t(mag) << 9) | (uint64_t(minF) << 11) | (uint64_t(mip) << 13) |
           (uint64_t(anisoMinus1) << 20) | (uint64_t(lodMinH) << 24) | (uint64_t(lodMaxH) << 40);
}

// 1. constant T * (NO dereferenceable attribute) read unconditionally in entry block.
constexpr const char *kAirConstPtrEntry = R"IR(
define <4 x float> @fs_const_ptr(<2 x float> %uv, ptr addrspace(2) %params) {
entry:
  %p0 = getelementptr inbounds <4 x float>, ptr addrspace(2) %params, i64 0
  %p1 = getelementptr inbounds <4 x float>, ptr addrspace(2) %params, i64 1
  %c0 = load <4 x float>, ptr addrspace(2) %p0, align 16
  %c1 = load <4 x float>, ptr addrspace(2) %p1, align 16
  %u = extractelement <2 x float> %uv, i32 0
  %us = insertelement <4 x float> undef, float %u, i32 0
  %uv4 = shufflevector <4 x float> %us, <4 x float> undef, <4 x i32> zeroinitializer
  %m = fmul <4 x float> %c0, %uv4
  %out = fadd <4 x float> %m, %c1
  ret <4 x float> %out
}

!air.fragment = !{!0}
!0 = !{ptr @fs_const_ptr, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"float4"}
)IR";

// 2. Liquid Glass style: entry block reads [0..32), per-pixel `if (uv.x > 0.5)` re-reads [0..16)
//    (within proven bounds -> safe to speculate), while another test reads offset 48 (beyond proven -> unsafe!).
constexpr const char *kAirConstPtrInBoundsBranch = R"IR(
define <4 x float> @fs_inbounds_branch(<2 x float> %uv, ptr addrspace(2) %params) {
entry:
  %p1 = getelementptr inbounds <4 x float>, ptr addrspace(2) %params, i64 1
  %c1 = load <4 x float>, ptr addrspace(2) %p1, align 16
  %u = extractelement <2 x float> %uv, i32 0
  %cond = fcmp ogt float %u, 0.5
  br i1 %cond, label %then, label %done
then:
  %c0 = load <4 x float>, ptr addrspace(2) %params, align 16
  %sum = fadd <4 x float> %c0, %c1
  br label %done
done:
  %res = phi <4 x float> [ %sum, %then ], [ %c1, %entry ]
  ret <4 x float> %res
}

!air.fragment = !{!0}
!0 = !{ptr @fs_inbounds_branch, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"float4"}
)IR";

// 3a. Variable-sized buffer: entry block reads [0..16), `if` reads offset 48 (beyond proven [0..16)).
constexpr const char *kAirConstPtrOobTailBranch = R"IR(
define <4 x float> @fs_oob_tail(<2 x float> %uv, ptr addrspace(2) %params) {
entry:
  %hdr = load <4 x float>, ptr addrspace(2) %params, align 16
  %flag = extractelement <4 x float> %hdr, i32 0
  %cond = fcmp ogt float %flag, 0.5
  br i1 %cond, label %then, label %done
then:
  %p3 = getelementptr inbounds <4 x float>, ptr addrspace(2) %params, i64 3
  %tail = load <4 x float>, ptr addrspace(2) %p3, align 16
  %sum = fadd <4 x float> %hdr, %tail
  br label %done
done:
  %res = phi <4 x float> [ %sum, %then ], [ %hdr, %entry ]
  ret <4 x float> %res
}

!air.fragment = !{!0}
!0 = !{ptr @fs_oob_tail, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"float4"}
)IR";

// 3b. Mutable `device float4 *` (address space 1) in entry block -> MUST NOT speculate.
constexpr const char *kAirDevicePtrEntry = R"IR(
define <4 x float> @fs_device_ptr(<2 x float> %uv, ptr addrspace(1) %buf) {
entry:
  %v = load <4 x float>, ptr addrspace(1) %buf, align 16
  ret <4 x float> %v
}

!air.fragment = !{!0}
!0 = !{ptr @fs_device_ptr, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_name", !"float4"}
)IR";

// 3c. Double-indirection pointer loaded from an argument buffer (`ab->maybeNull`) -> MUST NOT speculate inner load!
constexpr const char *kAirDoubleIndirPtr = R"IR(
define <4 x float> @fs_double_indir(<2 x float> %uv, ptr addrspace(2) %argbuf) {
entry:
  %innerPtr = load ptr addrspace(2), ptr addrspace(2) %argbuf, align 8
  %val = load <4 x float>, ptr addrspace(2) %innerPtr, align 16
  ret <4 x float> %val
}

!air.fragment = !{!0}
!0 = !{ptr @fs_double_indir, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"uv", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"ptr"}
)IR";

// 3d. Dynamic-indexed constant array `u[dynIdx]` in entry block -> MUST NOT speculate!
constexpr const char *kAirDynamicIndexConst = R"IR(
define <4 x float> @fs_dyn_idx(i32 %idx, ptr addrspace(2) %arr) {
entry:
  %idx64 = zext i32 %idx to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(2) %arr, i64 %idx64
  %v = load <4 x float>, ptr addrspace(2) %p, align 16
  ret <4 x float> %v
}

!air.fragment = !{!0}
!0 = !{ptr @fs_dyn_idx, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"idx", !"air.location_index", i32 0, i32 1, !"air.flat", !"air.arg_type_name", !"uint"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"float4"}
)IR";

// 4. Dynamic-indexed struct with `ior(shl(idx, 4), 4/8/12)` scalar float loads -> peels to 128-bit ldg.4!
constexpr const char *kAirPeelDisjointOr = R"IR(
define <4 x float> @fs_peel_or(i32 %idx, ptr addrspace(2) %base) {
entry:
  %sh = shl i32 %idx, 4
  %o1 = or i32 %sh, 4
  %o2 = or i32 %sh, 8
  %o3 = or i32 %sh, 12
  %e0 = zext i32 %sh to i64
  %e1 = zext i32 %o1 to i64
  %e2 = zext i32 %o2 to i64
  %e3 = zext i32 %o3 to i64
  %p0 = getelementptr i8, ptr addrspace(2) %base, i64 %e0
  %p1 = getelementptr i8, ptr addrspace(2) %base, i64 %e1
  %p2 = getelementptr i8, ptr addrspace(2) %base, i64 %e2
  %p3 = getelementptr i8, ptr addrspace(2) %base, i64 %e3
  %f0 = load float, ptr addrspace(2) %p0, align 4
  %f1 = load float, ptr addrspace(2) %p1, align 4
  %f2 = load float, ptr addrspace(2) %p2, align 4
  %f3 = load float, ptr addrspace(2) %p3, align 4
  %v0 = insertelement <4 x float> undef, float %f0, i32 0
  %v1 = insertelement <4 x float> %v0, float %f1, i32 1
  %v2 = insertelement <4 x float> %v1, float %f2, i32 2
  %v3 = insertelement <4 x float> %v2, float %f3, i32 3
  ret <4 x float> %v3
}

!air.fragment = !{!0}
!0 = !{ptr @fs_peel_or, !1, !2}
!1 = !{!3}
!3 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!2 = !{!4, !5}
!4 = !{i32 0, !"air.fragment_input", !"idx", !"air.location_index", i32 0, i32 1, !"air.flat", !"air.arg_type_name", !"uint"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"uint8_t"}
)IR";

// Builds an AIR fragment shader testing `sample_texture_2d` with configurable texture slot,
// constexpr sampler word, level/lod, offset, min_lod, half2 UV, computed UV, or branch.
std::string makeAirTxlShader(unsigned texSlot, uint64_t samplerWord, bool useConstSampler,
                             const char *lodStr, bool halfUv = false, bool computedUv = false,
                             bool inBranch = false, bool withOffset = false, const char *minLodStr = "0.0") {
    std::string ir;
    ir += "declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float)\n";
    if (useConstSampler) {
        ir += "@const_samp = internal addrspace(2) constant i64 " + std::to_string(samplerWord) + "\n";
    }
    ir += "define <4 x float> @fs_txl(";
    ir += halfUv ? "<2 x half> %uv_in" : "<2 x float> %uv_in";
    ir += ", ptr addrspace(1) %tex";
    if (!useConstSampler) ir += ", ptr addrspace(2) %samp";
    ir += ") {\nentry:\n";
    if (halfUv) ir += "  %uv0 = fpext <2 x half> %uv_in to <2 x float>\n";
    else ir += "  %uv0 = bitcast <2 x float> %uv_in to <2 x float>\n";
    if (computedUv) ir += "  %uv = fmul <2 x float> %uv0, <float 2.0, float 2.0>\n";
    else ir += "  %uv = bitcast <2 x float> %uv0 to <2 x float>\n";

    const char *sampRef = useConstSampler ? "@const_samp" : "%samp";
    const char *offFlag = withOffset ? "true" : "false";
    const char *offVal = withOffset ? "<i32 1, i32 0>" : "zeroinitializer";
    std::string sampleCall = std::string("  %c = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) ") +
                             sampRef + ", <2 x float> %uv, i1 " + offFlag + ", <2 x i32> " + offVal +
                             ", i1 true, float " + lodStr + ", float " + minLodStr + ")\n";
    if (inBranch) {
        ir += "  %u = extractelement <2 x float> %uv, i32 0\n";
        ir += "  %cond = fcmp ogt float %u, 0.5\n";
        ir += "  br i1 %cond, label %then, label %done\nthen:\n";
        ir += sampleCall;
        ir += "  br label %done\ndone:\n";
        ir += "  %res = phi <4 x float> [ %c, %then ], [ zeroinitializer, %entry ]\n";
        ir += "  ret <4 x float> %res\n";
    } else {
        ir += sampleCall;
        ir += "  ret <4 x float> %c\n";
    }
    ir += "}\n\n";
    ir += "!air.fragment = !{!0}\n";
    ir += "!0 = !{ptr @fs_txl, !1, !2}\n";
    ir += "!1 = !{!3}\n";
    ir += "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n";
    ir += useConstSampler ? "!2 = !{!4, !5}\n" : "!2 = !{!4, !5, !6}\n";
    ir += std::string("!4 = !{i32 0, !\"air.fragment_input\", !\"uv\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"") +
          (halfUv ? "half2" : "float2") + "\"}\n";
    ir += "!5 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 " + std::to_string(texSlot) +
          ", i32 1, !\"air.read\", !\"air.arg_type_name\", !\"texture2d<float>\"}\n";
    if (!useConstSampler) {
        ir += "!6 = !{i32 2, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"sampler\"}\n";
    } else {
        ir += "!air.sampler_states = !{!7}\n";
        ir += "!7 = !{i32 0, ptr addrspace(2) @const_samp}\n";
    }
    return ir;
}

}  // namespace

int main() {
    static_assert(shader::directPrefetchSet == 2);
    static_assert(shader::directTextureCount == 8);
    static_assert(shader::directSamplerBase == 8);
    static_assert(shader::directConstSamplerBase == 12);
    static_assert(shader::directDescriptorCount == 16);
    static_assert(shader::directDescriptorBytes == 1024);

    fd_dev_id id{};
    id.chip_id = shader::chipID;  // 0x43030b00 (Adreno 735 / FD735)
    struct fd_dev_info info = fd_dev_info(&id);
    CHECK(info.props.has_early_preamble);
    CHECK(info.props.has_fs_tex_prefetch);

    tu_compiler_options options{};
    options.no_multi_pos = true;
    tu_compiler compiler{};
    CHECK(tu_compiler_init(&compiler, &id, &info, &options, info.props.max_sets - 1,
                           info.props.supports_double_threadsize, shader::ucheTrapBase,
                           vk_default_allocator()) == VK_SUCCESS);
    const nir_shader_compiler_options *nirOpts = ir3_get_compiler_options(compiler.ir3);

    // ---- Test 1: Entry-block `constant T *` gains ACCESS_CAN_SPECULATE + hoists into preamble (0 main-body ldg) ----
    {
        EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", nullptr);
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirConstPtrEntry);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        CHECK(tr.stages.size() == 1);

        const GlobalLoadCounts before = countGlobalLoads(tr.stages[0]);
        CHECK(before.nonSpeculatable == 2);  // 2 constant buffer loads lack dereferenceable

        CHECK(compiler::optimizePreambleConstLoads(tr.stages[0]));
        const GlobalLoadCounts after = countGlobalLoads(tr.stages[0]);
        CHECK(after.nonSpeculatable == 0);
        CHECK(after.speculatable == before.total);

        tu_shader *sh = nullptr;
        const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
        CHECK(v->info.preamble_instrs_count > 0);
        const std::string asmText = disasmVariant(v);
        CHECK(countOccurrences(mainBodyDisasm(asmText), "ldg.") == 0);
        tu_shader_free(sh, compiler.alloc);
    }

    // ---- Test 1b: Kill-switch TURNIP_METAL_PREAMBLE_CONST=0 reverts cleanly ----
    {
        EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", "0");
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kAirConstPtrEntry);
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        const shader::CompileKey key{.stage = shader::Stage::Fragment};
        auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
        const GlobalLoadCounts before = countGlobalLoads(tr.stages[0]);
        CHECK(!compiler::optimizePreambleConstLoads(tr.stages[0]));
        const GlobalLoadCounts after = countGlobalLoads(tr.stages[0]);
        CHECK(after.nonSpeculatable == before.nonSpeculatable);
        ralloc_free(tr.stages[0]);
    }

    // ---- Test 2: Liquid Glass branch-local `constant T *` within proven bounds hoists out of per-pixel branch! ----
    // With opt ON: 0 per-pixel `ldg.` in main shader body (hoisted to preamble consts!).
    // With TURNIP_METAL_PREAMBLE_CONST=0: per-pixel `ldg.` remains in main shader body (UCHE stall!).
    {
        unsigned mainLdgOpt = 0, mainLdgOff = 0;
        {
            EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", nullptr);
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, kAirConstPtrInBoundsBranch);
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();

            const GlobalLoadCounts before = countGlobalLoads(tr.stages[0]);
            CHECK(before.nonSpeculatable == 2);
            CHECK(compiler::optimizePreambleConstLoads(tr.stages[0]));
            const GlobalLoadCounts after = countGlobalLoads(tr.stages[0]);
            // Both entry load [16..32) and branch load [0..16) are strictly within proven [0..32)!
            CHECK(after.nonSpeculatable == 0);

            tu_shader *sh = nullptr;
            const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
            CHECK(v->info.preamble_instrs_count > 0);
            mainLdgOpt = countOccurrences(mainBodyDisasm(disasmVariant(v)), "ldg.");
            tu_shader_free(sh, compiler.alloc);
        }
        {
            EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", "0");
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, kAirConstPtrInBoundsBranch);
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
            CHECK(!compiler::optimizePreambleConstLoads(tr.stages[0]));
            tu_shader *sh = nullptr;
            const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
            mainLdgOff = countOccurrences(mainBodyDisasm(disasmVariant(v)), "ldg.");
            tu_shader_free(sh, compiler.alloc);
        }
        CHECK(mainLdgOpt == 0);
        CHECK(mainLdgOff >= 1);
    }

    // ---- Test 3: Strict memory-safety negatives (MUST NOT speculate OOB/device/double-indir/dyn/post-demote) ----
    {
        EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", nullptr);

        // 3a: Tail field at offset 48 inside `if` when entry block only proved [0..16).
        {
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, kAirConstPtrOobTailBranch);
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
            CHECK(compiler::optimizePreambleConstLoads(tr.stages[0]));
            const GlobalLoadCounts after = countGlobalLoads(tr.stages[0]);
            // Entry load [0..16) promoted, tail load [48..64) MUST stay non-speculatable!
            CHECK(after.nonSpeculatable == 1);
            ralloc_free(tr.stages[0]);
        }

        // 3b: Mutable `device float4 *` buffer in entry block -> MUST NOT gain ACCESS_CAN_SPECULATE.
        {
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, kAirDevicePtrEntry);
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
            const GlobalLoadCounts before = countGlobalLoads(tr.stages[0]);
            CHECK(before.nonSpeculatable == 1);
            CHECK(!compiler::markSpeculatableGlobalConstLoads(tr.stages[0]));
            CHECK(countGlobalLoads(tr.stages[0]).nonSpeculatable == 1);
            ralloc_free(tr.stages[0]);
        }

        // 3c: Double-indirection pointer (`ab->maybeNull`) -> outer load promotes, inner MUST NOT!
        {
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, kAirDoubleIndirPtr);
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
            CHECK(compiler::markSpeculatableGlobalConstLoads(tr.stages[0]));
            const GlobalLoadCounts after = countGlobalLoads(tr.stages[0]);
            CHECK(after.nonSpeculatable == 1);
            ralloc_free(tr.stages[0]);
        }

        // 3d: Dynamic-indexed `constant` array `u[dynIdx]` -> MUST NOT speculate!
        {
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, kAirDynamicIndexConst);
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
            const GlobalLoadCounts before = countGlobalLoads(tr.stages[0]);
            CHECK(before.nonSpeculatable == 1);
            CHECK(!compiler::markSpeculatableGlobalConstLoads(tr.stages[0]));
            CHECK(countGlobalLoads(tr.stages[0]).nonSpeculatable == 1);
            ralloc_free(tr.stages[0]);
        }

        // 3e: Entry-block `constant` load AFTER `demote` -> MUST NOT speculate!
        {
            nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nirOpts, "post_demote_test");
            nir_shader *s = b.shader;
            nir_def *recAddr = nir_pack_64_2x32(
                &b, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Fragment)),
                                           .base = 0, .range = shader::pushConstantBytes(false)));
            nir_deref_instr *rec = nir_build_deref_cast_with_alignment(
                &b, recAddr, nir_var_mem_global, glsl_array_type(glsl_uvec2_type(), 0, 4), 0, 16, 0);
            const auto recAcc = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
            nir_def *bufAddr = nir_pack_64_2x32(&b, nir_load_deref_with_access(&b, nir_build_deref_array(&b, rec, nir_imm_int64(&b, 0)), recAcc));
            nir_demote(&b);
            nir_deref_instr *buf = nir_build_deref_cast_with_alignment(
                &b, bufAddr, nir_var_mem_global, glsl_vec4_type(), 16, 16, 0);
            nir_def *v = nir_load_deref_with_access(&b, buf, gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER));
            nir_variable *outV = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "out");
            outV->data.location = FRAG_RESULT_DATA0;
            nir_store_var(&b, outV, v, 0xf);
            CHECK(!compiler::markSpeculatableGlobalConstLoads(s));
            CHECK(countGlobalLoads(s).nonSpeculatable == 1);
            ralloc_free(s);
        }

        // 3f: Swizzled vector constant `u64vec4(0, 16, 32, 48).z` (`swizzle[0] = 2` -> offset 32, lane 0 = 0):
        //     Entry block proves [0..16). Branch load at offset 32 is OOB and MUST NOT be marked speculatable
        //     (nor crash debug assert on `nir_src_num_components == 1`)!
        {
            nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nirOpts, "swizzle_const_oob");
            nir_shader *s = b.shader;
            nir_variable *inV = nir_variable_create(s, nir_var_shader_in, glsl_float_type(), "u");
            inV->data.location = VARYING_SLOT_VAR0;
            nir_def *u = nir_load_var(&b, inV);

            nir_def *recAddr = nir_pack_64_2x32(
                &b, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Fragment)),
                                           .base = 0, .range = shader::pushConstantBytes(false)));
            nir_deref_instr *rec = nir_build_deref_cast_with_alignment(
                &b, recAddr, nir_var_mem_global, glsl_array_type(glsl_uvec2_type(), 0, 4), 0, 16, 0);
            const auto recAcc = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
            nir_def *bufAddr = nir_pack_64_2x32(
                &b, nir_load_deref_with_access(&b, nir_build_deref_array(&b, rec, nir_imm_int64(&b, 0)), recAcc));

            const auto constAcc = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
            // Entry load proves [0..16).
            nir_def *hdr = nir_load_global(&b, 4, 32, bufAddr, .access = constAcc, .align_mul = 16);

            nir_const_value offVals[4]{};
            offVals[0].u64 = 0;
            offVals[1].u64 = 16;
            offVals[2].u64 = 32;
            offVals[3].u64 = 48;
            nir_def *offVec = nir_build_imm(&b, 4, 64, offVals);

            nir_def *cond = nir_flt(&b, nir_imm_float(&b, 0.5f), u);
            nir_push_if(&b, cond);
            nir_alu_instr *add = nir_alu_instr_create(s, nir_op_iadd);
            nir_def_init(&add->instr, &add->def, 1, 64);
            add->src[0].src = nir_src_for_ssa(bufAddr);
            add->src[1].src = nir_src_for_ssa(offVec);
            add->src[1].swizzle[0] = 2;  // .z = 32 (NOT lane 0 = 0!)
            nir_builder_instr_insert(&b, &add->instr);
            nir_def *oobLoad = nir_load_global(&b, 4, 32, &add->def, .access = constAcc, .align_mul = 16);
            nir_def *sum = nir_fadd(&b, hdr, oobLoad);
            nir_pop_if(&b, nullptr);

            nir_def *res = nir_if_phi(&b, sum, hdr);
            nir_variable *outV = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "out");
            outV->data.location = FRAG_RESULT_DATA0;
            nir_store_var(&b, outV, res, 0xf);

            nir_validate_shader(s, "before_swizzle_mark");
            CHECK(compiler::markSpeculatableGlobalConstLoads(s));
            nir_validate_shader(s, "after_swizzle_mark");

            // Entry load promoted, swizzled OOB branch load at offset 32 MUST stay non-speculatable!
            CHECK(nir_intrinsic_access(nir_def_as_intrinsic(hdr)) & ACCESS_CAN_SPECULATE);
            CHECK(!(nir_intrinsic_access(nir_def_as_intrinsic(oobLoad)) & ACCESS_CAN_SPECULATE));
            CHECK(countGlobalLoads(s).nonSpeculatable == 1);
            ralloc_free(s);
        }

        // 3g: Non-entrypoint helper function MUST NOT have its entry-block load marked speculatable.
        {
            nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nirOpts, "non_entry_helper");
            nir_shader *s = b.shader;
            nir_function *helperFn = nir_function_create(s, "helper_fn");
            helperFn->is_entrypoint = false;
            nir_function_impl *helperImpl = nir_function_impl_create(helperFn);
            nir_builder hb = nir_builder_at(nir_before_impl(helperImpl));

            nir_def *recAddr = nir_pack_64_2x32(
                &hb, nir_load_push_constant(&hb, 2, 32, nir_imm_int(&hb, shader::recordAddressOffset(shader::Stage::Fragment)),
                                            .base = 0, .range = shader::pushConstantBytes(false)));
            nir_deref_instr *rec = nir_build_deref_cast_with_alignment(
                &hb, recAddr, nir_var_mem_global, glsl_array_type(glsl_uvec2_type(), 0, 4), 0, 16, 0);
            const auto recAcc = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
            nir_def *bufAddr = nir_pack_64_2x32(
                &hb, nir_load_deref_with_access(&hb, nir_build_deref_array(&hb, rec, nir_imm_int64(&hb, 0)), recAcc));
            nir_def *helperLoad = nir_load_global(
                &hb, 4, 32, bufAddr, .access = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER), .align_mul = 16);
            nir_variable *outV = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "out");
            outV->data.location = FRAG_RESULT_DATA0;
            nir_store_var(&hb, outV, helperLoad, 0xf);

            nir_validate_shader(s, "before_non_entry_helper");
            CHECK(!compiler::markSpeculatableGlobalConstLoads(s));
            CHECK(!(nir_intrinsic_access(nir_def_as_intrinsic(helperLoad)) & ACCESS_CAN_SPECULATE));
            ralloc_free(s);
        }
    }

    // ---- Test 4: peelGlobalConstOffset() coalesces scalar loads into 128-bit `ldg.*.4` on FD735 ----
    {
        // 4a: AIR `ior(shl(idx, 4), 4/8/12)` -> peels and vectorizes to 1x 128-bit ldg.4 instead of 4x scalar ldg.1!
        unsigned ldg4WithPeel = 0, ldg1WithPeel = 0;
        unsigned ldg4WithoutPeel = 0, ldg1WithoutPeel = 0;
        {
            EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", nullptr);
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, kAirPeelDisjointOr);
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
            CHECK(compiler::peelGlobalConstOffset(tr.stages[0]));
            tu_shader *sh = nullptr;
            const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
            const std::string mainAsm = mainBodyDisasm(disasmVariant(v));
            ldg4WithPeel = countOccurrences(mainAsm, "], 4");
            ldg1WithPeel = countOccurrences(mainAsm, "], 1");
            CHECK(countOccurrences(mainAsm, "ldg.") == 1);
            CHECK(countOccurrences(mainAsm, "or.b") == 0);
            tu_shader_free(sh, compiler.alloc);
        }
        {
            EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", "0");
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, kAirPeelDisjointOr);
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
            CHECK(!compiler::peelGlobalConstOffset(tr.stages[0]));
            tu_shader *sh = nullptr;
            const auto *v = compileFs(&compiler, tr.stages[0], &sh, false);
            const std::string mainAsm = mainBodyDisasm(disasmVariant(v));
            ldg4WithoutPeel = countOccurrences(mainAsm, "], 4");
            ldg1WithoutPeel = countOccurrences(mainAsm, "], 1");
            CHECK(countOccurrences(mainAsm, "ldg.") == 4);
            tu_shader_free(sh, compiler.alloc);
        }
        CHECK(ldg4WithPeel == 1 && ldg1WithPeel == 0);
        CHECK(ldg4WithoutPeel == 0 && ldg1WithoutPeel == 4);

        // 4b: Direct `load_global` with `u2u64(ior(shl(idx, 4), 4))` peels, while non-disjoint `ior(dyn, 4)`
        //     and wrapping `iadd(dyn, 4)` without nuw/nsw MUST NOT peel!
        {
            EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", nullptr);
            auto makeGlobalPeelShader = [&](bool useOr, bool makeSafe) {
                nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nirOpts, "global_peel");
                nir_shader *s = b.shader;
                nir_variable *inV = nir_variable_create(s, nir_var_shader_in, glsl_uint_type(), "idx");
                inV->data.location = VARYING_SLOT_VAR0;
                inV->data.interpolation = INTERP_MODE_FLAT;
                nir_def *idx = nir_load_var(&b, inV);
                nir_def *base = nir_pack_64_2x32(
                    &b, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, 8), .base = 0, .range = 16));
                nir_def *dyn = makeSafe ? nir_ishl_imm(&b, idx, 4) : idx;
                nir_def *off32 = useOr ? nir_ior_imm(&b, dyn, 4) : nir_iadd_imm(&b, dyn, 4);
                nir_def *addr = nir_iadd(&b, base, nir_u2u64(&b, off32));
                nir_def *val = nir_load_global(&b, 1, 32, addr, .align_mul = 4);
                nir_variable *outV = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "out");
                outV->data.location = FRAG_RESULT_DATA0;
                nir_store_var(&b, outV, nir_replicate(&b, val, 4), 0xf);
                return s;
            };
            nir_shader *sSafeOr = makeGlobalPeelShader(true, true);
            CHECK(compiler::peelGlobalConstOffset(sSafeOr));
            ralloc_free(sSafeOr);

            nir_shader *sSafeAdd = makeGlobalPeelShader(false, true);
            CHECK(compiler::peelGlobalConstOffset(sSafeAdd));
            ralloc_free(sSafeAdd);

            nir_shader *sUnsafeOr = makeGlobalPeelShader(true, false);
            CHECK(!compiler::peelGlobalConstOffset(sUnsafeOr));
            ralloc_free(sUnsafeOr);

            nir_shader *sUnsafeAdd = makeGlobalPeelShader(false, false);
            CHECK(!compiler::peelGlobalConstOffset(sUnsafeAdd));
            ralloc_free(sUnsafeAdd);
        }

        // 4c: Swizzled vector constants (`uvec4(0, 16, 32, 48).z` with `swizzle[0] = 2`) in `peelGlobalConstOffset`:
        //     Must peel exact swizzled offset 32 (NOT lane 0 = 0!), honor swizzled shift lane, and reject
        //     non-disjoint swizzled shift even when lane 0 would have been disjoint!
        {
            EnvGuard guard("TURNIP_METAL_PREAMBLE_CONST", nullptr);

            auto makeSwizzledPeelShader = [&](uint32_t sh0, uint32_t sh2, bool useDerefArray) {
                nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, nirOpts, "swizzle_peel");
                nir_shader *s = b.shader;
                nir_variable *inV = nir_variable_create(s, nir_var_shader_in, glsl_uint_type(), "idx");
                inV->data.location = VARYING_SLOT_VAR0;
                inV->data.interpolation = INTERP_MODE_FLAT;
                nir_def *idx = nir_load_var(&b, inV);
                nir_def *base = nir_pack_64_2x32(
                    &b, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, 8), .base = 0, .range = 16));

                nir_const_value shVals[4]{};
                shVals[0].u32 = sh0;
                shVals[1].u32 = 1;
                shVals[2].u32 = sh2;
                shVals[3].u32 = 8;
                nir_def *shVec = nir_build_imm(&b, 4, 32, shVals);

                nir_const_value offVals[4]{};
                offVals[0].u32 = 0;
                offVals[1].u32 = 16;
                offVals[2].u32 = 32;
                offVals[3].u32 = 48;
                nir_def *offVec = nir_build_imm(&b, 4, 32, offVals);

                nir_alu_instr *shl = nir_alu_instr_create(s, nir_op_ishl);
                nir_def_init(&shl->instr, &shl->def, 1, 32);
                shl->src[0].src = nir_src_for_ssa(idx);
                shl->src[1].src = nir_src_for_ssa(shVec);
                shl->src[1].swizzle[0] = 2;  // .z = sh2 (NOT lane 0 = sh0!)
                nir_builder_instr_insert(&b, &shl->instr);

                nir_alu_instr *ior = nir_alu_instr_create(s, nir_op_ior);
                nir_def_init(&ior->instr, &ior->def, 1, 32);
                ior->src[0].src = nir_src_for_ssa(&shl->def);
                ior->src[1].src = nir_src_for_ssa(offVec);
                ior->src[1].swizzle[0] = 2;  // .z = 32 (NOT lane 0 = 0!)
                nir_builder_instr_insert(&b, &ior->instr);

                nir_def *val = nullptr;
                if (useDerefArray) {
                    val = nir_load_global_offset(&b, 1, 32, base, &ior->def, .align_mul = 4);
                } else {
                    nir_def *addr = nir_iadd(&b, base, nir_u2u64(&b, &ior->def));
                    val = nir_load_global(&b, 1, 32, addr, .align_mul = 4);
                }
                nir_variable *outV = nir_variable_create(s, nir_var_shader_out, glsl_vec4_type(), "out");
                outV->data.location = FRAG_RESULT_DATA0;
                nir_store_var(&b, outV, nir_replicate(&b, val, 4), 0xf);
                return s;
            };

            auto findConstInAddTree = [](nir_def *def, uint64_t &outConst) -> bool {
                std::vector<nir_def *> work{def};
                for (size_t i = 0; i < work.size() && i < 16; ++i) {
                    nir_instr *in = nir_def_instr(work[i]);
                    if (in->type != nir_instr_type_alu) continue;
                    nir_alu_instr *alu = nir_instr_as_alu(in);
                    if (alu->op != nir_op_iadd) continue;
                    for (int s = 0; s < 2; ++s) {
                        const nir_scalar sc = nir_scalar_resolved(alu->src[s].src.ssa, alu->src[s].swizzle[0]);
                        if (nir_scalar_is_const(sc)) {
                            outConst = nir_scalar_as_uint(sc);
                            return true;
                        }
                        work.push_back(alu->src[s].src.ssa);
                    }
                }
                return false;
            };

            // Positive load_global case: shVec.z = 6 (2^6 = 64 > 32, disjoint), offVec.z = 32 (lane 0 = 0).
            {
                nir_shader *s = makeSwizzledPeelShader(/*sh0=*/0, /*sh2=*/6, /*useDerefArray=*/false);
                nir_validate_shader(s, "before_swizzle_peel_global");
                CHECK(compiler::peelGlobalConstOffset(s));
                nir_validate_shader(s, "after_swizzle_peel_global");

                bool foundLoad = false;
                bool foundIor = false;
                uint64_t peeledConst = 0;
                nir_foreach_function_impl(impl, s) {
                    nir_foreach_block(block, impl) {
                        nir_foreach_instr(instr, block) {
                            if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == nir_op_ior)
                                foundIor = true;
                            if (instr->type == nir_instr_type_intrinsic &&
                                nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_global) {
                                foundLoad = true;
                                CHECK(findConstInAddTree(nir_instr_as_intrinsic(instr)->src[0].ssa, peeledConst));
                            }
                        }
                    }
                }
                CHECK(foundLoad);
                CHECK(!foundIor);
                CHECK(peeledConst == 32u);
                ralloc_free(s);
            }

            // Positive load_global_offset case (`extractDisjointOr32`): offVec.z = 32, shVec.z = 6.
            {
                nir_shader *s = makeSwizzledPeelShader(/*sh0=*/0, /*sh2=*/6, /*useDerefArray=*/true);
                nir_validate_shader(s, "before_swizzle_peel_offset");
                CHECK(compiler::peelGlobalConstOffset(s));
                nir_validate_shader(s, "after_swizzle_peel_offset");

                bool foundLoad = false;
                bool foundIor = false;
                uint64_t peeledConst = 0;
                nir_foreach_function_impl(impl, s) {
                    nir_foreach_block(block, impl) {
                        nir_foreach_instr(instr, block) {
                            if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == nir_op_ior)
                                foundIor = true;
                            if (instr->type == nir_instr_type_intrinsic &&
                                nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_global_offset) {
                                foundLoad = true;
                                CHECK(findConstInAddTree(nir_instr_as_intrinsic(instr)->src[1].ssa, peeledConst));
                            }
                        }
                    }
                }
                CHECK(foundLoad);
                CHECK(!foundIor);
                CHECK(peeledConst == 32u);
                ralloc_free(s);
            }

            // Negative swizzled-shift case: shVec.x = 6 (would look disjoint!), but shVec.z = 2 (2^2 = 4 < 32 -> NOT disjoint!).
            {
                nir_shader *s = makeSwizzledPeelShader(/*sh0=*/6, /*sh2=*/2, /*useDerefArray=*/false);
                nir_validate_shader(s, "before_swizzle_peel_unsafe");
                CHECK(!compiler::peelGlobalConstOffset(s));
                ralloc_free(s);
            }
        }
    }

    // ---- Test 5: Rank #5a — txl(lod=0) on non-mipmapped constexpr sampler unlocks SP_FS_PREFETCH ----
    {
        constexpr uint64_t kLinearNoMip = packConstSampler(VK_FILTER_LINEAR, VK_FILTER_LINEAR, 0);
        constexpr uint64_t kNearestNoMip = packConstSampler(VK_FILTER_NEAREST, VK_FILTER_NEAREST, 0);
        constexpr uint64_t kLinearMipLinear = packConstSampler(VK_FILTER_LINEAR, VK_FILTER_LINEAR, 2);
        constexpr uint64_t kLinearMipClamp0 = packConstSampler(VK_FILTER_LINEAR, VK_FILTER_LINEAR, 2, 0, 0x0000, 0x0000);
        constexpr uint64_t kMismatchMinMag = packConstSampler(VK_FILTER_LINEAR, VK_FILTER_NEAREST, 0);
        constexpr uint64_t kAniso4NoMip = packConstSampler(VK_FILTER_LINEAR, VK_FILTER_LINEAR, 0, 3);

        auto runTxlCase = [&](const std::string &ir, bool expectRewrite, unsigned expectPrefetch,
                              unsigned expectTexBindless = 0, const char *killEnv = nullptr) {
            EnvGuard guard("TURNIP_METAL_PREFETCH_TXL0", killEnv);
            llvm::LLVMContext ctx;
            auto mod = parseIR(ctx, ir.c_str());
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            auto tr = compiler::Translator(entry, *mod, key, nirOpts).run();
            CHECK_VOID(tr.stages.size() == 1);
            CHECK_VOID(countTexOps(tr.stages[0]).txl == 1);

            uint8_t usedTex = 0, usedSamp = 0;
            compiler::promoteDescriptors(tr.stages[0], tr.stage, true, usedTex, usedSamp);
            tr.stage.directTextures = usedTex;
            tr.stage.directSamplers = usedSamp;

            const bool rewrote = compiler::rewritePrefetchableTxlZeroToTex(tr.stages[0], tr.stage);
            CHECK_VOID(rewrote == expectRewrite);
            const TexOpCounts tc = countTexOps(tr.stages[0]);
            CHECK_VOID(tc.tex == (expectRewrite ? 1u : 0u));
            CHECK_VOID(tc.txl == (expectRewrite ? 0u : 1u));

            tu_shader *sh = nullptr;
            const auto *v = compileFs(&compiler, tr.stages[0], &sh, true);
            CHECK_VOID(v->num_sampler_prefetch == expectPrefetch);
            if (expectPrefetch > 0) {
                CHECK_VOID(v->sampler_prefetch[0].bindless);
                CHECK_VOID(v->sampler_prefetch[0].tex_id == shader::directPrefetchSet);
                CHECK_VOID(v->sampler_prefetch[0].samp_id == shader::directPrefetchSet);
                CHECK_VOID(v->sampler_prefetch[0].tex_bindless_id == expectTexBindless);
                CHECK_VOID(v->sampler_prefetch[0].samp_bindless_id == shader::directConstSamplerBase);
            }
            tu_shader_free(sh, compiler.alloc);
        };

        // Positive cases: float2 UV + linear no-mip, nearest no-mip, half2 UV, mipmapped clamped to lodMax==0.0.
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, true, "0.0"), true, 1, 0);
        runTxlCase(makeAirTxlShader(0, kNearestNoMip, true, "0.0"), true, 1, 0);
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, true, "0.0", /*halfUv=*/true), true, 1, 0);
        runTxlCase(makeAirTxlShader(0, kLinearMipClamp0, true, "0.0"), true, 1, 0);

        // Kill-switch TURNIP_METAL_PREFETCH_TXL0=0 reverts cleanly!
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, true, "0.0"), false, 0, 0, "0");

        // Negative safety cases (MUST stay nir_texop_txl with 0 prefetches):
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, true, "1.0"), false, 0);                     // non-zero LOD
        runTxlCase(makeAirTxlShader(0, kLinearMipLinear, true, "0.0"), false, 0);                 // mipmapped linear
        runTxlCase(makeAirTxlShader(0, kMismatchMinMag, true, "0.0"), false, 0);                  // minFilter != magFilter
        runTxlCase(makeAirTxlShader(0, kAniso4NoMip, true, "0.0"), false, 0);                     // anisotropy > 1
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, false, "0.0"), false, 0);                    // runtime API sampler
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, true, "0.0", false, true), false, 0);        // computed UV
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, true, "0.0", false, false, true), false, 0); // divergent branch
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, true, "0.0", false, false, false, true), false, 0);        // offset
        runTxlCase(makeAirTxlShader(0, kLinearNoMip, true, "0.0", false, false, false, false, "0.5"), false, 0); // min_lod

        // ---- Test 6: directTextureCount == 8 end-to-end (texture(7) + constexpr sampler -> SP_FS_PREFETCH) ----
        runTxlCase(makeAirTxlShader(7, kLinearNoMip, true, "0.0"), true, 1, 7);

        // Also verify full CodeGenerator::generate() end-to-end on texture(7) + txl(0).
        {
            EnvGuard guard("TURNIP_METAL_PREFETCH_TXL0", nullptr);
            llvm::LLVMContext ctx;
            const std::string ir = makeAirTxlShader(7, kLinearNoMip, true, "0.0");
            auto mod = parseIR(ctx, ir.c_str());
            const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
            const shader::CompileKey key{.stage = shader::Stage::Fragment};
            compiler::CodeGenerator gen;
            auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
            std::vector<uint8_t> code;
            gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
            CHECK(!code.empty());
            CHECK(tr.stage.directTextures == (1u << 7));
            CHECK(tr.stage.directSamplers == (1u << 4));
        }
    }

    tu_compiler_finish(&compiler);
    std::printf("PASS: test_metal_z83d_compiler (early_preamble_const_ptr, inbounds_branch_hoist, "
                "killswitch_preamble_const, safety_negatives_7x_incl_swizzle_and_non_entry, peel_ldg4_vec4+swizzle, "
                "txl0_prefetch_set2+killswitch+negatives_9x, direct_tex7_set2_e2e)\n");
    return 0;
}
