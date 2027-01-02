// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "simdgroups.h"

#include <functional>
#include <vector>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

namespace compiler {

namespace {

struct Waves {
    nir_builder *b;
    unsigned wave, threads;

    nir_def *lane() const { return nir_load_subgroup_invocation(b); }           // of the wave
    nir_def *member() const { return nir_iand_imm(b, lane(), threads - 1); }    // of the simdgroup
    nir_def *start() const { return nir_iand_imm(b, lane(), ~(threads - 1)); }

    // The members for which it is true, one bit each.
    nir_def *members(nir_def *x) const {
        nir_def *lanes = nir_ballot(b, 4, 32, x);
        nir_def *word = wave > 32 ? nir_vector_extract(b, lanes, nir_ushr_imm(b, lane(), 5)) : nir_channel(b, lanes, 0);
        if (threads == 32) return word;
        return nir_iand_imm(b, nir_ushr(b, word, nir_iand_imm(b, start(), 31)), (1u << threads) - 1);
    }

    // What VALUE makes in each simdgroup while only its threads run. VALUE is given the simdgroup's first lane.
    nir_def *apart(const std::function<nir_def *(unsigned)> &value, unsigned first = 0) const {
        if (first + threads == wave) return value(first);
        nir_if *branch = nir_push_if(b, nir_ult_imm(b, lane(), first + threads));
        nir_def *here = value(first);
        nir_push_else(b, branch);
        nir_def *others = apart(value, first + threads);
        nir_pop_if(b, branch);
        return nir_if_phi(b, here, others);
    }

    nir_def *replacement(nir_intrinsic_instr *i) const {
        nir_def *x = nir_intrinsic_infos[i->intrinsic].num_srcs ? i->src[0].ssa : nullptr;
        // The operation itself, with another operand where it has one.
        auto again = [&](nir_def *operand = nullptr) {
            auto *copy = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &i->instr));
            if (operand) copy->src[1] = nir_src_for_ssa(operand);
            nir_builder_instr_insert(b, &copy->instr);
            return &copy->def;
        };
        switch (i->intrinsic) {
        case nir_intrinsic_load_subgroup_invocation: return member();
        case nir_intrinsic_load_subgroup_size: return nir_imm_int(b, threads);
        case nir_intrinsic_ballot: return nir_pad_vector_imm_int(b, members(x), 0, 4);
        case nir_intrinsic_elect: return nir_ieq(b, nir_find_lsb(b, members(nir_imm_true(b))), member());
        case nir_intrinsic_vote_any: return nir_ine_imm(b, members(x), 0);
        case nir_intrinsic_vote_all: return nir_ieq_imm(b, members(nir_inot(b, x)), 0);
        case nir_intrinsic_read_first_invocation: return apart([&](unsigned) { return again(); });
        case nir_intrinsic_read_invocation: return apart([&](unsigned first) { return again(nir_iadd_imm(b, i->src[1].ssa, first)); });
        case nir_intrinsic_shuffle: return nir_shuffle(b, x, nir_iadd(b, start(), i->src[1].ssa));
        case nir_intrinsic_rotate: {
            nir_def *count = nir_iand_imm(b, i->src[1].ssa, threads - 1), *rest = nir_isub(b, nir_imm_int(b, threads), count);
            return nir_bcsel(b, nir_ult(b, member(), rest), nir_shuffle_down(b, x, count), nir_shuffle_up(b, x, rest));
        }
        case nir_intrinsic_reduce:
            if (!nir_intrinsic_cluster_size(i)) nir_intrinsic_set_cluster_size(i, threads);
            return nullptr;
        case nir_intrinsic_inclusive_scan: case nir_intrinsic_exclusive_scan: return apart([&](unsigned) { return again(); });
        default: return nullptr;                       // among them quads, and shuffles whose other lane is undefined outside the simdgroup
        }
    }
};

}  // namespace

void splitWaves(nir_shader *shader, unsigned wave, unsigned threads) {
    if (wave == threads) return;
    nir_foreach_function_impl(impl, shader) {
        std::vector<nir_intrinsic_instr *> all;
        nir_foreach_block(block, impl)
            nir_foreach_instr(instruction, block)
                if (instruction->type == nir_instr_type_intrinsic) all.push_back(nir_instr_as_intrinsic(instruction));
        nir_builder b = nir_builder_create(impl);
        const Waves waves{&b, wave, threads};
        bool changed = false;
        for (auto *i : all) {
            b.cursor = nir_before_instr(&i->instr);
            nir_def *made = waves.replacement(i);
            if (!made) continue;
            nir_def_replace(&i->def, made);
            changed = true;
        }
        nir_progress(changed, impl, nir_metadata_none);
    }
}

void orderThreads(nir_shader *shader) {
    if (shader->info.derivative_group != DERIVATIVE_GROUP_NONE) return;
    auto knowsItsSimdgroup = [](nir_intrinsic_instr *i) {
        return nir_intrinsic_has_semantic(i, NIR_INTRINSIC_SUBGROUP) || (i->intrinsic == nir_intrinsic_barrier && nir_intrinsic_execution_scope(i) == SCOPE_SUBGROUP);
    };
    nir_foreach_function_impl(impl, shader)
        nir_foreach_block(block, impl)
            nir_foreach_instr(instruction, block)
                if (instruction->type == nir_instr_type_intrinsic && knowsItsSimdgroup(nir_instr_as_intrinsic(instruction)))
                    shader->info.derivative_group = DERIVATIVE_GROUP_LINEAR;
}

}  // namespace compiler
