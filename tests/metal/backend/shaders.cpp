// SPDX-License-Identifier: BSD-2-Clause-Patent
// The compiler's half of the backend tests, as a process of its own: writes the machine code of a few shaders into a directory. They find
// their arguments through the push constants and the heap as shader_abi.h says, without its records.
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#include "tu_device.h"
#include "tu_shader.h"
#include "nir/nir_builder.h"
#include "ir3/ir3_nir.h"
#include "util/blob.h"

// As in shader_abi.h, which needs C++20, where GCC refuses the initializers of NIR's builder.
constexpr uint32_t chipID = 0x43030b00u, pushConstantBytes = 16;
constexpr uint64_t ucheTrapBase = 0x1fffffffff000;

static const auto constant = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE);

static nir_def *pointer(nir_builder *b, unsigned offset) {
    return nir_pack_64_2x32(b, nir_load_push_constant(b, 2, 32, nir_imm_int(b, offset), .base = 0, .range = pushConstantBytes));
}

static nir_variable *variable(nir_builder *b, nir_variable_mode mode, const char *name, int location) {
    nir_variable *v = nir_variable_create(b->shader, mode, glsl_vec4_type(), name);
    v->data.location = location;
    return v;
}

static nir_shader *vertex(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "vertex");
    nir_def *position = nir_load_global_offset(&b, 4, 32, pointer(&b, 0), nir_imul_imm(&b, nir_load_vertex_id(&b), 16),
                                               .access = ACCESS_NON_WRITEABLE, .align_mul = 16);
    nir_def *offset = nir_load_global_offset(&b, 4, 32, pointer(&b, 8), nir_imm_int(&b, 16), .access = constant, .align_mul = 16);
    nir_store_var(&b, variable(&b, nir_var_shader_out, "pos", VARYING_SLOT_POS), nir_fadd(&b, position, offset), 0xf);
    nir_store_var(&b, variable(&b, nir_var_shader_out, "uv", VARYING_SLOT_VAR0), position, 0xf);
    return b.shader;
}

static nir_def *sample(nir_builder *b, nir_def *uv, nir_def *texture, nir_def *sampler) {
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 3);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(b, uv, 2));
    tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, nir_bindless_resource_ir3(b, 32, texture, .desc_set = 0, .access = constant));
    tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, nir_bindless_resource_ir3(b, 32, sampler, .desc_set = 0, .access = constant));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}

static nir_def *fetch(nir_builder *b) {
    nir_variable *attachment = nir_variable_create(b->shader, nir_var_uniform,
                                                   glsl_texture_type(GLSL_SAMPLER_DIM_SUBPASS, false, GLSL_TYPE_FLOAT), "dst");
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 3);
    tex->op = nir_texop_txf;
    tex->sampler_dim = GLSL_SAMPLER_DIM_SUBPASS;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_f2i32(b, nir_trim_vector(b, nir_load_frag_coord(b), 2)));
    tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));
    tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &nir_build_deref_var(b, attachment)->def);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}

static nir_shader *fragment(const nir_shader_compiler_options *options, bool fetches, float scale) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "fragment");
    nir_variable *uv = variable(&b, nir_var_shader_in, "uv", VARYING_SLOT_VAR0);
    nir_variable *color = variable(&b, nir_var_shader_out, "color", FRAG_RESULT_DATA0);
    // { device const float4 *tint; uint texture, sampler; }
    nir_def *arguments = nir_load_global_offset(&b, 4, 32, pointer(&b, 8), nir_imm_int(&b, 0), .access = constant, .align_mul = 16);
    nir_def *tint = nir_load_global_offset(&b, 4, 32, nir_pack_64_2x32(&b, nir_trim_vector(&b, arguments, 2)), nir_imm_int(&b, 0),
                                           .access = constant, .align_mul = 16);
    nir_def *texel = sample(&b, nir_load_var(&b, uv), nir_channel(&b, arguments, 2), nir_channel(&b, arguments, 3));
    nir_def *result = nir_fmul_imm(&b, nir_fmul(&b, texel, tint), scale);
    if (fetches)
        result = nir_fadd(&b, result, fetch(&b));
    nir_store_var(&b, color, result, 0xf);
    return b.shader;
}

// A blur of 243 samples in one direction, whose offsets do not all fit into registers.
static nir_shader *blur(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "blur");
    nir_variable *uv = variable(&b, nir_var_shader_in, "uv", VARYING_SLOT_VAR0);
    nir_variable *color = variable(&b, nir_var_shader_out, "color", FRAG_RESULT_DATA0);
    nir_def *arguments = nir_load_global_offset(&b, 4, 32, pointer(&b, 8), nir_imm_int(&b, 0), .access = constant, .align_mul = 16);
    nir_def *center = nir_trim_vector(&b, nir_load_var(&b, uv), 2), *step = nir_trim_vector(&b, arguments, 2), *sum = nir_imm_float(&b, 0);
    for (int i = -121; i <= 121; ++i) {
        nir_def *at = nir_fadd(&b, center, nir_fmul_imm(&b, step, i));
        nir_def *texel = sample(&b, at, nir_channel(&b, arguments, 2), nir_channel(&b, arguments, 3));
        sum = nir_fadd(&b, sum, nir_fmul_imm(&b, nir_channel(&b, texel, 3), 1.0f / (3 + i * i)));
    }
    nir_store_var(&b, color, nir_replicate(&b, sum, 4), 0xf);
    return b.shader;
}

static nir_shader *kernelShader(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "kernel");
    b.shader->info.workgroup_size[0] = 32;
    b.shader->info.workgroup_size[1] = b.shader->info.workgroup_size[2] = 1;
    b.shader->info.shared_size = 256;
    b.shader->info.api_subgroup_size = b.shader->info.max_subgroup_size = b.shader->info.min_subgroup_size = 64;
    nir_def *destination = pointer(&b, 0), *index = nir_load_local_invocation_index(&b);
    nir_store_shared(&b, index, nir_imul_imm(&b, index, 4), .align_mul = 4);
    nir_barrier(&b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL,
                .memory_modes = nir_var_mem_shared);
    nir_def *other = nir_load_shared(&b, 1, 32, nir_ixor(&b, nir_imul_imm(&b, index, 4), nir_imm_int(&b, 4)), .align_mul = 4);
    nir_def *sum = nir_reduce(&b, other, .reduction_op = nir_op_iadd);
    nir_store_global_offset(&b, sum, destination, nir_imul_imm(&b, index, 4), .align_mul = 4);
    return b.shader;
}

// Its threadgroup's size and memory are the dispatch's, and it looks at the size and the count.
static nir_shader *anySize(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "any size");
    b.shader->info.workgroup_size_variable = true;
    b.shader->info.shared_size = 1;
    b.shader->info.api_subgroup_size = b.shader->info.max_subgroup_size = b.shader->info.min_subgroup_size = 64;
    nir_def *index = nir_load_local_invocation_index(&b), *at = nir_imul_imm(&b, index, 16);
    nir_store_shared(&b, index, nir_imul_imm(&b, index, 4), .align_mul = 4);
    nir_def *size = nir_load_workgroup_size(&b), *count = nir_load_num_workgroups(&b);
    nir_def *value = nir_vec4(&b, nir_channel(&b, size, 0), nir_channel(&b, size, 1), nir_channel(&b, count, 0), nir_channel(&b, count, 1));
    nir_store_global_offset(&b, value, pointer(&b, 0), at, .align_mul = 16);
    return b.shader;
}

// It takes commands: what it wants to know of its dispatch lies where its second push constant says. LENGTH is of its code.
static nir_shader *commanded(const nir_shader_compiler_options *options, unsigned length) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "commanded");
    b.shader->info.workgroup_size_variable = true;
    b.shader->info.shared_size = 1;
    b.shader->info.api_subgroup_size = b.shader->info.max_subgroup_size = b.shader->info.min_subgroup_size = 64;
    nir_def *size = nir_load_global_offset(&b, 4, 32, pointer(&b, 8), nir_imm_int(&b, 0), .access = constant, .align_mul = 16);
    nir_def *id = nir_load_local_invocation_id(&b);
    nir_def *sum = nir_iadd(&b, nir_channel(&b, id, 0), nir_imul(&b, nir_channel(&b, id, 1), nir_channel(&b, size, 0)));
    for (unsigned i = 0; i < length; i++) sum = nir_ixor(&b, nir_imul_imm(&b, sum, 0x10001 + 2 * i), nir_ushr_imm(&b, sum, 1 + i % 31));
    nir_store_shared(&b, sum, nir_imul_imm(&b, sum, 4), .align_mul = 4);
    nir_store_global_offset(&b, sum, pointer(&b, 0), nir_imul_imm(&b, sum, 4), .align_mul = 4);
    return b.shader;
}

// Patches of one vertex, placed by its index, all with the same factors.
static nir_shader *patchVertex(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "patch vertex");
    nir_def *index = nir_u2f32(&b, nir_load_vertex_id(&b));
    nir_store_var(&b, variable(&b, nir_var_shader_out, "place", VARYING_SLOT_VAR0), nir_replicate(&b, index, 4), 0xf);
    return b.shader;
}
static nir_shader *patchControl(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_TESS_CTRL, options, "patch control");
    b.shader->info.tess.tcs_vertices_out = 1;
    for (const auto &[location, size] : {std::pair(VARYING_SLOT_TESS_LEVEL_OUTER, 4), {VARYING_SLOT_TESS_LEVEL_INNER, 2}}) {
        nir_variable *levels = nir_variable_create(b.shader, nir_var_shader_out, glsl_array_type(glsl_float_type(), size, 0), "levels");
        levels->data.location = location;
        levels->data.patch = levels->data.compact = true;
        nir_def *factor = nir_imm_float(&b, 3);
        for (int i = 0; i < size; i++) nir_store_deref(&b, nir_build_deref_array_imm(&b, nir_build_deref_var(&b, levels), i), factor, 1);
    }
    nir_variable *from = nir_variable_create(b.shader, nir_var_shader_in, glsl_array_type(glsl_vec4_type(), 1, 0), "place");
    from->data.location = VARYING_SLOT_VAR0;
    nir_variable *to = variable(&b, nir_var_shader_out, "place", VARYING_SLOT_PATCH0);
    to->data.patch = true;
    nir_store_var(&b, to, nir_load_deref(&b, nir_build_deref_array_imm(&b, nir_build_deref_var(&b, from), 0)), 0xf);
    return b.shader;
}
static nir_shader *patchEvaluation(const nir_shader_compiler_options *options, tess_primitive_mode domain) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_TESS_EVAL, options, "patch evaluation");
    b.shader->info.tess._primitive_mode = domain;
    b.shader->info.tess.spacing = TESS_SPACING_EQUAL;
    nir_variable *place = variable(&b, nir_var_shader_in, "place", VARYING_SLOT_PATCH0);
    place->data.patch = true;
    nir_def *at = nir_fadd(&b, nir_load_var(&b, place), nir_pad_vec4(&b, nir_load_tess_coord(&b)));
    nir_store_var(&b, variable(&b, nir_var_shader_out, "pos", VARYING_SLOT_POS), at, 0xf);
    nir_store_var(&b, variable(&b, nir_var_shader_out, "uv", VARYING_SLOT_VAR0), at, 0xf);
    return b.shader;
}

// Halves the first attachment of the pass it is dispatched in, a texel for each thread.
static nir_shader *tile(const nir_shader_compiler_options *options) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, options, "tile");
    b.shader->info.workgroup_size_variable = true;
    b.shader->info.api_subgroup_size = b.shader->info.max_subgroup_size = b.shader->info.min_subgroup_size = 64;
    nir_def *first = nir_load_global_offset(&b, 2, 32, pointer(&b, 0), nir_imm_int(&b, 16), .access = ACCESS_NON_WRITEABLE, .align_mul = 16);
    nir_def *group = nir_iadd(&b, nir_trim_vector(&b, nir_load_workgroup_id(&b), 2), first);
    nir_def *at = nir_iadd(&b, nir_ishl_imm(&b, group, 5), nir_trim_vector(&b, nir_load_local_invocation_id(&b), 2));
    nir_def *attachment = nir_bindless_resource_ir3(&b, 32, nir_imm_int(&b, 0), .desc_set = 1), *zero = nir_imm_int(&b, 0);
    nir_def *color = nir_bindless_image_load(&b, 4, 32, attachment, nir_pad_vec4(&b, at), zero, zero, .image_dim = GLSL_SAMPLER_DIM_2D,
                                             .dest_type = nir_type_float32);
    nir_bindless_image_store(&b, attachment, nir_pad_vec4(&b, at), zero, nir_fmul_imm(&b, color, 0.5), zero,
                             .image_dim = GLSL_SAMPLER_DIM_2D, .src_type = nir_type_float32);
    return b.shader;
}

int main(int, char **arguments) {
    const fd_dev_id id = {.chip_id = chipID};
    const struct fd_dev_info info = fd_dev_info(&id);
    const tu_compiler_options none = {};
    tu_compiler compiler;
    if (tu_compiler_init(&compiler, &id, &info, &none, info.props.max_sets - 1, info.props.supports_double_threadsize, ucheTrapBase,
                         vk_default_allocator()) != VK_SUCCESS)
        return 1;
    const nir_shader_compiler_options *options = ir3_get_compiler_options(compiler.ir3);
    tu_pipeline_layout layout = {};
    layout.push_constant_size = pushConstantBytes;

    // Those in a line are compiled together.
    const std::vector<std::pair<const char *, nir_shader *>> shaders[] = {
        {{"vertex", vertex(options)}},
        {{"fragment0", fragment(options, false, 0.25f)}},
        {{"fragment1", fragment(options, false, 0.5f)}},
        {{"fragment2", fragment(options, false, 0.75f)}},
        {{"fetch", fragment(options, true, 1.0f)}},
        {{"blur", blur(options)}},
        {{"kernel", kernelShader(options)}},
        {{"anysize", anySize(options)}},
        {{"commanded", commanded(options, 1)}},
        {{"commanded long", commanded(options, 1000)}},
        {{"triangles vertex", patchVertex(options)}, {"triangles control", patchControl(options)},
         {"triangles", patchEvaluation(options, TESS_PRIMITIVE_TRIANGLES)}},
        {{"quads vertex", patchVertex(options)}, {"quads control", patchControl(options)}, {"quads", patchEvaluation(options, TESS_PRIMITIVE_QUADS)}},
        {{"tile", tile(options)}},
    };
    for (const auto &together : shaders) {
        nir_shader *stages[MESA_SHADER_STAGES] = {};
        tu_shader_key keys[MESA_SHADER_STAGES] = {};
        tu_shader *compiled[MESA_SHADER_STAGES] = {};
        VkPipelineCreationFeedback feedback[MESA_SHADER_STAGES] = {};
        // tu_compile_nir consumes the input NIR. Keep the stage IDs, not
        // pointers into that storage, to select the serialized outputs.
        std::vector<std::pair<const char *, mesa_shader_stage>> outputs;
        for (const auto &[name, nir] : together) {
            const mesa_shader_stage stage = nir->info.stage;
            outputs.emplace_back(name, stage);
            stages[stage] = nir;
            if (stage == MESA_SHADER_FRAGMENT) {
                keys[stage].dynamic_renderpass = true;
                keys[stage].read_only_input_attachments = uint16_t(~BITFIELD_MASK(TU_DYN_INPUT_ATT_OFFSET + MAX_RTS));
            }
            tu_shader_key_subgroup_size(&keys[stage], false, false, nullptr, &compiler);
            tu_preprocess_nir(&compiler, nir, &keys[stage]);
        }
        if (tu_compile_nir(&compiler, stages, keys, &layout, nullptr, false, compiled, nullptr, feedback) != VK_SUCCESS)
            return 1;
        for (const auto &[name, stage] : outputs) {
            tu_shader *shader = compiled[stage];
            if (!shader || !shader->variant) return 1;
            blob code;
            blob_init(&code);
            tu_shader_write(shader, &code);
            FILE *file = fopen((std::string(arguments[1]) + "/" + name).c_str(), "wb");
            if (!file) return 1;
            const bool written = fwrite(code.data, 1, code.size, file) == code.size;
            if (fclose(file) || !written) return 1;
            const ir3_info &result = shader->variant->info;
            printf("%s: %zu bytes, %u instructions\n", name, code.size, result.instrs_count);
            blob_finish(&code);
            if (result.stp_count || result.ldp_count) {
                printf("%s: keeps registers in memory, %u stores and %u loads\n", name, result.stp_count, result.ldp_count);
                return 1;
            }
            tu_shader_free(shader, compiler.alloc);
        }
    }
}
