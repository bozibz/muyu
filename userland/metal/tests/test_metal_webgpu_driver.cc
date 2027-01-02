// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host unit tests for Z72 TurnipMetal WebGPU/FP16 compiler & driver fixes:
//   - P0-1: shader_abi.h singleWaveThreads/doubleThreadsize ABI & Pipeline.mm lazy THREAD64 policy
//   - P0-2: air.cpp isOpenCL detection & builtins.cpp Metal 2-operand air.wg.barrier(2, 1) fix
//   - P0-3: loop_bounds.cpp dead bounded loop-exit folding & compiler.cpp integration
//   - P1-3: builtins.cpp fastHyperbolicTangent for fast_tanh without regressing exact tanh
//   - P1-4: Capabilities.mm MTLGPUFamilyMetal3 & supports32BitFloatFiltering
//   - P2-1: Draws.h / Draws.mm bound index buffer cache & invalidation
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "shader_abi.h"

namespace {

std::string readFile(const char *relPath) {
    const char *prefixes[] = {"", "../../", "../../../"};
    for (const char *p : prefixes) {
        std::ifstream f(std::string(p) + relPath);
        if (f) {
            std::ostringstream ss;
            ss << f.rdbuf();
            return ss.str();
        }
    }
    std::fprintf(stderr, "FAIL: cannot open %s\n", relPath);
    std::exit(1);
}

// Mirrors AdrenoComputePipeline's takesThreadgroup: / lazy THREAD64 specialization decision table.
struct ComputePolicyModel {
    uint32_t fitting = 1024;
    uint32_t requiredWidth = 0;
    bool doubleThreadsize = true;

    bool takesThreadgroup(uint32_t w, uint32_t h, uint32_t d) const {
        const uint64_t threads = uint64_t(w) * h * d;
        if (!threads || threads > fitting) return false;
        return !doubleThreadsize || requiredWidth != 0 || threads > shader::singleWaveThreads;
    }

    bool mustFit(uint32_t w, uint32_t h, uint32_t d) const {
        const uint64_t threads = uint64_t(w) * h * d;
        return threads > fitting;
    }
};

// Mirrors Draws::BoundIndices caching & invalidation behavior.
struct IndexBindModel {
    struct BoundIndices {
        uint64_t address = 0;
        uint64_t bytes = 0;
        VkIndexType type = VK_INDEX_TYPE_MAX_ENUM;
        bool operator==(const BoundIndices &) const = default;
    } bound = {};
    uint32_t bindCount = 0;

    void bind(uint64_t addr, uint64_t bytes, VkIndexType type) {
        const BoundIndices wanted = {addr, bytes, type};
        if (wanted == bound) return;
        bound = wanted;
        bindCount++;
    }
    void invalidate() { bound = {}; }
};

void testShaderAbi() {
    static_assert(shader::singleWaveThreads == 64);
    static_assert(shader::mostThreads == 1024);
    static_assert(shader::chipID == 0x43030b00u);
    shader::CompiledStage st{};
    assert(!st.doubleThreadsize);
    st.doubleThreadsize = true;
    assert(st.doubleThreadsize);
}

void testComputeWavePolicy() {
    // Variable-WG THREAD128 pipeline (WebGPU @workgroup_size(64) / (8,8,1) / (32,1,1)).
    ComputePolicyModel var128{.fitting = 1024, .requiredWidth = 0, .doubleThreadsize = true};
    assert(!var128.takesThreadgroup(64, 1, 1));
    assert(!var128.mustFit(64, 1, 1));
    assert(!var128.takesThreadgroup(8, 8, 1));
    assert(!var128.takesThreadgroup(32, 1, 1));
    assert(!var128.takesThreadgroup(1, 1, 1));
    // > 64 threads stays on THREAD128 directly (e.g. 16x16=256 FP16 GEMM).
    assert(var128.takesThreadgroup(16, 16, 1));
    assert(var128.takesThreadgroup(128, 1, 1));
    assert(var128.takesThreadgroup(256, 1, 1));
    // Degenerate zero or > mostThreads rejected.
    assert(!var128.takesThreadgroup(0, 64, 1));
    assert(!var128.takesThreadgroup(1024, 2, 1));
    assert(var128.mustFit(1024, 2, 1));

    // Specialized THREAD64 variant accepts {64, 1, 1} directly with zero further recompile.
    ComputePolicyModel spec64{.fitting = 1024, .requiredWidth = 64, .doubleThreadsize = false};
    assert(spec64.takesThreadgroup(64, 1, 1));
    assert(spec64.takesThreadgroup(8, 8, 1));

    // Fixed-WG THREAD128 pipeline (e.g. [[required_threads_per_threadgroup(16,16,1)]]) never re-specializes.
    ComputePolicyModel fixed256{.fitting = 256, .requiredWidth = 16, .doubleThreadsize = true};
    assert(fixed256.takesThreadgroup(16, 16, 1));
    assert(fixed256.takesThreadgroup(64, 1, 1));

    // Barrier-limited variable pipeline: > _fitting triggers strict mustFit path.
    ComputePolicyModel roomy256{.fitting = 256, .requiredWidth = 0, .doubleThreadsize = false};
    assert(roomy256.takesThreadgroup(64, 1, 1));
    assert(roomy256.takesThreadgroup(256, 1, 1));
    assert(!roomy256.takesThreadgroup(512, 1, 1));
    assert(roomy256.mustFit(512, 1, 1));
}

void testIndexBufferCache() {
    IndexBindModel m;
    // 3 identical torus layers (150K Triangles benchmark) bind only once.
    m.bind(0x100000, 1843200, VK_INDEX_TYPE_UINT32);
    m.bind(0x100000, 1843200, VK_INDEX_TYPE_UINT32);
    m.bind(0x100000, 1843200, VK_INDEX_TYPE_UINT32);
    assert(m.bindCount == 1);
    // Changing type, bytes, or address re-binds.
    m.bind(0x100000, 1843200, VK_INDEX_TYPE_UINT16);
    assert(m.bindCount == 2);
    m.bind(0x100000, 921600, VK_INDEX_TYPE_UINT16);
    assert(m.bindCount == 3);
    m.bind(0x200000, 921600, VK_INDEX_TYPE_UINT16);
    assert(m.bindCount == 4);
    // ICB expectPipelines invalidation forces re-bind even for same IBO.
    m.invalidate();
    m.bind(0x200000, 921600, VK_INDEX_TYPE_UINT16);
    assert(m.bindCount == 5);
}

void testSourceContracts() {
    const std::string machineCode = readFile("userland/metal/compiler/machine_code.cpp");
    assert(machineCode.find("k.api_wavesize = k.real_wavesize = IR3_SINGLE_ONLY") != std::string::npos);
    assert(machineCode.find("stage.doubleThreadsize = s->variant->info.double_threadsize") != std::string::npos);

    const std::string pipelineMm = readFile("userland/metal/driver/Pipeline.mm");
    assert(pipelineMm.find("_doubleThreadsize = compiled.doubleThreadsize;") != std::string::npos);
    assert(pipelineMm.find("threads > shader::singleWaveThreads") != std::string::npos);

    const std::string airCpp = readFile("userland/metal/compiler/air.cpp");
    assert(airCpp.find("air.language_version") != std::string::npos);
    assert(airCpp.find("entry.isOpenCL") != std::string::npos);

    const std::string builtinsCpp = readFile("userland/metal/compiler/builtins.cpp");
    assert(builtinsCpp.find("!c.t.entry.isOpenCL") != std::string::npos);
    assert(builtinsCpp.find("fastHyperbolicTangent") != std::string::npos);
    assert(builtinsCpp.find("{\"tanh\", A(fastHyperbolicTangent(b, x[0]))}") != std::string::npos);
    // Guard the default table separately from the opt-in strict table. The
    // native NIR tests also compile both profiles through IR3.
    const size_t start = builtinsCpp.find("Emit strictBuiltin(");
    const size_t end = builtinsCpp.find("&preciseTable()", start);
    assert(start != std::string::npos && end != std::string::npos);
    for (const char *op : {"precise::squareRoot", "precise::exponential", "precise::wave("}) {
        const size_t pos = builtinsCpp.find(op);
        assert(pos >= start && pos < end && builtinsCpp.find(op, end) == std::string::npos);
    }
    assert(builtinsCpp.find("lookupBuiltin(bare, t.key.strictMath)") != std::string::npos);
    assert(builtinsCpp.find("if (strict &&") < builtinsCpp.find("strictBuiltin(family,"));
    const std::string translatorCpp = readFile("userland/metal/compiler/translator.cpp");
    const size_t div = translatorCpp.find("case I::FDiv:");
    const size_t guard = translatorCpp.find("key.strictMath && !i.hasAllowReciprocal()", div);
    const size_t precise = translatorCpp.find("return {precise::divide(", guard);
    const size_t compact = translatorCpp.find("return {nir_fdiv(&b, x(0), x(1))};", precise);
    assert(div < guard && guard < precise && precise < compact && compact < translatorCpp.find("case I::FRem:", div));
    assert(translatorCpp.find("nir_fp_no_contract") == std::string::npos);
    assert(translatorCpp.find("nir_fp_no_reassoc") == std::string::npos);
    assert(translatorCpp.find("nir_fp_no_transform") == std::string::npos);
    assert(translatorCpp.find("nir_fp_preserve_nan") != std::string::npos);
    assert(translatorCpp.find("nir_fp_preserve_inf") != std::string::npos);
    assert(translatorCpp.find("nir_fp_preserve_signed_zero") != std::string::npos);

    const std::string loopBoundsCpp = readFile("userland/metal/compiler/loop_bounds.cpp");
    assert(loopBoundsCpp.find("classifyCountedTerminatingLoop") != std::string::npos);
    assert(loopBoundsCpp.find("isDeadUniformForwardProgressExit") != std::string::npos);
    assert(loopBoundsCpp.find("guardEdgeMaxHeaderPhi") != std::string::npos);
    assert(loopBoundsCpp.find("partialUnrollCompactLoops") != std::string::npos);

    const std::string mesaSeries = readFile("userland/metal/mesa/series");
    for (const char *guardrail : {
             "0024-ir3-round-default-rne.patch",
             "0025-tu-a735-gmem-tile-budget.patch",
             "0028-tu-lazy-patchpoints-ctx.patch",
             "0029-tu-lazy-patchpoints-dyn-rendering.patch",
             "0030-ir3-mark-loop-fmad-divergent.patch",
             "0031-tu-Draw-with-packets-from-memory.patch",
             "0059-tu-scope-dispatch-wait-for-me.patch",
             "0060-tu-autotune-gmem-clear-depth.patch",
             "0061-nir-skip-multiuse-two-const-fmad-fusion.patch",
             "0062-tu-skip-duplicate-wfi-after-cche-invalidate.patch",
             "0063-ir3-loop-uniform-fp-alu-valu.patch",
         }) {
        assert(mesaSeries.find(guardrail) != std::string::npos);
    }
    // Z75-B: 0058 forced THREAD128 regressed Attention+GELU 3x via register spilling and must stay absent.
    assert(mesaSeries.find("0058-ir3-loop-weighted-16bit-threadsize.patch") == std::string::npos);

    const std::string compilerCpp = readFile("userland/metal/compiler/compiler.cpp");
    assert(compilerCpp.find("optimizeBoundedLoops(function)") != std::string::npos);

    const std::size_t optPos = loopBoundsCpp.find("void optimizeBoundedLoops(");
    assert(optPos != std::string::npos);
    const std::size_t optEnd = loopBoundsCpp.find("\n}", optPos);
    assert(optEnd != std::string::npos);
    const std::string optBody = loopBoundsCpp.substr(optPos, optEnd - optPos);
    assert(optBody.find("foldDeadBoundedLoopExitsImpl(") != std::string::npos);
    assert(optBody.find("hoistLoopInvariantConstantLoadsImpl(") != std::string::npos);
    assert(optBody.find("partialUnrollCompactLoopsImpl(") != std::string::npos);

    const std::string capsMm = readFile("userland/metal/driver/Capabilities.mm");
    assert(capsMm.find("MTLGPUFamilyMetal3") != std::string::npos);
    assert(capsMm.find("supports32BitFloatFiltering { return YES; }") != std::string::npos);

    const std::string drawsMm = readFile("userland/metal/driver/Draws.mm");
    assert(drawsMm.find("if (wanted == _boundIndices) return;") != std::string::npos);
    assert(drawsMm.find("_boundIndices = {};") != std::string::npos);
}

}  // namespace

int main() {
    testShaderAbi();
    testComputeWavePolicy();
    testIndexBufferCache();
    testSourceContracts();
    std::printf("PASS: test_metal_webgpu_driver (P0-1_wave64_policy, P0-2_barrier, P0-3_loop_bounds, P1-3_fast_tanh, P1-4_metal3_fp32filter, P2-1_ibo_cache)\n");
    return 0;
}
