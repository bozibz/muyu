// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "translator.h"

#include "util/bitscan.h"

namespace compiler {

namespace {

struct Factors {
    nir_def *levels[6];
    nir_def *drawn;                                    // whether any edge factor discards the patch
};

// Reads a patch's factors: half floats, the edges' first. Metal scales them, takes them to the partition's range and, for powers of
// two, up to the next. An edge factor that is not above zero discards the patch.
Factors readFactors(nir_builder *b, const shader::Tessellation &t, nir_def *address, nir_def *scale, nir_def *most) {
    enum { PowersOfTwo, Integer, FractionalOdd, FractionalEven };
    const unsigned edges = t.vertices, count = edges == 3 ? 4 : 6;
    if (t.partition == FractionalOdd) most = nir_fadd_imm(b, most, -1);
    Factors f{{}, nir_imm_true(b)};
    b->fp_math_ctrl = nir_fp_exact;
    for (unsigned i = 0; i < count; ++i) {
        nir_def *half = nir_load_global(b, 1, 16, nir_iadd_imm(b, address, 2 * i), .access = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER), .align_mul = 2);
        constexpr unsigned infinity = 0x7c00;
        if (i < edges) f.drawn = nir_iand(b, f.drawn, nir_ult_imm(b, nir_iadd_imm(b, nir_u2u32(b, half), -1), infinity));
        nir_def *level = nir_fmin(b, nir_fmax(b, nir_fmul(b, nir_f2f32(b, half), scale), nir_imm_float(b, t.partition == FractionalEven ? 2 : 1)), most);
        if (t.partition == PowersOfTwo)
            level = nir_u2f32(b, nir_ishl(b, nir_imm_int(b, 1), nir_iadd_imm(b, nir_ufind_msb(b, nir_iadd_imm(b, nir_f2u32(b, nir_fceil(b, level)), -1)), 1)));
        f.levels[i] = level;
    }
    b->fp_math_ctrl = nir_fp_fast_math;
    return f;
}

void writeLevels(nir_builder *b, unsigned location, unsigned size, nir_def **levels, unsigned count) {
    auto *v = nir_variable_create(b->shader, nir_var_shader_out, glsl_array_type(glsl_float_type(), size, 0), "levels");
    v->data.location = location;
    v->data.patch = v->data.compact = true;
    for (unsigned i = 0; i < size; ++i) nir_store_deref(b, nir_build_deref_array_imm(b, nir_build_deref_var(b, v), i), i < count ? levels[i] : nir_imm_float(b, 0), 1);
}

nir_variable *pairVariable(nir_shader *shader, nir_variable_mode mode, const glsl_type *type, unsigned location, const char *name) {
    auto *v = nir_variable_create(shader, mode, type, name);
    v->data.location = location;
    v->data.interpolation = INTERP_MODE_FLAT;
    return v;
}

}  // namespace

std::vector<nir_shader *> patchStages(const shader::CompileKey &key, const shader::Arguments &arguments, const nir_shader_compiler_options *options) {
    const shader::Tessellation &t = key.tessellation;
    const glsl_type *pair = glsl_uvec2_type();

    auto vertex = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "patch");
    nir_def *base = addPushed(&vertex, key, nir_load_base_instance(&vertex), shader::baseInstanceOffset);
    nir_def *drawn = nir_vec2(&vertex, nir_load_vertex_id(&vertex), loadInstance(&vertex, base));
    nir_store_var(&vertex, pairVariable(vertex.shader, nir_var_shader_out, pair, VARYING_SLOT_VAR0, "patch"), drawn, 3);

    auto control = nir_builder_init_simple_shader(MESA_SHADER_TESS_CTRL, options, "patch factors");
    auto *b = &control;
    b->shader->info.tess.tcs_vertices_out = 1;
    auto *from = pairVariable(b->shader, nir_var_shader_in, glsl_array_type(pair, 1, 0), VARYING_SLOT_VAR0, "patch");
    nir_def *patch = nir_load_deref(b, nir_build_deref_array_imm(b, nir_build_deref_var(b, from), 0));
    using F = shader::TessellationFactors;
    static_assert(offsetof(F, instanceStride) == 8 && offsetof(F, patchStride) == 12 && offsetof(F, scale) == 16 && offsetof(F, most) == 20);
    const uint32_t at = arguments.drawOffset();
    nir_def *where = loadRecord(b, shader::Stage::Vertex, at, 4), *range = loadRecord(b, shader::Stage::Vertex, at + offsetof(F, scale), 2);

    nir_def *start = nir_channels(b, where, 0b0011), *instanceStride = nir_channel(b, where, 2);
    if (key.takesCommands) {
        start = pushConstant(b, shader::patchOffset + offsetof(shader::PatchConstants, factors), 2);
        instanceStride = nir_iand(b, instanceStride, pushConstant(b, shader::patchOffset + offsetof(shader::PatchConstants, instanceStride), 1));
    }
    nir_def *steps = nir_u2u64(b, nir_imul(b, patch, nir_vec2(b, nir_channel(b, where, 3), instanceStride)));
    nir_def *address = nir_iadd(b, nir_pack_64_2x32(b, start), nir_iadd(b, nir_channel(b, steps, 0), nir_channel(b, steps, 1)));
    auto factors = readFactors(b, t, address, nir_channel(b, range, 0), nir_channel(b, range, 1));
    for (unsigned i = 0; i < t.vertices; ++i) factors.levels[i] = nir_bcsel(b, factors.drawn, factors.levels[i], nir_imm_float(b, 0));
    writeLevels(b, VARYING_SLOT_TESS_LEVEL_OUTER, 4, factors.levels, t.vertices);
    writeLevels(b, VARYING_SLOT_TESS_LEVEL_INNER, 2, factors.levels + t.vertices, t.vertices == 3 ? 1 : 2);

    auto *to = pairVariable(b->shader, nir_var_shader_out, pair, patchLocation, "patch");
    to->data.patch = true;
    nir_store_var(b, to, patch, 3);
    for (auto *s : {vertex.shader, control.shader}) nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
    return {vertex.shader, control.shader};
}

}  // namespace compiler
