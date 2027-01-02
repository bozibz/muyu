// SPDX-License-Identifier: BSD-2-Clause-Patent
// How shaders write commands into memory, see shader::Commands: the ones the compiler makes of a client's functions, and the backend's own.
#pragma once
#include "compiler/nir/nir_builder.h"
#include "shader_abi.h"

#include <algorithm>
#include <array>
#include <span>

namespace shader {

inline void storeWords(nir_builder *b, nir_def *address, std::span<nir_def *const> words) {
    for (size_t i = 0; i < words.size(); i += 4)
        nir_store_global(b, nir_vec(b, const_cast<nir_def **>(&words[i]), unsigned(std::min<size_t>(words.size() - i, 4))), nir_iadd_imm(b, address, 4 * i), .align_mul = 4);
}

// What a draw's initiator begins with, and whether an index of all ones starts another primitive.
struct Primitive {
    nir_def *initiator, *restarts;
};
inline Primitive primitiveOf(nir_builder *b, nir_def *type) {            // a MTLPrimitiveType
    nir_def *initiator = nir_iand_imm(b, nir_ushr(b, nir_imm_int(b, DrawCommand::primitives), nir_imul_imm(b, type, 4)), 15);
    return {initiator, nir_iand_imm(b, nir_ushr(b, nir_imm_int(b, DrawCommand::strips), type), 1)};
}

// A DrawCommand's work. Without INDICES the draw has none, else theirs are INDEXBITS wide.
inline std::array<nir_def *, DrawCommand::words> drawWords(nir_builder *b, const Primitive &primitive, nir_def *count, nir_def *indices,
                                                           unsigned indexBits, nir_def *instances, nir_def *baseVertex, nir_def *baseInstance) {
    std::array<nir_def *, DrawCommand::words> words;
    for (unsigned i = 0; i < DrawCommand::words; ++i) words[i] = nir_imm_int(b, DrawCommand::packets[i]);
    words[DrawCommand::BaseVertex] = words[DrawCommand::VertexAdded] = baseVertex;
    words[DrawCommand::BaseInstance] = words[DrawCommand::InstanceAdded] = baseInstance;
    words[DrawCommand::Instances] = instances;
    words[DrawCommand::Count] = count;
    nir_def *initiator = primitive.initiator;
    if (indices) {
        words[DrawCommand::Restarts] = words[DrawCommand::RestartsVertices] = primitive.restarts;
        words[DrawCommand::RestartIndex] = nir_imm_int(b, BITFIELD_MASK(indexBits));
        const uint32_t width = indexBits == 8 ? DrawCommand::indices8 : indexBits == 16 ? DrawCommand::indices16 : DrawCommand::indices32;
        initiator = nir_ior_imm(b, initiator, width);
        words[DrawCommand::Indices] = nir_unpack_64_2x32_split_x(b, indices);
        words[DrawCommand::Indices + 1] = nir_unpack_64_2x32_split_y(b, indices);
        words[DrawCommand::MostIndices] = count;
    } else {
        initiator = nir_ior_imm(b, initiator, DrawCommand::plain);
        words[DrawCommand::drawAt] = nir_imm_int(b, DrawCommand::plainDraw);
        words[DrawCommand::restAt] = nir_imm_int(b, DrawCommand::plainRest);
    }
    words[DrawCommand::Initiator] = initiator;
    return words;
}

// The part of the DispatchCommand at the address COMMAND that says how much to run: THREADS in threadgroups of SIZE, three numbers each.
inline void writeDispatch(nir_builder *b, nir_def *command, nir_def *threads, nir_def *size) {
    nir_def *before = nir_iadd_imm(b, threads, -1), *whole = nir_udiv(b, before, size), *groups = nir_iadd_imm(b, whole, 1);
    auto fields = [&](nir_def *lessOne, uint32_t low) {
        nir_def *word = nir_imm_int(b, low);
        for (unsigned i = 0; i < 3; i++) word = nir_ior(b, word, nir_ishl_imm(b, nir_channel(b, lessOne, i), DispatchCommand::sizeShift[i]));
        return word;
    };
    nir_def *zero = nir_imm_int(b, 0), *t[3], *g[3];
    for (unsigned i = 0; i < 3; i++) t[i] = nir_channel(b, threads, i), g[i] = nir_channel(b, groups, i);
    nir_def *words[] = {
        nir_imm_int(b, DispatchCommand::sizePacket), fields(nir_iadd_imm(b, size, -1), DispatchCommand::dimensions), t[0], zero, t[1], zero, t[2], zero,
        nir_imm_int(b, DispatchCommand::lastSizePacket), fields(nir_isub(b, before, nir_imul(b, whole, size)), 0),
        nir_imm_int(b, DispatchCommand::runPacket), zero, g[0], g[1], g[2],
    };
    static_assert(sizeof words / sizeof *words == sizeof(DispatchCommand::dispatch) / 4);
    nir_def *runs = nir_ine_imm(b, nir_umin(b, nir_umin(b, t[0], t[1]), t[2]), 0);
    for (nir_def *&word : words) word = nir_bcsel(b, runs, word, nir_imm_int(b, nothing));
    storeWords(b, nir_iadd_imm(b, command, offsetof(DispatchCommand, dispatch)), words);
    constexpr uint32_t grid = offsetof(DispatchCommand, grid);
    storeWords(b, nir_iadd_imm(b, command, grid + offsetof(CommandGrid, threads)), t);
    nir_def *shape[] = {nir_channel(b, size, 0), nir_channel(b, size, 1), nir_channel(b, size, 2), g[0], g[1], g[2]};
    storeWords(b, nir_iadd_imm(b, command, grid + offsetof(CommandGrid, threadsPerThreadgroup)), shape);
}

// What both steps of a mesh draw begin with.
struct MeshStep {
    nir_builder *b;
    nir_def *load(nir_def *address, uint32_t offset, unsigned words) const {
        return nir_load_global(b, words, 32, nir_iadd_imm(b, address, offset), .align_mul = words == 2 ? 8u : 4u);
    }
    nir_def *address(nir_def *at, uint32_t offset) const { return nir_pack_64_2x32(b, load(at, offset, 2)); }
    nir_variable *variable(nir_def *value) const {
        nir_variable *v = nir_local_variable_create(b->impl, glsl_vector_type(GLSL_TYPE_UINT, value->num_components), "step");
        nir_store_var(b, v, value, nir_component_mask(value->num_components));
        return v;
    }
    nir_def *isFirst() const { return nir_ieq_imm(b, nir_load_subgroup_invocation(b), 0); }

    // Calls BODY with a number from FIRST on, each of which one thread gets, and whether it is one below END. A thread may get several.
    template <typename Body> void forEach(nir_def *first, nir_def *end, Body body) const {
        nir_variable *done = variable(first);
        nir_push_loop(b);
        nir_def *before = nir_load_var(b, done), *number = nir_iadd(b, before, nir_load_subgroup_invocation(b));
        nir_break_if(b, nir_uge(b, before, end));
        body(number, nir_ult(b, number, end));
        nir_store_var(b, done, nir_iadd(b, before, nir_load_subgroup_size(b)), 1);
        nir_pop_loop(b, nullptr);
    }
    // Takes BYTES of the heap of DRAW, or more than it has when that is not all: from which unit on, and whether there was room.
    std::pair<nir_def *, nir_def *> take(nir_def *draw, nir_def *bytes, nir_def *all) const {
        nir_def *heap = address(draw, offsetof(MeshDraw, heap)), *size = load(heap, offsetof(MeshHeap, units), 1);
        nir_def *units = nir_ushr_imm(b, nir_iadd_imm(b, bytes, meshUnitBytes - 1), std::countr_zero(meshUnitBytes));
        units = nir_bcsel(b, all, units, nir_iadd_imm(b, size, 1));
        nir_def *place = nir_global_atomic(b, 32, nir_iadd_imm(b, heap, offsetof(MeshHeap, used)), units, .atomic_op = nir_atomic_op_iadd);
        return {place, nir_uge(b, size, nir_uadd_sat(b, place, units))};
    }
    nir_def *unitAt(nir_def *draw, nir_def *place) const {
        return nir_iadd(b, address(draw, offsetof(MeshDraw, memory)), nir_imul_imm(b, nir_u2u64(b, place), meshUnitBytes));
    }
};

// See MeshRoom, whose address is ROOM. A threadgroup of a single wave runs this.
inline void makeMeshRoom(nir_builder *b, nir_def *room) {
    const MeshStep step{b};
    const auto product = [&](nir_def *grid) {
        const auto side = [&](unsigned i) { return nir_umin_imm(b, nir_channel(b, grid, i), MeshRoom::most + 1); };
        return nir_umin_imm(b, nir_imul(b, nir_umin_imm(b, nir_imul(b, side(0), side(1)), MeshRoom::most + 1), side(2)), MeshRoom::most + 1);
    };
    nir_def *draw = step.address(room, offsetof(MeshRoom, draw));
    nir_def *meshes = nir_ine_imm(b, step.load(room, offsetof(MeshRoom, meshes), 1), 0);
    static_assert(!offsetof(MeshDraw, objects));
    nir_def *part = nir_bcsel(b, meshes, nir_iadd_imm(b, draw, offsetof(MeshDraw, meshes)), draw);
    nir_def *given = step.load(part, offsetof(MeshThreadgroups, grid), 3);
    nir_variable *grid = step.variable(given), *total = step.variable(product(given));

    nir_push_if(b, nir_ine_imm(b, step.load(room, offsetof(MeshRoom, launched), 1), 0));
    nir_def *grids = step.address(draw, offsetof(MeshDraw, objects.memory));
    nir_def *objects = step.load(draw, offsetof(MeshDraw, objects.count), 1);
    nir_store_var(b, total, nir_imm_int(b, 0), 1);
    step.forEach(nir_imm_int(b, 0), objects, [&](nir_def *object, nir_def *exists) {
        nir_def *launched = nir_load_var(b, total), *own = nir_iadd(b, grids, nir_imul_imm(b, nir_u2u64(b, object), sizeof(MeshGrid)));
        nir_def *zero = nir_imm_zero(b, 3, 32);
        nir_push_if(b, exists);
        nir_def *read = step.load(own, offsetof(MeshGrid, threadgroups), 3);
        nir_pop_if(b, nullptr);
        nir_def *count = product(nir_if_phi(b, read, zero));
        nir_def *first = nir_iadd(b, launched, nir_exclusive_scan(b, count, .reduction_op = nir_op_iadd));
        nir_push_if(b, exists);
        nir_store_global(b, first, nir_iadd_imm(b, own, offsetof(MeshGrid, first)), .align_mul = 4);
        nir_pop_if(b, nullptr);
        nir_store_var(b, total, nir_umin_imm(b, nir_iadd(b, launched, nir_reduce(b, count, .reduction_op = nir_op_iadd)), MeshRoom::most + 1), 1);
    });
    // The grid of a single object is that of its meshes. Theirs find their own places in those of several.
    nir_push_if(b, nir_ieq_imm(b, objects, 1));
    nir_def *only = step.load(grids, offsetof(MeshGrid, threadgroups), 3);
    nir_push_else(b, nullptr);
    nir_def *row = nir_vec3(b, nir_load_var(b, total), nir_imm_int(b, 1), nir_imm_int(b, 1));
    nir_pop_if(b, nullptr);
    nir_store_var(b, grid, nir_if_phi(b, only, row), 7);
    nir_pop_if(b, nullptr);

    nir_push_if(b, step.isFirst());
    nir_def *threadgroups = nir_load_var(b, total), *none = nir_imm_int(b, 0), *one = nir_imm_int(b, 1);
    nir_def *draws = nir_ushr_imm(b, nir_iadd_imm(b, threadgroups, Meshlet::perDraw - 1), std::countr_zero(Meshlet::perDraw));
    nir_def *drawWords = nir_imul_imm(b, draws, DrawCommand::words), *meshletBytes = nir_imul_imm(b, threadgroups, sizeof(Meshlet));
    nir_def *gridBytes = nir_imul(b, threadgroups, nir_iadd_imm(b, step.load(draw, offsetof(MeshDraw, payloadBytes), 1), sizeof(MeshGrid)));
    nir_def *bytes = nir_bcsel(b, meshes, nir_iadd(b, meshletBytes, nir_imul_imm(b, drawWords, 4)), gridBytes);
    const auto [place, fits] = step.take(draw, bytes, nir_uge(b, nir_imm_int(b, MeshRoom::most), threadgroups));
    nir_def *memory = step.unitAt(draw, place);
    threadgroups = nir_bcsel(b, fits, threadgroups, none);
    nir_def *sides = nir_bcsel(b, fits, nir_load_var(b, grid), nir_imm_zero(b, 3, 32));
    nir_def *words[] = {nir_unpack_64_2x32_split_x(b, memory), nir_unpack_64_2x32_split_y(b, memory), threadgroups,
                        nir_channel(b, sides, 0), nir_channel(b, sides, 1), nir_channel(b, sides, 2)};
    static_assert(sizeof words / sizeof *words == sizeof(MeshThreadgroups) / 4);
    storeWords(b, part, words);
    nir_push_if(b, meshes);
    nir_def *drawn[] = {nir_bcsel(b, fits, draws, none), one, one};
    storeWords(b, nir_iadd_imm(b, draw, offsetof(MeshDraw, draws)), drawn);
    nir_def *commands = nir_iadd(b, memory, nir_u2u64(b, meshletBytes)), *no = nir_imm_int(b, nothing), *some = nir_ine_imm(b, threadgroups, 0);
    nir_def *jump[] = {no, nir_imm_int(b, packet(CP_INDIRECT_BUFFER_CHAIN, 3)), nir_unpack_64_2x32_split_x(b, commands),
                       nir_unpack_64_2x32_split_y(b, commands), drawWords};
    for (nir_def *&word : jump) word = nir_bcsel(b, some, word, no);
    storeWords(b, nir_iadd_imm(b, draw, offsetof(MeshDraw, jump)), jump);
    nir_pop_if(b, nullptr);
    nir_pop_if(b, nullptr);
}

// Makes draw N of the MeshDraw whose address is DRAW, of the meshlets that its functions left. A threadgroup of a single wave runs this.
inline void makeMeshletDraw(nir_builder *b, nir_def *draw, nir_def *n) {
    const MeshStep step{b};
    nir_def *meshlets = step.address(draw, offsetof(MeshDraw, meshes.memory)), *count = step.load(draw, offsetof(MeshDraw, meshes.count), 1);
    nir_def *corners = step.load(draw, offsetof(MeshDraw, corners), 1), *shared = nir_ine_imm(b, step.load(draw, offsetof(MeshDraw, shared), 1), 0);
    nir_def *first = nir_imul_imm(b, n, Meshlet::perDraw), *end = nir_umin(b, count, nir_iadd_imm(b, first, Meshlet::perDraw));
    nir_def *indexBytes = nir_bcsel(b, shared, nir_imm_int(b, Meshlet::indexBits(true) / 8), nir_imm_int(b, Meshlet::indexBits(false) / 8));
    nir_def *zero = nir_imm_int(b, 0), *none = nir_imm_zero(b, 3, 32), *nowhere = nir_imm_int(b, ~0);
    // Calls BODY with the number of a meshlet, its indices and those before it. Returns those of all.
    const auto forEachMeshlet = [&](auto body) {
        nir_variable *total = step.variable(zero);
        step.forEach(first, end, [&](nir_def *number, nir_def *exists) {
            nir_push_if(b, exists);
            nir_def *read = step.load(nir_iadd(b, meshlets, nir_imul_imm(b, nir_u2u64(b, number), sizeof(Meshlet))), 0, 3);
            nir_pop_if(b, nullptr);
            nir_def *own = nir_if_phi(b, read, none), *before = nir_load_var(b, total);
            nir_def *indices = nir_imul(b, nir_channel(b, own, offsetof(Meshlet, count) / 4), corners);
            body(number, nir_channel(b, own, offsetof(Meshlet, primitives) / 4), indices, before);
            nir_store_var(b, total, nir_iadd(b, before, nir_reduce(b, indices, .reduction_op = nir_op_iadd)), 1);
        });
        return nir_load_var(b, total);
    };
    nir_def *indices = forEachMeshlet([](auto...) {});

    nir_push_if(b, step.isFirst());
    const auto [place, fits] = step.take(draw, nir_imul(b, indices, indexBytes), nir_imm_true(b));
    nir_def *draws = nir_iand(b, fits, nir_ine_imm(b, indices, 0));
    nir_def *type = nir_ushr(b, nir_imm_int(b, 3 << 6 | 1 << 3 | 0), nir_imul_imm(b, nir_iadd_imm(b, corners, -1), 3));       // MTLPrimitiveType
    const Primitive primitive = primitiveOf(b, nir_iand_imm(b, type, 7));
    auto words = drawWords(b, primitive, indices, step.unitAt(draw, place), Meshlet::indexBits(true), nir_imm_int(b, 1), zero, zero);
    nir_def *wide = nir_ixor(b, words[DrawCommand::Initiator], nir_imm_int(b, DrawCommand::indices16 ^ DrawCommand::indices32));
    words[DrawCommand::Initiator] = nir_bcsel(b, shared, words[DrawCommand::Initiator], wide);
    words[DrawCommand::VertexAdded] = first;
    words[0] = nir_bcsel(b, draws, words[0], nir_imm_int(b, packet(CP_NOP, DrawCommand::words - 1)));
    nir_def *commands = nir_iadd(b, meshlets, nir_imul_imm(b, nir_u2u64(b, count), sizeof(Meshlet)));
    storeWords(b, nir_iadd(b, commands, nir_imul_imm(b, nir_u2u64(b, n), 4 * DrawCommand::words)), words);
    nir_def *there = nir_bcsel(b, draws, place, nowhere);
    nir_pop_if(b, nullptr);
    nir_def *listed = nir_read_first_invocation(b, nir_if_phi(b, there, nowhere));

    nir_push_if(b, nir_ine_imm(b, listed, ~0u));
    nir_def *list = step.unitAt(draw, listed);
    forEachMeshlet([&](nir_def *number, nir_def *primitives, nir_def *own, nir_def *before) {
        nir_def *place = nir_iadd(b, before, nir_exclusive_scan(b, own, .reduction_op = nir_op_iadd));
        nir_def *to = nir_iadd(b, list, nir_u2u64(b, nir_imul(b, place, indexBytes)));
        nir_def *from = step.unitAt(draw, primitives), *which = nir_isub(b, number, first);
        // Four at a time, and what is left one by one: behind it are those of another thread.
        const auto write = [&](unsigned bits, auto index) {
            nir_variable *done = step.variable(zero);
            nir_push_loop(b);
            nir_def *at = nir_load_var(b, done), *place = nir_iadd(b, to, nir_u2u64(b, nir_imul_imm(b, at, bits / 8)));
            nir_break_if(b, nir_uge(b, at, own));
            nir_def *four = nir_u2uN(b, nir_ior(b, index(at), nir_ishl_imm(b, which, bits / 2)), bits), *left = nir_isub(b, own, at);
            nir_push_if(b, nir_uge_imm(b, left, 4));
            nir_store_global(b, four, place, .align_mul = bits / 8);
            nir_push_else(b, nullptr);
            for (unsigned i = 0; i < 3; i++) {
                nir_push_if(b, nir_ugt_imm(b, left, i));
                nir_store_global(b, nir_channel(b, four, i), nir_iadd_imm(b, place, i * bits / 8), .align_mul = bits / 8);
                nir_pop_if(b, nullptr);
            }
            nir_pop_if(b, nullptr);
            nir_store_var(b, done, nir_iadd_imm(b, at, 4), 1);
            nir_pop_loop(b, nullptr);
        };
        nir_push_if(b, shared);
        write(Meshlet::indexBits(true), [&](nir_def *at) {
            nir_def *four = nir_load_global(b, 1, 32, nir_iadd(b, from, nir_u2u64(b, at)), .align_mul = 4);
            return nir_iand_imm(b, nir_ushr(b, nir_replicate(b, four, 4), nir_imm_ivec4(b, 0, 8, 16, 24)), 0xff);
        });
        nir_push_else(b, nullptr);
        write(Meshlet::indexBits(false), [&](nir_def *at) { return nir_iadd(b, nir_replicate(b, at, 4), nir_imm_ivec4(b, 0, 1, 2, 3)); });
        nir_pop_if(b, nullptr);
    });
    nir_pop_if(b, nullptr);
}

}  // namespace shader
