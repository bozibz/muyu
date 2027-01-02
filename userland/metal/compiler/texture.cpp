// SPDX-License-Identifier: BSD-2-Clause-Patent
// Texture functions: <operation>_<texture|depth>_<shape>[_grad][.i16][.<s|u>].<type>. In NIR a texture or sampler is a heap offset,
// counted in slots.
#include "builtins.h"

#include "compiler/nir/nir_builtin_builder.h"

namespace compiler {

using llvm::dyn_cast, llvm::StringRef;

namespace {

struct Shape {
    glsl_sampler_dim dim;
    bool array, depth;
    bool cube() const { return dim == GLSL_SAMPLER_DIM_CUBE; }
    bool multisampled() const { return dim == GLSL_SAMPLER_DIM_MS; }
    bool buffer() const { return dim == GLSL_SAMPLER_DIM_BUF; }
};

Shape shapeOf(const Call &c) {
    auto name = c.name.split('.').first;
    Shape s{GLSL_SAMPLER_DIM_2D, name.contains("_array"), name.contains("_depth_")};
    if (name.contains("_buffer_1d")) s.dim = GLSL_SAMPLER_DIM_BUF;
    else if (name.contains("_1d")) s.dim = GLSL_SAMPLER_DIM_1D;
    else if (name.contains("_3d")) s.dim = GLSL_SAMPLER_DIM_3D;
    else if (name.contains("_cube")) s.dim = GLSL_SAMPLER_DIM_CUBE;
    else if (name.contains("_2d_ms")) s.dim = GLSL_SAMPLER_DIM_MS;
    else if (!name.contains("_2d")) c.refuse();
    return s;
}

// Reads a call's operands in order.
struct Operands {
    const Call &c;
    unsigned at = 0;

    const llvm::Value *peek() const {
        if (at >= c.count()) c.refuse("has too few operands");
        return c.operand(at);
    }
    nir_def *next() { return peek(), c.def(at++); }
    nir_def *index() { return nir_u2u32(c.b(), next()); }
    nir_def *signedIndex() { return nir_i2i32(c.b(), next()); }
    nir_def *slot() { return peek(), c.t.heapSlot(c.operand(at++)); }
    uint64_t immediate() { return c.immediate(at++); }
    void skip(unsigned n = 1) { at += n; }
};

nir_def *append(nir_builder *b, nir_def *v, nir_def *lane) {
    nir_def *lanes[4];
    for (unsigned i = 0; i < v->num_components; ++i) lanes[i] = nir_channel(b, v, i);
    lanes[v->num_components] = lane;
    return nir_vec(b, lanes, v->num_components + 1);
}

bool isZero(const llvm::Value *v) {
    auto *c = dyn_cast<llvm::Constant>(v);
    return c && c->isNullValue();
}

// The type of a texel, which a sample, gather or read may return beside its residency.
llvm::Type *texelOf(const Call &c) {
    auto *t = c.call.getType();
    return t->isStructTy() ? t->getStructElementType(0) : t;
}

nir_alu_type numberOf(const Call &c, const llvm::Type *texel) {
    return texel->isFPOrFPVectorTy() ? nir_type_float : c.name.contains(".s.") ? nir_type_int : nir_type_uint;
}

// Most functions leave the status alone that comes with a texel, and to know it takes the hardware an instruction more.
bool asksForResidency(const Call &c) {
    return c.call.getType()->isStructTy() && llvm::any_of(c.call.users(), [](const llvm::User *user) {
        auto *part = dyn_cast<llvm::ExtractValueInst>(user);
        return !part || (part->getIndices()[0] == 1 && !part->use_empty());
    });
}

struct Texel { nir_def *value, *code = nullptr; };                        // the code of its residency, if the function asks

Texel withCode(const Call &c, nir_def *both) {
    const unsigned last = both->num_components - 1;
    return {nir_trim_vector(c.b(), both, last), nir_channel(c.b(), both, last)};
}

// Bit 0 of the status says that memory was missing. A texel of 64 bits is in the two words of an RG32Uint texture.
Value withResidency(const Call &c, Texel texel) {
    auto *b = c.b();
    nir_def *value = texel.value;
    if (texelOf(c)->getScalarSizeInBits() == 64)
        value = nir_vec4(b, nir_pack_64_2x32(b, nir_trim_vector(b, value, 2)), nir_imm_int64(b, 0), nir_imm_int64(b, 0), nir_imm_int64(b, 1));
    value = c.t.fit(value, texelOf(c));
    if (!c.call.getType()->isStructTy()) return {value};
    return {nullptr, {{value}, {texel.code ? nir_b2i8(b, nir_inot(b, nir_is_sparse_texels_resident(b, 1, texel.code))) : nir_imm_intN_t(b, 0, 8)}}};
}

nir_def *emit(const Call &c, nir_texop op, const Shape &s, nir_alu_type number, llvm::ArrayRef<nir_tex_src> sources, bool compare = false, unsigned component = 0,
              bool code = false) {
    auto *b = c.b();
    auto *tex = nir_tex_instr_create(b->shader, sources.size());
    tex->op = op;
    tex->sampler_dim = s.dim;
    tex->is_array = s.array;
    tex->is_shadow = compare;
    tex->is_sparse = code;
    tex->is_new_style_shadow = compare && op != nir_texop_tg4;            // one component, not four
    tex->component = component;
    tex->dest_type = nir_alu_type(number | 32);
    for (unsigned i = 0; i < sources.size(); ++i) {
        tex->src[i] = sources[i];
        const auto kind = sources[i].src_type;
        if (kind == nir_tex_src_coord) tex->coord_components = nir_src_num_components(sources[i].src);
        // Kept conservative here while CFG is unstructured; promoteDescriptors() runs nir_divergence_analysis()
        // once CF is structured to clear redundant non_uniform flags on uniform handles (TURNIP_METAL_FORCE_NONUNIFORM=1 reverts).
        if (kind == nir_tex_src_texture_heap_offset) tex->texture_non_uniform = true;
        if (kind == nir_tex_src_sampler_heap_offset) tex->sampler_non_uniform = true;
    }
    nir_def_init(&tex->instr, &tex->def, nir_tex_instr_dest_size(tex), 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}

Texel fetch(const Call &c, nir_texop op, const Shape &s, nir_alu_type number, llvm::ArrayRef<nir_tex_src> sources, bool compare = false, unsigned component = 0) {
    const bool code = asksForResidency(c);
    nir_def *texel = emit(c, op, s, number, sources, compare, component, code);
    return code ? withCode(c, texel) : Texel{texel};
}

nir_def *sizeOfLevel(const Call &c, const Shape &s, nir_def *slot, nir_def *level) {        // in texels, then the layers
    llvm::SmallVector<nir_tex_src, 2> sources{nir_tex_src_for_ssa(nir_tex_src_texture_heap_offset, slot)};
    if (!s.multisampled() && !s.buffer()) sources.push_back(nir_tex_src_for_ssa(nir_tex_src_lod, level));
    return emit(c, nir_texop_txs, s, nir_type_int, sources);
}
nir_def *sizeInTexels(const Call &c, const Shape &s, nir_def *slot) {
    return nir_i2f32(c.b(), nir_trim_vector(c.b(), sizeOfLevel(c, s, slot, nir_imm_int(c.b(), 0)), 2));
}

// The colour that a texture's codes stand for, see shader::TextureCodes. The coordinate is normalized; a layer may follow it.
nir_def *colourOfCodes(const Call &c, unsigned texture, const Shape &s, nir_def *codes, nir_def *coordinate) {
    static_assert(offsetof(shader::TextureCodes, alpha) == 48 && offsetof(shader::TextureCodes, planeIsAlpha) == 60);
    auto *b = c.b();
    const uint32_t at = c.t.stage.arguments.codesOffset(texture);
    nir_def *how = c.t.recordWords(at + offsetof(shader::TextureCodes, alpha), 4);
    if (s.dim == GLSL_SAMPLER_DIM_2D) {
        nir_def *plane = nir_channel(b, how, 2);
        codes = c.t.choose(nir_ine_imm(b, plane, 0), [&] {
            nir_def *second = emit(c, nir_texop_txl, s, nir_type_float, {nir_tex_src_for_ssa(nir_tex_src_texture_heap_offset, plane), nir_tex_src_for_ssa(nir_tex_src_sampler_heap_offset, c.t.plainSampler(VK_FILTER_LINEAR)),
                                                                         nir_tex_src_for_ssa(nir_tex_src_coord, coordinate), nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(b, 0))});
            return nir_bcsel(b, nir_ine_imm(b, nir_channel(b, how, 3), 0), nir_vector_insert_imm(b, codes, nir_channel(b, second, 0), 3),
                             nir_vec4(b, nir_channel(b, codes, 0), nir_channel(b, second, 0), nir_channel(b, second, 1), nir_channel(b, codes, 3)));
        }, codes);
    }
    nir_def *rows[3];
    for (unsigned row = 0; row < 3; ++row) {
        nir_def *m = c.t.recordWords(at + 16 * row, 4);
        rows[row] = nir_fadd(b, nir_fdot(b, nir_trim_vector(b, m, 3), nir_trim_vector(b, codes, 3)), nir_channel(b, m, 3));
    }
    nir_def *encoded = nir_vec(b, rows, 3);
    nir_def *colour = c.t.choose(nir_ine_imm(b, c.t.recordWords(at + offsetof(shader::TextureCodes, srgb), 1), 0), [&] {
        nir_def *size = nir_fabs(b, encoded), *curve = nir_fpow(b, nir_fmul_imm(b, nir_fadd_imm(b, size, 0.055), 1 / 1.055), nir_imm_float(b, 2.4f));
        return nir_fmul(b, nir_fsign(b, encoded), nir_bcsel(b, nir_fle_imm(b, size, 0.04045), nir_fmul_imm(b, size, 1 / 12.92), curve));
    }, encoded);
    nir_def *alpha = nir_fadd(b, nir_fmul(b, nir_channel(b, codes, 3), nir_channel(b, how, 0)), nir_channel(b, how, 1));
    return nir_vec4(b, nir_channel(b, colour, 0), nir_channel(b, colour, 1), nir_channel(b, colour, 2), alpha);
}

// (texture, sampler, [i32], coordinate, [layer], [reference], [dx, dy, least LOD], [has offset, offset], ...)
Value sample(const Call &c) {
    auto *b = c.b();
    auto name = c.name.split('.').first;
    const Shape s = shapeOf(c);
    const bool gather = name.starts_with("gather"), compare = name.contains("_compare_"), gradient = name.ends_with("_grad");
    const auto coded = c.t.codedTexture(c.operand(0));
    if (coded && (gather || compare)) c.refuse("does not take textures of video or BGR10_XR");
    Operands o{c};
    llvm::SmallVector<nir_tex_src, 10> sources;
    auto source = [&](nir_tex_src_type kind, nir_def *x) { sources.push_back(nir_tex_src_for_ssa(kind, x)); };
    nir_def *slot = o.slot();
    source(nir_tex_src_texture_heap_offset, slot);
    const auto constant = c.t.entry.samplers.find(o.peek()->stripPointerCasts());
    source(nir_tex_src_sampler_heap_offset, c.t.samplerSlot(o.peek(), samplesIntegers(c.call.getCalledFunction()->getName())));
    o.skip(s.depth ? 2 : 1);
    nir_def *coordinate = nir_f2f32(b, o.next());
    if (s.array) coordinate = append(b, coordinate, nir_u2f32(b, o.index()));
    source(nir_tex_src_coord, coordinate);
    if (coded && s.dim == GLSL_SAMPLER_DIM_2D && constant != c.t.entry.samplers.end() && constant->second.unnormalized) {
        nir_def *size = sizeInTexels(c, s, slot);
        coordinate = nir_fdiv(b, coordinate, s.array ? append(b, size, nir_imm_float(b, 1)) : size);
    }
    if (compare) source(nir_tex_src_comparator, nir_f2f32(b, o.next()));
    nir_texop op = gather ? nir_texop_tg4 : nir_texop_tex;
    auto leastLod = [&] {
        if (!o.peek()->getType()->isFloatTy()) return;
        if (!isZero(o.peek())) source(nir_tex_src_min_lod, o.next());
        else o.skip();
    };
    if (gradient) {
        op = nir_texop_txd;
        source(nir_tex_src_ddx, nir_f2f32(b, o.next()));
        source(nir_tex_src_ddy, nir_f2f32(b, o.next()));
        leastLod();
    }
    if (!s.cube()) {
        const bool offset = o.immediate();
        if (offset && !isZero(o.peek())) {
            nir_def *texels = o.signedIndex();
            source(nir_tex_src_offset, texels);
            if (coded && s.dim == GLSL_SAMPLER_DIM_2D) {
                nir_def *moved = nir_fdiv(b, nir_i2f32(b, texels), sizeInTexels(c, s, slot));
                coordinate = nir_fadd(b, coordinate, s.array ? append(b, moved, nir_imm_float(b, 0)) : moved);
            }
        } else o.skip();
    }
    unsigned component = 0;
    if (gather && !s.depth) component = o.immediate();
    if (!gather && !gradient) {
        const bool level = o.immediate();
        const bool none = isZero(o.peek());
        nir_def *lod = none ? (o.skip(), nir_imm_float(b, 0)) : nir_f2f32(b, o.next());
        if (level) op = nir_texop_txl, source(nir_tex_src_lod, lod);
        else if (!none) op = nir_texop_txb, source(nir_tex_src_bias, lod);
        leastLod();
        // Without derivatives a function samples the first level, moved by the bias.
        if (!level && c.t.entry.stage != shader::Stage::Fragment) {
            op = nir_texop_txl;
            if (none) source(nir_tex_src_lod, nir_imm_float(b, 0));
            else for (auto &x : sources) if (x.src_type == nir_tex_src_bias) x.src_type = nir_tex_src_lod;
        }
    }
    Texel texel = fetch(c, op, s, numberOf(c, texelOf(c)), sources, compare, component);
    if (coded) texel.value = colourOfCodes(c, *coded, s, texel.value, coordinate);
    return withResidency(c, texel);
}

// (coordinate, [face], [layer]) of a texel, as the coordinate NIR takes.
nir_def *texelCoordinate(const Call &c, const Shape &s, Operands &o) {
    auto *b = c.b();
    nir_def *coordinate = o.index();
    if (s.cube()) {
        nir_def *face = o.index();
        if (s.array) face = nir_iadd(b, face, nir_imul_imm(b, o.index(), 6));
        return append(b, coordinate, face);
    }
    return s.array ? append(b, coordinate, o.index()) : coordinate;
}

// A cube's faces are the layers of a 2D array to an operation that addresses texels.
Shape addressed(Shape s) {
    if (s.cube()) s.dim = GLSL_SAMPLER_DIM_2D, s.array = true;
    return s;
}

// A read takes a sampler for its address modes, and air.get_read_sampler() where the program gave none. Outside the level a read is zero.
nir_def *addressTexel(const Call &c, const Shape &s, nir_def *slot, nir_def *coordinate, nir_def *level, const llvm::Value *sampler) {
    auto *none = dyn_cast<llvm::CallInst>(sampler);
    if (isZero(sampler) || (none && none->getCalledFunction() && none->getCalledFunction()->getName() == "air.get_read_sampler")) return coordinate;
    // The language gives the argument for clamp_to_edge alone, so that is what a sampler stands for whose state only the running program knows.
    shader::SamplerState state{.addressU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if (auto constant = c.t.entry.samplers.find(sampler->stripPointerCasts()); constant != c.t.entry.samplers.end()) state = constant->second;
    const uint8_t modes[] = {state.addressU, state.addressV, state.addressW};
    auto *b = c.b();
    nir_def *last = nir_iadd_imm(b, sizeOfLevel(c, s, slot, level), -1);
    const unsigned axes = s.dim == GLSL_SAMPLER_DIM_3D ? 3 : s.dim == GLSL_SAMPLER_DIM_1D || s.buffer() ? 1 : 2;
    for (unsigned axis = 0; axis < axes; ++axis) {
        if (modes[axis] == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE)
            coordinate = nir_vector_insert_imm(b, coordinate, nir_iclamp(b, nir_channel(b, coordinate, axis), nir_imm_int(b, 0), nir_channel(b, last, axis)), axis);
        else if (modes[axis] != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER || state.borderColor != VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK)
            c.refuse("has a sampler with another address mode than clamp_to_edge and clamp_to_zero");
    }
    return coordinate;
}

// Reads a cube, whose descriptor takes directions only, by sampling a face at the centre of a texel.
Texel readCube(const Call &c, const Shape &s, nir_def *slot, nir_alu_type number, Operands &o, const llvm::Value *sampler) {
    auto *b = c.b();
    nir_def *texel = o.index(), *face = o.index(), *layer = s.array ? o.index() : nullptr, *level = o.at + 1 < c.count() ? o.index() : nir_imm_int(b, 0);
    if (sampler) texel = addressTexel(c, s, slot, texel, level, sampler);
    nir_def *size = sizeOfLevel(c, s, slot, level);
    nir_def *at = nir_fadd_imm(b, nir_fdiv(b, nir_fadd_imm(b, nir_fmul_imm(b, nir_u2f32(b, texel), 2), 1), nir_i2f32(b, nir_trim_vector(b, size, 2))), -1);
    nir_def *right = nir_channel(b, at, 0), *down = nir_channel(b, at, 1), *left = nir_fneg(b, right), *up = nir_fneg(b, down), *one = nir_imm_float(b, 1), *back = nir_imm_float(b, -1);
    nir_def *directions[] = {nir_vec3(b, one, up, left), nir_vec3(b, back, up, right), nir_vec3(b, right, one, down),
                             nir_vec3(b, right, back, up), nir_vec3(b, right, up, one), nir_vec3(b, left, up, back)};
    nir_def *direction = directions[0];
    for (unsigned i = 1; i < 6; ++i) direction = nir_bcsel(b, nir_ieq_imm(b, face, i), directions[i], direction);
    if (layer) direction = append(b, direction, nir_u2f32(b, layer));
    return fetch(c, nir_texop_txl, s, number, {nir_tex_src_for_ssa(nir_tex_src_texture_heap_offset, slot), nir_tex_src_for_ssa(nir_tex_src_sampler_heap_offset, c.t.plainSampler(VK_FILTER_NEAREST)),
                                               nir_tex_src_for_ssa(nir_tex_src_coord, direction), nir_tex_src_for_ssa(nir_tex_src_lod, nir_u2f32(b, level))});
}

constexpr uint64_t readWrite = 3;                      // the access operand: sample, read, write, read_write

struct Image {
    nir_def *slot, *coordinate;
    glsl_sampler_dim dim;
    bool array;
};
Image image(const Call &c, const Shape &s, nir_def *coordinate, nir_def *level = nullptr) {
    const Shape a = addressed(s);
    return {c.t.writableSlot(c.operand(0), level), nir_pad_vec4(c.b(), coordinate), a.dim, a.array};
}

// (texture, [sampler], [i32], coordinate, [face], [layer], [offset], level or sample, access); the sampler and the offset came with the
// residency.
Value read(const Call &c) {
    auto *b = c.b();
    const Shape s = shapeOf(c);
    const auto *sampler = c.call.getType()->isStructTy() && c.count() > 1 && c.operand(1)->getType()->isPointerTy() ? c.operand(1) : nullptr;
    Operands o{c};
    nir_def *slot = o.slot();
    if (sampler) o.skip();
    if (s.depth) o.skip();
    const uint64_t access = c.immediate(c.count() - 1);
    const auto number = numberOf(c, texelOf(c));
    const auto coded = c.t.codedTexture(c.operand(0));
    if (coded && (access == readWrite || number != nir_type_float || s.cube())) c.refuse("does not take textures of video or BGR10_XR");
    if (s.cube() && access != readWrite) return withResidency(c, readCube(c, s, slot, number, o, sampler));
    nir_def *coordinate = texelCoordinate(c, s, o);
    if (sampler && !s.cube() && !s.multisampled() && !s.buffer() && o.at + 3 == c.count()) {
        if (!isZero(o.peek())) {
            nir_def *offset = o.signedIndex();
            coordinate = nir_iadd(b, coordinate, s.array ? append(b, offset, nir_imm_int(b, 0)) : offset);
        } else o.skip();
    }
    nir_def *level = o.at + 1 < c.count() ? o.index() : nir_imm_int(b, 0);
    if (sampler) coordinate = addressTexel(c, s, slot, coordinate, level, sampler);
    if (access == readWrite) {                         // through the level's writable view, to see what this function wrote
        auto i = image(c, s, coordinate, level);
        nir_def *zero = nir_imm_int(b, 0);
        const auto type = nir_alu_type(number | 32);
        if (asksForResidency(c))
            return withResidency(c, withCode(c, nir_image_heap_sparse_load(b, 5, 32, i.slot, i.coordinate, zero, zero, .image_dim = i.dim, .image_array = i.array,
                                                                           .access = ACCESS_NON_UNIFORM, .dest_type = type)));
        return withResidency(c, {nir_image_heap_load(b, 4, 32, i.slot, i.coordinate, zero, zero, .image_dim = i.dim, .image_array = i.array,
                                                     .access = ACCESS_NON_UNIFORM, .dest_type = type)});
    }
    llvm::SmallVector<nir_tex_src, 4> sources{nir_tex_src_for_ssa(nir_tex_src_texture_heap_offset, slot), nir_tex_src_for_ssa(nir_tex_src_coord, coordinate)};
    if (s.multisampled()) sources.push_back(nir_tex_src_for_ssa(nir_tex_src_ms_index, level));
    else if (!s.buffer()) sources.push_back(nir_tex_src_for_ssa(nir_tex_src_lod, level));
    Texel texel = fetch(c, s.multisampled() ? nir_texop_txf_ms : nir_texop_txf, s, number, sources);
    if (coded) {
        nir_def *centre = nullptr;
        if (s.dim == GLSL_SAMPLER_DIM_2D) {
            centre = nir_fdiv(b, nir_fadd_imm(b, nir_u2f32(b, nir_trim_vector(b, coordinate, 2)), 0.5), sizeInTexels(c, s, slot));
            if (s.array) centre = append(b, centre, nir_u2f32(b, nir_channel(b, coordinate, 2)));
        }
        texel.value = colourOfCodes(c, *coded, s, texel.value, centre);
    }
    return withResidency(c, texel);
}

void store(nir_builder *b, const Image &i, nir_def *texel, nir_alu_type number) {
    if (texel->bit_size < 16) texel = number == nir_type_int ? nir_i2i32(b, texel) : nir_u2u32(b, texel);
    nir_image_heap_store(b, i.slot, i.coordinate, nir_imm_int(b, 0), nir_pad_vec4(b, texel), nir_imm_int(b, 0), .image_dim = i.dim, .image_array = i.array,
                         .access = gl_access_qualifier(ACCESS_NON_READABLE | ACCESS_NON_UNIFORM), .src_type = nir_alu_type(number | texel->bit_size));
}

// (texture, coordinate, [face], [layer], texel, [level], access)
Value write(const Call &c) {
    auto *b = c.b();
    if (c.t.codedTexture(c.operand(0))) c.refuse("does not take textures of video or BGR10_XR");
    const Shape s = shapeOf(c);
    Operands o{c};
    o.skip();
    nir_def *coordinate = texelCoordinate(c, s, o);
    auto *t = o.peek()->getType();
    nir_def *texel = o.next(), *level = !s.buffer() && o.at + 1 < c.count() && !isZero(o.peek()) ? o.index() : nullptr;
    const auto number = numberOf(c, t);
    if (texel->bit_size == 64) texel = nir_unpack_64_2x32(b, nir_channel(b, texel, 0));
    store(b, image(c, s, coordinate, level), texel, number);
    return {};
}

// (texture, place of a member in the first pixel of the imageblock, has size, zero, size, coordinate, [face], [layer], level, false, access)
Value writeSlice(const Call &c) {
    auto *b = c.b();
    if (c.t.codedTexture(c.operand(0))) c.refuse("does not take textures of video or BGR10_XR");
    const Shape s = shapeOf(c);
    if (addressed(s).dim != GLSL_SAMPLER_DIM_2D) c.refuse("writes to another texture than a 2D or cube texture");
    auto name = c.name.rsplit('.').second;                                  // half4 is v4f16
    const unsigned lanes = name.consume_front("v") ? name.front() - '0' : 1;
    if (lanes > 1) name = name.drop_front();
    auto &context = c.call.getContext();
    auto *lane = name == "f32" ? llvm::Type::getFloatTy(context) : name == "f16" ? llvm::Type::getHalfTy(context) : name == "i32" ? llvm::Type::getInt32Ty(context)
               : name == "i16" ? llvm::Type::getInt16Ty(context) : name == "i8" ? llvm::Type::getInt8Ty(context) : nullptr;
    if (!lane) c.refuse();
    auto *type = lanes > 1 ? static_cast<llvm::Type *>(llvm::FixedVectorType::get(lane, lanes)) : lane;

    PixelBlock block(c.t);
    block.start = c.def(1);
    nir_def *size[] = {block.size[0], block.size[1]};
    if (c.immediate(2))
        for (unsigned i = 0; i < 2; ++i) size[i] = nir_u2u32(b, nir_channel(b, c.def(4), i));
    Operands o{c, 5};
    nir_def *corner = texelCoordinate(c, s, o), *level = isZero(o.peek()) ? nullptr : o.index();
    Image i = image(c, s, corner, level);
    corner = i.coordinate;
    // One thread calls it for all of the threadgroup.
    c.t.repeat(size[1], [&](nir_def *y) {
        c.t.repeat(size[0], [&](nir_def *x) {
            auto *member = nir_build_deref_cast(b, block.at(b, x, y), block.mode, c.t.stored(type), 0);
            i.coordinate = nir_iadd(b, corner, nir_pad_vector_imm_int(b, nir_vec2(b, x, y), 0, 4));
            store(b, i, c.t.load(member, type, 0).def, numberOf(c, type));
        });
    });
    return {};
}

// atomic_<operation>_explicit_<texture>: (texture, coordinate, [layer], [offset], value, order, access); a store has its value first, and a
// compare-exchange before the value a pointer to the expected one, where it leaves the old one, and after it another order.
Value atomic(const Call &c) {
    auto *b = c.b();
    const Shape s = shapeOf(c);
    auto operation = c.name.drop_front(strlen("atomic_")).split("_explicit").first;
    operation.consume_front("fetch_");
    const bool isSigned = c.name.contains(".s.");
    Operands o{c};
    o.skip();
    nir_def *value = operation == "store" ? o.next() : nullptr, *coordinate = texelCoordinate(c, s, o);
    const unsigned rest = operation == "load" || operation == "store" ? 2 : operation == "compare_exchange_weak" ? 5 : 3;
    if (o.at + rest < c.count()) {
        if (!isZero(o.peek())) coordinate = nir_iadd(b, coordinate, s.array ? append(b, o.signedIndex(), nir_imm_int(b, 0)) : o.signedIndex());
        else o.skip();
    }
    auto i = image(c, s, coordinate);
    nir_def *zero = nir_imm_int(b, 0);
    constexpr auto access = gl_access_qualifier(ACCESS_COHERENT | ACCESS_NON_UNIFORM);
    const auto number = nir_alu_type((isSigned ? nir_type_int : nir_type_uint) | 32);
    const unsigned bits = c.name.ends_with("i64") ? 64 : 32;
    const auto format = bits == 64 ? PIPE_FORMAT_R64_UINT : isSigned ? PIPE_FORMAT_R32_SINT : PIPE_FORMAT_R32_UINT;
    if (operation == "load")
        return {c.t.fit(nir_image_heap_load(b, 4, 32, i.slot, i.coordinate, zero, zero, .image_dim = i.dim, .image_array = i.array, .format = format, .access = access, .dest_type = number), c.call.getType())};
    if (operation == "store") {
        nir_image_heap_store(b, i.slot, i.coordinate, zero, value, zero, .image_dim = i.dim, .image_array = i.array, .format = format, .access = access, .src_type = number);
        return {};
    }
    if (operation == "compare_exchange_weak" && bits == 32) {
        auto *texel = c.operand(o.at + 1)->getType();
        auto *expected = c.t.deref(o.peek(), texel);
        o.skip();
        nir_def *was = nir_channel(b, nir_load_deref(b, expected), 0), *next = nir_channel(b, o.next(), 0);
        nir_def *old = nir_image_heap_atomic_swap(b, 32, i.slot, i.coordinate, zero, was, next, .image_dim = i.dim, .image_array = i.array, .format = format, .access = access,
                                                  .atomic_op = nir_atomic_op_cmpxchg);
        nir_store_deref(b, expected, nir_vec4(b, old, zero, zero, nir_imm_int(b, 1)), 15);
        return {nir_ieq(b, old, was)};
    }
    static constexpr std::pair<const char *, nir_atomic_op> operations[] = {
        {"add", nir_atomic_op_iadd}, {"sub", nir_atomic_op_iadd}, {"and", nir_atomic_op_iand}, {"or", nir_atomic_op_ior}, {"xor", nir_atomic_op_ixor}, {"exchange", nir_atomic_op_xchg}};
    std::optional<nir_atomic_op> op;
    for (auto [spelled, each] : operations) if (operation == spelled) op = each;
    if (operation == "min") op = isSigned ? nir_atomic_op_imin : nir_atomic_op_umin;
    if (operation == "max") op = isSigned ? nir_atomic_op_imax : nir_atomic_op_umax;
    if (!op || o.peek()->getType()->getScalarSizeInBits() != bits) c.refuse();
    value = nir_channel(b, o.next(), 0);
    if (operation == "sub") value = nir_ineg(b, value);
    auto change = [&] {
        return nir_image_heap_atomic(b, bits, i.slot, i.coordinate, zero, value, .image_dim = i.dim, .image_array = i.array, .format = format, .access = access, .atomic_op = *op);
    };
    if (bits == 64) return c.atomic64(change), Value{};
    return {nir_vec4(b, change(), zero, zero, nir_imm_int(b, 1))};
}

Value query(const Call &c) {
    auto *b = c.b();
    const Shape s = shapeOf(c);
    Operands o{c};
    nir_def *slot = o.slot();
    const auto texture = nir_tex_src_for_ssa(nir_tex_src_texture_heap_offset, slot);
    if (c.name.starts_with("get_num_mip_levels")) return {emit(c, nir_texop_query_levels, s, nir_type_int, texture)};
    if (c.name.starts_with("get_num_samples")) return {emit(c, nir_texop_texture_samples, s, nir_type_int, texture)};
    nir_def *size = sizeOfLevel(c, s, slot, o.at < c.count() ? o.index() : nir_imm_int(b, 0));
    const unsigned lane = c.name.starts_with("get_width") ? 0 : c.name.starts_with("get_height") ? (s.cube() ? 0 : 1) : size->num_components - 1;
    return {nir_channel(b, size, lane)};
}

// calculate_<clamped|unclamped>_lod: (texture, sampler, coordinate, access)
Value levelOfDetail(const Call &c) {
    auto *b = c.b();
    Shape s = shapeOf(c);
    Operands o{c};
    nir_tex_src sources[] = {nir_tex_src_for_ssa(nir_tex_src_texture_heap_offset, o.slot()), nir_tex_src_for_ssa(nir_tex_src_sampler_heap_offset, o.slot()), {}};
    s.array = false;
    sources[2] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_f2f32(b, o.next()));
    return {nir_channel(b, emit(c, nir_texop_lod, s, nir_type_float, sources), c.name.starts_with("calculate_clamped") ? 0 : 1)};
}

}  // namespace

Value emitTexture(const Call &c) {
    auto starts = [&](const char *prefix) { return c.name.starts_with(prefix); };
    if (starts("sample_") || starts("gather_")) return sample(c);
    if (starts("read_")) return read(c);
    if (starts("write_imageblock_slice_")) return writeSlice(c);
    if (starts("write_")) return write(c);
    if (starts("atomic_")) return atomic(c);
    if (starts("calculate_")) return levelOfDetail(c);
    return query(c);
}

}  // namespace compiler
