// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tile functions: compute functions that a render pass runs between its draws, a threadgroup for each tile, and the imageblocks by which they
// reach the attachments there.
#include "builtins.h"

namespace compiler {

static nir_def *loadTiles(nir_builder *b, shader::Stage stage, const shader::Arguments &arguments, uint32_t offset, unsigned words) {
    nir_def *tiles = loadRecord(b, stage, arguments.drawOffset() + offsetof(shader::PassArguments, tiles), 2);
    return loadArguments(b, nir_pack_64_2x32(b, tiles), offset, words);
}

nir_def *Translator::tileWords(uint32_t offset, unsigned words) {
    if (key.takesCommands) throw Refusal("Imageblocks and the threadgroup memory of a render pass are not supported with indirect command buffers");
    stage.arguments.readsTiles = 1;
    return loadTiles(&b, entry.stage, stage.arguments, offset, words);
}

nir_def *Translator::pixel() { return nir_f2u32(&b, nir_trim_vector(&b, nir_load_frag_coord(&b), 2)); }

nir_def *Translator::tile() {
    if (isTile()) return nir_trim_vector(&b, nir_load_workgroup_id(&b), 2);
    return nir_ushr(&b, pixel(), nir_ufind_msb(&b, tileWords(offsetof(shader::Tiles, size), 2)));       // a power of two
}

nir_def *Translator::tileMemory(nir_def *offset) {
    nir_def *at = tile(), *row = nir_imul(&b, nir_channel(&b, at, 1), tileWords(offsetof(shader::Tiles, count), 1));
    nir_def *place = nir_iadd(&b, nir_imul(&b, nir_iadd(&b, row, nir_channel(&b, at, 0)), tileWords(offsetof(shader::Tiles, tileBytes), 1)), offset);
    return nir_iadd(&b, nir_pack_64_2x32(&b, tileWords(offsetof(shader::Tiles, threadgroupMemory), 2)), nir_u2u64(&b, place));
}

// What Turnip cannot know of a tile function's grid, which is the pass. The hardware numbers the tiles that it renders at a time from zero.
static bool readTiles(nir_builder *b, nir_intrinsic_instr *i, void *data) {
    auto &arguments = *static_cast<const shader::Arguments *>(data);
    b->cursor = nir_after_instr(&i->instr);
    auto deep = [&](nir_def *two, int depth) { return nir_vector_insert_imm(b, nir_pad_vector(b, two, 3), nir_imm_int(b, depth), 2); };
    switch (i->intrinsic) {
    case nir_intrinsic_load_workgroup_size:
        nir_def_replace(&i->def, nir_u2uN(b, deep(loadRecord(b, shader::Stage::Compute, arguments.drawOffset() + offsetof(shader::PassArguments, threads), 2), 1), i->def.bit_size));
        return true;
    case nir_intrinsic_load_num_workgroups:
        nir_def_replace(&i->def, nir_u2uN(b, deep(loadTiles(b, shader::Stage::Compute, arguments, offsetof(shader::Tiles, count), 2), 1), i->def.bit_size));
        return true;
    case nir_intrinsic_load_workgroup_id:
        nir_def_rewrite_uses_after(&i->def, nir_iadd(b, &i->def, deep(loadTiles(b, shader::Stage::Compute, arguments, offsetof(shader::Tiles, first), 2), 0)));
        return true;
    default: return false;
    }
}

// A tile function's quads are two threads wide and high. In that mode the hardware counts through blocks of 4 by 4 threads, or of 2 where the
// threadgroup is no multiple of 4.
nir_def *Translator::tileThread() {
    nir_def *size = nir_ushr_imm(&b, nir_load_workgroup_size(&b), 1), *at = nir_load_local_invocation_id(&b), *quad = nir_ushr_imm(&b, at, 1);
    nir_def *shift = nir_isub_imm(&b, 1, nir_iand_imm(&b, size, 1));      // of blocks, in quads
    nir_def *within = nir_iand(&b, quad, shift), *block = nir_ushr(&b, quad, shift), *blocks = nir_ushr(&b, size, shift);
    auto x = [&](nir_def *v) { return nir_channel(&b, v, 0); };
    auto y = [&](nir_def *v) { return nir_channel(&b, v, 1); };
    nir_def *index = nir_iadd(&b, nir_imul(&b, y(block), x(blocks)), x(block));
    index = nir_ior(&b, nir_ishl(&b, index, y(shift)), y(within));
    index = nir_ior(&b, nir_ishl(&b, index, x(shift)), x(within));
    return nir_ior(&b, nir_ishl_imm(&b, index, 2), nir_ior(&b, nir_ishl_imm(&b, nir_iand_imm(&b, y(at), 1), 1), nir_iand_imm(&b, x(at), 1)));
}

void Translator::placeTiles() {
    shader->info.derivative_group = DERIVATIVE_GROUP_QUADS;
    const nir_lower_compute_system_values_options withoutBase{};
    NIR_PASS(_, shader, nir_lower_compute_system_values, &withoutBase);
    NIR_PASS(_, shader, nir_shader_intrinsics_pass, readTiles, nir_metadata_control_flow, &stage.arguments);
}

// ---- implicit layouts: the attachments themselves

namespace {

struct Texel {
    unsigned attachment;
    nir_def *at;                                       // in the pass
};
Texel texelOf(const Call &c, unsigned first) {         // the operands from there: the attachment, the coordinate in the tile
    if (!c.t.isTile()) c.refuse("is only there in a tile function of a render pass");
    if (c.t.key.samples > 1)
        c.refuse("is not supported in a pass with " + std::to_string(c.t.key.samples) + " samples a pixel, of which the GPU's compute functions cannot write one");
    const unsigned attachment = c.immediate(first);
    if (attachment > 7) c.refuse("names colour attachment " + std::to_string(attachment) + ", above Metal's limit");
    auto *b = c.b();
    nir_def *corner = nir_imul(b, c.t.tile(), c.t.tileWords(offsetof(shader::Tiles, size), 2));
    return {attachment, nir_pad_vec4(b, nir_iadd(b, corner, nir_u2u32(b, c.def(first + 1))))};
}

}  // namespace

// (attachment, coordinate, sample or colour, which of them)
Value loadImageblock(const Call &c) {
    auto *b = c.b();
    auto *t = c.call.getType();
    const Texel texel = texelOf(c, 0);
    c.t.stage.readsAttachments |= 1u << texel.attachment;
    nir_def *zero = nir_imm_int(b, 0);
    nir_def *color = nir_image_load(b, 4, 32, nir_imm_int(b, texel.attachment), texel.at, zero, zero, .image_dim = GLSL_SAMPLER_DIM_2D,
                                    .dest_type = nir_alu_type(c.t.numberOf(texel.attachment, t) | 32));
    return {c.t.fit(c.t.decoded(texel.attachment, color), t)};
}

// (value, attachment, coordinate, sample or colour, which of them), or the last a mask of samples
Value storeImageblock(const Call &c) {
    auto *b = c.b();
    const Texel texel = texelOf(c, 1);
    const auto number = c.t.numberOf(texel.attachment, c.operand(0)->getType());
    c.t.stage.writesAttachments |= 1u << texel.attachment;
    nir_def *zero = nir_imm_int(b, 0), *color = c.t.encoded(texel.attachment, c.def(0));
    if (color->bit_size < 16) color = number == nir_type_int ? nir_i2i32(b, color) : nir_u2u32(b, color);
    auto store = [&] {
        nir_image_store(b, nir_imm_int(b, texel.attachment), texel.at, zero, nir_pad_vec4(b, color), zero, .image_dim = GLSL_SAMPLER_DIM_2D,
                        .access = ACCESS_NON_READABLE, .src_type = nir_alu_type(number | color->bit_size));
    };
    if (c.name.contains(".mask.")) c.t.when(nir_test_mask(b, c.def(3), 1), store);
    else store();
    return {};
}

// ---- explicit layouts: memory for all pixels of a render pass, see shader::Tiles, or else threadgroup memory

PixelBlock::PixelBlock(Translator &t) : mode(t.inPass() ? nir_var_mem_global : nir_var_mem_shared) {
    auto *b = &t.b;
    if (t.inPass()) {
        nir_def *side = t.tileWords(offsetof(shader::Tiles, size), 2), *across = t.tileWords(offsetof(shader::Tiles, count), 1);
        for (unsigned i = 0; i < 2; ++i) size[i] = nir_channel(b, side, i);
        pixelBytes = t.tileWords(offsetof(shader::Tiles, pixelBytes), 1);
        rowBytes = nir_imul(b, nir_imul(b, across, size[0]), pixelBytes);
        start = nir_pack_64_2x32(b, t.tileWords(offsetof(shader::Tiles, imageblocks), 2));
        if (!t.isTile()) return;
        nir_def *corner = nir_imul(b, t.tile(), side);
        start = at(b, nir_channel(b, corner, 0), nir_channel(b, corner, 1));
        return;
    }
    const shader::Arguments &arguments = t.stage.arguments;
    if (!(arguments.threadgroupBuffers >> shader::imageblockMemory)) throw Refusal("The function has no imageblock with an explicit layout");
    nir_def *word = t.recordWords(arguments.threadgroupOffset(shader::imageblockMemory), 1);
    start = nir_ishl_imm(b, nir_iand_imm(b, word, 0x7ff), 4);
    for (unsigned i = 0; i < 2; ++i) size[i] = nir_iadd_imm(b, nir_ubitfield_extract_imm(b, word, 11 + 10 * i, 10), 1);
    pixelBytes = nir_imm_int(b, t.stage.imageblockBytes);
    rowBytes = nir_imul(b, size[0], pixelBytes);
}

nir_def *PixelBlock::at(nir_builder *b, nir_def *x, nir_def *y) const {
    return nir_iadd(b, start, nir_u2uN(b, nir_iadd(b, nir_imul(b, y, rowBytes), nir_imul(b, x, pixelBytes)), start->bit_size));
}

// (coordinate, sample or colour, which of them): the address of the pixel
Value imageblockData(const Call &c) {
    auto *b = c.b();
    nir_def *place = nir_u2u32(b, c.def(0));
    return {PixelBlock(c.t).at(b, nir_channel(b, place, 0), nir_channel(b, place, 1))};
}

Value imageblockSize(const Call &c) {
    const bool height = c.name == "get_imageblock_height";
    nir_def *size = c.t.isTile() ? c.t.tileWords(offsetof(shader::Tiles, size) + 4 * height, 1) : PixelBlock(c.t).size[height];
    return {c.t.fit(size, c.call.getType())};
}

// What a fragment function takes of its pixel or leaves there. That may be a part of the layout, whose members have the same names.
void Translator::eachOfPixel(const Item &item, llvm::Type *t, llvm::function_ref<void(unsigned, llvm::Type *, nir_deref_instr *)> visit) {
    if (key.samples > 1) throw Refusal("The imageblock " + item.name() + " is not supported in a pass with " + std::to_string(key.samples) + " samples a pixel");
    auto *structure = dyn_cast<llvm::StructType>(t);
    if (!structure) throw Refusal("The imageblock " + item.name() + " has a form that is not supported");
    const auto here = item.members("struct_type_info"), all = item.members(item.has("imageblock_master") ? "imageblock_master" : "struct_type_info");
    const uint32_t align = item.value("arg_type_align_size").value_or(4);
    for (auto &member : all) stage.imageblockBytes = std::max<uint32_t>(stage.imageblockBytes, llvm::alignTo(member.offset + member.bytes, align));
    stage.ordered = true;
    nir_def *at = pixel(), *place = PixelBlock(*this).at(&b, nir_channel(&b, at, 0), nir_channel(&b, at, 1));
    for (auto &member : here) {
        auto found = llvm::find_if(all, [&](auto &one) { return one.name == member.name; });
        if (found == all.end()) throw Refusal("The imageblock " + item.name() + " has no member " + member.name.str());
        const unsigned index = layout.getStructLayout(structure)->getElementContainingOffset(member.offset);
        auto *type = structure->getElementType(index);
        visit(index, type, nir_build_deref_cast(&b, nir_iadd_imm(&b, place, found->offset), nir_var_mem_global, stored(type), 0));
    }
}

}  // namespace compiler
