// SPDX-License-Identifier: BSD-2-Clause-Patent
// The matrices that the 32 threads of a simdgroup hold together: air.simdgroup_matrix_8x8_*, where each thread has two elements of a row
// beside each other, and the products of other sizes that Apple's own libraries ask of the GPU.
#include "builtins.h"

namespace compiler {

namespace {

// Which two is not ours to choose: the kernels of MLX and of MPS work it out from the thread's number and fill the lanes themselves.
// From the highest, the number's bits are those of the row and of the pair as r2, p1, r1, r0, p0.
struct Place {
    nir_def *row, *pair;                               // the columns are 2 * pair and the next
    explicit Place(nir_builder *b) {
        nir_def *thread = nir_load_subgroup_invocation(b);
        row = nir_ior(b, nir_iand_imm(b, nir_ushr_imm(b, thread, 1), 3), nir_iand_imm(b, nir_ushr_imm(b, thread, 2), 4));
        pair = nir_ior(b, nir_iand_imm(b, thread, 1), nir_iand_imm(b, nir_ushr_imm(b, thread, 2), 2));
    }
};

// Where memory has the thread's elements. After the pointer, AIR 2.8 gives an extent, the elements from one column and from one row to the
// next, and the column and row to start at; earlier versions the elements in a row of memory, the origin in memory and whether to transpose.
std::pair<nir_deref_instr *, nir_deref_instr *> cells(const Call &c, unsigned pointer, llvm::Type *element) {
    auto *b = c.b();
    auto word = [&](unsigned i) { return nir_u2u32(b, c.def(pointer + i)); };
    nir_def *step, *origin;
    if (c.operand(pointer + 1)->getType()->isVectorTy()) step = word(2), origin = word(3);
    else {
        nir_def *transposed = c.def(pointer + 3);
        auto turned = [&](nir_def *x) { return nir_bcsel(b, transposed, nir_vec2(b, nir_channel(b, x, 1), nir_channel(b, x, 0)), x); };
        step = turned(nir_vec2(b, nir_imm_int(b, 1), word(1)));
        origin = turned(word(2));
    }
    const Place place(b);
    nir_def *at = nir_imul(b, nir_iadd(b, nir_vec2(b, nir_ishl_imm(b, place.pair, 1), place.row), origin), step);
    auto *start = c.t.deref(c.operand(pointer), element, c.t.layout.getABITypeAlign(element).value());
    auto after = [&](nir_deref_instr *d, nir_def *count) { return nir_build_deref_ptr_as_array(b, d, nir_u2uN(b, count, d->def.bit_size)); };
    auto *first = after(start, nir_iadd(b, nir_channel(b, at, 0), nir_channel(b, at, 1)));
    return {first, after(first, nir_channel(b, step, 0))};
}

}  // namespace

Value loadMatrix(const Call &c) {
    auto [first, second] = cells(c, 0, c.call.getType()->getScalarType());
    return {nir_vec2(c.b(), nir_load_deref(c.b(), first), nir_load_deref(c.b(), second))};
}

Value storeMatrix(const Call &c) {
    nir_def *x = c.def(0);
    auto [first, second] = cells(c, 1, c.operand(0)->getType()->getScalarType());
    nir_store_deref(c.b(), first, nir_channel(c.b(), x, 0), 1);
    nir_store_deref(c.b(), second, nir_channel(c.b(), x, 1), 1);
    return {};
}

Value filledMatrix(const Call &c) { return {nir_replicate(c.b(), c.def(0), 2)}; }

Value diagonalMatrix(const Call &c) {
    auto *b = c.b();
    nir_def *x = filledMatrix(c).def;
    const Place place(b);
    nir_def *offset = nir_isub(b, place.row, nir_ishl_imm(b, place.pair, 1));          // of the diagonal, from the first column
    return {nir_bcsel(b, nir_ieq(b, nir_replicate(b, offset, 2), nir_imm_ivec2(b, 0, 1)), x, nir_imm_zero(b, 2, x->bit_size))};
}

Value elementsPerThread(const Call &c) { return {c.t.fit(nir_imm_int(c.b(), 2), c.call.getType())}; }

Value elementCoordinates(const Call &c) {
    auto *b = c.b();
    const Place place(b);
    return {c.t.fit(nir_vec2(b, nir_iadd(b, nir_ishl_imm(b, place.pair, 1), nir_u2u32(b, c.def(0))), place.row), c.call.getType())};
}

namespace {

// sum + left * right. A row of PAIRS threads beside each other has WIDTH elements in each: two pairs of threads and two elements in 8x8,
// one pair in 4x4, of which a simdgroup holds four. In 16x16 there are four elements, and those of the row eight further down after them.
// OPEN makes elements of what a thread exchanged of the left (0) or right (1) matrix, ADD is sum + x * y.
// The threads that hold this one's columns in the other rows are at constant distances from it, by exclusive or, for which the hardware
// has one instruction. The right matrix comes that way, row (row ^ k) at the distance of k, and the left row is put into the same order.
template <class Open, class Add>
nir_def *product(const Call &c, unsigned pairs, unsigned width, nir_def *left, nir_def *right, nir_def *sum, const Open &open, const Add &add) {
    auto *b = c.b();
    c.t.stage.threadExecutionWidth = simdgroupThreads;
    const unsigned threads = 2 * pairs, size = pairs * width, rows = size / threads, own = nir_component_mask(width);
    // Lane n of the row is element width * pair ^ n: pair ^ 1 is the thread beside this one, and pair ^ 2 eight further.
    std::vector<nir_def *> blocks{left, nir_quad_swap_horizontal(b, left)};
    for (unsigned n = 2; n < pairs; ++n) blocks.push_back(nir_shuffle_xor(b, blocks[n - 2], nir_imm_int(b, 8)));
    for (nir_def *&block : blocks) block = open(block, 0);
    const Place place(b);
    nir_def *wanted = nir_ixor(b, place.row, nir_ishl_imm(b, place.pair, util_logbase2(width)));          // lane k from lane k ^ wanted
    nir_def *orders[2], *sums[2];
    for (unsigned r = 0; r < rows; ++r) {
        nir_def *lanes[16];
        for (unsigned n = 0; n < size; ++n) lanes[n] = nir_channel(b, blocks[n / width], r * width + n % width);
        orders[r] = nir_vec(b, lanes, size);
        for (unsigned bit = 1; bit < size; bit <<= 1) {
            unsigned swapped[16];
            for (unsigned n = 0; n < size; ++n) swapped[n] = n ^ bit;
            orders[r] = nir_bcsel(b, nir_test_mask(b, wanted, bit), nir_swizzle(b, orders[r], swapped, size), orders[r]);
        }
        sums[r] = nir_channels(b, sum, own << r * width);
    }
    for (unsigned k = 0; k < threads; ++k) {
        nir_def *held = open(k ? nir_shuffle_xor(b, right, nir_imm_int(b, (k & 3) << 1 | (k & 4) << 2)) : right, 1);
        for (unsigned h = 0; h < rows; ++h)
            for (unsigned r = 0; r < rows; ++r)
                sums[r] = add(sums[r], nir_channel(b, orders[r], k + h * threads), nir_channels(b, held, own << h * width));
    }
    if (rows == 1) return sums[0];
    nir_def *all[16];
    for (unsigned n = 0; n < width * rows; ++n) all[n] = nir_channel(b, sums[n / width], n % width);
    return nir_vec(b, all, width * rows);
}

nir_def *addFloats(nir_builder *b, nir_def *sum, nir_def *x, nir_def *y) { return nir_fadd(b, nir_fmul(b, x, y), sum); }

template <unsigned pairs> Value multiplyPairs(const Call &c) {
    auto *b = c.b();
    llvm::Type *types[] = {c.operand(0)->getType(), c.operand(1)->getType(), c.operand(2)->getType(), c.call.getType()};
    const bool halves = llvm::all_of(types, [](llvm::Type *t) { return t->getScalarType()->isHalfTy(); });
    auto *between = halves ? types[0] : llvm::Type::getFloatTy(c.call.getContext());
    nir_def *left = convertFloat(b, c.def(0), types[0], between), *right = convertFloat(b, c.def(1), types[1], between), *sum = convertFloat(b, c.def(2), types[2], between);
    sum = product(c, pairs, 2, left, right, sum, [](nir_def *x, int) { return x; }, [&](auto... x) { return addFloats(b, x...); });
    return {convertFloat(b, sum, between, types[3])};
}

}  // namespace

Value multiplyAccumulate(const Call &c) { return multiplyPairs<4>(c); }
Value multiplyAccumulate4(const Call &c) { return multiplyPairs<2>(c); }

// left, whether it is transposed, right, whether it is, sum
Value multiplyAccumulate16(const Call &c) {
    auto *b = c.b();
    if (c.immediate(1) || c.immediate(3)) c.refuse("of a transposed matrix is not supported");
    return {product(c, 4, 4, c.def(0), c.def(2), c.def(4), [&](nir_def *x, int) { return nir_f2f32(b, x); }, [&](auto... x) { return addFloats(b, x...); })};
}

// Three sizes, the type of the result, left and its type, right and its type, sum and its type. Of a type, 64 says that it is signed.
Value multiplyIntegers(const Call &c) {
    enum { Word = 9, Byte = 11, Signed = 64 };
    auto *b = c.b();
    const uint64_t types[] = {c.immediate(5), c.immediate(7)};
    for (unsigned n = 0; n < 3; ++n)
        if (c.immediate(n) != 16) c.refuse("of another size than 16x16x16 is not supported");
    if ((c.immediate(3) & ~Signed) != Word || c.immediate(9) != c.immediate(3) || (types[0] & ~Signed) != Byte || (types[1] & ~Signed) != Byte)
        c.refuse("of these types is not supported");
    auto open = [&](nir_def *words, int side) {
        nir_def *bytes[8];
        for (unsigned n = 0; n < 8; ++n) {
            nir_def *word = nir_channel(b, words, n / 4), *place = nir_imm_int(b, n % 4);
            bytes[n] = types[side] & Signed ? nir_extract_i8(b, word, place) : nir_extract_u8(b, word, place);
        }
        return nir_vec(b, bytes, 8);
    };
    return {product(c, 4, 4, nir_unpack_64_2x32(b, c.def(4)), nir_unpack_64_2x32(b, c.def(6)), c.def(8), open,
                    [&](nir_def *sum, nir_def *x, nir_def *y) { return nir_iadd(b, nir_imul24_relaxed(b, x, y), sum); })};
}

}  // namespace compiler
