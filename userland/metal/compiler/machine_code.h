// SPDX-License-Identifier: BSD-2-Clause-Patent
// NIR into what the back end loads, by Turnip's compiler. No device is involved.
#pragma once
#include "translator.h"

struct tu_compiler;

namespace compiler {

// Promotes eligible constant-offset fragment texture/sampler loads to direct descriptor Set 2 (SP_FS_PREFETCH)
// and rewrites all remaining heap offsets / attachment loads to bindless IR3 handles.
void promoteDescriptors(nir_shader *shader, const shader::CompiledStage &stage, bool isFragment,
                        uint8_t &usedDirectTextures, uint8_t &usedDirectSamplers);

// Rewrites entry-block fragment txl(lod=0) samples on direct Set 2 non-mipmapped / single-level constant
// samplers with prefetchable 2D varying coordinates to nir_texop_tex so ir3 emits SP_FS_PREFETCH.
// Killswitch: TURNIP_METAL_PREFETCH_TXL0=0.
bool rewritePrefetchableTxlZeroToTex(nir_shader *shader, const shader::CompiledStage &stage);

// Marks provably-safe constant-address-space stage-buffer loads with ACCESS_CAN_SPECULATE (restoring
// early_preamble + preamble hoisting without risking null/OOB global faults) and peels small constant
// 32-bit offsets out of 64-bit global address extensions so nir_opt_load_store_vectorize coalesces
// scalar loads into 128-bit ldg.4. Killswitch: TURNIP_METAL_PREAMBLE_CONST=0.
bool markSpeculatableGlobalConstLoads(nir_shader *shader);
bool peelGlobalConstOffset(nir_shader *shader);
bool optimizePreambleConstLoads(nir_shader *shader);

// Lowers pure-ALU fragment quad derivatives (ddx/ddy/ddx_coarse/ddx_fine/ddy_coarse/ddy_fine) to
// SP-internal shfl.xor + fsub when >= 2 derivatives are present and the shader has no implicit-LOD
// texture ops, discards, or conflicting quad/subgroup ops. Killswitch: TURNIP_METAL_SHFL_DERIV=0.
bool lowerFragmentDerivativesToShflXor(nir_shader *shader, bool hasShfl = true);

// Single-thread (1,1,1) compute workgroups have zero sibling lanes to share SALU registers with;
// disabling has_scalar_alu keeps loop accumulators in VALU registers with native cat3 mad.f32.
inline bool isSingleThreadComputeWorkgroup(bool isCompute, bool workgroupSizeVariable,
                                           uint16_t wgX, uint16_t wgY, uint16_t wgZ,
                                           unsigned maxTotalThreads) {
    if (!isCompute) return false;
    if (!workgroupSizeVariable && uint64_t(wgX) * wgY * wgZ == 1) return true;
    return maxTotalThreads == 1;
}

class CodeGenerator {
public:
    CodeGenerator();
    ~CodeGenerator();
    const nir_shader_compiler_options *options() const;

    // Consumes the shaders of one Metal stage, in pipeline order: one, or vertex, tessellation control and evaluation. Appends the
    // code of each and completes the header. A maxTotalThreads of zero leaves the limit of a threadgroup open. Returns how often the code
    // reaches private memory.
    unsigned generate(std::vector<nir_shader *> shaders, const shader::CompileKey &, unsigned maxTotalThreads, shader::CompiledStage &, std::vector<uint8_t> &code);

private:
    struct State;
    std::unique_ptr<State> state;
};

}  // namespace compiler
