// SPDX-License-Identifier: BSD-2-Clause-Patent
// The GPU's ray_intersection in software, for nodes as Turnip's bvh/encode.comp writes them. With it the tests run the loop over the nodes
// that Turnip makes of a ray query, as the GPU does.
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_builtin_builder.h"

namespace {

enum NodeType : uint32_t { NodeOfInstances = 1 << 24, NodeIsLeaf = 1 << 25, NodeNonOpaque = 1 << 26, NodeOfBoxes = 1 << 27 };        // in word 15
enum Answer : uint32_t { AnswerInstance = 1 << 8, AnswerLeaf = 1 << 9, AnswerNonOpaque = 1 << 10, AnswerBox = 1 << 11, AnswerBackFace = 1 << 12 };
enum RayFlag : uint32_t { ForcesOpaque = 1, ForcesNonOpaque = 2, CullsBack = 0x10, CullsFront = 0x20, CullsOpaque = 0x40, CullsNonOpaque = 0x80, SkipsTriangles = 0x100, SkipsBoxes = 0x200 };
enum InstanceFlag : uint32_t { NoFaceCulling = 1, TurnsFaces = 2, IsOpaque = 4, IsNonOpaque = 8 };

struct Machine {
    nir_builder *b;
    nir_def *origin, *least, *direction, *most, *flags, *instanceFlags, *words[16];

    nir_def *test(nir_def *x, uint32_t mask) const { return nir_test_mask(b, x, mask); }
    nir_def *either(nir_def *x, nir_def *y) const { return nir_ior(b, x, y); }
    nir_def *both(nir_def *x, nir_def *y) const { return nir_iand(b, x, y); }
    nir_def *without(nir_def *x) const { return nir_inot(b, x); }
    nir_def *floats(unsigned word) const { return nir_vec3(b, words[word], words[word + 1], words[word + 2]); }
    nir_def *bits(unsigned byte, unsigned count) const { return nir_ubitfield_extract_imm(b, words[byte / 4], 8 * (byte % 4), count); }
    nir_def *dot(nir_def *x, nir_def *y) const { return nir_fdot3(b, x, y); }
    nir_def *bit(nir_def *condition, uint32_t value) const { return nir_bcsel(b, condition, nir_imm_int(b, value), nir_imm_int(b, 0)); }

    nir_def *meetsBox(nir_def *low, nir_def *high, nir_def **entry) const {
        nir_def *inverse = nir_frcp(b, direction);
        nir_def *x = nir_fmul(b, nir_fsub(b, low, origin), inverse), *y = nir_fmul(b, nir_fsub(b, high, origin), inverse);
        nir_def *in = nir_fmin(b, x, y), *out = nir_fmax(b, x, y);
        *entry = nir_fmax(b, least, nir_fmax(b, nir_channel(b, in, 0), nir_fmax(b, nir_channel(b, in, 1), nir_channel(b, in, 2))));
        nir_def *exit = nir_fmin(b, most, nir_fmin(b, nir_channel(b, out, 0), nir_fmin(b, nir_channel(b, out, 1), nir_channel(b, out, 2))));
        return nir_fge(b, exit, *entry);
    }

    // The children it meets, nearest first: the last bits say where the first one's number is, and each lies three bits below the one before.
    nir_def *inner() const {
        nir_def *base[3], *scale[3], *met[8], *entry[8], *count = nir_imm_int(b, 0), *children = count;
        for (unsigned axis = 0; axis < 3; ++axis) {
            base[axis] = nir_ishl_imm(b, bits(4 + 2 * axis, 16), 16);
            scale[axis] = nir_fmul_imm(b, nir_ishl_imm(b, bits(58 + axis, 8), 23), 1.0 / 128);
        }
        for (unsigned i = 0; i < 8; ++i) {
            auto corner = [&](unsigned end) {
                nir_def *at[3];
                for (unsigned axis = 0; axis < 3; ++axis) at[axis] = nir_fadd(b, base[axis], nir_fmul(b, nir_u2f32(b, bits(10 + 6 * i + 3 * end + axis, 8)), scale[axis]));
                return nir_vec(b, at, 3);
            };
            met[i] = both(meetsBox(corner(0), corner(1), &entry[i]), nir_ugt_imm(b, bits(61, 8), i));
            count = nir_iadd(b, count, nir_b2i32(b, met[i]));
        }
        for (unsigned i = 0; i < 8; ++i) {
            nir_def *farther = nir_imm_int(b, 0);
            for (unsigned j = 0; j < 8; ++j)
                if (j != i) farther = nir_iadd(b, farther, nir_b2i32(b, both(met[j], j < i ? nir_fge(b, entry[j], entry[i]) : nir_flt(b, entry[i], entry[j]))));
            nir_def *place = nir_iadd_imm(b, nir_imul_imm(b, farther, 3), 8);
            children = nir_ior(b, children, nir_bcsel(b, met[i], nir_ishl(b, nir_imm_int(b, i), place), nir_imm_int(b, 0)));
        }
        children = nir_ior(b, children, nir_iadd_imm(b, nir_imul_imm(b, count, 3), 5));
        return nir_vec5(b, nir_ishl_imm(b, count, 4), words[0], nir_imm_int(b, 0), children, nir_imm_int(b, 0));
    }

    nir_def *leaf() const {
        nir_def *type = words[15], *isInstance = test(type, NodeOfInstances), *isBox = test(type, NodeOfBoxes), *entry;
        nir_def *opaque = without(test(type, NodeNonOpaque));
        opaque = either(both(opaque, without(test(instanceFlags, IsNonOpaque))), test(instanceFlags, IsOpaque));
        opaque = either(both(opaque, without(test(flags, ForcesNonOpaque))), test(flags, ForcesOpaque));
        nir_def *boxMet = meetsBox(floats(1), floats(4), &entry);

        // Moeller and Trumbore's. The front is where the vertices go round clockwise, with x to the right, y up and z away from the eye.
        nir_def *corner = floats(1), *u = nir_fsub(b, floats(4), corner), *v = nir_fsub(b, floats(7), corner), *from = nir_fsub(b, origin, corner);
        nir_def *normal = nir_cross3(b, u, v), *facing = dot(direction, normal), *moment = nir_cross3(b, from, direction);
        nir_def *t = nir_fneg(b, nir_fdiv(b, dot(from, normal), facing)), *x = nir_fneg(b, nir_fdiv(b, dot(v, moment), facing)), *y = nir_fdiv(b, dot(u, moment), facing);
        nir_def *met = both(both(nir_fge_imm(b, x, 0), nir_fge_imm(b, y, 0)), nir_fge(b, nir_imm_float(b, 1), nir_fadd(b, x, y)));
        met = both(met, both(nir_flt(b, least, t), nir_flt(b, t, most)));
        nir_def *front = nir_ixor(b, nir_flt_imm(b, facing, 0), test(instanceFlags, TurnsFaces));
        met = both(met, either(test(instanceFlags, NoFaceCulling), nir_bcsel(b, front, without(test(flags, CullsFront)), without(test(flags, CullsBack)))));

        nir_def *kept = nir_bcsel(b, isBox, without(test(flags, SkipsBoxes)), without(test(flags, SkipsTriangles)));
        kept = both(kept, nir_bcsel(b, opaque, without(test(flags, CullsOpaque)), without(test(flags, CullsNonOpaque))));
        kept = nir_bcsel(b, isInstance, nir_ine_imm(b, nir_iand(b, nir_iand_imm(b, nir_ushr_imm(b, words[7], 8), 0xff), nir_iand_imm(b, nir_ushr_imm(b, rayWord, 16), 0xff)), 0), kept);
        nir_def *found = both(kept, nir_bcsel(b, either(isInstance, isBox), boxMet, met));
        nir_def *kind = nir_bcsel(b, isInstance, nir_imm_int(b, AnswerInstance), nir_ior(b, bit(without(opaque), AnswerNonOpaque), nir_bcsel(b, isBox, nir_imm_int(b, AnswerBox), bit(without(front), AnswerBackFace))));
        return nir_vec5(b, nir_ior(b, nir_ior_imm(b, kind, AnswerLeaf), bit(found, 1 << 4)), words[0], t, x, y);
    }
    nir_def *rayWord;
};

}  // namespace

bool intersectInSoftware(nir_builder *b, nir_intrinsic_instr *op, void *) {
    if (op->intrinsic == nir_intrinsic_load_global_offset) {
        b->cursor = nir_before_instr(&op->instr);
        nir_def *address = nir_iadd(b, op->src[0].ssa, nir_u2u64(b, op->src[1].ssa));
        nir_def_replace(&op->def, nir_load_global(b, op->def.num_components, op->def.bit_size, address, .align_mul = 4));
        return true;
    }
    if (op->intrinsic != nir_intrinsic_ray_intersection_ir3) return false;
    b->cursor = nir_before_instr(&op->instr);
    b->fp_math_ctrl = nir_fp_exact;
    nir_def *ray = op->src[2].ssa, *word = op->src[3].ssa;
    Machine m{b, nir_channels(b, ray, 7), nir_channel(b, ray, 3), nir_channels(b, ray, 7 << 4), nir_channel(b, ray, 7), nir_ubitfield_extract_imm(b, word, 4, 12), nir_ushr_imm(b, word, 24)};
    m.rayWord = word;
    nir_def *node = nir_iadd(b, nir_pack_64_2x32(b, op->src[0].ssa), nir_imul_imm(b, nir_u2u64(b, op->src[1].ssa), 64));
    for (unsigned i = 0; i < 4; ++i) {
        nir_def *four = nir_load_global(b, 4, 32, nir_iadd_imm(b, node, 16 * i), .align_mul = 16);
        for (unsigned n = 0; n < 4; ++n) m.words[4 * i + n] = nir_channel(b, four, n);
    }
    nir_def_replace(&op->def, nir_bcsel(b, nir_test_mask(b, m.words[15], NodeIsLeaf), m.leaf(), m.inner()));
    return true;
}
