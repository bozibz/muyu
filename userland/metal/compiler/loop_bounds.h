// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sound unsigned interval analysis over statically bounded loop nests.
// Folds provably-dead loop-exit comparisons (such as WebKit WGSL's nested __wgslEnsureForwardProgress
// guard inside bounded inner loops) so NIR's nir_opt_loop_unroll and ir3 FP16 dual-issue heuristics see
// clean single-exit loops. Never relies on nsw/nuw UB assumptions; rejects any arithmetic that could wrap.
#pragma once

namespace llvm {
class Function;
}

namespace compiler {

// Returns true if at least one provably-dead loop-exit condition was folded.
bool foldDeadBoundedLoopExits(llvm::Function &function);

// Hoists loop-invariant non-volatile, non-atomic loads from Metal constant address space (addrspace(2))
// out of guaranteed-to-execute loop blocks into the loop preheader (zero speculation) so NIR preamble
// hoisting can promote constant buffer lengths/descriptors into uniform c-registers.
bool hoistLoopInvariantConstantLoads(llvm::Function &function);

// Partially unrolls compact, pure-ALU, single-latch counted loops with exact constant trip count >= 32
// (where NIR's max_unroll_iterations=32 cannot fully unroll) by 4x or 2x to hide SFU/SALU latency and
// cut branch overhead without increasing register spills. Returns true if any loop was unrolled.
bool partialUnrollCompactLoops(llvm::Function &function);

// Runs foldDeadBoundedLoopExits, hoistLoopInvariantConstantLoads, and partialUnrollCompactLoops
// while reusing a single LLVM ModuleAnalysisManager/FunctionAnalysisManager across all stages.
void optimizeBoundedLoops(llvm::Function &function);

}  // namespace compiler
