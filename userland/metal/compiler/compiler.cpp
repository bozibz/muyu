// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "compiler.h"
#include "loop_bounds.h"
#include "machine_code.h"

#include <llvm/Analysis/AliasAnalysis.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/OptimizationRemarkEmitter.h>
#include <llvm/Analysis/ProfileSummaryInfo.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Analysis/TargetTransformInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/PassInstrumentation.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Transforms/Scalar/LoopUnrollPass.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Utils/LoopUtils.h>

namespace compiler {
namespace {

constexpr uint64_t kMostInstructions = 8192;

// Metal's front end marks loops for its back end to unroll. Variables indexed by such a loop's counter fit in registers only after that. NIR
// unrolls the short ones. Leaves a function alone that would grow beyond reason (MPS's recurrent networks).
void unrollLoops(llvm::Function &function) {
    llvm::ModuleAnalysisManager modules;
    llvm::FunctionAnalysisManager functions;
    modules.registerPass([] { return llvm::PassInstrumentationAnalysis(); });
    modules.registerPass([] { return llvm::ProfileSummaryAnalysis(); });
    functions.registerPass([] { return llvm::PassInstrumentationAnalysis(); });
    functions.registerPass([&] { return llvm::ModuleAnalysisManagerFunctionProxy(modules); });
    functions.registerPass([] { return llvm::DominatorTreeAnalysis(); });
    functions.registerPass([] { return llvm::LoopAnalysis(); });
    functions.registerPass([] { return llvm::AssumptionAnalysis(); });
    functions.registerPass([] { return llvm::TargetLibraryAnalysis(); });
    functions.registerPass([] { return llvm::TargetIRAnalysis(); });
    functions.registerPass([] { return llvm::ScalarEvolutionAnalysis(); });
    functions.registerPass([] { return llvm::OptimizationRemarkEmitterAnalysis(); });
    functions.registerPass([] { return llvm::AAManager(); });

    auto &loops = functions.getResult<llvm::LoopAnalysis>(function);
    auto &evolution = functions.getResult<llvm::ScalarEvolutionAnalysis>(function);
    uint64_t unrolled = 0;
    for (auto &block : function) {
        uint64_t copies = 1;
        for (auto *loop = loops.getLoopFor(&block); loop; loop = loop->getParentLoop())
            if (llvm::hasUnrollTransformation(loop) == llvm::TM_ForcedByUser) copies *= std::max(1u, evolution.getSmallConstantTripCount(loop));
        unrolled += copies * block.size();
    }
    if (unrolled > kMostInstructions) return;

    llvm::FunctionPassManager passes;
    passes.addPass(llvm::LoopUnrollPass(llvm::LoopUnrollOptions(2).setPartial(false).setRuntime(false).setPeeling(false)));
    passes.addPass(llvm::SROAPass(llvm::SROAOptions::PreserveCFG));
    passes.run(function, functions);
}

// Whether an index that only the running function knows leads into a private variable, which keeps it out of registers.
bool indexesVariables(const llvm::Module &module) {
    for (auto &function : module)
        for (auto &instruction : llvm::instructions(function))
            if (auto *step = llvm::dyn_cast<llvm::GetElementPtrInst>(&instruction);
                step && !step->hasAllConstantIndices() && llvm::isa<llvm::AllocaInst>(llvm::getUnderlyingObject(step)))
                return true;
    return false;
}

}  // namespace

struct Compiler::State {
    CodeGenerator generator;
};

Compiler::Compiler(std::unique_ptr<State> state) : state(std::move(state)) {}
Compiler::~Compiler() = default;

std::unique_ptr<Compiler> Compiler::create(std::string &error) try {
    return std::unique_ptr<Compiler>(new Compiler(std::make_unique<State>()));
} catch (const std::exception &e) {
    error = e.what();
    return nullptr;
}

std::variant<std::vector<uint8_t>, std::string> Compiler::compile(std::span<const uint8_t> bitcode, const shader::CompileKey &key,
                                                                  std::span<const uint8_t> libraries) try {
    llvm::LLVMContext context;
    const auto module = readModule(bitcode, libraries, context);
    const EntryPoint entry = readEntryPoint(*module);
    if (entry.stage != key.stage) return "The function is not of the stage its key names";
    if (key.codedTextures && key.stage != shader::Stage::Fragment && key.stage != shader::Stage::Compute)
        return "Textures of video or BGR10_XR are supported only in fragment functions and kernels";
    if (entry.patchVertices != key.tessellation.vertices) return "The function is not made for the pipeline's patches";

    for (auto &function : *module)
        if (!function.isDeclaration()) optimizeBoundedLoops(function);

    struct Reply {
        std::vector<uint8_t> bytes;
        unsigned privateAccesses;
    };
    shader::CompileKey dispatched = key;               // by an encoder
    if (key.stage == shader::Stage::Compute) dispatched.takesCommands = 0;
    auto translate = [&] {
        auto [stages, vertices, stage] = Translator(entry, *module, dispatched, state->generator.options()).run();
        Reply reply{std::vector<uint8_t>(sizeof stage)};
        reply.privateAccesses = state->generator.generate(std::move(stages), dispatched, entry.maxTotalThreads, stage, reply.bytes);
        if (vertices) {
            shader::CompileKey drawn = dispatched;
            drawn.takesCommands = 1;                   // each of its draws is a command
            shader::CompiledStage taken{};
            state->generator.generate({vertices}, drawn, 0, taken, reply.bytes);
            stage.codeBytes[1] = taken.codeBytes[0];
        }
        memcpy(reply.bytes.data(), &stage, sizeof stage);
        return reply;
    };
    Reply reply = translate();
    if (reply.privateAccesses && indexesVariables(*module)) {
        for (auto &function : *module)
            if (!function.isDeclaration()) unrollLoops(function);
        if (!indexesVariables(*module))
            if (Reply unrolled = translate(); unrolled.privateAccesses < reply.privateAccesses) reply = std::move(unrolled);
    }
    if (dispatched != key) {                           // the kernel once more, for commands
        shader::CompiledStage stage;
        memcpy(&stage, reply.bytes.data(), sizeof stage);
        Translator translator(entry, *module, key, state->generator.options());
        translator.stage.threadgroupBytes = stage.threadgroupBytes;
        auto [stages, vertices, taken] = translator.run();
        state->generator.generate(std::move(stages), key, stage.maxTotalThreads, taken, reply.bytes);
        stage.key = key;
        stage.maxTotalThreads = taken.maxTotalThreads;
        stage.codeBytes[1] = taken.codeBytes[0];
        memcpy(reply.bytes.data(), &stage, sizeof stage);
    }
    return std::move(reply.bytes);
} catch (const std::exception &e) {
    return std::string(e.what());
}

}  // namespace compiler
