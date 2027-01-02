// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "machine_code.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <map>
#include <mutex>
#include <optional>
#include <utility>

#include "compiler/nir/nir_deref.h"
#include "tu_descriptor_set.h"
#include "tu_lrz.h"
#include "tu_shader.h"
#include "util/blob.h"
#include "vk_alloc.h"

namespace compiler {

struct CodeGenerator::State {
    struct fd_dev_id id{};
    struct fd_dev_info info{};
    tu_compiler compiler{};
    struct fd_dev_info noSaluInfo{};
    tu_compiler noSaluCompiler{};
};

CodeGenerator::CodeGenerator() : state(std::make_unique<State>()) {
    state->id.chip_id = shader::chipID;
    state->info = fd_dev_info(&state->id);
    tu_compiler_options options{};
    options.no_multi_pos = true;                       // or the most views allowed would be what every draw has
    if (tu_compiler_init(&state->compiler, &state->id, &state->info, &options, state->info.props.max_sets - 1, state->info.props.supports_double_threadsize, shader::ucheTrapBase,
                         vk_default_allocator()) != VK_SUCCESS)
        throw Refusal("The GPU's compiler does not start");
    // Turnip's is Vulkan's limit, and numbers known to be that small are multiplied as 16 bits. Metal and the GPU go on beyond it.
    std::ranges::fill(state->compiler.ir3->nir_options.max_workgroup_count, 0);

    // Single-thread (1,1,1) compute workgroups have zero sibling lanes to share SALU registers with;
    // leaving has_scalar_alu=true forces loop accumulators into the 32-slot r48..r55 file which lacks
    // cat3 mad.f32 and thrashes with mov/xor swaps + (ss) stalls. Keep a dedicated has_scalar_alu=false
    // compiler instance for 1x1x1 compute shaders (immutable after init for thread safety).
    state->noSaluInfo = state->info;
    state->noSaluInfo.props.has_scalar_alu = false;
    if (tu_compiler_init(&state->noSaluCompiler, &state->id, &state->noSaluInfo, &options, state->noSaluInfo.props.max_sets - 1,
                         state->noSaluInfo.props.supports_double_threadsize, shader::ucheTrapBase, vk_default_allocator()) != VK_SUCCESS) {
        tu_compiler_finish(&state->compiler);
        throw Refusal("The GPU's no-SALU compiler does not start");
    }
    std::ranges::fill(state->noSaluCompiler.ir3->nir_options.max_workgroup_count, 0);
}

CodeGenerator::~CodeGenerator() {
    tu_compiler_finish(&state->noSaluCompiler);
    tu_compiler_finish(&state->compiler);
}

const nir_shader_compiler_options *CodeGenerator::options() const { return ir3_get_compiler_options(state->compiler.ir3); }

namespace {

// Slots of the argument record lead to descriptors that exist whether or not the code that uses them runs.
bool fromRecord(nir_def *slot) {
    auto scalar = nir_scalar_resolved(slot, 0);
    while (nir_scalar_is_alu(scalar)) {
        const nir_op op = nir_scalar_alu_op(scalar);
        if (op == nir_op_u2u32 || op == nir_op_u2u64 || op == nir_op_iadd) {
            scalar = nir_scalar_chase_alu_src(scalar, 0);
            continue;
        }
        if (op == nir_op_unpack_64_2x32_split_x) {
            const auto inner = nir_scalar_chase_alu_src(scalar, 0);
            if (nir_scalar_is_alu(inner) &&
                (nir_scalar_alu_op(inner) == nir_op_pack_64_2x32_split || nir_scalar_alu_op(inner) == nir_op_u2u64)) {
                scalar = nir_scalar_chase_alu_src(inner, 0);
                continue;
            }
        }
        break;
    }
    return nir_scalar_is_intrinsic(scalar) && nir_scalar_intrinsic_op(scalar) == nir_intrinsic_load_deref &&
           (nir_intrinsic_access(nir_instr_as_intrinsic(nir_def_instr(scalar.def))) & ACCESS_CAN_SPECULATE);
}

struct DescriptorContext {
    const shader::CompiledStage *stage = nullptr;
    bool isFragment = false;
    uint8_t usedDirectTextures = 0;
    uint8_t usedDirectSamplers = 0;
};

std::optional<uint32_t> pushConstWordOffset(nir_scalar s) {
    if (!nir_scalar_is_intrinsic(s)) return std::nullopt;
    auto *intr = nir_instr_as_intrinsic(nir_def_instr(s.def));
    if (intr->intrinsic != nir_intrinsic_load_push_constant || intr->def.bit_size != 32) return std::nullopt;
    if (!nir_src_is_const(intr->src[0])) return std::nullopt;
    const uint64_t byteOffset = uint64_t(nir_intrinsic_base(intr)) + nir_src_as_uint(intr->src[0]) + uint64_t(s.comp) * 4;
    if (byteOffset > UINT32_MAX) return std::nullopt;
    return uint32_t(byteOffset);
}

std::optional<uint32_t> pushConstAddressOffset(nir_def *addr) {
    if (!addr || addr->bit_size != 64 || addr->num_components != 1) return std::nullopt;
    const nir_scalar s = nir_scalar_resolved(addr, 0);
    if (nir_scalar_is_intrinsic(s)) {
        auto *intr = nir_instr_as_intrinsic(nir_def_instr(s.def));
        if (intr->intrinsic != nir_intrinsic_load_push_constant || intr->def.bit_size != 64) return std::nullopt;
        if (!nir_src_is_const(intr->src[0])) return std::nullopt;
        const uint64_t byteOffset = uint64_t(nir_intrinsic_base(intr)) + nir_src_as_uint(intr->src[0]) + uint64_t(s.comp) * 8;
        if (byteOffset > UINT32_MAX) return std::nullopt;
        return uint32_t(byteOffset);
    }
    if (!nir_scalar_is_alu(s)) return std::nullopt;
    auto *alu = nir_instr_as_alu(nir_def_instr(s.def));
    if (alu->op == nir_op_pack_64_2x32) {
        nir_def *src = alu->src[0].src.ssa;
        const auto lo = pushConstWordOffset(nir_scalar_resolved(src, alu->src[0].swizzle[0]));
        const auto hi = pushConstWordOffset(nir_scalar_resolved(src, alu->src[0].swizzle[1]));
        if (lo && hi && *hi == *lo + 4) return *lo;
        return std::nullopt;
    }
    if (alu->op == nir_op_pack_64_2x32_split) {
        const auto lo = pushConstWordOffset(nir_scalar_chase_alu_src(s, 0));
        const auto hi = pushConstWordOffset(nir_scalar_chase_alu_src(s, 1));
        if (lo && hi && *hi == *lo + 4) return *lo;
        return std::nullopt;
    }
    return std::nullopt;
}

// Verifies that ADDR traces directly back to recordAddress(shader::Stage::Fragment) (push constant at offset 8).
bool isFragmentRecordAddress(nir_def *addr) {
    const auto off = pushConstAddressOffset(addr);
    return off && *off == shader::recordAddressOffset(shader::Stage::Fragment);
}

bool isStageRecordPushOffset(uint32_t off) {
    return off == shader::recordAddressOffset(shader::Stage::Vertex) ||
           off == shader::recordAddressOffset(shader::Stage::Fragment) ||
           off == shader::bufferTableOffset(shader::Stage::Fragment) ||
           off == shader::bufferTableOffset(shader::Stage::Vertex);
}

struct StageBufferKey {
    uint32_t pushOffset = 0;
    uint32_t recordOffset = 0;
    bool isDirectRecord = false;
    auto operator<=>(const StageBufferKey &) const = default;
};

// If WORD loads a single 32-bit word from a stage argument record or buffer table with
// ACCESS_NON_WRITEABLE | ACCESS_CAN_SPECULATE, return (pushOffset, recordByteOffset).
std::optional<std::pair<uint32_t, uint32_t>> stageRecordWordLoad(nir_scalar s) {
    if (!nir_scalar_is_intrinsic(s)) return std::nullopt;
    auto *load = nir_instr_as_intrinsic(nir_def_instr(s.def));
    if (load->intrinsic != nir_intrinsic_load_deref || load->def.bit_size != 32) return std::nullopt;
    const auto acc = nir_intrinsic_access(load);
    if ((acc & (ACCESS_NON_WRITEABLE | ACCESS_CAN_SPECULATE)) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_SPECULATE))
        return std::nullopt;
    nir_deref_instr *deref = nir_src_as_deref(load->src[0]);
    if (!deref || deref->deref_type != nir_deref_type_array || !nir_src_is_const(deref->arr.index)) return std::nullopt;
    const uint32_t stride = nir_deref_instr_array_stride(deref);
    if (stride != 4 && stride != 8) return std::nullopt;
    nir_deref_instr *parent = nir_deref_instr_parent(deref);
    if (!parent || parent->deref_type != nir_deref_type_cast || !nir_deref_mode_is(parent, nir_var_mem_global))
        return std::nullopt;
    const auto pushOff = pushConstAddressOffset(parent->parent.ssa);
    if (!pushOff || !isStageRecordPushOffset(*pushOff)) return std::nullopt;
    const int64_t idx = nir_src_as_int(deref->arr.index);
    if (idx < 0 || uint64_t(idx) > (UINT32_MAX - uint64_t(s.comp) * 4) / stride) return std::nullopt;
    const uint32_t recOff = uint32_t(uint64_t(idx) * stride + uint64_t(s.comp) * 4);
    return std::pair{*pushOff, recOff};
}

// Verifies that ADDR traces directly to either a stage argument record/table push constant or a
// speculatable 64-bit buffer base address loaded directly from that record/table (never through
// double indirection, select, phi, or device memory).
std::optional<StageBufferKey> traceStageBufferBase(nir_def *addr) {
    if (!addr || addr->bit_size != 64 || addr->num_components != 1) return std::nullopt;
    if (const auto pushOff = pushConstAddressOffset(addr); pushOff && isStageRecordPushOffset(*pushOff))
        return StageBufferKey{.pushOffset = *pushOff, .recordOffset = 0, .isDirectRecord = true};

    const nir_scalar s = nir_scalar_resolved(addr, 0);
    if (nir_scalar_is_intrinsic(s)) {
        auto *load = nir_instr_as_intrinsic(nir_def_instr(s.def));
        if (load->intrinsic != nir_intrinsic_load_deref || load->def.bit_size != 64) return std::nullopt;
        const auto acc = nir_intrinsic_access(load);
        if ((acc & (ACCESS_NON_WRITEABLE | ACCESS_CAN_SPECULATE)) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_SPECULATE))
            return std::nullopt;
        nir_deref_instr *deref = nir_src_as_deref(load->src[0]);
        if (!deref || deref->deref_type != nir_deref_type_array || !nir_src_is_const(deref->arr.index)) return std::nullopt;
        const uint32_t stride = nir_deref_instr_array_stride(deref);
        if (stride != 4 && stride != 8 && stride != shader::bufferTableStride) return std::nullopt;
        nir_deref_instr *parent = nir_deref_instr_parent(deref);
        if (!parent || parent->deref_type != nir_deref_type_cast || !nir_deref_mode_is(parent, nir_var_mem_global))
            return std::nullopt;
        const auto pushOff = pushConstAddressOffset(parent->parent.ssa);
        if (!pushOff || !isStageRecordPushOffset(*pushOff)) return std::nullopt;
        const int64_t idx = nir_src_as_int(deref->arr.index);
        if (idx < 0 || uint64_t(idx) > (UINT32_MAX - uint64_t(s.comp) * 8) / stride) return std::nullopt;
        return StageBufferKey{.pushOffset = *pushOff,
                              .recordOffset = uint32_t(uint64_t(idx) * stride + uint64_t(s.comp) * 8),
                              .isDirectRecord = false};
    }
    if (!nir_scalar_is_alu(s)) return std::nullopt;
    auto *alu = nir_instr_as_alu(nir_def_instr(s.def));
    std::optional<std::pair<uint32_t, uint32_t>> lo, hi;
    if (alu->op == nir_op_pack_64_2x32) {
        nir_def *src = alu->src[0].src.ssa;
        lo = stageRecordWordLoad(nir_scalar_resolved(src, alu->src[0].swizzle[0]));
        hi = stageRecordWordLoad(nir_scalar_resolved(src, alu->src[0].swizzle[1]));
    } else if (alu->op == nir_op_pack_64_2x32_split) {
        lo = stageRecordWordLoad(nir_scalar_chase_alu_src(s, 0));
        hi = stageRecordWordLoad(nir_scalar_chase_alu_src(s, 1));
    }
    if (lo && hi && lo->first == hi->first && hi->second == lo->second + 4)
        return StageBufferKey{.pushOffset = lo->first, .recordOffset = lo->second, .isDirectRecord = false};
    return std::nullopt;
}

bool checkedAddSigned(int64_t a, int64_t b, int64_t &out) {
    return !__builtin_add_overflow(a, b, &out);
}

bool checkedMulSigned(int64_t a, int64_t b, int64_t &out) {
    return !__builtin_mul_overflow(a, b, &out);
}

std::optional<int64_t> aluSrcConstInt(const nir_alu_src &s) {
    if (!s.src.ssa || s.swizzle[0] >= s.src.ssa->num_components) return std::nullopt;
    const nir_scalar sc = nir_scalar_resolved(s.src.ssa, s.swizzle[0]);
    if (!nir_scalar_is_const(sc)) return std::nullopt;
    return nir_scalar_as_int(sc);
}

std::optional<uint64_t> aluSrcConstUint(const nir_alu_src &s) {
    if (!s.src.ssa || s.swizzle[0] >= s.src.ssa->num_components) return std::nullopt;
    const nir_scalar sc = nir_scalar_resolved(s.src.ssa, s.swizzle[0]);
    if (!nir_scalar_is_const(sc)) return std::nullopt;
    return nir_scalar_as_uint(sc);
}

// Traces a constant-offset global load back to a safe stage constant buffer base and returns
// its canonical StageBufferKey, non-negative byte offset, and access byte width.
bool traceGlobalConstAccess(nir_intrinsic_instr *intr, StageBufferKey &outKey, uint64_t &outOffset, uint64_t &outBytes) {
    nir_def *baseAddr = nullptr;
    int64_t off = 0;

    if (intr->intrinsic == nir_intrinsic_load_deref) {
        nir_deref_instr *d = nir_src_as_deref(intr->src[0]);
        if (!d || !nir_deref_mode_is(d, nir_var_mem_global)) return false;
        for (unsigned depth = 0; d && depth < 32; ++depth) {
            if (d->deref_type == nir_deref_type_struct) {
                nir_deref_instr *parent = nir_deref_instr_parent(d);
                if (!parent) return false;
                const int fieldOff = glsl_get_struct_field_offset(parent->type, d->strct.index);
                if (fieldOff < 0 || !checkedAddSigned(off, int64_t(fieldOff), off)) return false;
                d = parent;
            } else if (d->deref_type == nir_deref_type_array || d->deref_type == nir_deref_type_ptr_as_array) {
                if (!nir_src_is_const(d->arr.index)) return false;
                const uint32_t stride = nir_deref_instr_array_stride(d);
                int64_t delta = 0;
                if (!checkedMulSigned(nir_src_as_int(d->arr.index), int64_t(stride), delta)) return false;
                if (!checkedAddSigned(off, delta, off)) return false;
                d = nir_deref_instr_parent(d);
            } else if (d->deref_type == nir_deref_type_cast) {
                if (nir_def_instr(d->parent.ssa)->type == nir_instr_type_deref) {
                    d = nir_def_as_deref(d->parent.ssa);
                } else {
                    baseAddr = d->parent.ssa;
                    break;
                }
            } else {
                return false;
            }
        }
    } else if (intr->intrinsic == nir_intrinsic_load_global) {
        baseAddr = intr->src[0].ssa;
    } else if (intr->intrinsic == nir_intrinsic_load_global_offset) {
        if (!nir_src_is_const(intr->src[1])) return false;
        baseAddr = intr->src[0].ssa;
        if (!checkedAddSigned(nir_src_as_int(intr->src[1]), int64_t(nir_intrinsic_base(intr)), off)) return false;
    } else {
        return false;
    }

    if (!baseAddr || baseAddr->bit_size != 64 || baseAddr->num_components != 1) return false;

    for (unsigned depth = 0; depth < 8; ++depth) {
        if (nir_def_instr(baseAddr)->type != nir_instr_type_alu) break;
        auto *alu = nir_def_as_alu(baseAddr);
        if (alu->op != nir_op_iadd) break;
        int constIdx = -1;
        int64_t k = 0;
        if (const auto v = aluSrcConstInt(alu->src[1])) {
            constIdx = 1;
            k = *v;
        } else if (const auto v = aluSrcConstInt(alu->src[0])) {
            constIdx = 0;
            k = *v;
        } else {
            break;
        }
        if (!checkedAddSigned(off, k, off)) return false;
        baseAddr = alu->src[1 - constIdx].src.ssa;
        if (!baseAddr || baseAddr->bit_size != 64 || baseAddr->num_components != 1) return false;
    }

    if (off < 0) return false;
    const uint64_t bytes = uint64_t(intr->def.num_components) * std::max<uint64_t>(1u, intr->def.bit_size / 8u);
    if (uint64_t(off) > UINT64_MAX - bytes) return false;

    const auto key = traceStageBufferBase(baseAddr);
    if (!key) return false;
    outKey = *key;
    outOffset = uint64_t(off);
    outBytes = bytes;
    return true;
}

bool isBlockTerminatingIntrinsic(nir_intrinsic_op op) {
    switch (op) {
    case nir_intrinsic_demote:
    case nir_intrinsic_demote_if:
    case nir_intrinsic_demote_samples:
    case nir_intrinsic_terminate:
    case nir_intrinsic_terminate_if:
        return true;
    default:
        return false;
    }
}

bool isConstGlobalLoadCandidate(const nir_intrinsic_instr *intr) {
    if (intr->intrinsic != nir_intrinsic_load_deref &&
        intr->intrinsic != nir_intrinsic_load_global &&
        intr->intrinsic != nir_intrinsic_load_global_offset)
        return false;
    const auto acc = nir_intrinsic_access(intr);
    if ((acc & (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER)) != (ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER))
        return false;
    if (acc & ACCESS_VOLATILE) return false;
    return true;
}

bool preambleConstOptEnabled() {
    const char *env = std::getenv("TURNIP_METAL_PREAMBLE_CONST");
    return !(env && env[0] == '0' && env[1] == '\0');
}

bool prefetchTxl0Enabled() {
    const char *env = std::getenv("TURNIP_METAL_PREFETCH_TXL0");
    return !(env && env[0] == '0' && env[1] == '\0');
}

bool isDisjointBitwiseOr(nir_def *dyn32, uint32_t k) {
    if (!dyn32 || dyn32->bit_size != 32 || dyn32->num_components != 1) return false;
    if (nir_def_instr(dyn32)->type != nir_instr_type_alu) return false;
    auto *dalu = nir_def_as_alu(dyn32);
    if (dalu->op == nir_op_ishl) {
        if (const auto shVal = aluSrcConstUint(dalu->src[1])) {
            const uint32_t sh = uint32_t(*shVal) & 31u;
            return sh > 0u && sh < 32u && k < (1u << sh);
        }
    }
    if (dalu->op == nir_op_iand) {
        for (int s = 0; s < 2; ++s) {
            if (const auto maskVal = aluSrcConstUint(dalu->src[s])) {
                const uint32_t mask = uint32_t(*maskVal);
                if ((mask & k) == 0u) return true;
            }
        }
    }
    return false;
}

bool isNonWrappingAdd32(const nir_alu_instr *ialu, nir_def *dyn32, uint32_t k, bool isSignedExt) {
    if (isSignedExt ? ialu->no_signed_wrap : ialu->no_unsigned_wrap) return true;
    if (!dyn32 || dyn32->bit_size != 32 || dyn32->num_components != 1) return false;
    if (nir_def_instr(dyn32)->type != nir_instr_type_alu) return false;
    auto *dalu = nir_def_as_alu(dyn32);
    if (dalu->op == nir_op_ishl) {
        if (const auto shVal = aluSrcConstUint(dalu->src[1])) {
            const uint32_t sh = uint32_t(*shVal) & 31u;
            // Adding k < 2^sh to a multiple of 2^sh cannot carry into bit sh or bit 31.
            return sh > 0u && sh < 32u && k < (1u << sh);
        }
    }
    if (dalu->op == nir_op_iand) {
        for (int s = 0; s < 2; ++s) {
            if (const auto maskVal = aluSrcConstUint(dalu->src[s])) {
                const uint32_t mask = uint32_t(*maskVal);
                if (!isSignedExt && mask <= UINT32_MAX - k) return true;
                if (isSignedExt && (mask & 0x80000000u) == 0u && mask <= uint32_t(INT32_MAX) - k) return true;
            }
        }
    }
    return false;
}

bool extractPeelableOff32(nir_def *extDef, nir_op &outExtOp, nir_def *&outDyn32, uint64_t &outK) {
    if (!extDef || extDef->bit_size != 64 || extDef->num_components != 1) return false;
    nir_instr *ei = nir_def_instr(extDef);
    if (!ei || ei->type != nir_instr_type_alu) return false;
    nir_alu_instr *ealu = nir_instr_as_alu(ei);
    if (ealu->op != nir_op_i2i64 && ealu->op != nir_op_u2u64) return false;
    nir_def *in32 = ealu->src[0].src.ssa;
    if (!in32 || in32->bit_size != 32 || in32->num_components != 1) return false;
    nir_instr *ii = nir_def_instr(in32);
    if (!ii || ii->type != nir_instr_type_alu) return false;
    nir_alu_instr *ialu = nir_instr_as_alu(ii);
    if (ialu->op != nir_op_iadd && ialu->op != nir_op_ior) return false;

    int constIdx = -1;
    uint32_t k = 0;
    for (int s = 0; s < 2; ++s) {
        if (const auto val = aluSrcConstUint(ialu->src[s])) {
            const uint32_t v = uint32_t(*val);
            if (v > 0u && v <= 65536u) {
                constIdx = s;
                k = v;
                break;
            }
        }
    }
    if (constIdx < 0) return false;
    nir_def *dyn = ialu->src[1 - constIdx].src.ssa;
    if (!dyn || dyn->bit_size != 32 || dyn->num_components != 1) return false;

    if (ialu->op == nir_op_ior) {
        if (!isDisjointBitwiseOr(dyn, k)) return false;
    } else {
        if (!isNonWrappingAdd32(ialu, dyn, k, ealu->op == nir_op_i2i64)) return false;
    }

    outExtOp = ealu->op;
    outDyn32 = dyn;
    outK = uint64_t(k);
    return true;
}

bool extractDisjointOr32(nir_def *def32, nir_def *&outDyn32, uint32_t &outK) {
    if (!def32 || def32->bit_size != 32 || def32->num_components != 1) return false;
    nir_instr *ii = nir_def_instr(def32);
    if (!ii || ii->type != nir_instr_type_alu) return false;
    nir_alu_instr *ialu = nir_instr_as_alu(ii);
    if (ialu->op != nir_op_ior) return false;
    for (int s = 0; s < 2; ++s) {
        const auto val = aluSrcConstUint(ialu->src[s]);
        if (!val) continue;
        const uint32_t k = uint32_t(*val);
        if (k == 0u || k > 65536u) continue;
        nir_def *dyn = ialu->src[1 - s].src.ssa;
        if (isDisjointBitwiseOr(dyn, k)) {
            outDyn32 = dyn;
            outK = k;
            return true;
        }
    }
    return false;
}

bool peelGlobalAdd64Src(nir_builder *b, nir_src *addrSrc) {
    nir_def *addr = addrSrc->ssa;
    if (!addr || addr->bit_size != 64 || addr->num_components != 1) return false;
    nir_instr *ai = nir_def_instr(addr);
    if (!ai || ai->type != nir_instr_type_alu) return false;
    nir_alu_instr *aalu = nir_instr_as_alu(ai);
    if (aalu->op != nir_op_iadd) return false;

    nir_op extOp = nir_op_i2i64;
    nir_def *dyn32 = nullptr;
    nir_def *base64 = nullptr;
    uint64_t k = 0;
    if (extractPeelableOff32(aalu->src[1].src.ssa, extOp, dyn32, k)) {
        base64 = aalu->src[0].src.ssa;
    } else if (extractPeelableOff32(aalu->src[0].src.ssa, extOp, dyn32, k)) {
        base64 = aalu->src[1].src.ssa;
    } else {
        return false;
    }
    if (!base64 || base64->bit_size != 64 || base64->num_components != 1) return false;

    nir_def *ext = (extOp == nir_op_i2i64) ? nir_i2i64(b, dyn32) : nir_u2u64(b, dyn32);
    nir_def *newBase = nir_iadd(b, base64, ext);
    nir_def *newAddr = nir_iadd_imm(b, newBase, k);
    nir_src_rewrite(addrSrc, newAddr);
    return true;
}

bool isConstZeroFloat(nir_def *def) {
    if (!def || def->num_components != 1) return false;
    nir_scalar s = nir_scalar_resolved(def, 0);
    for (unsigned depth = 0; depth < 4 && nir_scalar_is_alu(s); ++depth) {
        const nir_op op = nir_scalar_alu_op(s);
        if (op == nir_op_f2f32 || op == nir_op_f2f16 || op == nir_op_f2f16_rtne ||
            op == nir_op_f2f16_rtz || op == nir_op_f2fmp || op == nir_op_mov) {
            s = nir_scalar_chase_alu_src(s, 0);
            continue;
        }
        break;
    }
    return nir_scalar_is_const(s) && nir_scalar_as_float(s) == 0.0;
}

bool isSingleLevelEquivalentSampler(const shader::SamplerState &s) {
    // Only rewrite txl(lod=0) -> tex when implicit LOD produces bit-identical filtering to level 0:
    // min/mag filters must match (so maxLod=0.25f minification selects the exact same filter),
    // anisotropy must be off, no shadow compare, and mip level must be clamped strictly to level 0.
    if (s.minFilter != s.magFilter || s.minFilter > VK_FILTER_LINEAR) return false;
    if (s.maxAnisotropy > 1) return false;
    if (s.compareOp != VK_COMPARE_OP_NEVER) return false;
    if (!s.mipmapped) return true;
    if (s.lodMin <= 0.0f && s.lodMax <= 0.0f) return true;
    return s.mipmapMode == VK_SAMPLER_MIPMAP_MODE_NEAREST && s.lodMin <= 0.0f && s.lodMax <= 0.25f;
}

struct VaryingComp {
    const nir_variable *var = nullptr;
    unsigned base = 0;
    unsigned comp = 0;
    bool isLowered = false;
    nir_intrinsic_op baryOp = nir_intrinsic_load_barycentric_pixel;
    unsigned interpMode = INTERP_MODE_SMOOTH;
};

std::optional<VaryingComp> resolvePrefetchVaryingComp(nir_scalar s) {
    for (unsigned depth = 0; depth < 4 && nir_scalar_is_alu(s); ++depth) {
        const nir_op op = nir_scalar_alu_op(s);
        if (op == nir_op_f2f32 || op == nir_op_f2fmp || op == nir_op_mov) {
            s = nir_scalar_chase_alu_src(s, 0);
            continue;
        }
        break;
    }
    if (!nir_scalar_is_intrinsic(s)) return std::nullopt;
    auto *intr = nir_instr_as_intrinsic(nir_def_instr(s.def));
    if (intr->intrinsic == nir_intrinsic_load_deref) {
        nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
        if (!deref || deref->deref_type != nir_deref_type_var || !nir_deref_mode_is(deref, nir_var_shader_in))
            return std::nullopt;
        const nir_variable *var = deref->var;
        if (!var || var->data.per_vertex || var->data.patch) return std::nullopt;
        const unsigned mode = var->data.interpolation;
        if (mode != INTERP_MODE_NONE && mode != INTERP_MODE_SMOOTH && mode != INTERP_MODE_NOPERSPECTIVE)
            return std::nullopt;
        return VaryingComp{.var = var, .comp = s.comp, .isLowered = false, .interpMode = mode};
    }
    if (intr->intrinsic == nir_intrinsic_load_interpolated_input) {
        if (!nir_src_is_intrinsic(intr->src[0]) || !nir_src_is_const(intr->src[1])) return std::nullopt;
        auto *interp = nir_def_as_intrinsic(intr->src[0].ssa);
        if (interp->intrinsic != nir_intrinsic_load_barycentric_pixel &&
            interp->intrinsic != nir_intrinsic_load_barycentric_sample &&
            interp->intrinsic != nir_intrinsic_load_barycentric_centroid)
            return std::nullopt;
        const unsigned mode = nir_intrinsic_interp_mode(interp);
        if (mode != INTERP_MODE_NONE && mode != INTERP_MODE_SMOOTH && mode != INTERP_MODE_NOPERSPECTIVE)
            return std::nullopt;
        const unsigned base = uint32_t(nir_src_as_uint(intr->src[1])) + nir_intrinsic_base(intr);
        const unsigned comp = nir_intrinsic_component(intr) + s.comp;
        return VaryingComp{.base = base, .comp = comp, .isLowered = true,
                           .baryOp = interp->intrinsic, .interpMode = mode};
    }
    return std::nullopt;
}

bool isPrefetchableCoord2D(nir_def *coord) {
    if (!coord || coord->num_components != 2) return false;
    const auto c0 = resolvePrefetchVaryingComp(nir_scalar_resolved(coord, 0));
    const auto c1 = resolvePrefetchVaryingComp(nir_scalar_resolved(coord, 1));
    if (!c0 || !c1 || c0->isLowered != c1->isLowered) return false;
    if (!c0->isLowered)
        return c0->var == c1->var && c1->comp == c0->comp + 1;
    return c0->baryOp == c1->baryOp && c0->interpMode == c1->interpMode &&
           (4 * c0->base + c0->comp) + 1 == (4 * c1->base + c1->comp);
}

std::optional<uint32_t> directSet2HandleIndex(nir_def *def) {
    if (!def || nir_def_instr(def)->type != nir_instr_type_intrinsic) return std::nullopt;
    auto *intr = nir_def_as_intrinsic(def);
    if (intr->intrinsic != nir_intrinsic_bindless_resource_ir3) return std::nullopt;
    if (nir_intrinsic_desc_set(intr) != shader::directPrefetchSet) return std::nullopt;
    if (!nir_src_is_const(intr->src[0])) return std::nullopt;
    const uint64_t idx = nir_src_as_uint(intr->src[0]);
    if (idx >= shader::directDescriptorCount) return std::nullopt;
    return uint32_t(idx);
}

// If SLOT is a constant-offset load from the fragment argument record for a direct fragment texture/sampler slot,
// return its direct descriptor Set 2 index (< shader::directDescriptorCount).
std::optional<uint32_t> directSlot(const DescriptorContext &ctx, nir_def *slot, bool isTexture) {
    if (!ctx.isFragment || !ctx.stage) return std::nullopt;
    const auto &stage = *ctx.stage;
    if (!(isTexture ? stage.directTextures : stage.directSamplers)) return std::nullopt;
    auto scalar = nir_scalar_resolved(slot, 0);
    while (nir_scalar_is_alu(scalar)) {
        const nir_op op = nir_scalar_alu_op(scalar);
        if (op == nir_op_u2u32 || op == nir_op_u2u64) {
            scalar = nir_scalar_chase_alu_src(scalar, 0);
            continue;
        }
        if (op == nir_op_unpack_64_2x32_split_x) {
            const auto inner = nir_scalar_chase_alu_src(scalar, 0);
            if (nir_scalar_is_alu(inner) &&
                (nir_scalar_alu_op(inner) == nir_op_pack_64_2x32_split || nir_scalar_alu_op(inner) == nir_op_u2u64)) {
                scalar = nir_scalar_chase_alu_src(inner, 0);
                continue;
            }
            break;
        }
        if (op == nir_op_iadd) {
            const auto s1 = nir_scalar_chase_alu_src(scalar, 1);
            if (nir_scalar_is_const(s1) && nir_scalar_as_uint(s1) == 0) {
                scalar = nir_scalar_chase_alu_src(scalar, 0);
                continue;
            }
        }
        break;
    }
    if (!nir_scalar_is_intrinsic(scalar) || nir_scalar_intrinsic_op(scalar) != nir_intrinsic_load_deref) return std::nullopt;
    auto *load = nir_instr_as_intrinsic(nir_def_instr(scalar.def));
    if (!(nir_intrinsic_access(load) & ACCESS_CAN_SPECULATE)) return std::nullopt;
    nir_deref_instr *deref = nir_src_as_deref(load->src[0]);
    if (!deref || deref->deref_type != nir_deref_type_array || !nir_src_is_const(deref->arr.index)) return std::nullopt;
    if (nir_deref_instr_array_stride(deref) != 4) return std::nullopt;
    nir_deref_instr *parent = nir_deref_instr_parent(deref);
    if (!parent || parent->deref_type != nir_deref_type_cast || !nir_deref_mode_is(parent, nir_var_mem_global)) return std::nullopt;
    if (!isFragmentRecordAddress(parent->parent.ssa)) return std::nullopt;
    const uint64_t index = nir_src_as_uint(deref->arr.index);
    if (index > UINT32_MAX / 4) return std::nullopt;
    const uint32_t offset = uint32_t(index * 4);
    if (isTexture) {
        for (unsigned i = 0; i < shader::directTextureCount; ++i)
            if ((stage.directTextures >> i & 1) && stage.arguments.textureOffset(i) == offset) return i;
        return std::nullopt;
    }
    for (unsigned i = 0; i < shader::directSamplerCount; ++i)
        if ((stage.directSamplers >> i & 1) && stage.arguments.samplerOffset(i) == offset) return shader::directSamplerBase + i;
    for (unsigned i = 0; i < shader::directConstSamplerCount; ++i)
        if ((stage.directSamplers >> (4 + i) & 1) && stage.arguments.samplerOffset(16 + i) == offset)
            return shader::directConstSamplerBase + i;
    return std::nullopt;
}

nir_def *descriptor(nir_builder *b, nir_def *slot) {
    return nir_bindless_resource_ir3(b, 32, slot, .desc_set = 0, .access = fromRecord(slot) ? ACCESS_CAN_SPECULATE : gl_access_qualifier(0));
}

bool useDescriptors(nir_builder *b, nir_instr *instruction, void *data) {
    auto *ctx = static_cast<DescriptorContext *>(data);
    b->cursor = nir_before_instr(instruction);
    if (instruction->type == nir_instr_type_tex) {
        auto *tex = nir_instr_as_tex(instruction);
        int texSrc = -1, sampSrc = -1;
        for (unsigned i = 0; i < tex->num_srcs; ++i) {
            if (tex->src[i].src_type == nir_tex_src_texture_heap_offset) texSrc = int(i);
            else if (tex->src[i].src_type == nir_tex_src_sampler_heap_offset) sampSrc = int(i);
        }
        // Only promote to direct Set 2 when both texture and sampler are constant-offset fragment record loads
        // so both share desc_set = shader::directPrefetchSet (2) with zero collision with Set 1 attachments.
        if (texSrc >= 0 && sampSrc >= 0 && ctx) {
            const auto dTex = directSlot(*ctx, tex->src[texSrc].src.ssa, true);
            const auto dSamp = directSlot(*ctx, tex->src[sampSrc].src.ssa, false);
            if (dTex && dSamp) {
                nir_src_rewrite(&tex->src[texSrc].src,
                                nir_bindless_resource_ir3(b, 32, nir_imm_int(b, int(*dTex)),
                                                          .desc_set = shader::directPrefetchSet, .access = ACCESS_CAN_SPECULATE));
                tex->src[texSrc].src_type = nir_tex_src_texture_handle;
                nir_src_rewrite(&tex->src[sampSrc].src,
                                nir_bindless_resource_ir3(b, 32, nir_imm_int(b, int(*dSamp)),
                                                          .desc_set = shader::directPrefetchSet, .access = ACCESS_CAN_SPECULATE));
                tex->src[sampSrc].src_type = nir_tex_src_sampler_handle;
                // Direct Set 2 indices are compile-time constants (uniform across all lanes); clear non_uniform
                // so ir3 emits uniform sam / SP_FS_PREFETCH instead of non-uniform texture instructions.
                tex->texture_non_uniform = false;
                tex->sampler_non_uniform = false;
                ctx->usedDirectTextures |= uint8_t(1u << *dTex);
                ctx->usedDirectSamplers |= uint8_t(1u << (*dSamp - shader::directSamplerBase));
                return true;
            }
        }
        bool progress = false;
        for (unsigned i = 0; i < tex->num_srcs; ++i) {
            const auto kind = tex->src[i].src_type;
            if (kind != nir_tex_src_texture_heap_offset && kind != nir_tex_src_sampler_heap_offset) continue;
            nir_src_rewrite(&tex->src[i].src, descriptor(b, tex->src[i].src.ssa));
            tex->src[i].src_type = kind == nir_tex_src_texture_heap_offset ? nir_tex_src_texture_handle : nir_tex_src_sampler_handle;
            progress = true;
        }
        return progress;
    }
    if (instruction->type != nir_instr_type_intrinsic) return false;
    auto *image = nir_instr_as_intrinsic(instruction);
    switch (image->intrinsic) {
    case nir_intrinsic_image_heap_load: case nir_intrinsic_image_heap_sparse_load: case nir_intrinsic_image_heap_store: case nir_intrinsic_image_heap_atomic:
    case nir_intrinsic_image_heap_atomic_swap:
        nir_rewrite_image_intrinsic(image, descriptor(b, image->src[0].ssa), nir_image_intrinsic_type_bindless);
        return true;
    case nir_intrinsic_image_load: case nir_intrinsic_image_store:         // of an attachment
        nir_rewrite_image_intrinsic(image, nir_bindless_resource_ir3(b, 32, image->src[0].ssa, .desc_set = shader::attachmentSet), nir_image_intrinsic_type_bindless);
        return true;
    default: return false;
    }
}

struct Compiled {
    tu_shader *stages[MESA_SHADER_STAGES]{};
    bool failed;

    // Consumes the shaders. THREADS are the most that a threadgroup of variable size may have.
    Compiled(tu_compiler &compiler, nir_shader **shaders, const tu_shader_key *keys, uint32_t pushConstantBytes, unsigned threads) {
        tu_pipeline_layout layout{};
        layout.push_constant_size = pushConstantBytes;
        VkPipelineCreationFeedback feedback[MESA_SHADER_STAGES]{};
        compiler.ir3->max_variable_workgroup_size = threads;
        failed = tu_compile_nir(&compiler, shaders, keys, &layout, nullptr, false, stages, nullptr, feedback) != VK_SUCCESS;
    }
    void free(tu_compiler &compiler) const {
        for (auto *s : stages)
            if (s) tu_shader_free(s, compiler.alloc);
    }
    // The accesses to private memory, for want of registers or not, of a compute function that a smaller threadgroup gives more registers.
    unsigned spills() const { return stages[MESA_SHADER_COMPUTE]->variant->has_barrier ? privateAccesses() : 0; }
    unsigned privateAccesses() const {
        unsigned sum = 0;
        for (auto *s : stages)
            if (s) sum += s->variant->info.ldp_count + s->variant->info.stp_count;
        return sum;
    }
};

bool forceNonUniformDescriptors() {
    static const bool forced = [] {
        const char *env = std::getenv("TURNIP_METAL_FORCE_NONUNIFORM");
        return env && env[0] == '1' && env[1] == '\0';
    }();
    return forced;
}

// Run NIR divergence analysis on structured shaders to clear redundant non_uniform flags on
// provably uniform texture/sampler/image heap offsets before lowering to bindless IR3 handles.
// Rollback with TURNIP_METAL_FORCE_NONUNIFORM=1.
void clearUniformNonUniformFlags(nir_shader *shader) {
    if (forceNonUniformDescriptors()) return;
    bool allStructured = true;
    nir_foreach_function_impl(impl, shader) {
        if (!impl->structured) allStructured = false;
    }
    if (!allStructured) return;

    nir_divergence_analysis(shader);
    nir_foreach_function_impl(impl, shader) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) {
                    auto *tex = nir_instr_as_tex(instr);
                    for (unsigned i = 0; i < tex->num_srcs; ++i) {
                        const auto kind = tex->src[i].src_type;
                        if (kind == nir_tex_src_texture_heap_offset && !tex->src[i].src.ssa->divergent)
                            tex->texture_non_uniform = false;
                        else if (kind == nir_tex_src_sampler_heap_offset && !tex->src[i].src.ssa->divergent)
                            tex->sampler_non_uniform = false;
                    }
                } else if (instr->type == nir_instr_type_intrinsic) {
                    auto *image = nir_instr_as_intrinsic(instr);
                    switch (image->intrinsic) {
                    case nir_intrinsic_image_heap_load:
                    case nir_intrinsic_image_heap_sparse_load:
                    case nir_intrinsic_image_heap_store:
                    case nir_intrinsic_image_heap_atomic:
                    case nir_intrinsic_image_heap_atomic_swap:
                        if (!image->src[0].ssa->divergent) {
                            const auto acc = nir_intrinsic_access(image);
                            nir_intrinsic_set_access(image, gl_access_qualifier(unsigned(acc) & ~unsigned(ACCESS_NON_UNIFORM)));
                        }
                        break;
                    default:
                        break;
                    }
                }
            }
        }
    }
}

bool shflDerivEnabled() {
    const char *env = std::getenv("TURNIP_METAL_SHFL_DERIV");
    return !(env && env[0] == '0' && env[1] == '\0');
}

// Returns true when every consumer of DEF is invariant under flipping its IEEE sign bit
// (e.g. fwidth(x) = fabs(ddx(x)) + fabs(ddy(x)), optionally through f2f16/f2f32).
bool allUsesSignInvariant(nir_def *def, unsigned depth = 0) {
    if (!def || depth > 2 || nir_def_is_unused(def)) return false;
    nir_foreach_use(use, def) {
        nir_instr *user = nir_src_use_instr(use);
        if (user->type != nir_instr_type_alu) return false;
        auto *alu = nir_instr_as_alu(user);
        if (alu->op == nir_op_fabs) continue;
        if ((alu->op == nir_op_f2f16 || alu->op == nir_op_f2f16_rtne || alu->op == nir_op_f2f16_rtz ||
             alu->op == nir_op_f2fmp || alu->op == nir_op_f2f32 || alu->op == nir_op_mov) &&
            allUsesSignInvariant(&alu->def, depth + 1)) {
            continue;
        }
        return false;
    }
    return true;
}

}  // namespace

bool lowerFragmentDerivativesToShflXor(nir_shader *shader, bool hasShfl) {
    if (!hasShfl || !shflDerivEnabled() || !shader || shader->info.stage != MESA_SHADER_FRAGMENT)
        return false;

    unsigned derivCount = 0;
    bool eligible = true;
    nir_foreach_function_impl(impl, shader) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) {
                    const auto *tex = nir_instr_as_tex(instr);
                    if (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
                        tex->op == nir_texop_lod || tex->op == nir_texop_tg4) {
                        eligible = false;
                        break;
                    }
                } else if (instr->type == nir_instr_type_intrinsic) {
                    const auto *intr = nir_instr_as_intrinsic(instr);
                    switch (intr->intrinsic) {
                    case nir_intrinsic_ddx:
                    case nir_intrinsic_ddy:
                    case nir_intrinsic_ddx_coarse:
                    case nir_intrinsic_ddy_coarse:
                    case nir_intrinsic_ddx_fine:
                    case nir_intrinsic_ddy_fine: {
                        const unsigned dstBits = intr->def.bit_size;
                        const unsigned srcBits = intr->src[0].ssa->bit_size;
                        if ((dstBits != 32u && dstBits != 16u) || dstBits != srcBits) {
                            eligible = false;
                            break;
                        }
                        ++derivCount;
                        break;
                    }
                    case nir_intrinsic_demote:
                    case nir_intrinsic_demote_if:
                    case nir_intrinsic_demote_samples:
                    case nir_intrinsic_terminate:
                    case nir_intrinsic_terminate_if:
                    case nir_intrinsic_quad_broadcast:
                    case nir_intrinsic_quad_swap_horizontal:
                    case nir_intrinsic_quad_swap_vertical:
                    case nir_intrinsic_quad_swap_diagonal:
                    case nir_intrinsic_quad_vote_all:
                    case nir_intrinsic_quad_vote_any:
                    case nir_intrinsic_ballot:
                    case nir_intrinsic_ballot_relaxed:
                    case nir_intrinsic_ballot_bit_count_exclusive:
                    case nir_intrinsic_ballot_bit_count_inclusive:
                    case nir_intrinsic_ballot_bit_count_reduce:
                    case nir_intrinsic_inverse_ballot:
                    case nir_intrinsic_elect:
                    case nir_intrinsic_elect_any_ir3:
                    case nir_intrinsic_first_invocation:
                    case nir_intrinsic_last_invocation:
                    case nir_intrinsic_reduce:
                    case nir_intrinsic_reduce_clusters_ir3:
                    case nir_intrinsic_inclusive_scan:
                    case nir_intrinsic_inclusive_scan_clusters_ir3:
                    case nir_intrinsic_exclusive_scan:
                    case nir_intrinsic_exclusive_scan_clusters_ir3:
                    case nir_intrinsic_vote_all:
                    case nir_intrinsic_vote_any:
                    case nir_intrinsic_vote_feq:
                    case nir_intrinsic_vote_ieq:
                    case nir_intrinsic_rotate:
                    case nir_intrinsic_read_invocation:
                    case nir_intrinsic_read_invocation_cond_ir3:
                    case nir_intrinsic_read_first_invocation:
                    case nir_intrinsic_read_getlast_ir3:
                    case nir_intrinsic_shuffle:
                    case nir_intrinsic_shuffle_xor:
                    case nir_intrinsic_shuffle_xor_uniform_ir3:
                    case nir_intrinsic_shuffle_up:
                    case nir_intrinsic_shuffle_up_uniform_ir3:
                    case nir_intrinsic_shuffle_down:
                    case nir_intrinsic_shuffle_down_uniform_ir3:
                        eligible = false;
                        break;
                    default:
                        break;
                    }
                }
            }
            if (!eligible) break;
        }
        if (!eligible) break;
    }
    if (!eligible || derivCount < 2u) return false;

    bool changed = false;
    nir_foreach_function_impl(impl, shader) {
        nir_builder b = nir_builder_create(impl);
        nir_def *lane = nullptr;
        nir_def *signX = nullptr;
        nir_def *signY = nullptr;
        auto getSign = [&](bool isY) -> nir_def * {
            if (!lane) {
                b.cursor = nir_before_impl(impl);
                lane = nir_load_subgroup_invocation(&b);
            }
            if (isY) {
                if (!signY) {
                    b.cursor = nir_after_def(lane);
                    signY = nir_ishl_imm(&b, nir_iand_imm(&b, lane, 2), 30);
                }
                return signY;
            }
            if (!signX) {
                b.cursor = nir_after_def(lane);
                signX = nir_ishl_imm(&b, nir_iand_imm(&b, lane, 1), 31);
            }
            return signX;
        };

        bool implChanged = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr_safe(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                auto *intr = nir_instr_as_intrinsic(instr);
                const bool isX = intr->intrinsic == nir_intrinsic_ddx ||
                                 intr->intrinsic == nir_intrinsic_ddx_coarse ||
                                 intr->intrinsic == nir_intrinsic_ddx_fine;
                const bool isY = intr->intrinsic == nir_intrinsic_ddy ||
                                 intr->intrinsic == nir_intrinsic_ddy_coarse ||
                                 intr->intrinsic == nir_intrinsic_ddy_fine;
                if (!isX && !isY) continue;

                const bool signInvariant = allUsesSignInvariant(&intr->def);
                nir_def *sign = signInvariant ? nullptr : getSign(isY);

                b.cursor = nir_before_instr(instr);
                nir_def *src = intr->src[0].ssa;
                const bool widen16 = src->bit_size == 16u;
                if (widen16) src = nir_f2f32(&b, src);

                const unsigned ncomp = src->num_components;
                nir_def *mask = nir_imm_int(&b, isY ? 2 : 1);
                nir_def *comps[NIR_MAX_VEC_COMPONENTS]{};
                for (unsigned c = 0; c < ncomp; ++c) {
                    nir_def *sc = ncomp == 1u ? src : nir_channel(&b, src, c);
                    nir_def *peer = nir_shuffle_xor(&b, sc, mask);
                    nir_def *diff = nir_fsub(&b, peer, sc);
                    comps[c] = sign ? nir_ixor(&b, diff, sign) : diff;
                }
                nir_def *res = ncomp == 1u ? comps[0] : nir_vec(&b, comps, ncomp);
                if (widen16) res = nir_f2f16(&b, res);
                nir_def_replace(&intr->def, res);
                implChanged = true;
                changed = true;
            }
        }
        if (implChanged)
            nir_progress(true, impl, nir_metadata_control_flow);
    }
    if (changed)
        shader->info.fs.require_full_quads = true;
    return changed;
}

bool markSpeculatableGlobalConstLoads(nir_shader *shader) {
    if (!preambleConstOptEnabled() || !shader) return false;

    bool changed = false;
    nir_foreach_function_impl(impl, shader) {
        if (!impl->function->is_entrypoint) continue;
        std::map<StageBufferKey, uint64_t> provenBytes;
        bool implChanged = false;

        // Seed proven in-bounds byte extents from already-speculatable stage-buffer loads (e.g., dereferenceable(N)).
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                auto *intr = nir_instr_as_intrinsic(instr);
                if (!isConstGlobalLoadCandidate(intr)) continue;
                if (!(nir_intrinsic_access(intr) & ACCESS_CAN_SPECULATE)) continue;
                StageBufferKey key;
                uint64_t off = 0, bytes = 0;
                if (traceGlobalConstAccess(intr, key, off, bytes)) {
                    auto &hi = provenBytes[key];
                    hi = std::max(hi, off + bytes);
                }
            }
        }

        // Pass 1: Entry-block unconditional constant-address-space stage-buffer loads at constant
        // non-negative offsets execute on every invocation (before any discard/terminate/call), so
        // they are provably non-null and in-bounds for the draw/dispatch.
        nir_block *entryBlock = nir_start_block(impl);
        nir_foreach_instr(instr, entryBlock) {
            if (instr->type == nir_instr_type_call) break;
            if (instr->type != nir_instr_type_intrinsic) continue;
            auto *intr = nir_instr_as_intrinsic(instr);
            if (isBlockTerminatingIntrinsic(intr->intrinsic)) break;
            if (!isConstGlobalLoadCandidate(intr)) continue;
            StageBufferKey key;
            uint64_t off = 0, bytes = 0;
            if (!traceGlobalConstAccess(intr, key, off, bytes)) continue;
            auto &hi = provenBytes[key];
            hi = std::max(hi, off + bytes);
            const auto acc = nir_intrinsic_access(intr);
            if (!(acc & ACCESS_CAN_SPECULATE)) {
                nir_intrinsic_set_access(intr, gl_access_qualifier(unsigned(acc) | unsigned(ACCESS_CAN_SPECULATE)));
                implChanged = true;
            }
        }

        // Pass 2: Promote branch/loop constant-address-space loads from the same stage buffer ONLY
        // when strictly within [0, provenBytes[key]) already proven valid above (zero OOB/null risk).
        if (!provenBytes.empty()) {
            nir_foreach_block(block, impl) {
                nir_foreach_instr(instr, block) {
                    if (instr->type != nir_instr_type_intrinsic) continue;
                    auto *intr = nir_instr_as_intrinsic(instr);
                    if (!isConstGlobalLoadCandidate(intr)) continue;
                    const auto acc = nir_intrinsic_access(intr);
                    if (acc & ACCESS_CAN_SPECULATE) continue;
                    StageBufferKey key;
                    uint64_t off = 0, bytes = 0;
                    if (!traceGlobalConstAccess(intr, key, off, bytes)) continue;
                    const auto it = provenBytes.find(key);
                    if (it != provenBytes.end() && off + bytes <= it->second) {
                        nir_intrinsic_set_access(intr, gl_access_qualifier(unsigned(acc) | unsigned(ACCESS_CAN_SPECULATE)));
                        implChanged = true;
                    }
                }
            }
        }

        if (implChanged) {
            nir_progress(true, impl, nir_metadata_control_flow);
            changed = true;
        }
    }
    return changed;
}

bool peelGlobalConstOffset(nir_shader *shader) {
    if (!preambleConstOptEnabled() || !shader) return false;

    bool progress = false;
    nir_foreach_function_impl(impl, shader) {
        bool implProgress = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_deref) {
                    auto *deref = nir_instr_as_deref(instr);
                    if (!nir_deref_mode_is(deref, nir_var_mem_global)) continue;
                    nir_builder b = nir_builder_at(nir_before_instr(instr));
                    if (deref->deref_type == nir_deref_type_cast) {
                        if (peelGlobalAdd64Src(&b, &deref->parent)) implProgress = true;
                    } else if (deref->deref_type == nir_deref_type_array ||
                               deref->deref_type == nir_deref_type_ptr_as_array) {
                        nir_op extOp = nir_op_i2i64;
                        nir_def *dyn32 = nullptr;
                        uint64_t k64 = 0;
                        uint32_t k32 = 0;
                        if (extractPeelableOff32(deref->arr.index.ssa, extOp, dyn32, k64)) {
                            nir_def *ext = (extOp == nir_op_i2i64) ? nir_i2i64(&b, dyn32) : nir_u2u64(&b, dyn32);
                            nir_src_rewrite(&deref->arr.index, nir_iadd_imm(&b, ext, k64));
                            implProgress = true;
                        } else if (extractDisjointOr32(deref->arr.index.ssa, dyn32, k32)) {
                            nir_src_rewrite(&deref->arr.index, nir_iadd_imm(&b, dyn32, k32));
                            implProgress = true;
                        }
                    }
                    continue;
                }
                if (instr->type != nir_instr_type_intrinsic) continue;
                auto *intr = nir_instr_as_intrinsic(instr);
                nir_builder b = nir_builder_at(nir_before_instr(instr));
                if (intr->intrinsic == nir_intrinsic_load_global) {
                    if (peelGlobalAdd64Src(&b, &intr->src[0])) implProgress = true;
                } else if (intr->intrinsic == nir_intrinsic_store_global) {
                    if (peelGlobalAdd64Src(&b, &intr->src[1])) implProgress = true;
                } else if (intr->intrinsic == nir_intrinsic_load_global_offset ||
                           intr->intrinsic == nir_intrinsic_store_global_offset) {
                    nir_src *offSrc = intr->intrinsic == nir_intrinsic_load_global_offset ? &intr->src[1] : &intr->src[2];
                    nir_def *dyn32 = nullptr;
                    uint32_t k32 = 0;
                    if (extractDisjointOr32(offSrc->ssa, dyn32, k32)) {
                        nir_src_rewrite(offSrc, nir_iadd_imm(&b, dyn32, k32));
                        implProgress = true;
                    }
                }
            }
        }
        if (implProgress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    if (progress) {
        nir_opt_copy_prop(shader);
        nir_opt_constant_folding(shader);
        nir_opt_algebraic(shader);
        nir_opt_cse(shader);
        nir_opt_dce(shader);
    }
    return progress;
}

bool optimizePreambleConstLoads(nir_shader *shader) {
    if (!preambleConstOptEnabled() || !shader) return false;
    bool progress = false;
    progress |= markSpeculatableGlobalConstLoads(shader);
    progress |= peelGlobalConstOffset(shader);
    return progress;
}

bool rewritePrefetchableTxlZeroToTex(nir_shader *shader, const shader::CompiledStage &stage) {
    if (!prefetchTxl0Enabled() || !shader || shader->info.stage != MESA_SHADER_FRAGMENT) return false;
    nir_function_impl *impl = nir_shader_get_entrypoint(shader);
    if (!impl) return false;

    bool changed = false;
    nir_block *entryBlock = nir_start_block(impl);
    nir_foreach_instr_safe(instr, entryBlock) {
        if (instr->type != nir_instr_type_tex) continue;
        auto *tex = nir_instr_as_tex(instr);
        if (tex->op != nir_texop_txl) continue;
        if (tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->is_array || tex->is_shadow || tex->is_sparse) continue;

        int texHandleIdx = -1, sampHandleIdx = -1, coordIdx = -1, lodIdx = -1;
        bool blocked = false;
        for (unsigned i = 0; i < tex->num_srcs; ++i) {
            switch (tex->src[i].src_type) {
            case nir_tex_src_texture_handle: texHandleIdx = int(i); break;
            case nir_tex_src_sampler_handle: sampHandleIdx = int(i); break;
            case nir_tex_src_coord: coordIdx = int(i); break;
            case nir_tex_src_lod: lodIdx = int(i); break;
            case nir_tex_src_bias:
            case nir_tex_src_comparator:
            case nir_tex_src_projector:
            case nir_tex_src_offset:
            case nir_tex_src_ddx:
            case nir_tex_src_ddy:
            case nir_tex_src_ms_index:
            case nir_tex_src_min_lod:
            case nir_tex_src_texture_offset:
            case nir_tex_src_sampler_offset:
                blocked = true;
                break;
            default:
                break;
            }
        }
        if (blocked || texHandleIdx < 0 || sampHandleIdx < 0 || coordIdx < 0 || lodIdx < 0) continue;
        if (!isConstZeroFloat(tex->src[lodIdx].src.ssa)) continue;

        const auto dTex = directSet2HandleIndex(tex->src[texHandleIdx].src.ssa);
        const auto dSamp = directSet2HandleIndex(tex->src[sampHandleIdx].src.ssa);
        if (!dTex || *dTex >= shader::directTextureCount) continue;
        if (!dSamp || *dSamp < shader::directConstSamplerBase) continue;
        const uint32_t constIdx = *dSamp - shader::directConstSamplerBase;
        if (constIdx >= stage.constantSamplers || constIdx >= std::size(stage.constantSampler)) continue;
        if (!isSingleLevelEquivalentSampler(stage.constantSampler[constIdx])) continue;
        if (!isPrefetchableCoord2D(tex->src[coordIdx].src.ssa)) continue;

        nir_tex_instr_remove_src(tex, unsigned(lodIdx));
        tex->op = nir_texop_tex;
        changed = true;
    }

    if (changed) nir_progress(true, impl, nir_metadata_control_flow);
    return changed;
}

void promoteDescriptors(nir_shader *shader, const shader::CompiledStage &stage, bool isFragment,
                        uint8_t &usedDirectTextures, uint8_t &usedDirectSamplers) {
    clearUniformNonUniformFlags(shader);
    DescriptorContext descCtx{.stage = &stage, .isFragment = isFragment};
    NIR_PASS(_, shader, nir_shader_instructions_pass, useDescriptors, nir_metadata_control_flow, &descCtx);
    usedDirectTextures = descCtx.usedDirectTextures;
    usedDirectSamplers = descCtx.usedDirectSamplers;
}

unsigned CodeGenerator::generate(std::vector<nir_shader *> shaders, const shader::CompileKey &key, unsigned maxTotalThreads, shader::CompiledStage &stage, std::vector<uint8_t> &code) {
    bool useNoSalu = false;
    for (auto *s : shaders) {
        if (isSingleThreadComputeWorkgroup(s->info.stage == MESA_SHADER_COMPUTE, s->info.workgroup_size_variable,
                                           s->info.workgroup_size[0], s->info.workgroup_size[1], s->info.workgroup_size[2],
                                           maxTotalThreads)) {
            useNoSalu = true;
            break;
        }
    }
    auto &compiler = useNoSalu ? state->noSaluCompiler : state->compiler;
    nir_shader *nir[MESA_SHADER_STAGES]{};
    tu_shader_key keys[MESA_SHADER_STAGES]{};
    bool usedShflDeriv = false;
    for (auto *s : shaders) {
        const auto which = s->info.stage;
        nir[which] = s;
        auto &k = keys[which];
        const bool knowsViews = which != MESA_SHADER_FRAGMENT || BITSET_TEST(s->info.system_values_read, SYSTEM_VALUE_VIEW_INDEX);
        if (key.amplification > 1 && knowsViews) k.multiview_mask = (1u << key.amplification) - 1;
        if (which == MESA_SHADER_FRAGMENT) {           // as Turnip fills it for dynamic rendering with colour input attachments only
            k.dynamic_renderpass = true;
            k.read_only_input_attachments = uint16_t(~BITFIELD_MASK(TU_DYN_INPUT_ATT_OFFSET + MAX_RTS));
        }
        tu_shader_key_subgroup_size(&k, false, false, nullptr, &compiler);
        if (which == MESA_SHADER_COMPUTE) {
            const uint64_t fixedThreads = s->info.workgroup_size_variable
                ? 0
                : uint64_t(s->info.workgroup_size[0]) * s->info.workgroup_size[1] * s->info.workgroup_size[2];
            const bool singleWave = (fixedThreads > 0 && fixedThreads <= state->info.threadsize_base) ||
                                    (maxTotalThreads > 0 && maxTotalThreads <= state->info.threadsize_base);
            if (singleWave) k.api_wavesize = k.real_wavesize = IR3_SINGLE_ONLY;
        }
        const unsigned width = state->info.threadsize_base * (k.real_wavesize == IR3_DOUBLE_ONLY ? 2 : 1);
        s->info.api_subgroup_size = s->info.min_subgroup_size = s->info.max_subgroup_size = width;
        if (stage.threadExecutionWidth) splitWaves(s, width, stage.threadExecutionWidth);
        else stage.threadExecutionWidth = width;
        if (which == MESA_SHADER_COMPUTE) orderThreads(s);
        uint8_t usedDirectTex = 0, usedDirectSamp = 0;
        promoteDescriptors(s, stage, which == MESA_SHADER_FRAGMENT, usedDirectTex, usedDirectSamp);
        if (which == MESA_SHADER_FRAGMENT) {
            stage.directTextures = usedDirectTex;
            stage.directSamplers = usedDirectSamp;
            rewritePrefetchableTxlZeroToTex(s, stage);
            if (lowerFragmentDerivativesToShflXor(s, compiler.ir3->has_shfl))
                usedShflDeriv = true;
        }
        optimizePreambleConstLoads(s);
        tu_preprocess_nir(&compiler, s, &k);
    }

    // All waves of a threadgroup that has barriers are on the core at once: with 1024 threads each has 12 registers, with 256 the 48 that code
    // can name. What does not fit goes to private memory, which is many times slower. So a function that leaves the limit open and does not
    // fit gets the registers it needs, and its limit is the threads that leaves room for. The driver compiles it again for a program that
    // dispatches more all the same.
    const unsigned most = maxTotalThreads ? std::min(maxTotalThreads, shader::mostThreads) : shader::mostThreads;
    nir_shader *&compute = nir[MESA_SHADER_COMPUTE];
    nir_shader *spare = compute && compute->info.workgroup_size_variable && !maxTotalThreads ? nir_shader_clone(nullptr, compute) : nullptr;
    const uint32_t pushConstantBytes = shader::pushConstantBytes(key.takesCommands || key.amplification > 1);
    Compiled best(compiler, nir, keys, pushConstantBytes, most);
    if (spare && (best.failed || best.spills())) {
        compute = std::exchange(spare, nullptr);
        Compiled roomy(compiler, nir, keys, pushConstantBytes, 256);
        if (!roomy.failed && (best.failed || roomy.spills() < best.spills())) std::swap(best, roomy);
        roomy.free(compiler);
    }
    ralloc_free(spare);

    unsigned written = 0;
    for (auto *s : best.stages) {
        if (!s) continue;
        if (!best.failed) {
            // The GPU tests early, as if the function wrote no memory, but not by the LRZ buffer: that has the depth of draws to come, and
            // would leave out fragments that a later one covers.
            if (stage.testsFirst && s->variant->type == MESA_SHADER_FRAGMENT) s->fs.lrz = {uint32_t(TU_LRZ_FORCE_DISABLE_LRZ), false};
            // ir3_legalize's mark_helpers() does not list OPC_SHFL yet, so it sets prefetch_end_of_quad
            // when all derivatives were lowered to shfl.xor. Keep full-quad helper invocations active on
            // both the primary and safe_const variants (serialized by tu_shader_write).
            if (usedShflDeriv && s->variant->type == MESA_SHADER_FRAGMENT) {
                auto patchVariant = [](const ir3_shader_variant *cv) {
                    if (!cv) return;
                    auto *v = const_cast<ir3_shader_variant *>(cv);
                    v->need_pixlod = true;
                    v->need_full_quad = true;
                    v->prefetch_end_of_quad = false;
                };
                patchVariant(s->variant);
                patchVariant(s->safe_const_variant);
            }
            blob bytes;
            blob_init(&bytes);
            tu_shader_write(s, &bytes);
            stage.codeBytes[written++] = bytes.size;
            code.insert(code.end(), bytes.data, bytes.data + bytes.size);
            blob_finish(&bytes);
            if (s->variant->type == MESA_SHADER_COMPUTE) {
                stage.maxTotalThreads = s->variant->has_barrier ? std::min<unsigned>(most, s->variant->info.max_waves * s->variant->info.subgroup_size) : most;
                stage.doubleThreadsize = s->variant->info.double_threadsize;
            }
        }
    }
    const unsigned accesses = best.failed ? 0 : best.privateAccesses();
    const auto *kernel = best.failed ? nullptr : best.stages[MESA_SHADER_COMPUTE];
    const bool asksTurnip = kernel && kernel->variant->const_state->num_driver_params;
    best.free(compiler);
    if (best.failed) throw Refusal("The GPU's compiler does not take this function");
    if (asksTurnip && key.takesCommands) throw Refusal("The function asks about its dispatch what a command does not say");
    return accesses;
}

}  // namespace compiler
