// SPDX-License-Identifier: BSD-2-Clause-Patent
// Types, addresses, loads and stores. Everything is laid out as LLVM's data layout says, because functions reach the same bytes
// through different types.
#include "translator.h"

#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/GetElementPtrTypeIterator.h>

#include "compiler/nir/nir_deref.h"

namespace compiler {

using llvm::cast, llvm::dyn_cast, llvm::isa;

namespace {

// AIR's data layout gives a vector the size and alignment of the next power of two of lanes.
void layoutOf(const glsl_type *type, unsigned *size, unsigned *align) {
    unsigned bytes = glsl_type_is_boolean(type) ? 4 : glsl_get_bit_size(type) / 8;
    *size = *align = bytes * util_next_power_of_two(glsl_get_vector_elements(type));
}

nir_deref_instr *asDeref(nir_def *def) {
    auto *instruction = nir_def_instr(def);
    return instruction->type == nir_instr_type_deref ? nir_instr_as_deref(instruction) : nullptr;
}

// The same lanes of the same width: one register is the other.
bool sameBits(const glsl_type *a, const glsl_type *b) {
    return glsl_type_is_vector_or_scalar(a) && glsl_type_is_vector_or_scalar(b) && !glsl_type_is_boolean(a) && !glsl_type_is_boolean(b) &&
        glsl_get_vector_elements(a) == glsl_get_vector_elements(b) && glsl_get_bit_size(a) == glsl_get_bit_size(b);
}

constexpr auto shaderMemory = nir_variable_mode(nir_var_function_temp | nir_var_shader_temp), named = nir_variable_mode(shaderMemory | nir_var_uniform);

}  // namespace

const glsl_type *Translator::type(llvm::Type *t) {
    if (auto it = types.find(t); it != types.end()) return it->second;
    auto text = [&] {
        std::string name;
        llvm::raw_string_ostream(name) << *t;
        return name;
    };
    const glsl_type *g;
    if (auto *v = dyn_cast<llvm::FixedVectorType>(t)) {
        const unsigned count = v->getNumElements(), lanes = isMatrix(t) ? 2 : count > 5 ? llvm::PowerOf2Ceil(count) : count;      // those NIR has
        if (!nir_num_components_valid(lanes) || v->getElementType()->isPointerTy()) throw Refusal("The type " + text() + " is not supported");
        g = glsl_vector_type(glsl_get_base_type(type(v->getElementType())), lanes);
    } else if (auto *a = dyn_cast<llvm::ArrayType>(t)) {
        g = glsl_array_type(stored(a->getElementType()), a->getNumElements(), layout.getTypeAllocSize(a->getElementType()));
    } else if (auto *s = dyn_cast<llvm::StructType>(t)) {
        std::vector<glsl_struct_field> fields;
        auto *offsets = layout.getStructLayout(s);
        for (unsigned i = 0; i < s->getNumElements(); ++i) {
            fields.push_back(glsl_struct_field(stored(s->getElementType(i)), "member"));
            fields.back().offset = offsets->getElementOffset(i);
        }
        g = glsl_struct_type(fields.data(), fields.size(), "structure", s->isPacked());
    } else if (t->isPointerTy() || t->isIntegerTy(64)) g = glsl_uint64_t_type();
    else if (t->isIntegerTy(1)) g = glsl_bool_type();
    else if (t->isIntegerTy() && t->getIntegerBitWidth() < 64 && heldBits(t->getIntegerBitWidth()) != t->getIntegerBitWidth())
        g = type(llvm::IntegerType::get(t->getContext(), heldBits(t->getIntegerBitWidth())));
    else if (t->isIntegerTy(8)) g = glsl_uint8_t_type();
    else if (t->isIntegerTy(16) || t->isBFloatTy()) g = glsl_uint16_t_type();
    else if (t->isIntegerTy(32)) g = glsl_uint_type();
    else if (t->isHalfTy()) g = glsl_float16_t_type();
    else if (t->isFloatTy()) g = glsl_float_type();
    else throw Refusal("The type " + text() + " is not supported");
    return types[t] = g;
}

// A matrix has room for all its lanes, two to an element of an array.
const glsl_type *Translator::stored(llvm::Type *t) {
    if (isMatrix(t)) return glsl_array_type(type(t), 32, layout.getTypeAllocSize(t) / 32);
    if (auto *v = dyn_cast<llvm::FixedVectorType>(t); v && v->getNumElements() != glsl_get_vector_elements(type(t)))
        throw Refusal("A vector of " + std::to_string(v->getNumElements()) + " lanes in memory is not supported");
    return t->isIntegerTy(1) ? glsl_uint8_t_type() : type(t);
}

// ---- pointers

bool Translator::inShader(const llvm::Value *p) {
    const unsigned space = p->getType()->getPointerAddressSpace();
    if (!inBuffers(space) || (space != Constant && space != Threadgroup)) return !inBuffers(space);
    if (auto it = frame->find(p); it != frame->end()) return it->second.def->bit_size == 32;
    llvm::SmallPtrSet<const llvm::Value *, 8> seen;
    llvm::SmallVector<const llvm::Value *, 8> open{p};
    bool found = false;
    while (!open.empty()) {
        auto *v = open.pop_back_val()->stripPointerCasts();
        if (!seen.insert(v).second || isa<llvm::ConstantPointerNull, llvm::UndefValue>(v)) continue;
        auto *global = dyn_cast<llvm::GlobalVariable>(v);
        if (auto it = frame->find(v); global || it != frame->end()) {
            if (global ? entry.samplers.contains(global) : !it->second.def || it->second.def->bit_size != 32) return false;
            found = true;
        } else if (auto *gep = dyn_cast<llvm::GEPOperator>(v)) open.push_back(gep->getPointerOperand());
        else if (auto *phi = dyn_cast<llvm::PHINode>(v)) open.append(phi->value_op_begin(), phi->value_op_end());
        else if (auto *choice = dyn_cast<llvm::SelectInst>(v)) open.append({choice->getTrueValue(), choice->getFalseValue()});
        else if (auto *member = dyn_cast<llvm::ExtractValueInst>(v)) open.push_back(member->getAggregateOperand());
        // A constant table has addresses of nothing but others.
        else if (auto *load = dyn_cast<llvm::LoadInst>(v); load && load->getPointerAddressSpace() == Constant) open.push_back(load->getPointerOperand());
        else return false;
    }
    return found;
}

// The address of a constant table among those of buffers, marked by the top bit.
constexpr uint64_t inTable = 1ull << 63;

nir_def *Translator::amongBuffers(nir_def *pointer) {
    if (pointer->bit_size == 64 || nir_def_is_const(pointer)) return nir_u2u64(&b, pointer);
    tablesAmongBuffers = true;
    return nir_bcsel(&b, nir_ieq_imm(&b, pointer, 0), nir_imm_int64(&b, 0), nir_ior_imm(&b, nir_u2u64(&b, pointer), inTable));
}

nir_variable_mode Translator::mode(const llvm::Value *p) {
    if (auto *d = asDeref(def(p))) return d->modes;
    switch (p->getType()->getPointerAddressSpace()) {
    case Private: case RayData: return nir_var_function_temp;
    case Threadgroup: case Imageblock: return def(p)->bit_size == 32 ? nir_var_mem_shared : nir_var_mem_global;
    case Constant: return def(p)->bit_size == 32 ? nir_var_mem_constant : nir_var_mem_global;
    case Device: case ObjectData: case Resources: return nir_var_mem_global;
    }
    throw Refusal("Memory in address space " + std::to_string(p->getType()->getPointerAddressSpace()) + " is not supported");
}

nir_deref_instr *Translator::deref(const llvm::Value *p, llvm::Type *pointee, unsigned align) {
    const glsl_type *g = stored(pointee);
    nir_def *address = def(p);
    const unsigned stride = layout.getTypeAllocSize(pointee);
    const auto modes = mode(p);
    if (align && !(modes & named)) return nir_build_deref_cast_with_alignment(&b, address, modes, g, stride, align, 0);
    auto *d = asDeref(address);
    // The first member of an aggregate has its address, and floats may be written as integers (Metal's service does for bfloat): naming the
    // member keeps private variables out of memory.
    for (auto *inner = d; inner; ) {
        if (inner->type == g || ((inner->modes & shaderMemory) && sameBits(inner->type, g))) return inner;
        if (glsl_type_is_struct(inner->type) && glsl_get_length(inner->type)) inner = nir_build_deref_struct(&b, inner, 0);
        else if (glsl_type_is_array(inner->type) || (glsl_type_is_vector(inner->type) && glsl_get_scalar_type(inner->type) == g))
            inner = nir_build_deref_array_imm(&b, inner, 0);
        else break;
    }
    return nir_build_deref_cast(&b, address, modes, g, stride);
}

// INDEX times STRIDE in 64 bits with a sign, from 32 where it is no wider: a product of halves costs a third of a general one.
nir_def *Translator::bytes(const llvm::Value *index, uint64_t stride) {
    auto *extended = dyn_cast<llvm::SExtInst>(index);
    nir_def *i = def(extended ? extended->getOperand(0) : index);
    if (i->bit_size == 64) return nir_imul_imm(&b, i, stride);
    i = nir_i2i32(&b, i);
    if (util_is_power_of_two_nonzero64(stride) && stride < 1ull << 31) {
        const int shift = util_logbase2_64(stride);
        return nir_pack_64_2x32_split(&b, nir_ishl_imm(&b, i, shift), nir_ishr_imm(&b, i, shift ? 32 - shift : 31));
    }
    if (stride >= 1 << 15) return nir_imul_imm(&b, nir_i2i64(&b, i), stride);
    nir_def *scale = nir_imm_int(&b, stride), *high = nir_imul24(&b, nir_ishr_imm(&b, i, 16), scale), *low = nir_imul24(&b, nir_iand_imm(&b, i, 0xffff), scale);
    return nir_pack_64_2x32_split(&b, nir_iadd(&b, nir_ishl_imm(&b, high, 16), low), nir_ishr_imm(&b, nir_iadd(&b, high, nir_ushr_imm(&b, low, 16)), 16));
}

nir_def *Translator::address(const llvm::GEPOperator &gep) {
    const llvm::Value *base = gep.getPointerOperand();
    llvm::Type *source = gep.getSourceElementType();
    if (gep.hasAllZeroIndices()) return def(base);
    // A buffer may be bound at an offset, and reach back from it. The offsets of a dereference are added up in 32 bits and without a sign,
    // so an index that may be negative moves the pointer itself.
    auto movesPointer = [&](const llvm::Value *index) { return mode(base) == nir_var_mem_global && !llvm::isKnownNonNegative(index, layout); };
    nir_def *start = def(base);
    for (auto it = llvm::gep_type_begin(gep), end = llvm::gep_type_end(gep); it != end; ++it)
        if (!it.isStruct() && movesPointer(it.getOperand())) start = nir_iadd(&b, start, bytes(it.getOperand(), it.getSequentialElementStride(layout)));
    const bool moved = start != def(base);
    auto it = llvm::gep_type_begin(gep);
    auto index = [&](const llvm::Value *i) { return movesPointer(i) ? nir_imm_intN_t(&b, 0, start->bit_size) : nir_i2iN(&b, def(i), start->bit_size); };
    auto *first = dyn_cast<llvm::ConstantInt>(it.getOperand());
    auto *d = moved ? nir_build_deref_cast(&b, start, mode(base), stored(source), layout.getTypeAllocSize(source)) : asDeref(start);
    if (first && first->isZero()) d = moved ? d : deref(base, source);
    else {
        // Arithmetic on a pointer to an array's element moves within the array.
        auto *g = stored(source);
        const bool element = d && d->type == g &&
            (moved || d->deref_type == nir_deref_type_ptr_as_array || (d->deref_type == nir_deref_type_array && glsl_type_is_array(nir_deref_instr_parent(d)->type)));
        if (!element && d && glsl_type_is_array(d->type) && glsl_get_array_element(d->type) == g) d = nir_build_deref_array_imm(&b, d, 0);
        else if (!element) d = nir_build_deref_cast(&b, start, mode(base), g, layout.getTypeAllocSize(source));
        d = nir_build_deref_ptr_as_array(&b, d, index(it.getOperand()));
    }
    ++it;
    for (auto end = llvm::gep_type_end(gep); it != end; ++it) {
        auto *k = dyn_cast<llvm::ConstantInt>(it.getOperand());
        const bool vector = glsl_type_is_vector(d->type), counted = vector || glsl_type_is_array(d->type);
        const bool element = vector && (d->modes & shaderMemory) && (d->deref_type == nir_deref_type_array || d->deref_type == nir_deref_type_ptr_as_array);
        if (it.isStruct()) d = nir_build_deref_struct(&b, d, k->getZExtValue());
        else if (element && llvm::computeKnownBits(it.getOperand(), layout).getMaxValue().uge(glsl_get_vector_elements(d->type))) {
            // MLX counts the lanes of an array of vectors through.
            auto *array = nir_deref_instr_parent(d);
            const auto place = d->deref_type == nir_deref_type_array ? nir_build_deref_array : nir_build_deref_ptr_as_array;
            const int lanes = util_next_power_of_two(glsl_get_vector_elements(d->type));
            nir_def *lane = index(it.getOperand());
            d = place(&b, array, nir_iadd(&b, d->arr.index.ssa, nir_ishr_imm(&b, lane, util_logbase2(lanes))));
            d = nir_build_deref_array(&b, d, nir_iand_imm(&b, lane, lanes - 1));
        }
        else if (it.isVector() && !vector) {           // a matrix
            nir_def *lane = index(it.getOperand());
            d = nir_build_deref_array(&b, nir_build_deref_array(&b, d, nir_ushr_imm(&b, lane, 1)), nir_iand_imm(&b, lane, 1));
        } else if (k ? counted && k->getZExtValue() >= (vector ? glsl_get_vector_elements(d->type) : glsl_get_length(d->type)) : vector && !(d->modes & named)) {
            // Past the end, which NIR does not follow: only an address. OpenGL names each float of a block as an element of its first vector.
            auto *g = glsl_get_array_element(d->type);
            d = nir_build_deref_ptr_as_array(&b, nir_build_deref_cast(&b, &d->def, d->modes, g, it.getSequentialElementStride(layout)), index(it.getOperand()));
        } else d = nir_build_deref_array(&b, d, index(it.getOperand()));
    }
    llvm::APInt offset(64, 0);
    if (auto known = readable.find(def(base)); known != readable.end() && gep.accumulateConstantOffset(layout, offset) && offset.ule(known->second))
        readable.emplace(&d->def, known->second - offset.getZExtValue());
    return &d->def;
}

nir_constant *Translator::initializer(const llvm::Constant *c) {
    auto *r = rzalloc(shader, nir_constant);
    auto *t = c->getType();
    auto scalar = [&](const llvm::Constant *lane) {
        if (auto *i = dyn_cast<llvm::ConstantInt>(lane)) return nir_const_value_for_raw_uint(i->getZExtValue(), std::max(8u, heldBits(i->getBitWidth())));
        if (auto *f = dyn_cast<llvm::ConstantFP>(lane)) {
            auto bits = f->getValueAPF().bitcastToAPInt();
            return nir_const_value_for_raw_uint(bits.getZExtValue(), bits.getBitWidth());
        }
        if (isa<llvm::UndefValue>(lane) || lane->isNullValue()) return nir_const_value{};
        llvm::APInt offset(64, 0);
        auto *table = lane->getType()->isPointerTy() ? dyn_cast<llvm::GlobalVariable>(lane->stripAndAccumulateConstantOffsets(layout, offset, true)) : nullptr;
        if (!table || table->getAddressSpace() != Constant || !table->isConstant() || entry.samplers.contains(table))
            throw Refusal("A constant table holds the address of " + lane->stripPointerCasts()->getName().str());
        addressesInTables = true;
        return nir_const_value_for_raw_uint(inTable | (variableOf(table)->data.driver_location + offset.getZExtValue()), 64);
    };
    r->is_null_constant = c->isNullValue() || isa<llvm::UndefValue>(c);
    if (t->isAggregateType()) {
        r->num_elements = t->isStructTy() ? t->getStructNumElements() : t->getArrayNumElements();
        r->elements = ralloc_array(shader, nir_constant *, r->num_elements);
        for (unsigned i = 0; i < r->num_elements; ++i) r->elements[i] = initializer(c->getAggregateElement(i));
    } else if (isMatrix(t)) {
        r->num_elements = 32;
        r->elements = ralloc_array(shader, nir_constant *, r->num_elements);
        for (unsigned i = 0; i < 64; ++i) {
            if (i % 2 == 0) r->elements[i / 2] = rzalloc(shader, nir_constant);
            r->elements[i / 2]->values[i % 2] = scalar(c->getAggregateElement(i));
        }
    } else if (auto *vector = dyn_cast<llvm::FixedVectorType>(t))
        for (unsigned i = 0; i < vector->getNumElements(); ++i) r->values[i] = scalar(c->getAggregateElement(i));
    else r->values[0] = scalar(c);
    return r;
}

nir_def *Translator::global(const llvm::GlobalVariable *g) {
    if (auto found = entry.samplers.find(g); found != entry.samplers.end()) return nir_u2u64(&b, constantSampler(found->second));
    return &nir_build_deref_var(&b, variableOf(g))->def;
}

nir_variable *Translator::variableOf(const llvm::GlobalVariable *g) {
    auto &variable = globals[g];
    if (!variable) {
        const bool threadgroup = g->getAddressSpace() == Threadgroup, own = g->getAddressSpace() == Private && g->isThreadLocal();
        const bool computed = !threadgroup && !g->isConstant() && !entry.constructors.empty();
        if (!threadgroup && !g->hasInitializer()) throw Refusal("The global " + g->getName().str() + " has no value");
        if (!threadgroup && !own && !g->isConstant() && g->getAddressSpace() != Constant) throw Refusal("The variable " + g->getName().str() + " outlives a thread");
        auto *held = stored(g->getValueType());
        auto name = g->getName().str();
        variable = own || computed ? nir_local_variable_create(impl, held, name.c_str()) : nir_variable_create(shader, threadgroup ? nir_var_mem_shared : nir_var_mem_constant, held, name.c_str());
        if (variable->data.mode == nir_var_mem_constant) {
            // Its place, as nir_lower_vars_to_explicit_types will find it: another table may have its address.
            unsigned bytes, alignment;
            glsl_get_explicit_type_for_size_align(held, layoutOf, &bytes, &alignment);
            variable->data.driver_location = align(tableBytes, alignment);
            tableBytes = variable->data.driver_location + bytes;
        }
        if (!threadgroup) variable->constant_initializer = initializer(g->getInitializer());
    }
    return variable;
}

// ---- loads and stores

unsigned Translator::access(const llvm::Value *p, uint64_t bytes) {
    if (p->getType()->getPointerAddressSpace() != Constant) return 0;
    auto known = readable.find(def(p));
    return ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | (known != readable.end() && bytes <= known->second ? ACCESS_CAN_SPECULATE : 0);
}

Value Translator::load(nir_deref_instr *d, llvm::Type *t, unsigned access) {
    if (t->isAggregateType()) {
        Value v;
        for (unsigned i = 0, n = t->isStructTy() ? t->getStructNumElements() : t->getArrayNumElements(); i < n; ++i)
            v.members.push_back(t->isStructTy() ? load(nir_build_deref_struct(&b, d, i), t->getStructElementType(i), access)
                                                : load(nir_build_deref_array_imm(&b, d, i), t->getArrayElementType(), access));
        return v;
    }
    if (isMatrix(t)) d = nir_build_deref_array_imm(&b, d, 0);
    nir_def *x = nir_load_deref_with_access(&b, d, gl_access_qualifier(access));
    if (t->isPointerTy()) x = nir_u2uN(&b, x, t->getPointerAddressSpace() == Constant && nir_deref_mode_is(d, nir_var_mem_constant) ? 32 : pointerBits(t));
    if (t->isIntegerTy(1)) x = nir_ine_imm(&b, nir_iand_imm(&b, x, 1), 0);
    return {x};
}

void Translator::store(nir_deref_instr *d, llvm::Type *t, const Value &v, unsigned access) {
    if (t->isAggregateType()) {
        for (unsigned i = 0; i < v.members.size(); ++i)
            if (t->isStructTy()) store(nir_build_deref_struct(&b, d, i), t->getStructElementType(i), v.members[i], access);
            else store(nir_build_deref_array_imm(&b, d, i), t->getArrayElementType(), v.members[i], access);
        return;
    }
    if (isMatrix(t)) d = nir_build_deref_array_imm(&b, d, 0);
    nir_def *x = t->isPointerTy() ? t->getPointerAddressSpace() == Constant ? amongBuffers(v.def) : nir_u2u64(&b, kept(v.def, t)) : t->isIntegerTy(1) ? nir_b2i8(&b, v.def) : v.def;
    nir_store_deref_with_access(&b, d, x, nir_component_mask(x->num_components), gl_access_qualifier(access));
}

// Longer than this, clears and copies become loops: the back end's time grows with the square of the instructions. The system's own
// shaders stay below it.
constexpr unsigned mostPieces = 64, mostBytes = 16 * mostPieces;

// For each number below count, in turn.
void Translator::repeat(nir_def *count, llvm::function_ref<void(nir_def *)> body) {
    if (auto known = nir_get_scalar(count, 0); nir_scalar_is_const(known) && nir_scalar_as_uint(known) <= mostPieces) {
        for (unsigned n = 0; n < nir_scalar_as_uint(known); ++n) body(nir_imm_int(&b, n));
        return;
    }
    auto *counter = nir_local_variable_create(impl, glsl_uint_type(), "counter");
    nir_block *again = block(), *after = block();
    nir_store_var(&b, counter, nir_imm_int(&b, 0), 1);
    nir_goto_if(&b, again, nir_ine_imm(&b, count, 0), after);
    b.cursor = nir_after_block(again);
    nir_def *n = nir_load_var(&b, counter), *next = nir_iadd_imm(&b, n, 1);
    body(n);
    nir_store_var(&b, counter, next, 1);
    nir_goto_if(&b, again, nir_ult(&b, next, count), after);
    b.cursor = nir_after_block(after);
}

// So many bytes as an array of the largest elements that the alignment allows, up to four words.
static llvm::ArrayType *piecesOf(llvm::LLVMContext &context, uint64_t bytes, unsigned align) {
    const unsigned size = 1u << std::countr_zero(bytes | (align < 4 ? align : 16));
    llvm::Type *piece = llvm::IntegerType::get(context, 8 * std::min(size, 4u));
    if (size > 4) piece = llvm::FixedVectorType::get(piece, size / 4);
    return llvm::ArrayType::get(piece, bytes / size);
}

static nir_deref_instr *element(nir_builder *b, nir_deref_instr *array, nir_def *n) { return nir_build_deref_array(b, array, nir_u2uN(b, n, array->def.bit_size)); }

void Translator::copy(const llvm::Value *to, const llvm::Value *from, const llvm::Value *size, unsigned toAlign, unsigned fromAlign, bool overlapping) {
    auto *known = dyn_cast<llvm::ConstantInt>(size);
    const uint64_t bytes = known ? known->getZExtValue() : UINT32_MAX;     // else one at a time
    if (mode(from) == nir_var_mem_constant) tablesAmongBuffers |= addressesInTables;
    const auto reads = gl_access_qualifier(access(from, bytes));
    overlapping &= to->getType() == from->getType();   // else in different memory
    auto *pieces = piecesOf(module.getContext(), bytes, std::min(toAlign, fromAlign));
    // Mesa finds the variables' own types behind a copy, which keeps private ones out of memory.
    if (!overlapping && bytes <= mostBytes) {
        auto *byte = llvm::Type::getInt8Ty(module.getContext());
        auto side = [&](const llvm::Value *p, unsigned align) {
            auto *d = asDeref(def(p));
            return d && (d->modes & named) ? d : deref(p, byte, align);
        };
        nir_memcpy_deref_with_access(&b, side(to, toAlign), side(from, fromAlign), nir_imm_int(&b, bytes), gl_access_qualifier(0), reads);
        return;
    }
    auto *target = deref(to, pieces, toAlign), *source = deref(from, pieces, fromAlign);
    nir_def *count = known ? nir_imm_int(&b, pieces->getNumElements()) : nir_u2u32(&b, def(size));
    // From the end where the target lies above the source, so that nothing is written before it is read.
    nir_def *fromEnd = overlapping ? nir_ult(&b, &source->def, &target->def) : nir_imm_false(&b);
    repeat(count, [&](nir_def *n) {
        n = nir_bcsel(&b, fromEnd, nir_isub(&b, nir_iadd_imm(&b, count, -1), n), n);
        nir_store_deref(&b, element(&b, target, n), nir_load_deref_with_access(&b, element(&b, source, n), reads), ~0);
    });
}

// Clears the members that make up the bytes from start to end. False when those cut through one.
static bool clear(nir_builder *b, nir_deref_instr *d, int64_t start, int64_t end) {
    auto *g = d->type;
    const bool structure = glsl_type_is_struct(g);
    if (structure || glsl_type_is_array(g)) {
        const unsigned count = glsl_get_length(g);
        auto offset = [&](unsigned i) { return i == count ? end : structure ? glsl_get_struct_field_offset(g, i) : int64_t(i) * glsl_get_explicit_stride(g); };
        for (unsigned i = 0; i < count; ++i) {
            const int64_t at = offset(i), from = std::max(start, at), to = std::min(end, offset(i + 1));
            if (from < to && !clear(b, structure ? nir_build_deref_struct(b, d, i) : nir_build_deref_array_imm(b, d, i), from - at, to - at)) return false;
        }
        return true;
    }
    const unsigned lanes = glsl_get_vector_elements(g), size = std::max(1u, lanes * glsl_get_bit_size(g) / 8);
    if (start >= size) return true;                    // padding
    if (start || end < size) return false;
    nir_store_deref(b, d, nir_imm_zero(b, lanes, glsl_get_bit_size(g)), nir_component_mask(lanes));
    return true;
}

// Clears private memory by the types of the variable it belongs to, which keeps that out of memory.
static bool clearMembers(nir_builder *b, nir_deref_instr *d, int64_t bytes) {
    int64_t start = 0;                                 // of the bytes, in what d leads to
    while (d && d->deref_type != nir_deref_type_var) {
        auto *whole = nir_deref_instr_parent(d);
        if (d->deref_type == nir_deref_type_struct) start += glsl_get_struct_field_offset(whole->type, d->strct.index);
        else if (d->deref_type != nir_deref_type_cast) {
            const int64_t stride = nir_deref_instr_array_stride(d);
            if (nir_src_is_const(d->arr.index)) start += nir_src_as_int(d->arr.index) * stride;
            else if (start >= 0 && start + bytes <= stride) break;
            else return false;
        }
        d = whole;
    }
    return d && clear(b, d, start, start + bytes);
}

void Translator::fill(const llvm::Value *to, uint8_t byte, uint64_t bytes, unsigned align) {
    auto *d = asDeref(def(to));
    if (!byte && bytes <= mostBytes && d && (d->modes & shaderMemory) && clearMembers(&b, d, bytes)) return;
    auto *pieces = piecesOf(module.getContext(), bytes, align);
    auto *cells = deref(to, pieces, align);
    auto *g = glsl_get_array_element(cells->type);
    nir_def *value = nir_replicate(&b, nir_imm_intN_t(&b, 0x0101010101010101ull * byte, glsl_get_bit_size(g)), glsl_get_vector_elements(g));
    repeat(nir_imm_int(&b, pieces->getNumElements()), [&](nir_def *n) { nir_store_deref(&b, element(&b, cells, n), value, ~0); });
}

// ---- lowering

namespace {

// Whether a variable is reached only through its own members, so it may live in registers.
bool typedOnly(nir_deref_instr *d) {
    nir_foreach_use_including_if(use, &d->def) {
        if (nir_src_is_if(use)) return false;
        auto *user = nir_src_use_instr(use);
        if (user->type == nir_instr_type_deref) {
            auto *inner = nir_instr_as_deref(user);
            if ((inner->deref_type != nir_deref_type_struct && inner->deref_type != nir_deref_type_array) || !typedOnly(inner)) return false;
        } else if (user->type == nir_instr_type_intrinsic) {
            auto op = nir_instr_as_intrinsic(user)->intrinsic;
            if (op != nir_intrinsic_load_deref && op != nir_intrinsic_copy_deref && !(op == nir_intrinsic_store_deref && use == &nir_instr_as_intrinsic(user)->src[0])) return false;
        } else return false;
    }
    return true;
}

// Variables whose address escapes their type move to nir_var_shader_temp, which becomes scratch memory.
void separateAddressed(nir_shader *shader, nir_function_impl *impl) {
    struct set *addressed = _mesa_pointer_set_create(nullptr);
    nir_foreach_block(block, impl) nir_foreach_instr(i, block)
        if (i->type == nir_instr_type_deref)
            if (auto *d = nir_instr_as_deref(i); d->deref_type == nir_deref_type_var && d->modes == nir_var_function_temp && !typedOnly(d)) _mesa_set_add(addressed, d->var);
    nir_foreach_block(block, impl) nir_foreach_instr(i, block) {
        if (i->type != nir_instr_type_deref) continue;
        auto *d = nir_instr_as_deref(i);
        if (d->modes != nir_var_function_temp) continue;
        auto *variable = nir_deref_instr_get_variable(d);
        if (!variable || variable->data.mode == nir_var_shader_temp || _mesa_set_search(addressed, variable)) d->modes = nir_var_shader_temp;
    }
    nir_foreach_function_temp_variable_safe(variable, impl) {
        if (!_mesa_set_search(addressed, variable)) continue;
        exec_node_remove(&variable->node);
        variable->data.mode = nir_var_shader_temp;
        nir_shader_add_variable(shader, variable);
    }
    _mesa_set_destroy(addressed, nullptr);
}

// The GPU has no atomic float arithmetic: compute, and try again when another thread wrote in between.
bool retryFloatAtomics(nir_builder *b, nir_intrinsic_instr *atomic, void *) {
    if (atomic->intrinsic != nir_intrinsic_deref_atomic || nir_atomic_op_type(nir_intrinsic_atomic_op(atomic)) != nir_type_float) return false;
    b->cursor = nir_before_instr(&atomic->instr);
    b->fp_math_ctrl = nir_fp_exact;
    auto *cell = nir_src_as_deref(atomic->src[0]);
    const auto access = nir_intrinsic_access(atomic);
    auto *seen = nir_local_variable_create(b->impl, glsl_float_type(), "seen");
    nir_store_var(b, seen, nir_load_deref_with_access(b, cell, access), 1);
    nir_push_loop(b);
    nir_def *before = nir_load_var(b, seen), *after = nir_build_alu2(b, nir_atomic_op_to_alu(nir_intrinsic_atomic_op(atomic)), before, atomic->src[1].ssa);
    nir_def *found = nir_deref_atomic_swap(b, 32, &cell->def, before, after, .access = access, .atomic_op = nir_atomic_op_cmpxchg);
    nir_store_var(b, seen, found, 1);
    nir_break_if(b, nir_ieq(b, found, before));
    nir_pop_loop(b, nullptr);
    nir_def_replace(&atomic->def, nir_load_var(b, seen));
    return true;
}

bool reachesScratchByIndex(nir_shader *shader) {
    nir_foreach_function_impl(impl, shader) nir_foreach_block(block, impl) nir_foreach_instr(i, block) {
        if (i->type != nir_instr_type_intrinsic) continue;
        auto *access = nir_instr_as_intrinsic(i);
        if (access->intrinsic == nir_intrinsic_load_scratch && !nir_src_is_const(access->src[0])) return true;
        if (access->intrinsic == nir_intrinsic_store_scratch && !nir_src_is_const(access->src[1])) return true;
    }
    return false;
}

// Metal's front end leaves loops over the bytes of a variable, to clear the padding of a structure for one, for its back end to unroll.
// With them gone the places in scratch memory are known, and what is there fits in registers after all.
void leaveScratch(nir_shader *shader) {
    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, shader, nir_opt_copy_prop);
        NIR_PASS(progress, shader, nir_opt_dce);
        NIR_PASS(progress, shader, nir_opt_dead_cf);
        NIR_PASS(progress, shader, nir_opt_cse);
        NIR_PASS(progress, shader, nir_opt_algebraic);
        NIR_PASS(progress, shader, nir_opt_constant_folding);
        NIR_PASS(progress, shader, nir_opt_loop_unroll);
    } while (progress);
    if (!reachesScratchByIndex(shader)) NIR_PASS(_, shader, nir_lower_scratch_to_var);
}

// Where the variables start, for none to be at zero, the null pointer. Threadgroup memory has nothing to spare for that: a function may
// declare all that the GPU has.
unsigned firstOffset(nir_shader *shader, nir_variable_mode mode) {
    nir_foreach_variable_with_modes(variable, shader, mode) return 16;
    return 0;
}

// Whether an address may be one of a constant table: comes from there, or from memory of the program's own.
bool mayBeInTable(nir_def *x, llvm::SmallPtrSetImpl<nir_def *> &seen) {
    if (!seen.insert(x).second) return false;
    auto *i = nir_def_instr(x);
    switch (i->type) {
    case nir_instr_type_deref: {
        auto *place = nir_instr_as_deref(i);
        return nir_deref_mode_is(place, nir_var_mem_constant) || (place->deref_type != nir_deref_type_var && mayBeInTable(place->parent.ssa, seen));
    }
    case nir_instr_type_intrinsic: {
        auto *load = nir_instr_as_intrinsic(i);
        return load->intrinsic == nir_intrinsic_load_deref && !nir_deref_mode_is(nir_src_as_deref(load->src[0]), nir_var_mem_global);
    }
    case nir_instr_type_alu: case nir_instr_type_phi:
        return !nir_foreach_src(i, [](nir_src *s, void *seen) { return !mayBeInTable(s->ssa, *static_cast<llvm::SmallPtrSetImpl<nir_def *> *>(seen)); }, &seen);
    default: return false;
    }
}

bool readBufferOrTable(nir_builder *b, nir_intrinsic_instr *load, void *) {
    if (load->intrinsic != nir_intrinsic_load_deref) return false;
    auto *place = nir_src_as_deref(load->src[0]);
    llvm::SmallPtrSet<nir_def *, 16> seen;
    if (!nir_deref_mode_is(place, nir_var_mem_global) || !mayBeInTable(&place->def, seen)) return false;
    uint32_t unit = 0, offset = 0;
    nir_get_explicit_deref_align(place, true, &unit, &offset);
    b->cursor = nir_before_instr(&load->instr);
    nir_push_if(b, nir_ilt_imm(b, &place->def, 0));
    nir_def *fixed = nir_load_deref(b, nir_build_deref_cast_with_alignment(b, nir_u2u32(b, &place->def), nir_var_mem_constant, place->type, 0, unit, offset));
    nir_push_else(b, nullptr);
    nir_def *bound = nir_load_deref_with_access(b, place, nir_intrinsic_access(load));
    nir_pop_if(b, nullptr);
    nir_def_replace(&load->def, nir_if_phi(b, fixed, bound));
    return true;
}

}  // namespace

bool Translator::readTable(nir_builder *b, nir_intrinsic_instr *load) {
    if (load->intrinsic != nir_intrinsic_load_deref) return false;
    auto *place = nir_src_as_deref(load->src[0]);
    if (!nir_deref_mode_is(place, nir_var_uniform)) return false;
    auto *table = tableOf(place);
    if (!table) throw Refusal("An array of resources that the function chooses among others is not supported");
    b->cursor = nir_before_instr(&load->instr);
    nir_def_replace(&load->def, tableEntry(b, *table, nir_build_deref_offset(b, place, glsl_get_natural_size_align_bytes)));
    return true;
}

void Translator::lowerMemory() {
    NIR_PASS(_, shader, nir_shader_intrinsics_pass, retryFloatAtomics, nir_metadata_none, nullptr);
    // Mesa's passes expect whole vectors to be loaded and stored.
    NIR_PASS(_, shader, nir_lower_array_deref_of_vec, nir_var_function_temp, nullptr,
             nir_lower_array_deref_of_vec_options(nir_lower_direct_array_deref_of_vec_load | nir_lower_indirect_array_deref_of_vec_load |
                                                  nir_lower_direct_array_deref_of_vec_store | nir_lower_indirect_array_deref_of_vec_store));
    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, shader, nir_opt_deref);
        NIR_PASS(progress, shader, nir_opt_memcpy);
        NIR_PASS(progress, shader, nir_lower_var_copies);
        NIR_PASS(progress, shader, nir_lower_vars_to_ssa);
        NIR_PASS(progress, shader, nir_opt_copy_prop);
        NIR_PASS(progress, shader, nir_opt_dce);
        NIR_PASS(progress, shader, nir_opt_constant_folding);
        NIR_PASS(progress, shader, nir_opt_copy_prop_vars);
        NIR_PASS(progress, shader, nir_opt_dead_write_vars);
        NIR_PASS(progress, shader, nir_opt_remove_phis);
        NIR_PASS(progress, shader, nir_opt_dead_cf);
        NIR_PASS(progress, shader, nir_opt_algebraic);
    } while (progress);
    if (!tables.empty())
        NIR_PASS(_, shader, nir_shader_intrinsics_pass, [](nir_builder *b, nir_intrinsic_instr *i, void *self) { return static_cast<Translator *>(self)->readTable(b, i); },
                 nir_metadata_control_flow, this);
    NIR_PASS(_, shader, nir_lower_memcpy);
    if (tablesAmongBuffers) {
        NIR_PASS(_, shader, nir_shader_intrinsics_pass, readBufferOrTable, nir_metadata_none, nullptr);
        nir_rematerialize_derefs_in_use_blocks_impl(impl);
    }
    NIR_PASS(_, shader, nir_remove_dead_variables, shaderMemory, nullptr);
    separateAddressed(shader, impl);

    const auto constant = nir_var_mem_constant;
    shader->constant_data_size = firstOffset(shader, constant);
    NIR_PASS(_, shader, nir_lower_vars_to_explicit_types, constant, layoutOf);
    assert(!shader->constant_data_size || shader->constant_data_size == tableBytes);
    if (shader->constant_data_size) {
        shader->constant_data = rzalloc_size(shader, shader->constant_data_size);
        nir_gather_explicit_io_initializers(shader, shader->constant_data, shader->constant_data_size, constant);
    }
    NIR_PASS(_, shader, nir_lower_explicit_io, constant, nir_address_format_32bit_offset);
    shader->scratch_size = firstOffset(shader, nir_var_shader_temp);
    NIR_PASS(_, shader, nir_lower_vars_to_explicit_types, nir_var_shader_temp, layoutOf);
    NIR_PASS(_, shader, nir_lower_explicit_io, nir_var_shader_temp, nir_address_format_32bit_offset);
    if (shader->scratch_size) leaveScratch(shader);
    if (computes(entry.stage)) {
        NIR_PASS(_, shader, nir_lower_vars_to_explicit_types, nir_var_mem_shared, layoutOf);
        stage.threadgroupBytes = align(shader->info.shared_size, 16);
        if (stage.threadgroupBytes > shader::mostThreadgroupBytes)
            throw Refusal("Threadgroup memory of " + std::to_string(stage.threadgroupBytes) + " bytes, of which there are " +
                          std::to_string(shader::mostThreadgroupBytes) + ", is not supported");
        if (stage.arguments.threadgroupBuffers || key.takesCommands)
            shader->info.shared_size = std::max(shader->info.shared_size, 1u);       // more comes with each dispatch
        NIR_PASS(_, shader, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
    }
    NIR_PASS(_, shader, nir_remove_dead_variables, nir_variable_mode(constant | nir_var_shader_temp | nir_var_mem_shared | nir_var_uniform), nullptr);
}

}  // namespace compiler
