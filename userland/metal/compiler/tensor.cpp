// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tensors. One that the application bound is the shader::Tensor its resource ID is the address of. One that the function makes itself, of a
// pointer or a part of another, is described in private memory in the same order, with no more dimensions than it has.
#include "builtins.h"

namespace compiler {

using llvm::cast, llvm::dyn_cast, llvm::isa;

namespace {

enum Of { Extent, Stride, Pitch };                     // each a row with a word for every dimension
constexpr unsigned groupWords = 2, addressBytes = sizeof(uint64_t);

llvm::StructType *described(llvm::LLVMContext &context, uint64_t bytes) {
    auto *word = llvm::Type::getInt32Ty(context);
    return llvm::StructType::get(context, {llvm::Type::getInt64Ty(context), llvm::ArrayType::get(word, (bytes - addressBytes) / 4)});
}

class Tensor {
public:
    Tensor(const Call &c, const llvm::Value *descriptor, unsigned rank) : b(c.b()), rank(rank) {
        if (rank > shader::mostDimensions) c.refuse("has too many dimensions");
        if (c.t.inBuffers(descriptor->getType()->getPointerAddressSpace())) record = c.t.def(descriptor);
        else own = c.t.deref(descriptor, described(c.call.getContext(), tensorBytes(rank)));
    }
    nir_def *address() { return record ? load(record, 64) : nir_load_deref(b, nir_build_deref_struct(b, own, 0)); }
    nir_def *groupBytes() { return word(nir_imm_int(b, 0)); }
    nir_def *groupLog2() { return word(nir_imm_int(b, 1)); }
    nir_def *of(Of what, nir_def *dimension) { return word(nir_iadd_imm(b, dimension, row(what))); }
    nir_def *of(Of what, unsigned dimension) { return of(what, nir_imm_int(b, dimension)); }

    // Bytes from the first element. No resource is as long as 4 GB.
    nir_def *offset(llvm::ArrayRef<nir_def *> indices) {
        nir_def *sum = nir_imm_int(b, 0);
        for (unsigned d = 0; d < indices.size(); ++d)
            sum = nir_iadd(b, sum, d ? nir_imul(b, indices[d], of(Pitch, d)) : nir_imul(b, nir_ushr(b, indices[d], groupLog2()), groupBytes()));
        return sum;
    }

    void setAddress(nir_def *x) { nir_store_deref(b, nir_build_deref_struct(b, own, 0), x, 1); }
    void setGroup(nir_def *bytes, nir_def *log2) { store(0, bytes), store(1, log2); }
    void set(Of what, unsigned dimension, nir_def *x) { store(row(what) + dimension, x); }

private:
    unsigned row(Of what) const { return groupWords + what * (record ? shader::mostDimensions : rank); }
    nir_deref_instr *place(nir_def *n) { return nir_build_deref_array(b, nir_build_deref_struct(b, own, 1), n); }
    void store(unsigned n, nir_def *x) { nir_store_deref(b, place(nir_imm_int(b, n)), x, 1); }
    nir_def *word(nir_def *n) { return record ? load(nir_iadd(b, record, nir_u2u64(b, nir_iadd_imm(b, nir_imul_imm(b, n, 4), addressBytes))), 32) : nir_load_deref(b, place(n)); }
    nir_def *load(nir_def *at, unsigned bits) {
        return nir_load_global(b, 1, bits, at, .access = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER), .align_mul = bits / 8);
    }

    nir_builder *b;
    unsigned rank;
    nir_def *record = nullptr;
    nir_deref_instr *own = nullptr;
};
static_assert(offsetof(shader::Tensor, groupBytes) == addressBytes && offsetof(shader::Tensor, groupLog2) == addressBytes + 4 &&
              offsetof(shader::Tensor, extent) == addressBytes + 4 * groupWords && offsetof(shader::Tensor, stride) == offsetof(shader::Tensor, extent) + 4 * shader::mostDimensions &&
              offsetof(shader::Tensor, pitch) == offsetof(shader::Tensor, stride) + 4 * shader::mostDimensions);

unsigned bitsOf(const Call &c, uint64_t element) {
    switch (element) {                                 // MSL numbers them so
    case 0: case 7: case 8: return 32;                 // float, int, uint
    case 1: case 2: case 5: case 6: return 16;         // half, bfloat, short, ushort
    case 3: case 4: case 25: case 26: return 8;        // char, uchar, and floating point of 8 bits
    case 20: case 21: return 4;                        // int4, uint4
    case 16: case 17: return 2;
    }
    c.refuse("makes a tensor of the element type " + std::to_string(element) + ", which is not supported");
}

// An array in private memory with an integer for every dimension, by the call's suffix: .s.i32
std::vector<nir_def *> integers(const Call &c, unsigned operand, unsigned rank) {
    const auto name = c.name.split('.').second;
    const unsigned bits = name.contains("i16") ? 16 : name.contains("i64") ? 64 : name.contains("i32") ? 32 : 0;
    if (!bits) c.refuse();
    auto *array = c.t.deref(c.operand(operand), llvm::ArrayType::get(llvm::IntegerType::get(c.call.getContext(), bits), rank));
    std::vector<nir_def *> values;
    for (unsigned d = 0; d < rank; ++d) {
        nir_def *x = nir_load_deref(c.b(), nir_build_deref_array_imm(c.b(), array, d));
        values.push_back(name.starts_with("u.") ? nir_u2u32(c.b(), x) : nir_i2i32(c.b(), x));
    }
    return values;
}

bool isNull(const Call &c, unsigned operand) { return isa<llvm::ConstantPointerNull>(c.operand(operand)->stripPointerCasts()); }

// (descriptor, rank, dimension), and after that which plane: only the first, the data, exists.
Value shape(const Call &c, Of what, bool inBytes = false) {
    if (c.count() > 3 && c.immediate(3)) c.refuse("asks for a plane that no tensor has");
    Tensor tensor(c, c.operand(0), c.immediate(1));
    nir_def *dimension = nir_u2u32(c.b(), c.def(2)), *value = tensor.of(what, dimension);
    if (inBytes) value = nir_bcsel(c.b(), nir_ieq_imm(c.b(), dimension, 0), tensor.groupBytes(), value);
    return {c.t.fit(value, c.call.getType())};
}

// (descriptor, rank, indices), and after those the element type, which the descriptor knows, and the plane.
Value pointer(const Call &c) {
    if (c.count() != 3 && (c.count() != 5 || c.immediate(4))) c.refuse("asks for a plane that no tensor has");
    const unsigned rank = c.immediate(1);
    Tensor tensor(c, c.operand(0), rank);
    nir_def *address = tensor.address();
    if (!isNull(c, 2)) address = nir_iadd(c.b(), address, nir_u2u64(c.b(), tensor.offset(integers(c, 2, rank))));
    return {nir_u2uN(c.b(), address, c.t.pointerBits(c.call.getType()))};
}

// (descriptor, rank, data, extents, strides, element type), and scales, which none has.
Value init(const Call &c) {
    nir_builder *b = c.b();
    if (c.count() != 9 || !isNull(c, 6)) c.refuse("makes a tensor with scales, which is not supported");
    if (isNull(c, 3) || isNull(c, 4)) c.refuse();
    const unsigned rank = c.immediate(1), bits = bitsOf(c, c.immediate(5)), log2 = bits < 8 ? util_logbase2(8 / bits) : 0;
    Tensor tensor(c, c.operand(0), rank);
    tensor.setAddress(nir_u2u64(b, c.def(2)));
    tensor.setGroup(nir_imm_int(b, std::max(bits / 8, 1u)), nir_imm_int(b, log2));
    const auto extents = integers(c, 3, rank), strides = integers(c, 4, rank);
    for (unsigned d = 0; d < rank; ++d) {
        tensor.set(Extent, d, extents[d]);
        tensor.set(Stride, d, strides[d]);
        tensor.set(Pitch, d, nir_ushr_imm(b, nir_imul_imm(b, strides[d], bits), 3));
    }
    return {};
}

// (new descriptor, descriptor, rank, offsets, extents): from the start without offsets, to the end without extents.
Value slice(const Call &c) {
    nir_builder *b = c.b();
    const unsigned rank = c.immediate(2);
    Tensor to(c, c.operand(0), rank), from(c, c.operand(1), rank);
    const auto offsets = isNull(c, 3) ? std::vector<nir_def *>(rank, nir_imm_int(b, 0)) : integers(c, 3, rank);
    const auto extents = isNull(c, 4) ? std::vector<nir_def *>() : integers(c, 4, rank);
    to.setAddress(nir_iadd(b, from.address(), nir_u2u64(b, from.offset(offsets))));
    to.setGroup(from.groupBytes(), from.groupLog2());
    for (unsigned d = 0; d < rank; ++d) {
        to.set(Extent, d, extents.empty() ? nir_isub(b, from.of(Extent, d), offsets[d]) : extents[d]);
        to.set(Stride, d, from.of(Stride, d));
        to.set(Pitch, d, from.of(Pitch, d));
    }
    return {};
}

}  // namespace

uint64_t tensorBytes(unsigned rank) { return addressBytes + 4 * (groupWords + 3 * rank); }

const glsl_type *Translator::sizedByFunction(const llvm::Value *size) {
    const auto bytes = constantOf(size);
    if (!bytes) throw Refusal("Private arrays of a variable size are not supported");
    return stored(described(module.getContext(), *bytes));
}

// Which name ends with "tensor" and what it is a tensor of: _global_tensor or _private_tensor.
Value emitTensor(const Call &c) {
    const auto name = c.name.split('.').first;
    if (name == "get_descriptor_size_tensor") return {nir_imm_intN_t(c.b(), tensorBytes(c.immediate(0)), 16)};
    if (name.starts_with("get_unique_identifier_")) return {c.def(0)};
    if (name.starts_with("get_extent_")) return shape(c, Extent);
    if (name.starts_with("get_stride_bytes_")) return shape(c, Pitch, true);
    if (name.starts_with("get_stride_")) return shape(c, Stride);
    if (name.starts_with("get_data_pointer_")) return pointer(c);
    if (name.starts_with("init_strided_")) return init(c);
    if (name.starts_with("slice_")) return slice(c);
    c.refuse();
}

}  // namespace compiler
