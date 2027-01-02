// SPDX-License-Identifier: BSD-2-Clause-Patent
// Calls through tables of functions. The GPU has no indirect call, so one is a choice among the functions that are linked in, each inlined
// where it is called.
#include "builtins.h"

namespace compiler {

void Translator::dispatch(llvm::ArrayRef<const llvm::Function *> functions, nir_def *handle, llvm::function_ref<void(const llvm::Function &)> then) {
    nir_block *after = block();
    auto search = [&](auto &search, llvm::ArrayRef<const llvm::Function *> among) -> void {
        if (among.size() == 1) {
            then(*among.front());
            nir_goto(&b, after);
            return;
        }
        const auto lower = among.take_front(among.size() / 2), upper = among.drop_front(lower.size());
        nir_block *below = block(), *above = block();
        nir_goto_if(&b, below, nir_ult_imm(&b, handle, handleOf(*upper.front())), above);
        b.cursor = nir_after_block(below);
        search(search, lower);
        b.cursor = nir_after_block(above);
        search(search, upper);
    };
    search(search, functions);
    b.cursor = nir_after_block(after);
}

Value Translator::callThroughTable(const llvm::CallInst &c) {
    std::vector<const llvm::Function *> callable;
    for (auto *f : entry.linked)
        if (f->getFunctionType() == c.getFunctionType()) callable.push_back(f);
    // What nothing can be called from, for want of a function or of the depth that the pipeline allows, is not reached.
    if (callable.empty()) return zero(c.getType());
    if (throughTables > key.deeperCalls) {
        if (key.deeperCalls == shader::endlessCalls) throw Refusal("Calls through tables are more than 64 deep");
        return zero(c.getType());
    }
    std::vector<Value> arguments;
    for (auto &a : c.args()) arguments.push_back(get(a));
    Leaves result;
    if (!c.getType()->isVoidTy()) addLeaves(c.getType(), false, result);
    unsigned at = 0;
    ++throughTables;
    auto outside = std::exchange(calls, {});           // a function may come to itself through a table, for the pipeline limits how often
    dispatch(callable, def(c.getCalledOperand()), [&](const llvm::Function &f) {
        Value value = call(f, arguments);
        at = 0;
        if (!result.empty()) put(value, result, at);
    });
    calls = std::move(outside);
    --throughTables;
    at = 0;
    return result.empty() ? Value{} : take(c.getType(), result, at);
}

static nir_def *entryOf(const Call &c, nir_def *index, uint32_t offset = 0) {
    return nir_iadd(c.b(), c.def(0), nir_u2u64(c.b(), nir_iadd_imm(c.b(), nir_imul_imm(c.b(), nir_u2u32(c.b(), index), sizeof(uint64_t)), offset)));
}
constexpr auto constantMemory = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);

Value tableFunction(const Call &c) {
    return {nir_load_global(c.b(), 1, 32, entryOf(c, c.def(1), sizeof(shader::FunctionTable)), .access = constantMemory, .align_mul = 8)};
}
Value tableSize(const Call &c) {
    return {nir_load_global(c.b(), 1, 32, nir_iadd_imm(c.b(), c.def(0), offsetof(shader::FunctionTable, count)), .access = constantMemory, .align_mul = 8)};
}
Value tableBuffer(const Call &c) { return {nir_load_global(c.b(), 1, 64, entryOf(c, c.def(1)), .align_mul = 8)}; }
Value setTableBuffer(const Call &c) {
    nir_store_global(c.b(), nir_u2u64(c.b(), c.def(1)), entryOf(c, c.def(2)), .align_mul = 8);
    return {};
}

}  // namespace compiler
