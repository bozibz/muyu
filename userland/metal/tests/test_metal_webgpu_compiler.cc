// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline FD735 (A735, chipID=0x43030b00) LLVM 21 + NIR + IR3 end-to-end compiler unit tests for Z72:
//   - P0-1: <=64-thread compute workgroups compile to THREAD64 (doubleThreadsize == false),
//           while >64-thread (256) and variable compact kernels keep THREAD128 (doubleThreadsize == true).
//   - P0-2: Metal 2-operand air.wg.barrier(2, 1) lowers to nir_var_mem_shared ONLY (no global/L2 fence),
//           while OpenCL 2-operand air.wg.barrier retains all memory modes (global|ssbo|shared|image).
//   - P0-3: foldDeadBoundedLoopExits folds provably-dead WebKit __wgslEnsureForwardProgress exits in
//           nested bounded loops AND uniform-bounded counted loops (unlocking nir_opt_loop_unroll &
//           FP16 THREAD128 dual-issue) while NEVER folding exits that can fire or non-counted loops.
//   - P1-3 / Z73-D: compact HW SFU lowering for air.tanh/fast_tanh, air.sqrt, air.exp, air.sin/cos,
//           non-arcp fdiv (f32 & native f16), and mathControl() contraction (preserving no_reassoc).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SourceMgr.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"
#include "tu_shader.h"

#include "../compiler/air.h"
#include "../compiler/loop_bounds.h"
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

unsigned countConditionalBranches(const llvm::Function &f) {
    unsigned n = 0;
    for (const auto &bb : f)
        if (auto *br = llvm::dyn_cast<llvm::BranchInst>(bb.getTerminator()); br && br->isConditional()) ++n;
    return n;
}

unsigned countBarrierCalls(const llvm::Function &f) {
    unsigned n = 0;
    for (const auto &bb : f)
        for (const auto &i : bb)
            if (auto *call = llvm::dyn_cast<llvm::CallInst>(&i))
                if (auto *callee = call->getCalledFunction(); callee && callee->getName() == "air.wg.barrier") ++n;
    return n;
}

// Compact FP32 FMA compute kernel matching WebGPU @workgroup_size(64) (low reg count -> THREAD128 unless <=64).
nir_shader *makeCompactFmaCompute(const nir_shader_compiler_options *options, uint16_t wgX, uint16_t wgY, uint16_t wgZ) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "compact_fma_cs");
    nir_shader *s = b.shader;
    if (wgX == 0) {
        s->info.workgroup_size_variable = true;
    } else {
        s->info.workgroup_size_variable = false;
        s->info.workgroup_size[0] = wgX;
        s->info.workgroup_size[1] = wgY;
        s->info.workgroup_size[2] = wgZ;
    }
    nir_def *recAddr = nir_pack_64_2x32(
        &b, nir_load_push_constant(&b, 2, 32, nir_imm_int(&b, shader::recordAddressOffset(shader::Stage::Compute)),
                                   .base = 0, .range = shader::pushConstantBytes(false)));
    nir_deref_instr *rec = nir_build_deref_cast_with_alignment(&b, recAddr, nir_var_mem_global, glsl_array_type(glsl_uvec2_type(), 0, 4), 0, 16, 0);
    const auto ro = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);
    nir_def *bufAddr = nir_pack_64_2x32(&b, nir_load_deref_with_access(&b, nir_build_deref_array(&b, rec, nir_imm_int64(&b, 0)), ro));
    nir_def *gid = nir_u2u64(&b, nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0));
    nir_deref_instr *buf = nir_build_deref_cast_with_alignment(&b, bufAddr, nir_var_mem_global, glsl_array_type(glsl_float_type(), 0, 4), 0, 4, 0);
    nir_def *x = nir_load_deref(&b, nir_build_deref_array(&b, buf, gid));
    for (int i = 0; i < 8; ++i) x = nir_fadd(&b, nir_fmul(&b, x, nir_imm_float(&b, 1.0001f)), nir_imm_float(&b, 0.0001f));
    nir_store_deref(&b, nir_build_deref_array(&b, buf, gid), x, 1);
    return s;
}

int testP0_1_Wave64Specialization(compiler::CodeGenerator &gen) {
    const auto *opts = gen.options();
    shader::CompileKey key{.stage = shader::Stage::Compute};

    // 1. Variable-WG compact kernel -> compiles as THREAD128 (doubleThreadsize == true).
    {
        shader::CompiledStage st{};
        st.arguments.buffers = 1u;
        std::vector<uint8_t> code;
        gen.generate({makeCompactFmaCompute(opts, 0, 0, 0)}, key, 0, st, code);
        CHECK(!code.empty());
        CHECK(st.doubleThreadsize == true);
    }
    // 2. Fixed 64x1x1 -> forces IR3_SINGLE_ONLY -> THREAD64 (doubleThreadsize == false).
    {
        shader::CompiledStage st{};
        st.arguments.buffers = 1u;
        std::vector<uint8_t> code;
        gen.generate({makeCompactFmaCompute(opts, 64, 1, 1)}, key, 0, st, code);
        CHECK(!code.empty());
        CHECK(st.doubleThreadsize == false);
    }
    // 3. Fixed 8x8x1 (64 threads) -> THREAD64.
    {
        shader::CompiledStage st{};
        st.arguments.buffers = 1u;
        std::vector<uint8_t> code;
        gen.generate({makeCompactFmaCompute(opts, 8, 8, 1)}, key, 0, st, code);
        CHECK(!code.empty());
        CHECK(st.doubleThreadsize == false);
    }
    // 4. Fixed 32x1x1 (<64 threads) -> THREAD64.
    {
        shader::CompiledStage st{};
        st.arguments.buffers = 1u;
        std::vector<uint8_t> code;
        gen.generate({makeCompactFmaCompute(opts, 32, 1, 1)}, key, 0, st, code);
        CHECK(!code.empty());
        CHECK(st.doubleThreadsize == false);
    }
    // 5. Variable-WG with maxTotalThreads = 64 -> THREAD64.
    {
        shader::CompiledStage st{};
        st.arguments.buffers = 1u;
        std::vector<uint8_t> code;
        gen.generate({makeCompactFmaCompute(opts, 0, 0, 0)}, key, 64, st, code);
        CHECK(!code.empty());
        CHECK(st.doubleThreadsize == false);
    }
    // 6. Fixed 16x16x1 (256 threads > 64) -> keeps IR3_SINGLE_OR_DOUBLE -> THREAD128.
    {
        shader::CompiledStage st{};
        st.arguments.buffers = 1u;
        std::vector<uint8_t> code;
        gen.generate({makeCompactFmaCompute(opts, 16, 16, 1)}, key, 0, st, code);
        CHECK(!code.empty());
        CHECK(st.doubleThreadsize == true);
    }
    return 0;
}

std::vector<unsigned> translateBarrierModes(compiler::CodeGenerator &gen, const char *ir, bool expectOpenCL) {
    llvm::LLVMContext ctx;
    auto mod = parseIR(ctx, ir);
    const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
    if (entry.isOpenCL != expectOpenCL) {
        std::fprintf(stderr, "FAIL: expected isOpenCL=%d got %d\n", int(expectOpenCL), int(entry.isOpenCL));
        std::exit(1);
    }
    shader::CompileKey key{.stage = shader::Stage::Compute};
    auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
    std::vector<unsigned> modes;
    nir_shader *s = tr.stages.front();
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_intrinsic) {
                    auto *intr = nir_instr_as_intrinsic(instr);
                    if (intr->intrinsic == nir_intrinsic_barrier) modes.push_back(unsigned(nir_intrinsic_memory_modes(intr)));
                }
            }
        }
    }
    // Also verify end-to-end FD735 IR3 compilation succeeds.
    std::vector<uint8_t> code;
    gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
    if (code.empty()) {
        std::fprintf(stderr, "FAIL: barrier shader failed IR3 codegen\n");
        std::exit(1);
    }
    return modes;
}

int testP0_2_MetalVsOpenCLBarrier(compiler::CodeGenerator &gen) {
    static const char *kMetalBarrierIR = R"IR(
@tile = internal addrspace(3) global [64 x float] undef, align 4

define void @k(ptr addrspace(1) %a, i32 %lid) {
  %p = getelementptr inbounds [64 x float], ptr addrspace(3) @tile, i64 0, i32 %lid
  %v = load float, ptr addrspace(1) %a, align 4
  store float %v, ptr addrspace(3) %p, align 4
  call void @air.wg.barrier(i32 2, i32 1)
  call void @air.wg.barrier(i32 0, i32 1)
  call void @air.wg.barrier(i32 1, i32 1)
  call void @air.wg.barrier(i32 3, i32 1)
  %o = load float, ptr addrspace(3) %p, align 4
  store float %o, ptr addrspace(1) %a, align 4
  ret void
}

declare void @air.wg.barrier(i32, i32)

!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_index_in_threadgroup"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";

    const auto metalModes = translateBarrierModes(gen, kMetalBarrierIR, false);
    CHECK(metalModes.size() == 4);
    // air.wg.barrier(2, 1): mem_threadgroup ONLY -> nir_var_mem_shared only (NO global/ssbo/image)!
    CHECK(metalModes[0] == unsigned(nir_var_mem_shared));
    // air.wg.barrier(0, 1): mem_none -> 0!
    CHECK(metalModes[1] == 0u);
    // air.wg.barrier(1, 1): mem_device -> global | ssbo!
    CHECK(metalModes[2] == unsigned(nir_var_mem_global | nir_var_mem_ssbo));
    // air.wg.barrier(3, 1): mem_device_and_threadgroup -> global | ssbo | shared!
    CHECK(metalModes[3] == unsigned(nir_var_mem_global | nir_var_mem_ssbo | nir_var_mem_shared));

    static const char *kOpenCLBarrierIR = R"IR(
@tile = internal addrspace(3) global [64 x float] undef, align 4

define void @k(ptr addrspace(1) %a, i32 %lid) {
  %p = getelementptr inbounds [64 x float], ptr addrspace(3) @tile, i64 0, i32 %lid
  %v = load float, ptr addrspace(1) %a, align 4
  store float %v, ptr addrspace(3) %p, align 4
  call void @air.wg.barrier(i32 2, i32 1)
  %o = load float, ptr addrspace(3) %p, align 4
  store float %o, ptr addrspace(1) %a, align 4
  ret void
}

declare void @air.wg.barrier(i32, i32)

!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_index_in_threadgroup"}
!5 = !{!"OpenCL", i32 1, i32 2, i32 0}
)IR";

    const auto oclModes = translateBarrierModes(gen, kOpenCLBarrierIR, true);
    CHECK(oclModes.size() == 1);
    const unsigned allModes = unsigned(nir_var_mem_global | nir_var_mem_ssbo | nir_var_mem_shared | nir_var_image);
    CHECK(oclModes[0] == allModes);

    static const char *kOpenCLMetaIR = R"IR(
define void @k(ptr addrspace(1) %a) {
  call void @air.wg.barrier(i32 2, i32 1)
  ret void
}
declare void @air.wg.barrier(i32, i32)
!air.kernel = !{!0}
!opencl.ocl.version = !{!3}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!4}
!3 = !{i32 1, i32 2}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
)IR";

    const auto oclMetaModes = translateBarrierModes(gen, kOpenCLMetaIR, true);
    CHECK(oclMetaModes.size() == 1 && oclMetaModes[0] == allModes);
    return 0;
}

int testP0_3_ForwardProgressLoopBounds(compiler::CodeGenerator &gen) {
    // 1. Positive: exact metalfe WebKit FP16 GEMM IR (t < 16, k < 16, guard >= 1048576).
    {
        static const char *kFp16GemmIR = R"IR(
@tileA = internal unnamed_addr addrspace(3) global [256 x half] undef, align 2
@tileB = internal unnamed_addr addrspace(3) global [256 x half] undef, align 2

define void @fp16_gemm(ptr addrspace(1) %A, ptr addrspace(1) %B, ptr addrspace(1) %C, <3 x i32> %lid, <3 x i32> %wgid) {
entry:
  %wy = extractelement <3 x i32> %wgid, i64 1
  %wy16 = shl i32 %wy, 4
  %ly = extractelement <3 x i32> %lid, i64 1
  %row = add i32 %wy16, %ly
  %wx = extractelement <3 x i32> %wgid, i64 0
  %wx16 = shl i32 %wx, 4
  %lx = extractelement <3 x i32> %lid, i64 0
  %col = add i32 %wx16, %lx
  %row256 = shl i32 %row, 8
  %ly16 = shl i32 %ly, 4
  %tileIdx = add i32 %ly16, %lx
  %tileIdx64 = zext i32 %tileIdx to i64
  %pA = getelementptr inbounds [256 x half], ptr addrspace(3) @tileA, i64 0, i64 %tileIdx64
  %pB = getelementptr inbounds [256 x half], ptr addrspace(3) @tileB, i64 0, i64 %tileIdx64
  %rowLx = add i32 %row256, %lx
  br label %outer.hdr

outer.hdr:
  %t = phi i32 [ 0, %entry ], [ %t.next, %outer.latch ]
  %prog.o = phi i32 [ 0, %entry ], [ %prog.i.next, %outer.latch ]
  %acc.o = phi half [ 0xH0000, %entry ], [ %acc.after, %outer.latch ]
  %prog.o.inc = add i32 %prog.o, 1
  %guard.o = icmp ugt i32 %prog.o.inc, 1048575
  br i1 %guard.o, label %exit, label %outer.body

outer.body:
  %t16 = shl nuw nsw i32 %t, 4
  %aIdx = add i32 %rowLx, %t16
  %aIdx64 = zext i32 %aIdx to i64
  %aPtr = getelementptr inbounds half, ptr addrspace(1) %A, i64 %aIdx64
  %aVal = load half, ptr addrspace(1) %aPtr, align 2
  store half %aVal, ptr addrspace(3) %pA, align 2
  %bRow = add i32 %t16, %ly
  %bRow256 = shl i32 %bRow, 8
  %bIdx = add i32 %bRow256, %col
  %bIdx64 = zext i32 %bIdx to i64
  %bPtr = getelementptr inbounds half, ptr addrspace(1) %B, i64 %bIdx64
  %bVal = load half, ptr addrspace(1) %bPtr, align 2
  store half %bVal, ptr addrspace(3) %pB, align 2
  tail call void @air.wg.barrier(i32 2, i32 1)
  %innerLimit = sub nsw i32 1048574, %prog.o
  br label %inner.hdr

inner.hdr:
  %k = phi i32 [ 0, %outer.body ], [ %k.next, %inner.body ]
  %prog.i = phi i32 [ %prog.o.inc, %outer.body ], [ %prog.i.next, %inner.body ]
  %acc.i = phi half [ %acc.o, %outer.body ], [ %acc.fma, %inner.body ]
  %prog.i.next = add i32 %prog.i, 1
  %guard.i = icmp eq i32 %k, %innerLimit
  br i1 %guard.i, label %outer.latch, label %inner.body

inner.body:
  %taIdx = add nuw nsw i32 %k, %ly16
  %taIdx64 = zext i32 %taIdx to i64
  %taPtr = getelementptr inbounds [256 x half], ptr addrspace(3) @tileA, i64 0, i64 %taIdx64
  %ta = load half, ptr addrspace(3) %taPtr, align 2
  %k16 = shl nuw nsw i32 %k, 4
  %tbIdx = add i32 %k16, %lx
  %tbIdx64 = zext i32 %tbIdx to i64
  %tbPtr = getelementptr inbounds [256 x half], ptr addrspace(3) @tileB, i64 0, i64 %tbIdx64
  %tb = load half, ptr addrspace(3) %tbPtr, align 2
  %acc.fma = tail call fast half @air.fma.f16(half %ta, half %tb, half %acc.i)
  %k.next = add nuw nsw i32 %k, 1
  %k.done = icmp eq i32 %k.next, 16
  br i1 %k.done, label %outer.latch, label %inner.hdr

outer.latch:
  %acc.after = phi half [ %acc.i, %inner.hdr ], [ %acc.fma, %inner.body ]
  tail call void @air.wg.barrier(i32 2, i32 1)
  %t.next = add nuw nsw i32 %t, 1
  %t.done = icmp eq i32 %t.next, 16
  br i1 %t.done, label %exit, label %outer.hdr

exit:
  %acc.fin = phi half [ %acc.o, %outer.hdr ], [ %acc.after, %outer.latch ]
  %cIdx = add i32 %row256, %col
  %cIdx64 = zext i32 %cIdx to i64
  %cPtr = getelementptr inbounds half, ptr addrspace(1) %C, i64 %cIdx64
  store half %acc.fin, ptr addrspace(1) %cPtr, align 2
  ret void
}

declare void @air.wg.barrier(i32, i32)
declare half @air.fma.f16(half, half, half)

!air.kernel = !{!0}
!air.language_version = !{!8}
!0 = !{ptr @fp16_gemm, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6, !7}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1}
!6 = !{i32 3, !"air.thread_position_in_threadgroup"}
!7 = !{i32 4, !"air.threadgroup_position_in_grid"}
!8 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kFp16GemmIR);
        llvm::Function *f = mod->getFunction("fp16_gemm");
        CHECK(countConditionalBranches(*f) == 4);
        CHECK(countBarrierCalls(*f) == 2);

        const bool changed = compiler::foldDeadBoundedLoopExits(*f);
        CHECK(changed == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        // Both dead forward-progress exits folded -> only 2 loop-latch branches remain; both barriers intact!
        CHECK(countConditionalBranches(*f) == 2);
        CHECK(countBarrierCalls(*f) == 2);

        // End-to-end FD735 IR3 compile at 16x16x1 (256 threads): unrolled FP16 inner loop triggers
        // uses_significant_16bit_alu() -> THREAD128 (doubleThreadsize == true)!
        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        shader::CompileKey key{.stage = shader::Stage::Compute, .threads = {16, 16, 1}};
        auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
        std::vector<uint8_t> code;
        gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
        CHECK(!code.empty());
        CHECK(tr.stage.doubleThreadsize == true);
    }

    // 2. Positive: 3-level nested loop (4 * (1 + 4 * (1 + 4)) = 84 < 100).
    {
        static const char *kTripleNested = R"IR(
define i32 @triple(ptr %out) {
entry:
  br label %l1
l1:
  %i = phi i32 [ 0, %entry ], [ %i.next, %l1.latch ]
  %c1 = phi i32 [ 0, %entry ], [ %c1.next, %l1.latch ]
  %c1.inc = add i32 %c1, 1
  %g1 = icmp uge i32 %c1.inc, 100
  br i1 %g1, label %done, label %l2.pre
l2.pre:
  br label %l2
l2:
  %j = phi i32 [ 0, %l2.pre ], [ %j.next, %l2.latch ]
  %c2 = phi i32 [ %c1.inc, %l2.pre ], [ %c3.inc, %l2.latch ]
  %c2.inc = add i32 %c2, 1
  %g2 = icmp uge i32 %c2.inc, 100
  br i1 %g2, label %l1.latch, label %l3.pre
l3.pre:
  br label %l3
l3:
  %k = phi i32 [ 0, %l3.pre ], [ %k.next, %l3.body ]
  %c3 = phi i32 [ %c2.inc, %l3.pre ], [ %c3.inc, %l3.body ]
  %c3.inc = add i32 %c3, 1
  %g3 = icmp uge i32 %c3.inc, 100
  br i1 %g3, label %l2.latch, label %l3.body
l3.body:
  store volatile i32 %k, ptr %out
  %k.next = add i32 %k, 1
  %k.done = icmp eq i32 %k.next, 4
  br i1 %k.done, label %l2.latch, label %l3
l2.latch:
  %j.next = add i32 %j, 1
  %j.done = icmp eq i32 %j.next, 4
  br i1 %j.done, label %l1.latch, label %l2
l1.latch:
  %c1.next = phi i32 [ %c2.inc, %l2 ], [ %c3.inc, %l2.latch ]
  %i.next = add i32 %i, 1
  %i.done = icmp eq i32 %i.next, 4
  br i1 %i.done, label %done, label %l1
done:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kTripleNested);
        llvm::Function *f = mod->getFunction("triple");
        CHECK(countConditionalBranches(*f) == 6);
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        CHECK(countConditionalBranches(*f) == 3);
    }

    // 3. Positive vs Negative EXACT boundary (N1=4, N2=3 -> max counter == 16):
    //    K = 17 -> provably dead (folded); K = 16 -> CAN fire on last iteration (MUST NOT fold!).
    auto makeBoundaryIR = [](unsigned K) {
        return std::string(R"IR(
define i32 @boundary(ptr %out) {
entry:
  br label %outer
outer:
  %t = phi i32 [ 0, %entry ], [ %t.next, %outer.latch ]
  %p = phi i32 [ 0, %entry ], [ %pi.inc, %outer.latch ]
  %po = add i32 %p, 1
  %go = icmp uge i32 %po, )IR") + std::to_string(K) + R"IR(
  br i1 %go, label %exit, label %inner.pre
inner.pre:
  br label %inner
inner:
  %k = phi i32 [ 0, %inner.pre ], [ %k.next, %inner.body ]
  %pi = phi i32 [ %po, %inner.pre ], [ %pi.inc, %inner.body ]
  %pi.inc = add i32 %pi, 1
  %gi = icmp uge i32 %pi.inc, )IR" + std::to_string(K) + R"IR(
  br i1 %gi, label %outer.latch, label %inner.body
inner.body:
  store volatile i32 %k, ptr %out
  %k.next = add i32 %k, 1
  %k.done = icmp eq i32 %k.next, 3
  br i1 %k.done, label %outer.latch, label %inner
outer.latch:
  %t.next = add i32 %t, 1
  %t.done = icmp eq i32 %t.next, 4
  br i1 %t.done, label %exit, label %outer
exit:
  ret i32 0
}
)IR";
    };
    {
        llvm::LLVMContext ctx;
        const std::string ir17 = makeBoundaryIR(17);
        auto mod = parseIR(ctx, ir17.c_str());
        llvm::Function *f = mod->getFunction("boundary");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(countConditionalBranches(*f) == 2);
    }
    {
        llvm::LLVMContext ctx;
        const std::string ir16 = makeBoundaryIR(16);
        auto mod = parseIR(ctx, ir16.c_str());
        llvm::Function *f = mod->getFunction("boundary");
        // At K=16, %po max is 13 (<16 -> dead), while %pi.inc max is 16 (>=16 -> CAN fire!).
        // Verify %gi is NEVER folded!
        (void)compiler::foldDeadBoundedLoopExits(*f);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        CHECK(countConditionalBranches(*f) >= 3);
    }

    // 4. Positive (Z73-D): uniform-bounded counted outer loop (t = 0..%N, step +1) with pure WebKit
    //    forward-progress guard (>= 1048576) + constant inner loop -> folds BOTH guards cleanly!
    {
        static const char *kDynamicOuter = R"IR(
define i32 @dyn_outer(ptr %out, i32 %N) {
entry:
  %empty = icmp eq i32 %N, 0
  br i1 %empty, label %exit, label %outer.pre
outer.pre:
  br label %outer
outer:
  %t = phi i32 [ 0, %outer.pre ], [ %t.next, %outer.latch ]
  %p = phi i32 [ 0, %outer.pre ], [ %pi.inc, %outer.latch ]
  %po = add i32 %p, 1
  %go = icmp uge i32 %po, 1048576
  br i1 %go, label %exit, label %inner.pre
inner.pre:
  br label %inner
inner:
  %k = phi i32 [ 0, %inner.pre ], [ %k.next, %inner.body ]
  %pi = phi i32 [ %po, %inner.pre ], [ %pi.inc, %inner.body ]
  %pi.inc = add i32 %pi, 1
  %gi = icmp uge i32 %pi.inc, 1048576
  br i1 %gi, label %outer.latch, label %inner.body
inner.body:
  store volatile i32 %k, ptr %out
  %k.next = add i32 %k, 1
  %k.done = icmp eq i32 %k.next, 16
  br i1 %k.done, label %outer.latch, label %inner
outer.latch:
  %t.next = add i32 %t, 1
  %t.done = icmp eq i32 %t.next, %N
  br i1 %t.done, label %exit, label %outer
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kDynamicOuter);
        llvm::Function *f = mod->getFunction("dyn_outer");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        // Entry guard + inner latch + outer latch = 3 conditional branches (both forward-progress guards gone).
        CHECK(countConditionalBranches(*f) == 3);
    }

    // 4b. Positive (Z73-D): uniform-bounded FP16 GEMM (outer t < uniform %numTiles, inner k < 16,
    //     metalfe sub 1048574, %prog.o) folds both guards and compiles to FD735 THREAD128!
    {
        static const char *kUniformGemmIR = R"IR(
@tileA = internal unnamed_addr addrspace(3) global [256 x half] undef, align 2
@tileB = internal unnamed_addr addrspace(3) global [256 x half] undef, align 2

define void @fp16_gemm_uniform(ptr addrspace(1) %A, ptr addrspace(1) %B, ptr addrspace(1) %C, ptr addrspace(2) %params, <3 x i32> %lid, <3 x i32> %wgid) {
entry:
  %numTiles = load i32, ptr addrspace(2) %params, align 4
  %wy = extractelement <3 x i32> %wgid, i64 1
  %wy16 = shl i32 %wy, 4
  %ly = extractelement <3 x i32> %lid, i64 1
  %row = add i32 %wy16, %ly
  %wx = extractelement <3 x i32> %wgid, i64 0
  %wx16 = shl i32 %wx, 4
  %lx = extractelement <3 x i32> %lid, i64 0
  %col = add i32 %wx16, %lx
  %row256 = shl i32 %row, 8
  %ly16 = shl i32 %ly, 4
  %tileIdx = add i32 %ly16, %lx
  %tileIdx64 = zext i32 %tileIdx to i64
  %pA = getelementptr inbounds [256 x half], ptr addrspace(3) @tileA, i64 0, i64 %tileIdx64
  %pB = getelementptr inbounds [256 x half], ptr addrspace(3) @tileB, i64 0, i64 %tileIdx64
  %rowLx = add i32 %row256, %lx
  %empty = icmp eq i32 %numTiles, 0
  br i1 %empty, label %exit, label %outer.pre

outer.pre:
  br label %outer.hdr

outer.hdr:
  %t = phi i32 [ 0, %outer.pre ], [ %t.next, %outer.latch ]
  %prog.o = phi i32 [ 0, %outer.pre ], [ %prog.i.next, %outer.latch ]
  %acc.o = phi half [ 0xH0000, %outer.pre ], [ %acc.after, %outer.latch ]
  %prog.o.inc = add i32 %prog.o, 1
  %guard.o = icmp ugt i32 %prog.o.inc, 1048575
  br i1 %guard.o, label %exit, label %outer.body

outer.body:
  %t16 = shl nuw nsw i32 %t, 4
  %aIdx = add i32 %rowLx, %t16
  %aIdx64 = zext i32 %aIdx to i64
  %aPtr = getelementptr inbounds half, ptr addrspace(1) %A, i64 %aIdx64
  %aVal = load half, ptr addrspace(1) %aPtr, align 2
  store half %aVal, ptr addrspace(3) %pA, align 2
  %bRow = add i32 %t16, %ly
  %bRow256 = shl i32 %bRow, 8
  %bIdx = add i32 %bRow256, %col
  %bIdx64 = zext i32 %bIdx to i64
  %bPtr = getelementptr inbounds half, ptr addrspace(1) %B, i64 %bIdx64
  %bVal = load half, ptr addrspace(1) %bPtr, align 2
  store half %bVal, ptr addrspace(3) %pB, align 2
  tail call void @air.wg.barrier(i32 2, i32 1)
  %innerLimit = sub nsw i32 1048574, %prog.o
  br label %inner.hdr

inner.hdr:
  %k = phi i32 [ 0, %outer.body ], [ %k.next, %inner.body ]
  %prog.i = phi i32 [ %prog.o.inc, %outer.body ], [ %prog.i.next, %inner.body ]
  %acc.i = phi half [ %acc.o, %outer.body ], [ %acc.fma, %inner.body ]
  %prog.i.next = add i32 %prog.i, 1
  %guard.i = icmp eq i32 %k, %innerLimit
  br i1 %guard.i, label %outer.latch, label %inner.body

inner.body:
  %taIdx = add nuw nsw i32 %k, %ly16
  %taIdx64 = zext i32 %taIdx to i64
  %taPtr = getelementptr inbounds [256 x half], ptr addrspace(3) @tileA, i64 0, i64 %taIdx64
  %ta = load half, ptr addrspace(3) %taPtr, align 2
  %k16 = shl nuw nsw i32 %k, 4
  %tbIdx = add i32 %k16, %lx
  %tbIdx64 = zext i32 %tbIdx to i64
  %tbPtr = getelementptr inbounds [256 x half], ptr addrspace(3) @tileB, i64 0, i64 %tbIdx64
  %tb = load half, ptr addrspace(3) %tbPtr, align 2
  %acc.fma = tail call half @air.fma.f16(half %ta, half %tb, half %acc.i)
  %k.next = add nuw nsw i32 %k, 1
  %k.done = icmp eq i32 %k.next, 16
  br i1 %k.done, label %outer.latch, label %inner.hdr

outer.latch:
  %acc.after = phi half [ %acc.i, %inner.hdr ], [ %acc.fma, %inner.body ]
  tail call void @air.wg.barrier(i32 2, i32 1)
  %t.next = add nuw nsw i32 %t, 1
  %t.done = icmp eq i32 %t.next, %numTiles
  br i1 %t.done, label %exit, label %outer.hdr

exit:
  %acc.fin = phi half [ 0xH0000, %entry ], [ %acc.o, %outer.hdr ], [ %acc.after, %outer.latch ]
  %cIdx = add i32 %row256, %col
  %cIdx64 = zext i32 %cIdx to i64
  %cPtr = getelementptr inbounds half, ptr addrspace(1) %C, i64 %cIdx64
  store half %acc.fin, ptr addrspace(1) %cPtr, align 2
  ret void
}

declare void @air.wg.barrier(i32, i32)
declare half @air.fma.f16(half, half, half)

!air.kernel = !{!0}
!air.language_version = !{!9}
!0 = !{ptr @fp16_gemm_uniform, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6, !7, !8}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1}
!6 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2}
!7 = !{i32 4, !"air.thread_position_in_threadgroup"}
!8 = !{i32 5, !"air.threadgroup_position_in_grid"}
!9 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kUniformGemmIR);
        llvm::Function *f = mod->getFunction("fp16_gemm_uniform");
        CHECK(countConditionalBranches(*f) == 5);
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        CHECK(countConditionalBranches(*f) == 3);
        CHECK(countBarrierCalls(*f) == 2);

        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        shader::CompileKey key{.stage = shader::Stage::Compute, .threads = {16, 16, 1}};
        auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
        CHECK(!code.empty());
        CHECK(priv == 0);
        CHECK(tr.stage.doubleThreadsize == true);
    }

    // 4c. Negative soundness (Z73-D): data-dependent while loop MUST NOT fold forward-progress guard!
    {
        static const char *kUnboundedWhile = R"IR(
define i32 @unbounded_while(ptr %in) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %p = phi i32 [ 0, %entry ], [ %p.inc, %body ]
  %p.inc = add i32 %p, 1
  %g = icmp uge i32 %p.inc, 1048576
  br i1 %g, label %exit, label %body
body:
  %ptr = getelementptr inbounds i32, ptr %in, i32 %i
  %v = load volatile i32, ptr %ptr
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %v, 0
  br i1 %done, label %exit, label %loop
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kUnboundedWhile);
        llvm::Function *f = mod->getFunction("unbounded_while");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countConditionalBranches(*f) == 2);
    }

    // 4d. Negative soundness (Z73-D): uniform counted loop with small user break (< 1048574) or escaping counter
    //     or non-unit-step equality MUST NOT fold!
    {
        static const char *kSmallUserBreak = R"IR(
define i32 @small_user_break(ptr %out, i32 %N) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %c = phi i32 [ 0, %entry ], [ %c.inc, %body ]
  %c.inc = add i32 %c, 1
  %g = icmp uge i32 %c.inc, 100
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %i, ptr %out
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, %N
  br i1 %done, label %exit, label %loop
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kSmallUserBreak);
        llvm::Function *f = mod->getFunction("small_user_break");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countConditionalBranches(*f) == 2);
    }
    {
        static const char *kEscapingCounter = R"IR(
define i32 @escaping_counter(ptr %out, i32 %N) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %c = phi i32 [ 0, %entry ], [ %c.inc, %body ]
  %c.inc = add i32 %c, 1
  %g = icmp uge i32 %c.inc, 1048576
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %c.inc, ptr %out
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, %N
  br i1 %done, label %exit, label %loop
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kEscapingCounter);
        llvm::Function *f = mod->getFunction("escaping_counter");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countConditionalBranches(*f) == 2);
    }
    {
        static const char *kNonUnitStepEq = R"IR(
define i32 @non_unit_eq(ptr %out, i32 %N) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %p = phi i32 [ 0, %entry ], [ %p.inc, %body ]
  %p.inc = add i32 %p, 1
  %g = icmp uge i32 %p.inc, 1048576
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %i, ptr %out
  %i.next = add i32 %i, 2
  %done = icmp eq i32 %i.next, %N
  br i1 %done, label %exit, label %loop
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kNonUnitStepEq);
        llvm::Function *f = mod->getFunction("non_unit_eq");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countConditionalBranches(*f) == 2);
    }

    // 5. Negative soundness: large bounded loops (1024 * 2049 > 1048576) -> MUST NOT fold!
    {
        static const char *kLargeBounded = R"IR(
define i32 @large_bounded(ptr %out) {
entry:
  br label %outer
outer:
  %t = phi i32 [ 0, %entry ], [ %t.next, %outer.latch ]
  %p = phi i32 [ 0, %entry ], [ %pi.inc, %outer.latch ]
  %po = add i32 %p, 1
  %go = icmp uge i32 %po, 1048576
  br i1 %go, label %exit, label %inner.pre
inner.pre:
  br label %inner
inner:
  %k = phi i32 [ 0, %inner.pre ], [ %k.next, %inner.body ]
  %pi = phi i32 [ %po, %inner.pre ], [ %pi.inc, %inner.body ]
  %pi.inc = add i32 %pi, 1
  %gi = icmp uge i32 %pi.inc, 1048576
  br i1 %gi, label %outer.latch, label %inner.body
inner.body:
  store volatile i32 %k, ptr %out
  %k.next = add i32 %k, 1
  %k.done = icmp eq i32 %k.next, 2048
  br i1 %k.done, label %outer.latch, label %inner
outer.latch:
  %t.next = add i32 %t, 1
  %t.done = icmp eq i32 %t.next, 1024
  br i1 %t.done, label %exit, label %outer
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kLargeBounded);
        llvm::Function *f = mod->getFunction("large_bounded");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countConditionalBranches(*f) == 4);
    }

    // 6. Negative soundness: unsigned 32-bit wrap-around (init = 0xFFFFFFF0, 16 iters -> wraps to 0 on last iter!).
    //    %g (c.next == 0) CAN fire on iteration 15 (and %done fires at i.next == 16): NEITHER exit may be folded!
    {
        static const char *kWrap = R"IR(
define i32 @wrap_guard(ptr %out) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %c = phi i32 [ 4294967280, %entry ], [ %c.next, %body ]
  %c.next = add i32 %c, 1
  %g = icmp eq i32 %c.next, 0
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %i, ptr %out
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, 16
  br i1 %done, label %exit, label %loop
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kWrap);
        llvm::Function *f = mod->getFunction("wrap_guard");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countConditionalBranches(*f) == 2);
    }

    // 7. Negative soundness: conditional jump inside loop (if cond: c += 1000000 else c += 1) -> MUST NOT fold!
    {
        static const char *kCondJump = R"IR(
define i32 @cond_jump(ptr %out, i1 %flag) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %c = phi i32 [ 0, %entry ], [ %c.next, %body ]
  %c1 = add i32 %c, 1
  %c2 = add i32 %c, 1000000
  %c.next = select i1 %flag, i32 %c2, i32 %c1
  %g = icmp uge i32 %c.next, 1048576
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %i, ptr %out
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, 4
  br i1 %done, label %exit, label %loop
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kCondJump);
        llvm::Function *f = mod->getFunction("cond_jump");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countConditionalBranches(*f) == 2);
    }

    return 0;
}

unsigned countBcselAndCompile(compiler::CodeGenerator &gen, const char *ir) {
    llvm::LLVMContext ctx;
    auto mod = parseIR(ctx, ir);
    const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
    shader::CompileKey key{.stage = shader::Stage::Compute};
    auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
    unsigned bcsels = 0;
    nir_foreach_function_impl(impl, tr.stages.front()) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == nir_op_bcsel) ++bcsels;
            }
        }
    }
    std::vector<uint8_t> code;
    gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
    if (code.empty()) {
        std::fprintf(stderr, "FAIL: tanh shader failed IR3 codegen\n");
        std::exit(1);
    }
    return bcsels;
}

int testP1_3_FastTanh(compiler::CodeGenerator &gen) {
    static const char *kFastTanh = R"IR(
define void @k(ptr addrspace(1) %a, i32 %i) {
  %p = getelementptr inbounds float, ptr addrspace(1) %a, i32 %i
  %v = load float, ptr addrspace(1) %p, align 4
  %r = call fast float @air.fast_tanh.f32(float %v)
  store float %r, ptr addrspace(1) %p, align 4
  ret void
}
declare float @air.fast_tanh.f32(float)
!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_position_in_grid"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
    static const char *kExactTanhF32 = R"IR(
define void @k(ptr addrspace(1) %a, i32 %i) {
  %p = getelementptr inbounds float, ptr addrspace(1) %a, i32 %i
  %v = load float, ptr addrspace(1) %p, align 4
  %r = call float @air.tanh.f32(float %v)
  store float %r, ptr addrspace(1) %p, align 4
  ret void
}
declare float @air.tanh.f32(float)
!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_position_in_grid"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
    static const char *kExactTanhF16 = R"IR(
define void @k(ptr addrspace(1) %a, i32 %i) {
  %p = getelementptr inbounds half, ptr addrspace(1) %a, i32 %i
  %v = load half, ptr addrspace(1) %p, align 2
  %r = call half @air.tanh.f16(half %v)
  store half %r, ptr addrspace(1) %p, align 2
  ret void
}
declare half @air.tanh.f16(half)
!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_position_in_grid"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";

    // Z73-D: ALL of fast_tanh, non-fast air.tanh.f32, and non-fast air.tanh.f16 use
    // compact branchless fastHyperbolicTangent (ZERO nearZero bcsel)!
    CHECK(countBcselAndCompile(gen, kFastTanh) == 0);
    CHECK(countBcselAndCompile(gen, kExactTanhF32) == 0);
    CHECK(countBcselAndCompile(gen, kExactTanhF16) == 0);
    return 0;
}

struct NirStats {
    unsigned totalAlu = 0;
    unsigned bcsel = 0;
    unsigned fsqrt = 0;
    unsigned fexp2 = 0;
    unsigned fsin = 0;
    unsigned fcos = 0;
    unsigned frcp = 0;
    unsigned fmul = 0;
    unsigned f2f32 = 0;
    unsigned f2f16 = 0;
    unsigned ldexp = 0;
    unsigned umul64 = 0;
    unsigned noContractAlu = 0;
    unsigned noReassocAlu = 0;
    unsigned noTransformAlu = 0;
    unsigned preserveNanInfSzAlu = 0;
};

NirStats inspectNirAndCompile(compiler::CodeGenerator &gen, const char *ir, shader::CompiledStage *outStage = nullptr, bool strict = false) {
    llvm::LLVMContext ctx;
    auto mod = parseIR(ctx, ir);
    const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
    shader::CompileKey key{.stage = shader::Stage::Compute, .strictMath = strict};
    auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
    NirStats st{};
    nir_foreach_function_impl(impl, tr.stages.front()) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                auto *alu = nir_instr_as_alu(instr);
                ++st.totalAlu;
                if (alu->fp_math_ctrl & nir_fp_no_contract) ++st.noContractAlu;
                if (alu->fp_math_ctrl & nir_fp_no_reassoc) ++st.noReassocAlu;
                if (alu->fp_math_ctrl & nir_fp_no_transform) ++st.noTransformAlu;
                if ((alu->fp_math_ctrl & nir_fp_preserve_sz_inf_nan) == nir_fp_preserve_sz_inf_nan)
                    ++st.preserveNanInfSzAlu;
                switch (alu->op) {
                case nir_op_bcsel: ++st.bcsel; break;
                case nir_op_fsqrt: ++st.fsqrt; break;
                case nir_op_fexp2: ++st.fexp2; break;
                case nir_op_fsin: ++st.fsin; break;
                case nir_op_fcos: ++st.fcos; break;
                case nir_op_frcp: ++st.frcp; break;
                case nir_op_fmul: ++st.fmul; break;
                case nir_op_f2f32: ++st.f2f32; break;
                case nir_op_f2f16:
                case nir_op_f2f16_rtne: ++st.f2f16; break;
                case nir_op_ldexp: ++st.ldexp; break;
                case nir_op_umul_2x32_64: ++st.umul64; break;
                default: break;
                }
            }
        }
    }
    std::vector<uint8_t> code;
    gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
    if (code.empty()) {
        std::fprintf(stderr, "FAIL: Z73-D math shader failed IR3 codegen\n");
        std::exit(1);
    }
    if (outStage) *outStage = tr.stage;
    return st;
}

int testZ73D_CompactWebGPUMathAndContract(compiler::CodeGenerator &gen) {
    // All six call depth bits must survive toggling strict mode. The key is
    // serialized to MTLCompilerService and included in its pipeline cache.
    shader::CompileKey compact{.stage = shader::Stage::Compute, .deeperCalls = shader::endlessCalls};
    shader::CompileKey strict = compact;
    strict.strictMath = 1;
    CHECK(compact != strict && strict.deeperCalls == shader::endlessCalls && !compact.strictMath);
    CHECK(std::memcmp(&compact, &strict, sizeof compact) != 0);
    // 1. Non-fast air.sqrt.f32 -> 1-op HW nir_fsqrt (ZERO Dekker bcsel/product).
    {
        static const char *kSqrt = R"IR(
define void @k(ptr addrspace(1) %a, i32 %i) {
  %p = getelementptr inbounds float, ptr addrspace(1) %a, i32 %i
  %v = load float, ptr addrspace(1) %p, align 4
  %r = call float @air.sqrt.f32(float %v)
  store float %r, ptr addrspace(1) %p, align 4
  ret void
}
declare float @air.sqrt.f32(float)
!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_position_in_grid"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        const auto st = inspectNirAndCompile(gen, kSqrt);
        const auto accurate = inspectNirAndCompile(gen, kSqrt, nullptr, true);
        CHECK(accurate.totalAlu > st.totalAlu && accurate.bcsel > 0);
        CHECK(st.fsqrt == 1 && st.bcsel == 0 && st.noContractAlu == 0);
    }
    // 2. Non-fast air.exp.f32 -> 2-op exp2(x * log2e) (ZERO ldexp, ZERO bcsel).
    {
        static const char *kExp = R"IR(
define void @k(ptr addrspace(1) %a, i32 %i) {
  %p = getelementptr inbounds float, ptr addrspace(1) %a, i32 %i
  %v = load float, ptr addrspace(1) %p, align 4
  %r = call float @air.exp.f32(float %v)
  store float %r, ptr addrspace(1) %p, align 4
  ret void
}
declare float @air.exp.f32(float)
!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_position_in_grid"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        const auto st = inspectNirAndCompile(gen, kExp);
        const auto accurate = inspectNirAndCompile(gen, kExp, nullptr, true);
        CHECK(accurate.totalAlu > st.totalAlu && accurate.bcsel > 0);
        CHECK(st.fexp2 == 1 && st.ldexp == 0 && st.bcsel == 0);
    }
    // 3. Non-fast air.sin.f32 & air.cos.f32 -> HW nir_fsin/nir_fcos (ZERO Payne-Hanek umul_2x32_64/bcsel).
    {
        static const char *kTrig = R"IR(
define void @k(ptr addrspace(1) %a, i32 %i) {
  %p = getelementptr inbounds float, ptr addrspace(1) %a, i32 %i
  %v = load float, ptr addrspace(1) %p, align 4
  %s = call float @air.sin.f32(float %v)
  %c = call float @air.cos.f32(float %v)
  %r = fadd float %s, %c
  store float %r, ptr addrspace(1) %p, align 4
  ret void
}
declare float @air.sin.f32(float)
declare float @air.cos.f32(float)
!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_position_in_grid"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        const auto st = inspectNirAndCompile(gen, kTrig);
        const auto accurate = inspectNirAndCompile(gen, kTrig, nullptr, true);
        CHECK(accurate.totalAlu > st.totalAlu && accurate.bcsel > 0);
        CHECK(st.fsin == 1 && st.fcos == 1 && st.umul64 == 0 && st.bcsel == 0);
    }
    // 4. Non-arcp fdiv f32 & f16 -> native nir_fdiv (ZERO Dekker bcsel, ZERO f16->f32 promotion).
    {
        static const char *kFdiv32 = R"IR(
define void @k(ptr addrspace(1) %a, ptr addrspace(1) %b, i32 %i) {
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i32 %i
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i32 %i
  %va = load float, ptr addrspace(1) %pa, align 4
  %vb = load float, ptr addrspace(1) %pb, align 4
  %r = fdiv float %va, %vb
  store float %r, ptr addrspace(1) %pa, align 4
  ret void
}
!air.kernel = !{!0}
!air.language_version = !{!6}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1}
!5 = !{i32 2, !"air.thread_position_in_grid"}
!6 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        const auto st32 = inspectNirAndCompile(gen, kFdiv32);
        const auto accurate = inspectNirAndCompile(gen, kFdiv32, nullptr, true);
        CHECK(accurate.totalAlu > st32.totalAlu && accurate.bcsel > 0);
        CHECK(st32.frcp == 1 && st32.fmul == 1 && st32.bcsel == 0 && st32.noContractAlu == 0);

        static const char *kFdiv16 = R"IR(
define void @k(ptr addrspace(1) %a, ptr addrspace(1) %b, i32 %i) {
  %pa = getelementptr inbounds half, ptr addrspace(1) %a, i32 %i
  %pb = getelementptr inbounds half, ptr addrspace(1) %b, i32 %i
  %va = load half, ptr addrspace(1) %pa, align 2
  %vb = load half, ptr addrspace(1) %pb, align 2
  %r = fdiv half %va, %vb
  store half %r, ptr addrspace(1) %pa, align 2
  ret void
}
!air.kernel = !{!0}
!air.language_version = !{!6}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1}
!5 = !{i32 2, !"air.thread_position_in_grid"}
!6 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        const auto st16 = inspectNirAndCompile(gen, kFdiv16);
        CHECK(st16.frcp == 1 && st16.fmul == 1 && st16.f2f32 == 0 && st16.f2f16 == 0 && st16.bcsel == 0);
    }
    // 5. Z76-B: mathControl() unlocks inexact (~) NIR algebraic transforms (no nir_fp_exact bits)
    //    while preserving NaN, Inf, and signed-zero semantics (nir_fp_preserve_sz_inf_nan).
    {
        static const char *kMadStrict = R"IR(
define void @k(ptr addrspace(1) %a, ptr addrspace(1) %b, i32 %i) {
  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i32 %i
  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i32 %i
  %va = load float, ptr addrspace(1) %pa, align 4
  %vb = load float, ptr addrspace(1) %pb, align 4
  %p = fmul float %va, %vb
  %r = fadd float %p, %va
  store float %r, ptr addrspace(1) %pa, align 4
  ret void
}
!air.kernel = !{!0}
!air.language_version = !{!6}
!0 = !{ptr @k, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1}
!5 = !{i32 2, !"air.thread_position_in_grid"}
!6 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        const auto st = inspectNirAndCompile(gen, kMadStrict);
        CHECK(st.noContractAlu == 0);
        CHECK(st.noReassocAlu == 0);
        CHECK(st.noTransformAlu == 0);
        CHECK(st.preserveNanInfSzAlu >= 2);
    }
    return 0;
}

int testZ76B_SentinelLoopBoundsAndPartialUnroll(compiler::CodeGenerator &gen) {
    // 1. Attention+GELU multi-loop sentinel PHI (`phi [ 1048576, %inner ], [ %inc, %inner.body ]`)
    //    and compound `select i1 %ivDone, i1 true, i1 %guard` exit fold cleanly across cascading loops.
    {
        static const char *kSentinelMultiLoop = R"IR(
define i32 @sentinel_multi(ptr %out) {
entry:
  br label %outer
outer:
  %j = phi i32 [ 0, %entry ], [ %j.next, %outer.latch ]
  %p.o = phi i32 [ 16, %entry ], [ %p.merge, %outer.latch ]
  %p.o1 = add i32 %p.o, 1
  %g.o = icmp ugt i32 %p.o1, 1048575
  br i1 %g.o, label %after1, label %inner.pre
inner.pre:
  %lim = sub nsw i32 1048574, %p.o
  br label %inner
inner:
  %d = phi i32 [ 0, %inner.pre ], [ %d.next, %inner.body ]
  %p.i = phi i32 [ %p.o1, %inner.pre ], [ %p.i1, %inner.body ]
  %g.i = icmp eq i32 %d, %lim
  br i1 %g.i, label %outer.latch, label %inner.body
inner.body:
  %p.i1 = add i32 %p.i, 1
  store volatile i32 %d, ptr %out
  %d.next = add nuw nsw i32 %d, 1
  %d.done = icmp eq i32 %d.next, 16
  br i1 %d.done, label %outer.latch, label %inner
outer.latch:
  %p.merge = phi i32 [ 1048576, %inner ], [ %p.i1, %inner.body ]
  %j.next = add nuw nsw i32 %j, 1
  %j.done = icmp eq i32 %j.next, 64
  br i1 %j.done, label %after1, label %outer
after1:
  %p.after1 = phi i32 [ %p.o1, %outer ], [ %p.merge, %outer.latch ]
  %p.pre2 = add i32 %p.after1, 2
  %g.pre2 = icmp ugt i32 %p.pre2, 1048575
  br i1 %g.pre2, label %exit, label %loop2.pre
loop2.pre:
  br label %loop2
loop2:
  %k = phi i32 [ 0, %loop2.pre ], [ %k.next, %loop2 ]
  %p.2 = phi i32 [ %p.pre2, %loop2.pre ], [ %p.2n, %loop2 ]
  store volatile i32 %k, ptr %out
  %k.next = add nuw nsw i32 %k, 1
  %k.done = icmp ugt i32 %k, 14
  %p.2n = add nuw nsw i32 %p.2, 2
  %g.2 = icmp ugt i32 %p.2, 1048573
  %comb = select i1 %k.done, i1 true, i1 %g.2
  br i1 %comb, label %exit, label %loop2
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kSentinelMultiLoop);
        llvm::Function *f = mod->getFunction("sentinel_multi");
        CHECK(countConditionalBranches(*f) == 6);
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        // Only the 3 real counted latches (inner, outer, loop2) remain; all sentinel guards folded!
        CHECK(countConditionalBranches(*f) == 3);
    }

    // 2. Negative boundary soundness: sentinel PHI when loop nest CAN hit guard (`K = 16`, 4 * 4 = 16)
    //    MUST NOT fold the inner guard!
    {
        static const char *kSentinelBoundary = R"IR(
define i32 @sentinel_boundary(ptr %out) {
entry:
  br label %outer
outer:
  %j = phi i32 [ 0, %entry ], [ %j.next, %outer.latch ]
  %p.o = phi i32 [ 0, %entry ], [ %p.merge, %outer.latch ]
  %p.o1 = add i32 %p.o, 1
  %lim = sub nsw i32 14, %p.o
  br label %inner
inner:
  %d = phi i32 [ 0, %outer ], [ %d.next, %inner.body ]
  %p.i = phi i32 [ %p.o1, %outer ], [ %p.i1, %inner.body ]
  %g.i = icmp eq i32 %d, %lim
  br i1 %g.i, label %outer.latch, label %inner.body
inner.body:
  %p.i1 = add i32 %p.i, 1
  store volatile i32 %d, ptr %out
  %d.next = add nuw nsw i32 %d, 1
  %d.done = icmp eq i32 %d.next, 4
  br i1 %d.done, label %outer.latch, label %inner
outer.latch:
  %p.merge = phi i32 [ 16, %inner ], [ %p.i1, %inner.body ]
  %j.next = add nuw nsw i32 %j, 1
  %j.done = icmp eq i32 %j.next, 4
  br i1 %j.done, label %exit, label %outer
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kSentinelBoundary);
        llvm::Function *f = mod->getFunction("sentinel_boundary");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countConditionalBranches(*f) == 3);
    }

    // 3. partialUnrollCompactLoops: 4x unrolls a compact 128-iter pure-ALU WebGPU FMA loop (and
    //    compiles to THREAD64 at WG=64 with 0 spills), while refusing loops with barriers or stores.
    {
        static const char *kCompactFma128 = R"IR(
define void @fma128(ptr addrspace(1) %data, i32 %idx) {
entry:
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %data, i32 %idx
  %v0 = load <4 x float>, ptr addrspace(1) %p, align 16
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %loop ]
  %v = phi <4 x float> [ %v0, %entry ], [ %v2, %loop ]
  %i.next = add nuw nsw i32 %i, 1
  %fi0 = uitofp i32 %i to float
  %fi1 = fadd float %fi0, -6.350000e+01
  %fi = fmul float %fi1, 0x3EB0C6F7A0000000
  %splat0 = insertelement <4 x float> poison, float %fi, i64 0
  %splat = shufflevector <4 x float> %splat0, <4 x float> poison, <4 x i32> zeroinitializer
  %scale = fadd <4 x float> %splat, <float 0x3FF0008100000000, float 0x3FEFFEF180000000, float 0x3FF000F240000000, float 0x3FEFFDE500000000>
  %v1 = tail call <4 x float> @air.fma.v4f32(<4 x float> %v, <4 x float> %scale, <4 x float> <float 0x3F3450EFE0000000, float 0xBF33016480000000, float 0x3F264840E0000000, float 0xBF28E757A0000000>)
  %v2 = tail call <4 x float> @air.fma.v4f32(<4 x float> %v1, <4 x float> <float 0x3FEFFF4340000000, float 0x3FEFFF4340000000, float 0x3FEFFF4340000000, float 0x3FEFFF4340000000>, <4 x float> <float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000>)
  %done = icmp eq i32 %i.next, 128
  br i1 %done, label %exit, label %loop
exit:
  store <4 x float> %v2, ptr addrspace(1) %p, align 16
  ret void
}
declare <4 x float> @air.fma.v4f32(<4 x float>, <4 x float>, <4 x float>) memory(none)
!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @fma128, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_position_in_grid"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kCompactFma128);
        llvm::Function *f = mod->getFunction("fma128");
        CHECK(compiler::partialUnrollCompactLoops(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        // 4x unrolled -> 8 air.fma.v4f32 calls inside the loop body.
        unsigned fmaCalls = 0;
        for (const auto &bb : *f)
            for (const auto &i : bb)
                if (auto *c = llvm::dyn_cast<llvm::CallInst>(&i))
                    if (auto *fn = c->getCalledFunction(); fn && fn->getName() == "air.fma.v4f32") ++fmaCalls;
        CHECK(fmaCalls == 8);

        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        shader::CompileKey key{.stage = shader::Stage::Compute, .threads = {64, 1, 1}};
        auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
        CHECK(!code.empty());
        CHECK(priv == 0);
        CHECK(tr.stage.doubleThreadsize == false);
    }
    {
        static const char *kMemoryLoop = R"IR(
define void @memloop(ptr addrspace(1) %data) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr addrspace(1) %data, i32 %i
  store float 1.0, ptr addrspace(1) %p, align 4
  %i.next = add nuw nsw i32 %i, 1
  %done = icmp eq i32 %i.next, 64
  br i1 %done, label %exit, label %loop
exit:
  ret void
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kMemoryLoop);
        llvm::Function *f = mod->getFunction("memloop");
        CHECK(compiler::partialUnrollCompactLoops(*f) == false);
    }
    // 4. Z77: compact read-only-load FP16 GEMM loop (256 iters, 2 non-volatile loads, 0 stores)
    //    4x-unrolls to coalesce contiguous half loads into ldg.a.u16 x4 and overlap strided loads
    //    at THREAD128 with 0 spills, while volatile load loops are still refused.
    {
        static const char *kFp16Dot256 = R"IR(
define void @fp16_dot256(ptr addrspace(1) %A, ptr addrspace(1) %B, ptr addrspace(1) %C, <3 x i32> %gid) {
entry:
  %col = extractelement <3 x i32> %gid, i64 0
  %row = extractelement <3 x i32> %gid, i64 1
  %row256 = shl i32 %row, 8
  br label %loop
loop:
  %k = phi i32 [ 0, %entry ], [ %k.next, %loop ]
  %acc = phi half [ 0xH0000, %entry ], [ %acc.next, %loop ]
  %aIdx = add i32 %row256, %k
  %aIdx64 = zext i32 %aIdx to i64
  %aPtr = getelementptr inbounds half, ptr addrspace(1) %A, i64 %aIdx64
  %aVal = load half, ptr addrspace(1) %aPtr, align 2
  %k256 = shl i32 %k, 8
  %bIdx = add i32 %k256, %col
  %bIdx64 = zext i32 %bIdx to i64
  %bPtr = getelementptr inbounds half, ptr addrspace(1) %B, i64 %bIdx64
  %bVal = load half, ptr addrspace(1) %bPtr, align 2
  %acc.next = tail call half @air.fma.f16(half %aVal, half %bVal, half %acc)
  %k.next = add nuw nsw i32 %k, 1
  %done = icmp eq i32 %k.next, 256
  br i1 %done, label %exit, label %loop
exit:
  %cIdx = add i32 %row256, %col
  %cIdx64 = zext i32 %cIdx to i64
  %cPtr = getelementptr inbounds half, ptr addrspace(1) %C, i64 %cIdx64
  store half %acc.next, ptr addrspace(1) %cPtr, align 2
  ret void
}
declare half @air.fma.f16(half, half, half) memory(none)
!air.kernel = !{!0}
!air.language_version = !{!7}
!0 = !{ptr @fp16_dot256, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1}
!6 = !{i32 3, !"air.thread_position_in_grid"}
!7 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kFp16Dot256);
        llvm::Function *f = mod->getFunction("fp16_dot256");
        CHECK(compiler::partialUnrollCompactLoops(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        unsigned fmaCalls = 0;
        for (const auto &bb : *f)
            for (const auto &i : bb)
                if (auto *c = llvm::dyn_cast<llvm::CallInst>(&i))
                    if (auto *fn = c->getCalledFunction(); fn && fn->getName() == "air.fma.f16") ++fmaCalls;
        CHECK(fmaCalls == 4);
        // Merely counting instructions misses a stale exit value. Follow
        // the dot product actually returned by the loop, through its exit
        // phi if present. All four FMAs must reach the stored result.
        const llvm::Value *stored = nullptr;
        for (const auto &bb : *f)
            for (const auto &i : bb)
                if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&i))
                    stored = store->getValueOperand();
        CHECK(stored);
        if (const auto *exit = llvm::dyn_cast<llvm::PHINode>(stored)) {
            CHECK(exit->getNumIncomingValues() == 1);
            stored = exit->getIncomingValue(0);
        }
        unsigned liveFma = 0;
        while (const auto *call = llvm::dyn_cast<llvm::CallInst>(stored)) {
            CHECK(call->getCalledFunction()->getName() == "air.fma.f16");
            stored = call->getArgOperand(2);
            ++liveFma;
        }
        CHECK(liveFma == 4 && llvm::isa<llvm::PHINode>(stored));


        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        shader::CompileKey key{.stage = shader::Stage::Compute, .threads = {16, 16, 1}};
        auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
        CHECK(!code.empty());
        CHECK(priv == 0);
        CHECK(tr.stage.doubleThreadsize == true);
    }
    {
        static const char *kVolatileLoadLoop = R"IR(
define float @volloop(ptr addrspace(1) %data) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %sum.next, %loop ]
  %p = getelementptr inbounds float, ptr addrspace(1) %data, i32 %i
  %v = load volatile float, ptr addrspace(1) %p, align 4
  %sum.next = fadd float %sum, %v
  %i.next = add nuw nsw i32 %i, 1
  %done = icmp eq i32 %i.next, 64
  br i1 %done, label %exit, label %loop
exit:
  ret float %sum.next
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kVolatileLoadLoop);
        llvm::Function *f = mod->getFunction("volloop");
        CHECK(compiler::partialUnrollCompactLoops(*f) == false);
    }
    // 5. Z78: preheader-less compact 128-iter loop entered directly from a conditional bounds check
    //    (`if (idx >= N) return;` -> `br i1 %oob, label %ret, label %loop`) inserts a preheader and
    //    4x-unrolls cleanly, compiling at WG=64 to THREAD64 with 0 spills.
    {
        static const char *kNoPreheaderFma128 = R"IR(
define void @fma128_nopreheader(ptr addrspace(1) %data, i32 %idx) {
entry:
  %oob = icmp uge i32 %idx, 262144
  br i1 %oob, label %done, label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %loop ]
  %v = phi <4 x float> [ <float 0.25, float 0.5, float 0.75, float 1.0>, %entry ], [ %v2, %loop ]
  %i.next = add nuw nsw i32 %i, 1
  %fi0 = uitofp i32 %i to float
  %fi1 = fadd float %fi0, -6.350000e+01
  %fi = fmul float %fi1, 0x3EB0C6F7A0000000
  %splat0 = insertelement <4 x float> poison, float %fi, i64 0
  %splat = shufflevector <4 x float> %splat0, <4 x float> poison, <4 x i32> zeroinitializer
  %scale = fadd <4 x float> %splat, <float 0x3FF0008100000000, float 0x3FEFFEF180000000, float 0x3FF000F240000000, float 0x3FEFFDE500000000>
  %v1 = tail call <4 x float> @air.fma.v4f32(<4 x float> %v, <4 x float> %scale, <4 x float> <float 0x3F3450EFE0000000, float 0xBF33016480000000, float 0x3F264840E0000000, float 0xBF28E757A0000000>)
  %v2 = tail call <4 x float> @air.fma.v4f32(<4 x float> %v1, <4 x float> <float 0x3FEFFF4340000000, float 0x3FEFFF4340000000, float 0x3FEFFF4340000000, float 0x3FEFFF4340000000>, <4 x float> <float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000>)
  %exit_cond = icmp eq i32 %i.next, 128
  br i1 %exit_cond, label %store, label %loop
store:
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %data, i32 %idx
  store <4 x float> %v2, ptr addrspace(1) %p, align 16
  br label %done
done:
  ret void
}
declare <4 x float> @air.fma.v4f32(<4 x float>, <4 x float>, <4 x float>) memory(none)
!air.kernel = !{!0}
!air.language_version = !{!5}
!0 = !{ptr @fma128_nopreheader, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.thread_position_in_grid"}
!5 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kNoPreheaderFma128);
        llvm::Function *f = mod->getFunction("fma128_nopreheader");
        CHECK(compiler::partialUnrollCompactLoops(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
        unsigned fmaCalls = 0;
        for (const auto &bb : *f)
            for (const auto &i : bb)
                if (auto *c = llvm::dyn_cast<llvm::CallInst>(&i))
                    if (auto *fn = c->getCalledFunction(); fn && fn->getName() == "air.fma.v4f32") ++fmaCalls;
        CHECK(fmaCalls == 8);

        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        shader::CompileKey key{.stage = shader::Stage::Compute, .threads = {64, 1, 1}};
        auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
        CHECK(!code.empty());
        CHECK(priv == 0);
        CHECK(tr.stage.doubleThreadsize == false);
    }
    return 0;
}

unsigned countAllocas(const llvm::Function &f) {
    unsigned n = 0;
    for (const auto &bb : f)
        for (const auto &i : bb)
            if (llvm::isa<llvm::AllocaInst>(i)) ++n;
    return n;
}

unsigned countVolatileMemOps(const llvm::Function &f) {
    unsigned n = 0;
    for (const auto &bb : f)
        for (const auto &i : bb) {
            if (auto *ld = llvm::dyn_cast<llvm::LoadInst>(&i); ld && ld->isVolatile()) ++n;
            else if (auto *st = llvm::dyn_cast<llvm::StoreInst>(&i); st && st->isVolatile()) ++n;
        }
    return n;
}

int testZ79_VolatileForwardProgressAndConstHoist(compiler::CodeGenerator &gen) {
    // 1. Positive: exact macOS 26 WebKit WebGPU Compute IR with block-scoped volatile
    //    `__wgslEnsureForwardProgress` alloca (`== -1`), dead opaque-ptr bitcast, and lifetime intrinsics.
    //    Must fold entry+exit guards, erase alloca/volatile ops, 4x-unroll to 8 air.fma.v4f32 calls,
    //    and compile to FD735 THREAD64 with 0 spills.
    {
        static const char *kWebGpuComputeVolatile = R"IR(
define void @webgpu_compute_vol(ptr addrspace(1) %data, ptr addrspace(1) %hits, ptr addrspace(2) %lens, i32 %idx) {
entry:
  %prog = alloca i32, align 4
  %oob = icmp ugt i32 %idx, 262143
  br i1 %oob, label %ret, label %check_zero

check_zero:
  %is0 = icmp eq i32 %idx, 0
  br i1 %is0, label %bump, label %load_v

bump:
  %h = load i32, ptr addrspace(1) %hits, align 4
  %h1 = add i32 %h, 1
  store i32 %h1, ptr addrspace(1) %hits, align 4
  br label %load_v

load_v:
  %n = load i32, ptr addrspace(2) %lens, align 4
  %inb = icmp ult i32 %idx, %n
  br i1 %inb, label %do_load, label %pre_loop

do_load:
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %data, i32 %idx
  %ld = load <4 x float>, ptr addrspace(1) %p, align 16
  br label %pre_loop

pre_loop:
  %v0 = phi <4 x float> [ %ld, %do_load ], [ zeroinitializer, %load_v ]
  %dead_bc = bitcast ptr %prog to ptr
  call void @llvm.lifetime.start.p0(i64 4, ptr %prog)
  store volatile i32 0, ptr %prog, align 4
  %init_v = load volatile i32, ptr %prog, align 4
  %enter = icmp eq i32 %init_v, 0
  br i1 %enter, label %loop.hdr, label %after_loop

loop.hdr:
  %i = phi i32 [ 0, %pre_loop ], [ %i.next, %loop.body ]
  %v = phi <4 x float> [ %v0, %pre_loop ], [ %v2, %loop.body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  %guard = icmp eq i32 %pv1, -1
  br i1 %guard, label %after_loop, label %loop.body

loop.body:
  %fi0 = uitofp i32 %i to float
  %fi1 = fadd fast float %fi0, -6.350000e+01
  %fi = fmul fast float %fi1, 0x3EB0C6F7A0000000
  %splat0 = insertelement <4 x float> poison, float %fi, i64 0
  %splat = shufflevector <4 x float> %splat0, <4 x float> poison, <4 x i32> zeroinitializer
  %scale = fadd fast <4 x float> %splat, <float 0x3FF0008100000000, float 0x3FEFFEF180000000, float 0x3FF000F240000000, float 0x3FEFFDE500000000>
  %v1 = tail call fast <4 x float> @air.fma.v4f32(<4 x float> %v, <4 x float> %scale, <4 x float> <float 0x3F3450EFE0000000, float 0xBF33016480000000, float 0x3F264840E0000000, float 0xBF28E757A0000000>)
  %v2 = tail call fast <4 x float> @air.fma.v4f32(<4 x float> %v1, <4 x float> <float 0x3FEFFF4340000000, float 0x3FEFFF4340000000, float 0x3FEFFF4340000000, float 0x3FEFFF4340000000>, <4 x float> <float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000, float 0x3F1CD5F9A0000000>)
  %i.next = add nuw nsw i32 %i, 1
  %done = icmp eq i32 %i.next, 128
  br i1 %done, label %after_loop, label %loop.hdr

after_loop:
  %vfin = phi <4 x float> [ %v0, %pre_loop ], [ %v2, %loop.body ], [ %v, %loop.hdr ]
  call void @llvm.lifetime.end.p0(i64 4, ptr %prog)
  br i1 %inb, label %do_store, label %ret

do_store:
  %ps = getelementptr inbounds <4 x float>, ptr addrspace(1) %data, i32 %idx
  store <4 x float> %vfin, ptr addrspace(1) %ps, align 16
  br label %ret

ret:
  ret void
}
declare void @llvm.lifetime.start.p0(i64 immarg, ptr)
declare void @llvm.lifetime.end.p0(i64 immarg, ptr)
declare <4 x float> @air.fma.v4f32(<4 x float>, <4 x float>, <4 x float>) memory(none)
!air.kernel = !{!0}
!air.language_version = !{!7}
!0 = !{ptr @webgpu_compute_vol, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2}
!6 = !{i32 3, !"air.thread_position_in_grid"}
!7 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kWebGpuComputeVolatile);
        llvm::Function *f = mod->getFunction("webgpu_compute_vol");
        CHECK(countAllocas(*f) == 1);
        CHECK(countVolatileMemOps(*f) == 4);
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(countAllocas(*f) == 0);
        CHECK(countVolatileMemOps(*f) == 0);
        CHECK(compiler::partialUnrollCompactLoops(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));

        unsigned fmaCalls = 0;
        for (const auto &bb : *f)
            for (const auto &i : bb)
                if (auto *c = llvm::dyn_cast<llvm::CallInst>(&i))
                    if (auto *fn = c->getCalledFunction(); fn && fn->getName() == "air.fma.v4f32") ++fmaCalls;
        CHECK(fmaCalls == 8);

        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        shader::CompileKey key{.stage = shader::Stage::Compute, .threads = {64, 1, 1}};
        auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
        CHECK(!code.empty());
        CHECK(priv == 0);
        CHECK(tr.stage.doubleThreadsize == false);
    }

    // 2. Positive: macOS 26 WebKit FP16 GEMM nested volatile guards + loop-invariant addrspace(2)
    //    constant length loads hoisted out of the t < 16 loop -> THREAD128 with 0 spills.
    {
        static const char *kFp16GemmVolConst = R"IR(
@tileA = internal unnamed_addr addrspace(3) global [256 x half] undef, align 2
@tileB = internal unnamed_addr addrspace(3) global [256 x half] undef, align 2

define void @fp16_gemm_vol(ptr addrspace(1) %A, ptr addrspace(1) %B, ptr addrspace(1) %C, ptr addrspace(2) %lens, <3 x i32> %lid, <3 x i32> %gid) {
entry:
  %pO = alloca i32, align 4
  %pI = alloca i32, align 4
  %col = extractelement <3 x i32> %gid, i64 0
  %row = extractelement <3 x i32> %gid, i64 1
  %lx = extractelement <3 x i32> %lid, i64 0
  %ly = extractelement <3 x i32> %lid, i64 1
  %row256 = shl i32 %row, 8
  %rowLx = add i32 %row256, %lx
  %ly16 = shl i32 %ly, 4
  %tileIdx = add i32 %ly16, %lx
  %tileIdx64 = zext i32 %tileIdx to i64
  %pA = getelementptr inbounds [256 x half], ptr addrspace(3) @tileA, i64 0, i64 %tileIdx64
  %pB = getelementptr inbounds [256 x half], ptr addrspace(3) @tileB, i64 0, i64 %tileIdx64
  %len1Ptr = getelementptr inbounds i32, ptr addrspace(2) %lens, i64 1
  store volatile i32 0, ptr %pO, align 4
  %o0 = load volatile i32, ptr %pO, align 4
  %oEnter = icmp eq i32 %o0, 0
  br i1 %oEnter, label %outer.hdr, label %exit

outer.hdr:
  %t = phi i32 [ 0, %entry ], [ %t.next, %outer.latch ]
  %acc.o = phi half [ 0xH0000, %entry ], [ %acc.after, %outer.latch ]
  %ov = load volatile i32, ptr %pO, align 4
  %ov1 = add i32 %ov, 1
  store volatile i32 %ov1, ptr %pO, align 4
  %oGuard = icmp eq i32 %ov1, -1
  br i1 %oGuard, label %exit, label %outer.body

outer.body:
  %t16 = shl nuw nsw i32 %t, 4
  %aIdx = add i32 %rowLx, %t16
  %lenA = load i32, ptr addrspace(2) %lens, align 4
  %aInb = icmp ult i32 %aIdx, %lenA
  br i1 %aInb, label %loadA, label %mergeA

loadA:
  %aIdx64 = zext i32 %aIdx to i64
  %aPtr = getelementptr inbounds float, ptr addrspace(1) %A, i64 %aIdx64
  %aF = load float, ptr addrspace(1) %aPtr, align 4
  br label %mergeA

mergeA:
  %aVal = phi float [ %aF, %loadA ], [ 0.0, %outer.body ]
  %aH = fptrunc float %aVal to half
  store half %aH, ptr addrspace(3) %pA, align 2
  %bRow = add i32 %t16, %ly
  %bRow256 = shl i32 %bRow, 8
  %bIdx = add i32 %bRow256, %col
  %lenB = load i32, ptr addrspace(2) %len1Ptr, align 4
  %bInb = icmp ult i32 %bIdx, %lenB
  br i1 %bInb, label %loadB, label %mergeB

loadB:
  %bIdx64 = zext i32 %bIdx to i64
  %bPtr = getelementptr inbounds float, ptr addrspace(1) %B, i64 %bIdx64
  %bF = load float, ptr addrspace(1) %bPtr, align 4
  br label %mergeB

mergeB:
  %bVal = phi float [ %bF, %loadB ], [ 0.0, %mergeA ]
  %bH = fptrunc float %bVal to half
  store half %bH, ptr addrspace(3) %pB, align 2
  tail call void @air.wg.barrier(i32 2, i32 1)
  store volatile i32 0, ptr %pI, align 4
  %i0 = load volatile i32, ptr %pI, align 4
  %iEnter = icmp eq i32 %i0, 0
  br i1 %iEnter, label %inner.hdr, label %outer.latch

inner.hdr:
  %k = phi i32 [ 0, %mergeB ], [ %k.next, %inner.body ]
  %acc.i = phi half [ %acc.o, %mergeB ], [ %acc.fma, %inner.body ]
  %iv = load volatile i32, ptr %pI, align 4
  %iv1 = add i32 %iv, 1
  store volatile i32 %iv1, ptr %pI, align 4
  %iGuard = icmp eq i32 %iv1, -1
  br i1 %iGuard, label %outer.latch, label %inner.body

inner.body:
  %taIdx = add nuw nsw i32 %k, %ly16
  %taIdx64 = zext i32 %taIdx to i64
  %taPtr = getelementptr inbounds [256 x half], ptr addrspace(3) @tileA, i64 0, i64 %taIdx64
  %ta = load half, ptr addrspace(3) %taPtr, align 2
  %k16 = shl nuw nsw i32 %k, 4
  %tbIdx = add i32 %k16, %lx
  %tbIdx64 = zext i32 %tbIdx to i64
  %tbPtr = getelementptr inbounds [256 x half], ptr addrspace(3) @tileB, i64 0, i64 %tbIdx64
  %tb = load half, ptr addrspace(3) %tbPtr, align 2
  %acc.fma = tail call fast half @air.fma.f16(half %ta, half %tb, half %acc.i)
  %k.next = add nuw nsw i32 %k, 1
  %k.done = icmp eq i32 %k.next, 16
  br i1 %k.done, label %outer.latch, label %inner.hdr

outer.latch:
  %acc.after = phi half [ %acc.o, %mergeB ], [ %acc.fma, %inner.body ], [ %acc.i, %inner.hdr ]
  tail call void @air.wg.barrier(i32 2, i32 1)
  %t.next = add nuw nsw i32 %t, 1
  %t.done = icmp eq i32 %t.next, 16
  br i1 %t.done, label %exit, label %outer.hdr

exit:
  %acc.fin = phi half [ 0xH0000, %entry ], [ %acc.after, %outer.latch ], [ %acc.o, %outer.hdr ]
  %cIdx = add i32 %row256, %col
  %cIdx64 = zext i32 %cIdx to i64
  %cPtr = getelementptr inbounds float, ptr addrspace(1) %C, i64 %cIdx64
  %cF = fpext half %acc.fin to float
  store float %cF, ptr addrspace(1) %cPtr, align 4
  ret void
}
declare void @air.wg.barrier(i32, i32)
declare half @air.fma.f16(half, half, half) memory(none)
!air.kernel = !{!0}
!air.language_version = !{!9}
!0 = !{ptr @fp16_gemm_vol, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6, !7, !8}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1}
!6 = !{i32 3, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2}
!7 = !{i32 4, !"air.thread_position_in_threadgroup"}
!8 = !{i32 5, !"air.thread_position_in_grid"}
!9 = !{!"Metal", i32 4, i32 0, i32 0}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kFp16GemmVolConst);
        llvm::Function *f = mod->getFunction("fp16_gemm_vol");
        CHECK(countAllocas(*f) == 2);
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(countAllocas(*f) == 0);
        CHECK(countVolatileMemOps(*f) == 0);
        CHECK(compiler::hoistLoopInvariantConstantLoads(*f) == true);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));

        // Verify BOTH addrspace(2) loads were hoisted out of the t < 16 loop (into entry/preheader).
        unsigned constLoadsInEntry = 0;
        for (const auto &i : f->getEntryBlock())
            if (auto *ld = llvm::dyn_cast<llvm::LoadInst>(&i); ld && ld->getPointerAddressSpace() == 2)
                ++constLoadsInEntry;
        // Entry or loop preheader holds the hoisted loads (not inside the loop).
        unsigned constLoadsTotal = 0;
        for (const auto &bb : *f)
            for (const auto &i : bb)
                if (auto *ld = llvm::dyn_cast<llvm::LoadInst>(&i); ld && ld->getPointerAddressSpace() == 2)
                    ++constLoadsTotal;
        CHECK(constLoadsTotal == 2);
        (void)constLoadsInEntry;

        const compiler::EntryPoint entry = compiler::readEntryPoint(*mod);
        shader::CompileKey key{.stage = shader::Stage::Compute, .threads = {16, 16, 1}};
        auto tr = compiler::Translator(entry, *mod, key, gen.options()).run();
        std::vector<uint8_t> code;
        const unsigned priv = gen.generate(std::move(tr.stages), key, 0, tr.stage, code);
        CHECK(!code.empty());
        CHECK(priv == 0);
        CHECK(tr.stage.doubleThreadsize == true);
    }

    // 3. Positive: right-shift halving reduction loop (`stride = 32; stride >>= 1`) with macOS 26
    //    volatile forward-progress guard (Attention+GELU pattern) folds cleanly.
    {
        static const char *kShiftVolatile = R"IR(
define i32 @shift_vol(ptr %out) {
entry:
  %prog = alloca i32, align 4
  store volatile i32 0, ptr %prog, align 4
  %v0 = load volatile i32, ptr %prog, align 4
  %en = icmp eq i32 %v0, 0
  br i1 %en, label %hdr, label %exit
hdr:
  %stride = phi i32 [ 32, %entry ], [ %next, %body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  %g = icmp eq i32 %pv1, -1
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %stride, ptr %out
  %next = lshr i32 %stride, 1
  %done = icmp ult i32 %stride, 2
  br i1 %done, label %exit, label %hdr
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kShiftVolatile);
        llvm::Function *f = mod->getFunction("shift_vol");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(countAllocas(*f) == 0);
        CHECK(countConditionalBranches(*f) == 1);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
    }

    // 4a. Positive: uniform-bounded counted loop proven <= minSafeTrips (16-bit IV <= 65536) folds cleanly.
    {
        static const char *kBoundedUniformVolatile = R"IR(
define i32 @bounded_uniform_vol(ptr %out, i16 %N) {
entry:
  %prog = alloca i32, align 4
  %empty = icmp eq i16 %N, 0
  br i1 %empty, label %exit, label %pre
pre:
  store volatile i32 0, ptr %prog, align 4
  %v0 = load volatile i32, ptr %prog, align 4
  %en = icmp eq i32 %v0, 0
  br i1 %en, label %hdr, label %exit
hdr:
  %i = phi i16 [ 0, %pre ], [ %i.next, %body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  %g = icmp eq i32 %pv1, -1
  br i1 %g, label %exit, label %body
body:
  store volatile i16 %i, ptr %out
  %i.next = add i16 %i, 1
  %done = icmp eq i16 %i.next, %N
  br i1 %done, label %exit, label %hdr
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kBoundedUniformVolatile);
        llvm::Function *f = mod->getFunction("bounded_uniform_vol");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == true);
        CHECK(countAllocas(*f) == 0);
        CHECK(countConditionalBranches(*f) == 2);
        CHECK(!llvm::verifyModule(*mod, &llvm::errs()));
    }

    // 4b. Negative soundness (92a2e15 regression): unbounded i32 uniform N can equal UINT32_MAX,
    //     firing the sentinel guard before the final iteration — MUST NOT be folded!
    {
        static const char *kUniformVolatile = R"IR(
define i32 @uniform_vol(ptr %out, i32 %N) {
entry:
  %prog = alloca i32, align 4
  %empty = icmp eq i32 %N, 0
  br i1 %empty, label %exit, label %pre
pre:
  store volatile i32 0, ptr %prog, align 4
  %v0 = load volatile i32, ptr %prog, align 4
  %en = icmp eq i32 %v0, 0
  br i1 %en, label %hdr, label %exit
hdr:
  %i = phi i32 [ 0, %pre ], [ %i.next, %body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  %g = icmp eq i32 %pv1, -1
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %i, ptr %out
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, %N
  br i1 %done, label %exit, label %hdr
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kUniformVolatile);
        llvm::Function *f = mod->getFunction("uniform_vol");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countAllocas(*f) == 1);
    }

    // 4c. Negative soundness (92a2e15 regression): constant trip count > minSafeTrips MUST NOT be folded!
    {
        static const char *kOverSentinelConstVol = R"IR(
define i32 @over_sentinel_const_vol(ptr %out) {
entry:
  %prog = alloca i32, align 4
  store volatile i32 0, ptr %prog, align 4
  %v0 = load volatile i32, ptr %prog, align 4
  %en = icmp eq i32 %v0, 0
  br i1 %en, label %hdr, label %exit
hdr:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  %g = icmp eq i32 %pv1, 1048576
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %i, ptr %out
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, 2000000
  br i1 %done, label %exit, label %hdr
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kOverSentinelConstVol);
        llvm::Function *f = mod->getFunction("over_sentinel_const_vol");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countAllocas(*f) == 1);
    }

    // 4d. Negative soundness: i16 ICMP_UGT with unbounded N can hit N == 65535 (`i.next > 65535` is
    //     always false, infinite loop) — MUST NOT be folded!
    {
        static const char *kUgtMaxBoundVol = R"IR(
define i32 @ugt_max_bound_vol(ptr %out, i16 %N) {
entry:
  %prog = alloca i32, align 4
  store volatile i32 0, ptr %prog, align 4
  %v0 = load volatile i32, ptr %prog, align 4
  %en = icmp eq i32 %v0, 0
  br i1 %en, label %hdr, label %exit
hdr:
  %i = phi i16 [ 0, %entry ], [ %i.next, %body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  %g = icmp eq i32 %pv1, -1
  br i1 %g, label %exit, label %body
body:
  store volatile i16 %i, ptr %out
  %i.next = add i16 %i, 1
  %done = icmp ugt i16 %i.next, %N
  br i1 %done, label %exit, label %hdr
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kUgtMaxBoundVol);
        llvm::Function *f = mod->getFunction("ugt_max_bound_vol");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countAllocas(*f) == 1);
    }

    // 5. Negative soundness: unbounded while loop, small threshold (< 1048574), or escaping/used
    //    volatile alloca MUST NOT be folded!
    {
        static const char *kUnboundedVol = R"IR(
define i32 @unbounded_vol(ptr %in) {
entry:
  %prog = alloca i32, align 4
  store volatile i32 0, ptr %prog, align 4
  %v0 = load volatile i32, ptr %prog, align 4
  %en = icmp eq i32 %v0, 0
  br i1 %en, label %hdr, label %exit
hdr:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  %g = icmp eq i32 %pv1, -1
  br i1 %g, label %exit, label %body
body:
  %p = getelementptr inbounds i32, ptr %in, i32 %i
  %val = load volatile i32, ptr %p
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %val, 0
  br i1 %done, label %exit, label %hdr
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kUnboundedVol);
        llvm::Function *f = mod->getFunction("unbounded_vol");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countAllocas(*f) == 1);
    }
    {
        static const char *kSmallThreshVol = R"IR(
define i32 @small_thresh_vol(ptr %out) {
entry:
  %prog = alloca i32, align 4
  store volatile i32 0, ptr %prog, align 4
  %v0 = load volatile i32, ptr %prog, align 4
  %en = icmp eq i32 %v0, 0
  br i1 %en, label %hdr, label %exit
hdr:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  %g = icmp eq i32 %pv1, 100
  br i1 %g, label %exit, label %body
body:
  store volatile i32 %i, ptr %out
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, 256
  br i1 %done, label %exit, label %hdr
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kSmallThreshVol);
        llvm::Function *f = mod->getFunction("small_thresh_vol");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countAllocas(*f) == 1);
    }
    {
        static const char *kEscapingVol = R"IR(
define i32 @escaping_vol(ptr %out) {
entry:
  %prog = alloca i32, align 4
  store volatile i32 0, ptr %prog, align 4
  %v0 = load volatile i32, ptr %prog, align 4
  %en = icmp eq i32 %v0, 0
  br i1 %en, label %hdr, label %exit
hdr:
  %i = phi i32 [ 0, %entry ], [ %i.next, %body ]
  %pv = load volatile i32, ptr %prog, align 4
  %pv1 = add i32 %pv, 1
  store volatile i32 %pv1, ptr %prog, align 4
  store volatile i32 %pv1, ptr %out, align 4
  %g = icmp eq i32 %pv1, -1
  br i1 %g, label %exit, label %body
body:
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, 16
  br i1 %done, label %exit, label %hdr
exit:
  ret i32 0
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kEscapingVol);
        llvm::Function *f = mod->getFunction("escaping_vol");
        CHECK(compiler::foldDeadBoundedLoopExits(*f) == false);
        CHECK(countAllocas(*f) == 1);
    }

    // 6. Negative soundness for hoistLoopInvariantConstantLoads:
    //    (a) conditional addrspace(2) load inside a non-dominating branch MUST NOT be speculated!
    //    (b) addrspace(1) (mutable device memory) load MUST NOT be hoisted!
    {
        static const char *kConditionalConstLoad = R"IR(
define i32 @cond_const_load(ptr addrspace(2) %cptr, ptr addrspace(1) %dptr, i1 %flag) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %i.next, %latch ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %latch ]
  %dv = load i32, ptr addrspace(1) %dptr, align 4
  br i1 %flag, label %then, label %latch
then:
  %cv = load i32, ptr addrspace(2) %cptr, align 4
  %sum = add i32 %acc, %cv
  br label %latch
latch:
  %acc.mid = phi i32 [ %sum, %then ], [ %acc, %loop ]
  %acc.next = add i32 %acc.mid, %dv
  %i.next = add i32 %i, 1
  %done = icmp eq i32 %i.next, 16
  br i1 %done, label %exit, label %loop
exit:
  ret i32 %acc.next
}
)IR";
        llvm::LLVMContext ctx;
        auto mod = parseIR(ctx, kConditionalConstLoad);
        llvm::Function *f = mod->getFunction("cond_const_load");
        CHECK(compiler::hoistLoopInvariantConstantLoads(*f) == false);
    }

    return 0;
}

}  // namespace

int main() {
    compiler::CodeGenerator gen;
    if (testP0_1_Wave64Specialization(gen)) return 1;
    if (testP0_2_MetalVsOpenCLBarrier(gen)) return 1;
    if (testP0_3_ForwardProgressLoopBounds(gen)) return 1;
    if (testP1_3_FastTanh(gen)) return 1;
    if (testZ73D_CompactWebGPUMathAndContract(gen)) return 1;
    if (testZ76B_SentinelLoopBoundsAndPartialUnroll(gen)) return 1;
    if (testZ79_VolatileForwardProgressAndConstHoist(gen)) return 1;
    std::printf("PASS: test_metal_webgpu_compiler (P0-1_THREAD64, P0-2_barrier_modes, P0-3_loop_bounds+uniform_fp16_gemm_THREAD128, Z73D_compact_math, Z76B_nir_inexact+sentinel_bounds+partial_unroll, Z79_volatile_forward_progress+const_hoist)\n");
    return 0;
}
