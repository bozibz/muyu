// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "translator.h"
#include "builtins.h"
#include "precise.h"

#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/IntrinsicInst.h>

namespace compiler {

using llvm::cast, llvm::dyn_cast, llvm::isa;

namespace {

unsigned memberCount(llvm::Type *type) { return type->isStructTy() ? type->getStructNumElements() : type->getArrayNumElements(); }
llvm::Type *memberType(llvm::Type *type, unsigned i) { return type->isStructTy() ? type->getStructElementType(i) : type->getArrayElementType(); }

// An integer of a width NIR lacks is held in the next one, with the bits above it zero.
unsigned oddWidth(llvm::Type *type) {
    auto *integer = dyn_cast<llvm::IntegerType>(type->getScalarType());
    return integer && heldBits(integer->getBitWidth()) != integer->getBitWidth() ? integer->getBitWidth() : 0;
}
bool takesOddWidths(const llvm::Instruction &i) {
    using I = llvm::Instruction;
    if (auto *call = dyn_cast<llvm::CallInst>(&i)) return call->getIntrinsicID() == llvm::Intrinsic::bitreverse;
    static constexpr unsigned others[] = {I::ICmp, I::Trunc, I::ZExt, I::SExt, I::UIToFP, I::SIToFP, I::Select, I::Freeze, I::ExtractElement, I::InsertElement, I::ShuffleVector};
    return i.isBinaryOp() || llvm::is_contained(others, i.getOpcode());
}
bool readsSigns(const llvm::Instruction &i) {
    using I = llvm::Instruction;
    static constexpr unsigned those[] = {I::SExt, I::SIToFP, I::AShr, I::SDiv, I::SRem};
    auto *compare = dyn_cast<llvm::ICmpInst>(&i);
    return compare ? compare->isSigned() : llvm::is_contained(those, i.getOpcode());
}

nir_def *lane(nir_builder *b, nir_def *x, unsigned n) { return n < x->num_components ? nir_channel(b, x, n) : nir_undef(b, 1, x->bit_size); }

uint32_t mathControl(const llvm::Instruction &instruction) {
    auto *op = dyn_cast<llvm::FPMathOperator>(&instruction);
    if (!op) return nir_fp_fast_math;
    uint32_t control = nir_fp_fast_math;
    if (!op->hasNoNaNs()) control |= nir_fp_preserve_nan;
    if (!op->hasNoInfs()) control |= nir_fp_preserve_inf;
    if (!op->hasNoSignedZeros()) control |= nir_fp_preserve_signed_zero;
    // Allow contraction and safe inexact (~) NIR algebraic transforms (flrp, fmad chains,
    // rcp/rsq/constant reassociation) matching Vulkan SPIR-V / GLSL ES defaults when the
    // instruction is not marked invariant/precise (nir_propagate_invariant & Exact RAII
    // still enforce nir_fp_exact where required). Preserving NaN/Inf/signed-zero keeps
    // IEEE edge cases intact while unlocking NIR's inexact simplification pass.
    return control;
}

}  // namespace

std::optional<uint64_t> constantOf(const llvm::Value *v) {
    if (auto *c = dyn_cast<llvm::ConstantInt>(v)) return c->getZExtValue();
    if (auto *cast = dyn_cast<llvm::CastInst>(v); cast && cast->isIntegerCast() && !isa<llvm::SExtInst>(cast)) {
        auto x = constantOf(cast->getOperand(0));
        if (x) *x &= llvm::maskTrailingOnes<uint64_t>(v->getType()->getIntegerBitWidth());
        return x;
    }
    auto *call = dyn_cast<llvm::CallInst>(v);
    auto *f = call ? call->getCalledFunction() : nullptr;
    if (!f) return std::nullopt;
    if (f->getName() == "air.get_descriptor_size_tensor") {
        const auto rank = constantOf(call->getArgOperand(0));
        return rank ? std::optional(tensorBytes(*rank)) : std::nullopt;
    }
    auto *returned = f->size() == 1 ? dyn_cast<llvm::ReturnInst>(f->front().getTerminator()) : nullptr;
    return returned && returned->getReturnValue() ? constantOf(returned->getReturnValue()) : std::nullopt;
}

Translator::Translator(const EntryPoint &entry, const llvm::Module &module, const shader::CompileKey &key, const nir_shader_compiler_options *options)
    : entry(entry), key(key), layout(module.getDataLayout()), module(module) {
    static constexpr mesa_shader_stage stages[] = {MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT, MESA_SHADER_COMPUTE, MESA_SHADER_COMPUTE, MESA_SHADER_COMPUTE};
    const bool evaluation = key.tessellation.vertices != 0;
    shader = nir_shader_create(nullptr, evaluation ? MESA_SHADER_TESS_EVAL : stages[int(entry.stage)], options);
    shader->info.name = ralloc_strdup(shader, entry.function->getName().str().c_str());
    auto *function = nir_function_create(shader, "main");
    function->is_entrypoint = true;
    impl = nir_function_impl_create(function);
    impl->structured = false;
    b = nir_builder_at(nir_after_impl(impl));
    stage.key = key;
    if (key.amplification > 1 && (evaluation || entry.stage == shader::Stage::Mesh)) throw Refusal("Vertex amplification of patches and meshes is not supported");
    if (evaluation) {
        static constexpr gl_tess_spacing spacings[] = {TESS_SPACING_EQUAL, TESS_SPACING_EQUAL, TESS_SPACING_FRACTIONAL_ODD, TESS_SPACING_FRACTIONAL_EVEN};
        shader->info.tess._primitive_mode = key.tessellation.vertices == 3 ? TESS_PRIMITIVE_TRIANGLES : TESS_PRIMITIVE_QUADS;
        shader->info.tess.spacing = spacings[key.tessellation.partition & 3];
        shader->info.tess.ccw = key.tessellation.clockwise;      // Metal's winding is that of the domain seen from the other side
        stage.arguments.tessellated = 1;
    }
}

Translator::~Translator() { ralloc_free(shader); }

Translation Translator::run() {
    assignArguments();
    const bool isMesh = entry.stage == shader::Stage::Mesh;
    if (isMesh || entry.stage == shader::Stage::Object) beginThreadgroup();
    std::vector<Value> arguments(entry.function->arg_size());
    for (auto &a : entry.function->args()) arguments[a.getArgNo()] = zero(a.getType());
    for (auto &input : entry.inputs)
        if (!input.argument->use_empty()) {
            auto &value = arguments[input.argument->getArgNo()] = argument(input);
            if (const uint64_t bytes = input.argument->getDereferenceableBytes()) readable[value.def] = bytes;
        }

    for (auto *constructor : entry.constructors) call(*constructor, {});
    Value result = call(*entry.function, std::move(arguments));
    const bool aggregate = !result.members.empty();
    for (unsigned i = 0; i < entry.outputs.size(); ++i)
        if (auto &item = entry.outputs[i]) output(*item, aggregate ? result.members.at(i) : result, aggregate ? memberType(entry.function->getReturnType(), i) : entry.function->getReturnType());
    if (entry.stage == shader::Stage::Vertex && asksVertices()) numberVertex();
    if (entry.stage == shader::Stage::Vertex && key.amplification > 1) placeView();
    if (isMesh) endMesh();
    nir_goto(&b, impl->end_block);
    finish();
    Translation translation;
    if (key.tessellation.vertices) translation.stages = patchStages(key, stage.arguments, shader->options);
    const auto *options = shader->options;
    translation.stages.push_back(std::exchange(shader, nullptr));
    if (isMesh) translation.vertices = meshVertices(options);
    translation.stage = stage;
    return translation;
}

// ---- values

nir_def *Translator::fit(nir_def *x, llvm::Type *to, bool isSigned) {
    auto *g = type(to);
    unsigned count = glsl_get_vector_elements(g), bits = glsl_get_bit_size(g);
    if (x->num_components > count) x = nir_trim_vector(&b, x, count);
    if (x->num_components < count) x = x->num_components == 1 ? nir_replicate(&b, x, count) : nir_pad_vector(&b, x, count);
    if (x->bit_size == bits) return x;
    if (x->bit_size == 1) return nir_b2iN(&b, x, bits);
    if (bits == 1) return nir_i2b(&b, x);
    return to->isFPOrFPVectorTy() ? nir_f2fN(&b, x, bits) : isSigned ? nir_i2iN(&b, x, bits) : nir_u2uN(&b, x, bits);
}

Value Translator::filled(llvm::Type *t, bool withZero) {
    Value v;
    if (t->isAggregateType()) {
        for (unsigned i = 0, n = memberCount(t); i < n; ++i) v.members.push_back(filled(memberType(t, i), withZero));
        return v;
    }
    unsigned count = 1, bits = t->isPointerTy() ? pointerBits(t) : 32;
    if (!t->isPointerTy() && !t->isVoidTy()) count = glsl_get_vector_elements(type(t)), bits = glsl_get_bit_size(type(t));
    v.def = withZero ? nir_imm_zero(&b, count, bits) : nir_undef(&b, count, bits);
    return v;
}

static nir_const_value scalar(const llvm::Constant *c) {
    if (auto *i = dyn_cast<llvm::ConstantInt>(c)) return nir_const_value_for_raw_uint(i->getZExtValue(), heldBits(i->getBitWidth()));
    if (auto *f = dyn_cast<llvm::ConstantFP>(c)) {
        auto bits = f->getValueAPF().bitcastToAPInt();
        return nir_const_value_for_raw_uint(bits.getZExtValue(), bits.getBitWidth());
    }
    return {};
}

Value Translator::constant(const llvm::Constant *c) {
    auto *t = c->getType();
    if (auto *variable = dyn_cast<llvm::GlobalVariable>(c)) return {global(variable)};
    if (auto *f = dyn_cast<llvm::Function>(c)) {
        if (!llvm::is_contained(entry.linked, f)) throw Refusal("The address of the function " + f->getName().str() + " is not supported");
        return {nir_imm_int(&b, handleOf(*f))};
    }
    if (auto *expression = dyn_cast<llvm::ConstantExpr>(c)) {
        if (auto *gep = dyn_cast<llvm::GEPOperator>(expression)) return {address(*gep)};
        if (expression->getOpcode() == llvm::Instruction::BitCast && t->isPointerTy()) return get(expression->getOperand(0));
        if (expression->getOpcode() == llvm::Instruction::IntToPtr || expression->getOpcode() == llvm::Instruction::PtrToInt)
            return {nir_u2uN(&b, def(expression->getOperand(0)), t->isPointerTy() ? pointerBits(t) : glsl_get_bit_size(type(t)))};
        throw Refusal(std::string("The constant expression ") + expression->getOpcodeName() + " is not supported");
    }
    if (isa<llvm::UndefValue>(c)) return filled(t, false);
    if (c->isNullValue()) return filled(t, true);
    if (t->isAggregateType()) {
        Value v;
        for (unsigned i = 0, n = memberCount(t); i < n; ++i) v.members.push_back(constant(c->getAggregateElement(i)));
        return v;
    }
    auto *g = type(t);
    const unsigned count = glsl_get_vector_elements(g);
    nir_const_value lanes[NIR_MAX_VEC_COMPONENTS]{};
    if (auto *v = dyn_cast<llvm::FixedVectorType>(t)) for (unsigned i = 0; i < std::min(count, v->getNumElements()); ++i) lanes[i] = scalar(c->getAggregateElement(i));
    else lanes[0] = scalar(c);
    return {nir_build_imm(&b, count, glsl_get_bit_size(g), lanes)};
}

Value Translator::get(const llvm::Value *v) {
    if (auto *c = dyn_cast<llvm::Constant>(v)) return constant(c);
    auto it = frame->find(v);
    if (it == frame->end()) throw Refusal("A value is used where its definition does not reach");
    return it->second;
}

// ---- calls and control flow

nir_block *Translator::block() {
    auto *created = nir_block_create(impl);
    exec_list_push_tail(&impl->body, &created->cf_node.node);
    exec_list_push_tail(&impl->cf_tree_order, &created->cf_tree_order);
    created->cf_node.parent = &impl->cf_node;
    return created;
}

void Translator::when(nir_def *condition, llvm::function_ref<void()> then) {
    nir_block *chosen = block(), *after = block();
    nir_goto_if(&b, chosen, condition, after);
    b.cursor = nir_after_block(chosen);
    then();
    nir_goto(&b, after);
    b.cursor = nir_after_block(after);
}

nir_def *Translator::choose(nir_def *condition, llvm::function_ref<nir_def *()> then, nir_def *otherwise) {
    const unsigned mask = nir_component_mask(otherwise->num_components);
    auto *result = nir_local_variable_create(impl, glsl_vector_type(otherwise->bit_size == 64 ? GLSL_TYPE_UINT64 : GLSL_TYPE_FLOAT, otherwise->num_components), "choice");
    nir_store_var(&b, result, otherwise, mask);
    when(condition, [&] { nir_store_var(&b, result, then(), mask); });
    return nir_load_var(&b, result);
}

Value Translator::choose(nir_def *condition, llvm::Type *t, llvm::function_ref<Value()> then, const Value &otherwise) {
    Leaves leaves;
    unsigned start = 0, end = 0, read = 0;
    addLeaves(t, false, leaves);
    put(otherwise, leaves, start);
    when(condition, [&] { put(then(), leaves, end); });
    return take(t, leaves, read);
}

void Translator::repeatWhile(llvm::function_ref<nir_def *()> condition, llvm::function_ref<void()> body) {
    nir_block *again = block(), *chosen = block(), *after = block();
    nir_goto(&b, again);
    b.cursor = nir_after_block(again);
    nir_goto_if(&b, chosen, condition(), after);
    b.cursor = nir_after_block(chosen);
    body();
    nir_goto(&b, again);
    b.cursor = nir_after_block(after);
}

void Translator::addLeaves(llvm::Type *t, bool inShader, Leaves &leaves) {
    if (t->isAggregateType()) {
        for (unsigned i = 0, n = memberCount(t); i < n; ++i) addLeaves(memberType(t, i), false, leaves);
        return;
    }
    auto *g = !t->isPointerTy() ? type(t) : inShader || pointerBits(t) == 32 ? glsl_uint_type() : glsl_uint64_t_type();
    leaves.push_back(nir_local_variable_create(impl, g, "phi"));
}

void Translator::put(const Value &v, const Leaves &leaves, unsigned &at) {
    if (v.def) {
        nir_variable *to = leaves.at(at++);
        nir_def *x = v.def;
        if (glsl_get_bit_size(to->type) == 64 && tableOf(x)) x = tableAddress(x);
        if (glsl_get_bit_size(to->type) != x->bit_size) x = glsl_get_bit_size(to->type) == 64 ? amongBuffers(x) : nir_u2uN(&b, x, 32);
        nir_store_var(&b, to, x, nir_component_mask(x->num_components));
    }
    for (auto &member : v.members) put(member, leaves, at);
}

Value Translator::take(llvm::Type *t, const Leaves &leaves, unsigned &at) {
    if (!t->isAggregateType()) return {nir_load_var(&b, leaves.at(at++))};
    Value v;
    for (unsigned i = 0, n = memberCount(t); i < n; ++i) v.members.push_back(take(memberType(t, i), leaves, at));
    return v;
}

void Translator::branch(const llvm::Instruction *t, std::unordered_map<const llvm::BasicBlock *, nir_block *> &blocks, nir_block *after) {
    if (auto *br = dyn_cast<llvm::BranchInst>(t)) {
        if (br->isConditional() && br->getSuccessor(0) != br->getSuccessor(1))
            nir_goto_if(&b, blocks[br->getSuccessor(0)], def(br->getCondition()), blocks[br->getSuccessor(1)]);
        else nir_goto(&b, blocks[br->getSuccessor(0)]);
    } else if (auto *sw = dyn_cast<llvm::SwitchInst>(t)) {
        nir_def *condition = def(sw->getCondition());
        for (auto &c : sw->cases()) {
            if (c.getCaseSuccessor() == sw->getDefaultDest()) continue;
            auto *next = block();
            nir_goto_if(&b, blocks[c.getCaseSuccessor()], nir_ieq_imm(&b, condition, c.getCaseValue()->getZExtValue()), next);
            b.cursor = nir_after_block(next);
        }
        nir_goto(&b, blocks[sw->getDefaultDest()]);
    } else if (isa<llvm::ReturnInst>(t) || isa<llvm::UnreachableInst>(t)) nir_goto(&b, after);
    else throw Refusal(std::string("The terminator ") + t->getOpcodeName() + " is not supported");
}

Value Translator::call(const llvm::Function &f, std::vector<Value> arguments) {
    if (llvm::is_contained(calls, &f)) throw Refusal("The function " + f.getName().str() + " calls itself");
    calls.push_back(&f);
    Frame local;
    Frame *outer = std::exchange(frame, &local);
    for (auto &a : f.args()) local[&a] = std::move(arguments.at(a.getArgNo()));
    if (f.isVarArg()) local[&f] = std::move(arguments.at(f.arg_size()));

    std::unordered_map<const llvm::BasicBlock *, nir_block *> blocks;
    std::unordered_map<const llvm::PHINode *, Leaves> phis;
    auto leavesOf = [&](const llvm::PHINode &phi) -> const Leaves & {
        auto &leaves = phis[&phi];
        if (leaves.empty()) addLeaves(phi.getType(), phi.getType()->isPointerTy() && inShader(&phi), leaves);
        return leaves;
    };
    Leaves result;
    const bool returns = !f.getReturnType()->isVoidTy();
    if (returns) addLeaves(f.getReturnType(), false, result);
    nir_block *after = block();
    llvm::ReversePostOrderTraversal<const llvm::Function *> order(&f);
    for (auto *bb : order) blocks[bb] = block();
    nir_goto(&b, blocks[&f.getEntryBlock()]);
    for (auto *bb : order) {
        b.cursor = nir_after_block(blocks[bb]);
        for (auto &phi : bb->phis()) {
            unsigned at = 0;
            local[&phi] = take(phi.getType(), leavesOf(phi), at);
        }
        for (auto &i : *bb) {
            if (isa<llvm::PHINode>(i) || i.isTerminator()) continue;
            b.fp_math_ctrl = mathControl(i);
            local[&i] = instruction(i);
            b.fp_math_ctrl = nir_fp_fast_math;
        }
        auto *t = bb->getTerminator();
        // Read every incoming value before writing any: one phi of a block may be another's incoming value.
        std::vector<std::pair<Value, const Leaves *>> moves;
        llvm::SmallPtrSet<const llvm::BasicBlock *, 4> seen;
        for (auto *next : llvm::successors(bb)) {
            if (!seen.insert(next).second) continue;
            for (auto &phi : next->phis()) {
                auto *incoming = phi.getIncomingValueForBlock(bb);
                if (!isa<llvm::UndefValue>(incoming)) moves.emplace_back(get(incoming), &leavesOf(phi));
            }
        }
        if (auto *ret = dyn_cast<llvm::ReturnInst>(t); ret && ret->getReturnValue()) moves.emplace_back(get(ret->getReturnValue()), &result);
        for (auto &[value, leaves] : moves) {
            unsigned at = 0;
            put(value, *leaves, at);
        }
        branch(t, blocks, after);
    }
    b.cursor = nir_after_block(after);
    unsigned at = 0;
    Value value = returns ? take(f.getReturnType(), result, at) : Value{};
    frame = outer;
    calls.pop_back();
    return value;
}

// The address of those from FIRST on, which lie in memory as the members of a structure do.
Value Translator::variableArguments(const llvm::CallInst &c, unsigned first) {
    std::vector<llvm::Type *> types;
    for (unsigned i = first; i < c.arg_size(); ++i) types.push_back(c.getArgOperand(i)->getType());
    auto *held = nir_build_deref_var(&b, nir_local_variable_create(impl, stored(llvm::StructType::get(module.getContext(), types)), "arguments"));
    for (unsigned i = 0; i < types.size(); ++i) store(nir_build_deref_struct(&b, held, i), types[i], get(c.getArgOperand(first + i)), 0);
    return {&held->def};
}

Value Translator::invoke(const llvm::CallInst &c) {
    if (const auto *assembly = dyn_cast<llvm::InlineAsm>(c.getCalledOperand())) {
        // Chromium keeps the compiler from dropping its loops with an empty statement in each.
        if (!assembly->getAsmString().empty() || !c.getType()->isVoidTy()) throw Refusal("Inline assembly is not supported");
        return {};
    }
    const auto *f = dyn_cast<llvm::Function>(c.getCalledOperand()->stripPointerCasts());
    if (!f) return callThroughTable(c);
    if (auto *start = dyn_cast<llvm::VAStartInst>(&c)) {
        auto *place = start->getArgList();
        store(deref(place, place->getType()), place->getType(), frame->at(c.getFunction()), 0);
        return {};
    }
    if (f->isDeclaration()) return emitBuiltin(*this, c, f->getName());
    if (f->getFunctionType() != c.getFunctionType()) throw Refusal("A call does not match the definition of " + f->getName().str());
    std::vector<Value> arguments;
    for (unsigned i = 0; i < f->arg_size(); ++i) arguments.push_back(get(c.getArgOperand(i)));
    if (f->isVarArg()) arguments.push_back(variableArguments(c, f->arg_size()));
    return call(*f, std::move(arguments));
}

// ---- instructions

Value Translator::select(nir_def *condition, const Value &x, const Value &y, llvm::Type *t) {
    Value v;
    if (x.def) {
        nir_def *l = kept(x.def, t), *r = kept(y.def, t);
        if (l->bit_size != r->bit_size) {
            if (nir_def_is_const(l)) l = nir_u2uN(&b, l, r->bit_size);
            else if (nir_def_is_const(r)) r = nir_u2uN(&b, r, l->bit_size);
            else l = amongBuffers(l), r = amongBuffers(r);
        }
        v.def = nir_bcsel(&b, condition, l, r);
    }
    for (unsigned i = 0; i < x.members.size(); ++i) v.members.push_back(select(condition, x.members[i], y.members[i], memberType(t, i)));
    return v;
}

nir_def *Translator::compare(const llvm::CmpInst &i, nir_def *x, nir_def *y) {
    using C = llvm::CmpInst;
    if (x->bit_size != y->bit_size) x = amongBuffers(x), y = amongBuffers(y);
    // The unordered predicates are the negated opposites of the ordered ones, which NIR's are.
    switch (i.getPredicate()) {
    case C::ICMP_EQ: return nir_ieq(&b, x, y);
    case C::ICMP_NE: return nir_ine(&b, x, y);
    case C::ICMP_UGT: return nir_ult(&b, y, x);
    case C::ICMP_UGE: return nir_uge(&b, x, y);
    case C::ICMP_ULT: return nir_ult(&b, x, y);
    case C::ICMP_ULE: return nir_uge(&b, y, x);
    case C::ICMP_SGT: return nir_ilt(&b, y, x);
    case C::ICMP_SGE: return nir_ige(&b, x, y);
    case C::ICMP_SLT: return nir_ilt(&b, x, y);
    case C::ICMP_SLE: return nir_ige(&b, y, x);
    case C::FCMP_OEQ: return nir_feq(&b, x, y);
    case C::FCMP_OGT: return nir_flt(&b, y, x);
    case C::FCMP_OGE: return nir_fge(&b, x, y);
    case C::FCMP_OLT: return nir_flt(&b, x, y);
    case C::FCMP_OLE: return nir_fge(&b, y, x);
    case C::FCMP_ONE: return nir_ior(&b, nir_flt(&b, x, y), nir_flt(&b, y, x));
    case C::FCMP_ORD: return nir_iand(&b, nir_feq(&b, x, x), nir_feq(&b, y, y));
    case C::FCMP_UNO: return nir_ior(&b, nir_fneu(&b, x, x), nir_fneu(&b, y, y));
    case C::FCMP_UEQ: return nir_inot(&b, nir_ior(&b, nir_flt(&b, x, y), nir_flt(&b, y, x)));
    case C::FCMP_UGT: return nir_inot(&b, nir_fge(&b, y, x));
    case C::FCMP_UGE: return nir_inot(&b, nir_flt(&b, x, y));
    case C::FCMP_ULT: return nir_inot(&b, nir_fge(&b, x, y));
    case C::FCMP_ULE: return nir_inot(&b, nir_flt(&b, y, x));
    case C::FCMP_UNE: return nir_fneu(&b, x, y);
    case C::FCMP_FALSE: return nir_imm_zero(&b, x->num_components, 1);
    case C::FCMP_TRUE: return nir_inot(&b, nir_imm_zero(&b, x->num_components, 1));
    default: throw Refusal("A comparison has an unknown predicate");
    }
}

Value Translator::instruction(const llvm::Instruction &i) {
    auto *t = i.getType();
    if (t->isSized()) type(t);                         // refuses what NIR has no values of
    const unsigned odd = oddWidth(t);
    if ((odd || llvm::any_of(i.operand_values(), [](const llvm::Value *v) { return oddWidth(v->getType()); })) && !takesOddWidths(i))
        throw Refusal(std::string("The instruction ") + i.getOpcodeName() + " is not supported for integers of other widths than 1, 8, 16, 32 and 64 bits");
    Value v = emit(i);
    if (odd) v.def = nir_iand_imm(&b, v.def, llvm::maskTrailingOnes<uint64_t>(odd));
    return v;
}

Value Translator::emit(const llvm::Instruction &i) {
    using I = llvm::Instruction;
    auto x = [&](unsigned n) {
        nir_def *operand = def(i.getOperand(n));
        const unsigned odd = readsSigns(i) ? oddWidth(i.getOperand(n)->getType()) : 0, above = odd ? operand->bit_size - odd : 0;
        return above ? nir_ishr_imm(&b, nir_ishl_imm(&b, operand, above), above) : operand;
    };
    auto *t = i.getType();
    const unsigned bits = t->isPtrOrPtrVectorTy() ? 0 : heldBits(t->getScalarSizeInBits());
    if (auto *c = dyn_cast<llvm::CallInst>(&i)) return invoke(*c);
    switch (i.getOpcode()) {
    case I::FAdd: return {nir_fadd(&b, x(0), x(1))};
    case I::FSub: return {nir_fsub(&b, x(0), x(1))};
    case I::FMul: return {nir_fmul(&b, x(0), x(1))};
    case I::FDiv:
        if (key.strictMath && !i.hasAllowReciprocal() && (bits == 16 || bits == 32))
            return {precise::divide(&b, x(0), x(1))};
        return {nir_fdiv(&b, x(0), x(1))};
    case I::FRem: return {nir_frem(&b, x(0), x(1))};
    case I::FNeg: return {nir_fneg(&b, x(0))};
    case I::Add: {
        nir_def *sum = nir_iadd(&b, x(0), x(1));
        if (!oddWidth(t) && nir_def_instr(sum)->type == nir_instr_type_alu) {
            auto *alu = nir_def_as_alu(sum);
            const auto &obo = cast<llvm::OverflowingBinaryOperator>(i);
            alu->no_unsigned_wrap = obo.hasNoUnsignedWrap();
            alu->no_signed_wrap = obo.hasNoSignedWrap();
        }
        return {sum};
    }
    case I::Sub: return {nir_isub(&b, x(0), x(1))};
    case I::Mul: return {nir_imul(&b, x(0), x(1))};
    case I::SDiv: return {nir_idiv(&b, x(0), x(1))};
    case I::UDiv: return {nir_udiv(&b, x(0), x(1))};
    case I::SRem: return {nir_irem(&b, x(0), x(1))};
    case I::URem: return {nir_umod(&b, x(0), x(1))};
    case I::Shl: return {nir_ishl(&b, x(0), nir_u2u32(&b, x(1)))};
    case I::LShr: return {nir_ushr(&b, x(0), nir_u2u32(&b, x(1)))};
    case I::AShr: return {nir_ishr(&b, x(0), nir_u2u32(&b, x(1)))};
    case I::And: return {nir_iand(&b, x(0), x(1))};
    case I::Or: return {nir_ior(&b, x(0), x(1))};
    case I::Xor: return {nir_ixor(&b, x(0), x(1))};
    case I::ICmp: case I::FCmp: return {compare(cast<llvm::CmpInst>(i), x(0), x(1))};
    case I::Select: return select(x(0), get(i.getOperand(1)), get(i.getOperand(2)), i.getType());
    case I::Trunc:
        if (bits == 1) return {nir_ine_imm(&b, nir_iand_imm(&b, x(0), 1), 0)};
        return {nir_u2uN(&b, x(0), bits)};
    case I::ZExt: return {convertNumber(&b, x(0), 'u', 'u', bits)};
    case I::SExt: return {convertNumber(&b, x(0), 's', 's', bits)};
    case I::FPTrunc: case I::FPExt: {
        const bool isPrecise = i.getMetadata("air.precise") != nullptr || (b.fp_math_ctrl & nir_fp_exact) != 0;
        // Preserve binary16 output at a compute buffer boundary even in
        // the compact profile. Do not expand ordinary texture conversions.
        const bool deviceStore = i.getOpcode() == I::FPTrunc && entry.stage == shader::Stage::Compute &&
            llvm::any_of(i.users(), [](const llvm::User *u) {
                const auto *store = llvm::dyn_cast<llvm::StoreInst>(u);
                return store && store->getPointerAddressSpace() == 1;
            });
        return {convertFloat(&b, x(0), i.getOperand(0)->getType(), t, isPrecise,
                             deviceStore || key.strictMath || i.getMetadata("air.precise") != nullptr)};
    }
    case I::UIToFP: return {convertNumber(&b, x(0), 'u', 'f', bits)};
    case I::SIToFP: return {convertNumber(&b, x(0), 's', 'f', bits)};
    case I::FPToUI: return {convertNumber(&b, x(0), 'f', 'u', bits)};
    case I::FPToSI: return {convertNumber(&b, x(0), 'f', 's', bits)};
    case I::PtrToInt: case I::IntToPtr: return {nir_u2uN(&b, x(0), t->isPointerTy() ? pointerBits(t) : bits)};
    case I::Freeze: case I::AddrSpaceCast: return get(i.getOperand(0));
    case I::BitCast: {
        nir_def *all = x(0);
        if (t->isPointerTy() || all->bit_size == bits) return {all};
        const unsigned count = glsl_get_vector_elements(type(t)), read = std::max(1u, count * bits / all->bit_size);
        if (all->num_components < read) all = nir_pad_vector(&b, all, read);
        return {nir_extract_bits(&b, &all, 1, 0, count, bits)};
    }
    case I::ExtractElement: {
        auto *k = dyn_cast<llvm::ConstantInt>(i.getOperand(1));
        return {k ? lane(&b, x(0), k->getZExtValue()) : nir_vector_extract(&b, x(0), convertNumber(&b, x(1), 'u', 'u', 32))};
    }
    case I::InsertElement: {
        auto *k = dyn_cast<llvm::ConstantInt>(i.getOperand(2));
        if (k && k->getZExtValue() >= x(0)->num_components) return {x(0)};
        return {k ? nir_vector_insert_imm(&b, x(0), x(1), k->getZExtValue()) : nir_vector_insert(&b, x(0), x(1), convertNumber(&b, x(2), 'u', 'u', 32))};
    }
    case I::ShuffleVector: {
        nir_def *l = x(0), *r = x(1), *lanes[NIR_MAX_VEC_COMPONENTS];
        const int given = cast<llvm::FixedVectorType>(i.getOperand(0)->getType())->getNumElements();
        const auto mask = cast<llvm::ShuffleVectorInst>(i).getShuffleMask();
        const unsigned count = glsl_get_vector_elements(type(t));
        for (unsigned n = 0; n < count; ++n) {
            const int m = n < mask.size() ? mask[n] : -1;                            // -1 where it does not matter
            lanes[n] = m < given ? lane(&b, l, m) : lane(&b, r, m - given);
        }
        return {nir_vec(&b, lanes, count)};
    }
    case I::ExtractValue: {
        Value v = get(i.getOperand(0));
        for (unsigned k : cast<llvm::ExtractValueInst>(i).indices()) {
            Value member = std::move(v.members.at(k));
            v = std::move(member);
        }
        return v;
    }
    case I::InsertValue: {
        Value v = get(i.getOperand(0)), *at = &v;
        for (unsigned k : cast<llvm::InsertValueInst>(i).indices()) at = &at->members.at(k);
        *at = get(i.getOperand(1));
        return v;
    }
    case I::Alloca: {
        auto &a = cast<llvm::AllocaInst>(i);
        auto *count = dyn_cast<llvm::ConstantInt>(a.getArraySize());
        auto *g = count ? stored(a.getAllocatedType()) : sizedByFunction(a.getArraySize());
        if (count && !count->isOne()) g = glsl_array_type(g, count->getZExtValue(), layout.getTypeAllocSize(a.getAllocatedType()));
        return {&nir_build_deref_var(&b, nir_local_variable_create(impl, g, "private"))->def};
    }
    case I::GetElementPtr: return {address(cast<llvm::GEPOperator>(i))};
    case I::Load: {
        auto &l = cast<llvm::LoadInst>(i);
        if (l.getPointerAddressSpace() == Resources && t->isPointerTy() && x(0)->bit_size == 64) return {readResource(x(0))};
        return load(deref(l.getPointerOperand(), t, l.getAlign().value()), t, access(l.getPointerOperand(), layout.getTypeStoreSize(t)) | (l.isVolatile() ? ACCESS_VOLATILE : 0));
    }
    case I::Store: {
        auto &s = cast<llvm::StoreInst>(i);
        auto *stored = s.getValueOperand()->getType();
        store(deref(s.getPointerOperand(), stored, s.getAlign().value()), stored, get(s.getValueOperand()), s.isVolatile() ? ACCESS_VOLATILE : 0);
        return {};
    }
    }
    throw Refusal(std::string("The instruction ") + i.getOpcodeName() + " is not supported");
}

// ---- the finished shader

// After copy propagation a half varying widened into a float color can be a
// direct scalar load. An FD735 half barycentric destination would truncate
// that value before widening it again. Keep the float interpolation when
// the load and its color pack have no other use.
static void keepFloatColorInputs(nir_intrinsic_instr *store) {
    auto *output = nir_intrinsic_get_var(store, 0);
    if (!output || output->data.mode != nir_var_shader_out || output->data.location < FRAG_RESULT_DATA0 ||
        output->data.location > FRAG_RESULT_DATA7 || glsl_get_base_type(output->type) != GLSL_TYPE_FLOAT) return;
    auto *value = store->src[1].ssa;
    if (!nir_def_is_alu(value) || !list_is_singular(&value->uses)) return;
    auto *pack = nir_def_as_alu(value);
    if (!nir_op_is_vec(pack->op)) return;
    for (unsigned c = 0; c < value->num_components; ++c) {
        auto *lane = pack->src[c].src.ssa;
        if (lane->num_components != 1 || !list_is_singular(&lane->uses) || !nir_def_is_intrinsic(lane)) continue;
        auto *load = nir_def_as_intrinsic(lane);
        if (load->intrinsic != nir_intrinsic_load_deref) continue;
        auto *input = nir_intrinsic_get_var(load, 0);
        if (input && input->data.mode == nir_var_shader_in && input->data.precision == GLSL_PRECISION_MEDIUM)
            input->data.precision = GLSL_PRECISION_HIGH;
    }
}

void Translator::finish() {
    auto &info = shader->info;
    if (computes(entry.stage)) {
        for (int i = 0; i < 3; ++i) info.workgroup_size[i] = stage.threads[i] = key.threads[0] ? key.threads[i] : entry.threads[i];
        info.workgroup_size_variable = !stage.threads[0];
    } else if (entry.stage == shader::Stage::Fragment) {
        info.fs.origin_upper_left = true;
        info.fs.early_fragment_tests = entry.earlyFragmentTests;
    }
    nir_rematerialize_derefs_in_use_blocks_impl(impl);
    NIR_PASS(_, shader, nir_lower_goto_ifs);
    NIR_PASS(_, shader, nir_lower_variable_initializers, nir_var_function_temp);
    if (entry.stage == shader::Stage::Vertex) NIR_PASS(_, shader, nir_propagate_invariant, false);
    if (isTile()) placeTiles();
    else if (entry.stage == shader::Stage::Compute && key.takesCommands) readCommandGrids();
    lowerMemory();
    if (rayQueries) placeRayQueries(shader, impl, rayQueries, rayLevels);
    NIR_PASS(_, shader, nir_opt_dce);
    nir_foreach_block(block, impl) nir_foreach_instr(i, block) {
        if (i->type != nir_instr_type_intrinsic) continue;
        auto *intr = nir_instr_as_intrinsic(i);
        if (intr->intrinsic == nir_intrinsic_image_deref_input_attachment_load)
            stage.readsAttachments |= 1u << nir_intrinsic_base(intr);
        else if (intr->intrinsic == nir_intrinsic_store_deref && entry.stage == shader::Stage::Fragment && !key.strictMath)
            keepFloatColorInputs(intr);
    }
    nir_shader_gather_info(shader, nir_shader_get_entrypoint(shader));
    if (stage.testsFirst && info.outputs_written & (BITFIELD64_BIT(FRAG_RESULT_DEPTH) | BITFIELD64_BIT(FRAG_RESULT_STENCIL)))
        throw Refusal("A fragment function that returns both an imageblock with an explicit layout and its depth or stencil is not supported");
    // Turnip takes the view for the layer of what a fragment reads, which here is any other.
    if (entry.stage == shader::Stage::Fragment && stage.readsAttachments && BITSET_TEST(info.system_values_read, SYSTEM_VALUE_VIEW_INDEX))
        throw Refusal("A fragment function that reads both [[amplification_id]] and colour attachments is not supported");
}

}  // namespace compiler
