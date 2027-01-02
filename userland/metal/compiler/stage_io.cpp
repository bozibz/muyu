// SPDX-License-Identifier: BSD-2-Clause-Patent
// How a stage finds its arguments and hands on its results: the argument record of shader_abi.h, varyings, system values,
// attachments.
#include "builtins.h"

#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/xxhash.h"

#include "compiler/nir/nir_deref.h"
#include "compiler/nir/nir_format_convert.h"

#include <cstdlib>
#include <limits>

namespace compiler {

using llvm::cast, llvm::dyn_cast, llvm::isa;

namespace {

const glsl_type *vector(glsl_base_type base, unsigned lanes) { return glsl_vector_type(base, lanes); }

bool isResource(llvm::StringRef kind) {
    return kind == "buffer" || kind == "indirect_buffer" || kind == "visible_function_table" || kind == "intersection_function_table" ||
           kind == "primitive_acceleration_structure" || kind == "instance_acceleration_structure" || kind == "tensor" || kind == "texture" || kind == "sampler";
}

// BGR10_XR, see shader::ColorCode.
constexpr double codesPerUnit = 510.0 / 1023, codeOfZero = 384.0 / 1023;

nir_def *encode(nir_builder *b, nir_def *x, shader::ColorCode code) {
    x = nir_f2f32(b, x);
    nir_def *alpha = x->num_components == 4 ? nir_channel(b, x, 3) : nir_imm_float(b, 1);
    nir_def *codes = nir_fmul_imm(b, nir_trim_vector(b, x, std::min<unsigned>(x->num_components, 3)), codesPerUnit);
    if (code == shader::ColorCode::Coded) codes = nir_fadd_imm(b, codes, codeOfZero);
    if (code == shader::ColorCode::CodedTimesAlpha) codes = nir_fadd(b, codes, nir_fmul_imm(b, alpha, codeOfZero));
    return x->num_components == 4 ? nir_vector_insert_imm(b, nir_pad_vec4(b, codes), alpha, 3) : codes;
}

nir_def *groupsIn(nir_builder *b, nir_def *size, nir_def *threads) {     // of so many threads, in a threadgroup of this size
    nir_def *total = nir_imul(b, nir_imul(b, nir_channel(b, size, 0), nir_channel(b, size, 1)), nir_channel(b, size, 2));
    return nir_udiv(b, nir_iadd(b, total, nir_iadd_imm(b, threads, -1)), threads);
}

bool fsPrefetchEnabled() {
    const char *env = std::getenv("TURNIP_METAL_FS_PREFETCH");
    return !(env && env[0] == '0' && env[1] == '\0');
}

// Metal interpolates an infinite varying as the largest finite number of its sign (measured on an M3 Max). bary.f makes a NaN of it.
nir_def *finite(nir_builder *b, nir_def *x) {
    constexpr double most = std::numeric_limits<float>::max();
    return nir_fmax(b, nir_fmin(b, x, nir_imm_floatN_t(b, most, x->bit_size)), nir_imm_floatN_t(b, -most, x->bit_size));
}

}  // namespace

// ---- the argument record

// Of any level, clamped to the edge.
static shader::SamplerState plain(VkFilter filter) {
    return {.minFilter = uint8_t(filter), .magFilter = uint8_t(filter), .addressU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxAnisotropy = 1, .mipmapped = 1, .lodMax = 1000};
}

static shader::SamplerState unfiltered(shader::SamplerState state) {
    state.minFilter = state.magFilter = VK_FILTER_NEAREST;
    state.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    return state;
}

// Which constexpr samplers the uses of one ask for: textures of integers are not filtered.
static void addSamplers(const llvm::Value *sampler, const shader::SamplerState &state, llvm::function_ref<void(const shader::SamplerState &)> add) {
    for (auto *user : sampler->users()) {
        auto *call = dyn_cast<llvm::CallInst>(user);
        if (isa<llvm::ConstantExpr>(user)) addSamplers(user, state, add);
        else add(call && call->getCalledFunction() && samplesIntegers(call->getCalledFunction()->getName()) ? unfiltered(state) : state);
    }
}

nir_def *Translator::constantSampler(const shader::SamplerState &state) {
    auto *found = llvm::find(llvm::make_range(stage.constantSampler, stage.constantSampler + stage.constantSamplers), state);
    return recordWords(stage.arguments.samplerOffset(16 + (found - stage.constantSampler)), 1);
}
nir_def *Translator::plainSampler(VkFilter filter) { return constantSampler(plain(filter)); }

// The MTLResourceID of the texture at a slot of the record.
static nir_def *textureID(nir_builder *b, nir_def *slot) { return nir_pack_64_2x32_split(b, slot, nir_imm_int(b, 1)); }

nir_def *Translator::writableSlot(const llvm::Value *texture, nir_def *level) {
    nir_def *id = def(texture), *slot = nir_unpack_64_2x32_split_x(&b, id), *apart = nir_unpack_64_2x32_split_y(&b, id);
    auto *made = nir_def_instr(id)->type == nir_instr_type_alu ? nir_def_as_alu(id) : nullptr;
    if (made && made->op == nir_op_pack_64_2x32_split && nir_src_is_const(made->src[1].src) && nir_src_as_uint(made->src[1].src) == 1)
        return nir_iadd_imm(&b, level ? nir_iadd(&b, slot, level) : slot, shader::writableSlot(0));
    return nir_iadd(&b, nir_imul24(&b, apart, level ? nir_iadd_imm(&b, level, 1) : nir_imm_int(&b, 1)), slot);
}

nir_def *Translator::samplerSlot(const llvm::Value *sampler, bool integers) {
    auto constant = entry.samplers.find(sampler->stripPointerCasts());
    return integers && constant != entry.samplers.end() ? constantSampler(unfiltered(constant->second)) : heapSlot(sampler);
}

// Whether the function points at arrays of resources that it made itself.
static bool keepsPrivateResources(const llvm::Module &module) {
    for (auto &function : module)
        for (auto &i : llvm::instructions(function))
            if (auto *cast = dyn_cast<llvm::AddrSpaceCastInst>(&i); cast && cast->getDestAddressSpace() == Resources && isa<llvm::AllocaInst>(cast->getPointerOperand()->stripInBoundsOffsets()))
                return true;
    return false;
}

static void refuseAliased(const Item &imageblock) {
    for (auto *key : {"alias_implicit_imageblock", "alias_implicit_imageblock_color"})
        if (imageblock.has(key)) throw Refusal("The imageblock " + imageblock.name() + ", which shares the memory of colour attachments, is not supported");
}

// Every index has to be known before the first argument is read, because each one's place depends on the others.
void Translator::assignArguments() {
    privateResources = keepsPrivateResources(module);
    auto &a = stage.arguments;
    for (auto &input : entry.inputs) {
        if (input.kind() == "imageblock" && input.semantic() == "explicit") {        // which the calls do not name
            const auto what = [&] { return "The imageblock " + input.name() + ", which has an explicit layout, is not supported "; };
            if (key.takesCommands) throw Refusal(what() + "with indirect command buffers");
            if (key.samples > 1) throw Refusal(what() + "in a pass with " + std::to_string(key.samples) + " samples a pixel");
            stage.imageblockBytes = input.value("imageblock_data_size").value_or(0);
            if (!isTile()) a.threadgroupBuffers |= 1u << shader::imageblockMemory;
        }
        refuseAliased(input);
        if (input.argument->use_empty()) continue;
        if (input.kind() == "buffer_stride") a.strides |= 1u << input.location();
        if (!isResource(input.kind())) continue;
        stage.ordered |= input.has("raster_order_group");
        const bool written = input.has("write") || input.has("read_write");
        const unsigned first = input.location(), end = first + input.count();
        const unsigned limit = input.kind() == "texture" ? 128 : input.kind() == "sampler" ? 16 : 31;
        if (end > limit) throw Refusal("The argument " + input.name() + " has an index above Metal's limit");
        for (unsigned n = first; n < end; ++n) {
            if (input.kind() == "texture") {
                a.textures[n / 64] |= uint64_t(1) << n % 64;
                if (written) a.writtenTextures[n / 64] |= uint64_t(1) << n % 64;
            } else if (input.kind() == "sampler") a.samplers |= 1u << n;
            else if (input.argument->getType()->isPointerTy() && input.argument->getType()->getPointerAddressSpace() == Threadgroup) a.threadgroupBuffers |= 1u << n;
            else {
                a.buffers |= 1u << n;
                if (written) a.writtenBuffers |= 1u << n;
            }
        }
    }
    a.codedTextures = key.codedTextures & a.textures[0];
    a.readsTiles = isTile();
    if (key.takesCommands && entry.stage == shader::Stage::Compute) a = a.ofCommands();
    a.buffersApart = key.takesCommands;
    std::vector<shader::SamplerState> samplers;
    auto add = [&](const shader::SamplerState &state) { if (!llvm::is_contained(samplers, state)) samplers.push_back(state); };
    for (auto &[sampler, state] : entry.samplers) addSamplers(sampler, state, add);
    if (a.codedTextures) add(plain(VK_FILTER_LINEAR));
    auto readsCube = [](const llvm::Function &f) { return !f.use_empty() && (f.getName().starts_with("air.read_texture_cube") || f.getName().starts_with("air.read_depth_cube")); };
    if (llvm::any_of(module.functions(), readsCube)) add(plain(VK_FILTER_NEAREST));
    if (samplers.size() > 16) throw Refusal("The function has more than 16 constexpr samplers");
    llvm::copy(samplers, stage.constantSampler);
    stage.constantSamplers = samplers.size();
    a.samplers |= ((1u << samplers.size()) - 1) << 16;

    // Candidate fragment slots eligible for direct descriptor set 2 (constant-index SP_FS_PREFETCH on A735).
    stage.directTextures = 0;
    stage.directSamplers = 0;
    if (entry.stage == shader::Stage::Fragment && !privateResources && !key.takesCommands && fsPrefetchEnabled()) {
        for (unsigned n = 0; n < shader::directTextureCount; ++n)
            if ((a.textures[0] >> n & 1) && !(a.writtenTextures[0] >> n & 1) && !(a.codedTextures >> n & 1))
                stage.directTextures |= uint8_t(1u << n);
        for (unsigned n = 0; n < shader::directSamplerCount; ++n)
            if (a.samplers >> n & 1)
                stage.directSamplers |= uint8_t(1u << n);
        for (unsigned n = 0; n < shader::directConstSamplerCount; ++n)
            if (a.samplers >> (16 + n) & 1)
                stage.directSamplers |= uint8_t(1u << (4 + n));
    }
}

nir_def *pushConstant(nir_builder *b, uint32_t offset, unsigned words) {
    return nir_load_push_constant(b, words, 32, nir_imm_int(b, offset), .base = 0, .range = offset + 4 * words);
}

static nir_def *recordAddress(nir_builder *b, shader::Stage stage) { return nir_pack_64_2x32(b, pushConstant(b, shader::recordAddressOffset(stage), 2)); }

nir_def *loadArguments(nir_builder *b, nir_def *address, uint32_t offset, unsigned words, nir_def *more) {
    auto *g = vector(GLSL_TYPE_UINT, words);
    auto *record = nir_build_deref_cast_with_alignment(b, address, nir_var_mem_global, glsl_array_type(g, 0, 4), 0, 16, 0);
    nir_def *index = nir_imm_int64(b, offset / 4);
    if (more) index = nir_iadd(b, index, nir_u2u64(b, nir_ushr_imm(b, more, 2)));
    return nir_load_deref_with_access(b, nir_build_deref_array(b, record, index), gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE));
}

nir_def *loadRecord(nir_builder *b, shader::Stage stage, uint32_t offset, unsigned words, nir_def *more) {
    return loadArguments(b, recordAddress(b, stage), offset, words, more);
}

nir_def *loadPushed(nir_builder *b, uint32_t constant, uint32_t offset, unsigned words) {
    return loadArguments(b, nir_pack_64_2x32(b, pushConstant(b, constant, 2)), offset, words);
}
static nir_def *loadCommandGrid(nir_builder *b, uint32_t offset, unsigned words) { return loadPushed(b, shader::commandGridOffset, offset, words); }

// What the hardware is told of a dispatch and Turnip is not, as it is a command that says it.
static bool readCommandGrid(nir_builder *b, nir_intrinsic_instr *i, void *) {
    const bool isSize = i->intrinsic == nir_intrinsic_load_workgroup_size;
    if (!isSize && i->intrinsic != nir_intrinsic_load_num_workgroups) return false;
    b->cursor = nir_before_instr(&i->instr);
    constexpr uint32_t size = offsetof(shader::CommandGrid, threadsPerThreadgroup), groups = offsetof(shader::CommandGrid, threadgroups);
    nir_def *three = loadCommandGrid(b, isSize ? size : groups, 3);
    nir_def_replace(&i->def, nir_u2uN(b, three, i->def.bit_size));
    return true;
}
void Translator::readCommandGrids() {
    const nir_lower_compute_system_values_options withoutBase{};
    NIR_PASS(_, shader, nir_lower_compute_system_values, &withoutBase);
    NIR_PASS(_, shader, nir_shader_intrinsics_pass, readCommandGrid, nir_metadata_control_flow, nullptr);
}

// Where the threadgroup memory of a command's buffer starts, see shader::CommandGrid.
nir_def *Translator::boundMemory(unsigned index) {
    nir_def *start = nir_imm_int(&b, stage.threadgroupBytes);
    for (unsigned below = 0; below < index; ++below) {
        nir_def *length = loadCommandGrid(&b, sizeof(shader::CommandGrid) + 4 * below, 1);
        start = nir_iadd(&b, start, nir_iand_imm(&b, nir_iadd_imm(&b, length, 15), ~15u));
    }
    return start;
}

nir_def *addPushed(nir_builder *b, const shader::CompileKey &key, nir_def *base, uint32_t offset) {
    return key.takesCommands ? nir_iadd(b, base, pushConstant(b, offset, 1)) : base;
}

nir_def *loadInstance(nir_builder *b, nir_def *base) {
    nir_def *instance = nir_load_instance_id(b);
    return b->shader->options->instance_id_includes_base_index ? instance : nir_iadd(b, instance, base);
}

uint32_t Translator::recordOffset(const Input &input, unsigned index) {
    auto &a = stage.arguments;
    if (input.kind() == "texture") return a.textureOffset(index);
    if (input.kind() == "sampler") return a.samplerOffset(index);
    return input.argument->getType()->isPointerTy() && input.argument->getType()->getPointerAddressSpace() == Threadgroup ? a.threadgroupOffset(index) : a.bufferOffset(index);
}

// Whether the function only loads from an array of resources. Pointers to resources lead into the record, but others to private memory.
static bool onlyLoaded(const llvm::Value *array) {
    return llvm::all_of(array->uses(), [](const llvm::Use &use) {
        auto *user = use.getUser();
        if (isa<llvm::LoadInst>(user)) return true;
        if (auto *cast = dyn_cast<llvm::AddrSpaceCastInst>(user)) return cast->getDestAddressSpace() == Resources;
        if (isa<llvm::GEPOperator, llvm::BitCastOperator, llvm::FreezeInst>(user)) return onlyLoaded(user);
        if (auto *copy = dyn_cast<llvm::MemTransferInst>(user)) return &use == &copy->getRawSourceUse();
        auto *call = dyn_cast<llvm::CallInst>(user);
        auto *f = call ? call->getCalledFunction() : nullptr;
        return f && !f->isDeclaration() && call->isArgOperand(&use) && onlyLoaded(f->getArg(call->getArgOperandNo(&use)));
    });
}

Value Translator::slots(const Input &input, llvm::Type *t, unsigned index) {
    if (t->isArrayTy()) {
        Value v;
        for (unsigned i = 0; i < t->getArrayNumElements(); ++i) v.members.push_back(slots(input, t->getArrayElementType(), index + i));
        return v;
    }
    if (t->isStructTy() && t->getStructNumElements() == 1) return {nullptr, {slots(input, t->getStructElementType(0), index)}};
    if (!t->isPointerTy()) throw Refusal("The argument " + input.name() + " has a form that is not supported");
    auto &a = stage.arguments;
    const uint32_t offset = recordOffset(input, index);
    const bool isTexture = input.kind() == "texture", isSampler = input.kind() == "sampler";
    if (t->getPointerAddressSpace() == Private) {      // an array, whose elements may be chosen while the function runs
        auto *type = glsl_array_type(glsl_uint64_t_type(), input.count(), 8);
        const Table table{offset, isTexture ? index : 0, !isTexture && !isSampler};
        if (table.addresses && a.buffersApart) throw Refusal("The array of buffers " + input.name() + " is not supported with indirect command buffers");
        if (onlyLoaded(input.argument)) {
            auto *variable = nir_variable_create(shader, nir_var_uniform, type, "resources");
            tables[variable] = table;
            return {&nir_build_deref_var(&b, variable)->def};
        }
        auto *copy = nir_local_variable_create(impl, type, "resources");
        for (unsigned i = 0; i < input.count(); ++i) nir_store_array_var_imm(&b, copy, i, tableEntry(&b, table, nir_imm_int(&b, 8 * i)), 1);
        return {&nir_build_deref_var(&b, copy)->def};
    }
    if (isTexture) {
        nir_def *slot = textureID(&b, recordWords(offset, 1));
        textureArguments[slot] = index < 64 && a.codedTextures >> index & 1 ? std::optional(index) : std::nullopt;
        return {slot};
    }
    if (isSampler) return {nir_u2u64(&b, recordWords(offset, 1))};
    if (t->getPointerAddressSpace() == Threadgroup) {
        if (inPass()) return {tileMemory(recordWords(offset, 1))};
        return {key.takesCommands ? boundMemory(index) : recordWords(offset, 1)};
    }
    return {nir_pack_64_2x32(&b, bufferWords(offset, 2))};
}

// At OFFSET of where the buffers are.
nir_def *Translator::bufferWords(uint32_t offset, unsigned words) {
    if (!stage.arguments.buffersApart) return recordWords(offset, words);
    return loadPushed(&b, shader::bufferTableOffset(entry.stage), offset, words);
}

const Translator::Table *Translator::tableOf(nir_deref_instr *place) {
    while (place && place->deref_type != nir_deref_type_var) place = nir_deref_instr_parent(place);
    auto it = place ? tables.find(place->var) : tables.end();
    return it == tables.end() ? nullptr : &it->second;
}

// The address of a place in a resource array, for a function that keeps it in memory or picks one of several. The function moves on by
// 64 bits for each element, as the record does for buffers. Slots are half as long, so theirs is twice the address, marked by its top bit.
// The next bit marks a place in private memory.
constexpr uint64_t ofSlots = 1ull << 63, ofPrivate = 1ull << 62;

nir_def *Translator::tableAddress(nir_def *place) {
    auto *table = tableOf(place);
    nir_def *offset = nir_u2u64(&b, nir_build_deref_offset(&b, nir_def_as_deref(place), glsl_get_natural_size_align_bytes));
    nir_def *start = nir_iadd_imm(&b, recordAddress(&b, entry.stage), table->offset);
    return table->addresses ? nir_iadd(&b, start, offset) : nir_ior_imm(&b, nir_iadd(&b, nir_ishl_imm(&b, start, 1), offset), ofSlots);
}

nir_def *Translator::kept(nir_def *pointer, llvm::Type *t) {
    if (!t->isPointerTy() || t->getPointerAddressSpace() != Resources) return pointer;
    if (tableOf(pointer)) return tableAddress(pointer);
    if (pointer->bit_size == 64 || nir_def_is_const(pointer)) return pointer;
    if (!privateResources) throw Refusal("A pointer to resources in this memory is not supported");
    return nir_ior_imm(&b, nir_u2u64(&b, pointer), ofPrivate);
}

// The element of 64 bits at that place. A slot takes half of that in the record.
nir_def *Translator::tableEntry(nir_builder *b, const Table &table, nir_def *at) {
    return table.addresses ? nir_pack_64_2x32(b, loadRecord(b, entry.stage, table.offset, 2, at)) : textureID(b, loadRecord(b, entry.stage, table.offset, 1, nir_ushr_imm(b, at, 1)));
}

nir_def *Translator::readResource(nir_def *address) {
    nir_def *slots = nir_ilt_imm(&b, address, 0), *at = nir_bcsel(&b, slots, nir_ushr_imm(&b, nir_iand_imm(&b, address, ~ofSlots), 1), address), *own = nullptr;
    if (privateResources) {
        own = nir_test_mask(&b, address, ofPrivate);
        at = nir_bcsel(&b, own, recordAddress(&b, entry.stage), at);
    }
    nir_def *words = nir_load_global(&b, 2, 32, at, .access = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER), .align_mul = 4);
    nir_def *resource = nir_pack_64_2x32_split(&b, nir_channel(&b, words, 0), nir_bcsel(&b, slots, nir_imm_int(&b, 1), nir_channel(&b, words, 1)));
    if (!own) return resource;
    nir_def *place = nir_bcsel(&b, own, nir_u2u32(&b, address), nir_imm_int(&b, 0));
    return nir_bcsel(&b, own, nir_load_deref(&b, nir_build_deref_cast(&b, place, nir_var_function_temp, glsl_uint64_t_type(), 8)), resource);
}

// The index of a texture that was read from an array at a constant place.
std::optional<unsigned> Translator::tableElement(nir_def *slot) {
    auto *load = nir_def_instr(slot)->type == nir_instr_type_intrinsic ? nir_def_as_intrinsic(slot) : nullptr;
    if (!load || load->intrinsic != nir_intrinsic_load_deref) return std::nullopt;
    auto *place = nir_src_as_deref(load->src[0]);
    auto *table = tableOf(place);
    if (!table || nir_deref_instr_has_indirect(place)) return std::nullopt;
    return table->first + nir_deref_instr_get_const_offset(place, glsl_get_natural_size_align_bytes) / 8;
}

// A texture is an argument, a buffer's, which holds no coded one, or one that the function picks among several.
std::optional<unsigned> Translator::codedTexture(const llvm::Value *texture) {
    if (!stage.arguments.codedTextures) return std::nullopt;
    nir_def *slot = def(texture);
    if (auto it = textureArguments.find(slot); it != textureArguments.end()) return it->second;
    if (auto index = tableElement(slot)) return *index < 64 && stage.arguments.codedTextures >> *index & 1 ? index : std::nullopt;
    auto *from = nir_def_instr(slot);
    while (from->type == nir_instr_type_alu && nir_op_infos[nir_instr_as_alu(from)->op].num_inputs == 1) from = nir_def_instr(nir_instr_as_alu(from)->src[0].src.ssa);
    const bool loaded = from->type == nir_instr_type_intrinsic && nir_instr_as_intrinsic(from)->intrinsic == nir_intrinsic_load_deref &&
                        nir_deref_mode_is(nir_src_as_deref(nir_instr_as_intrinsic(from)->src[0]), nir_var_mem_global);
    if (!loaded && from->type != nir_instr_type_load_const) throw Refusal("A texture of video or BGR10_XR that the function chooses among others is not supported");
    return std::nullopt;
}

// ---- system values

nir_def *Translator::patchInput(unsigned lane) {
    if (!patch) {
        patch = nir_variable_create(shader, nir_var_shader_in, vector(GLSL_TYPE_UINT, 2), "patch");
        patch->data.location = patchLocation;
        patch->data.interpolation = INTERP_MODE_FLAT;
        patch->data.patch = true;
    }
    return nir_channel(&b, nir_load_var(&b, patch), lane);
}

nir_def *Translator::systemValue(llvm::StringRef kind) {
    auto is = [&](const char *name) { return kind == name; };
    if (kind.contains("simdgroup") || is("thread_execution_width")) stage.threadExecutionWidth = simdgroupThreads;
    static_assert(offsetof(shader::CommandGrid, region) == offsetof(shader::Grid, region));
    auto grid = [&](uint32_t member) {
        if (entry.stage == shader::Stage::Mesh || isTile()) return nir_imm_zero(&b, 3, 32);             // is always one of whole threadgroups
        if (key.takesCommands) return loadCommandGrid(&b, member, 3);
        stage.arguments.readsGrid = 1;
        return recordWords(stage.arguments.gridOffset() + member, 3);
    };
    auto sizeHere = [&] {                              // less at the far edges of a grid that is not whole threadgroups
        nir_def *threads = grid(offsetof(shader::Grid, threads)), *size = nir_load_workgroup_size(&b);
        nir_def *left = nir_isub(&b, threads, nir_imul(&b, nir_load_workgroup_id(&b), size));
        return nir_bcsel(&b, nir_ieq_imm(&b, nir_channel(&b, threads, 0), 0), size, nir_umin(&b, size, left));
    };
    if (is("thread_index_in_simdgroup")) return nir_load_subgroup_invocation(&b);
    if (is("threads_per_simdgroup") || is("thread_execution_width")) return nir_load_subgroup_size(&b);
    if (is("threads_per_quadgroup")) return nir_imm_int(&b, 4);
    if (is("thread_index_in_quadgroup")) return nir_iand_imm(&b, nir_load_subgroup_invocation(&b), 3);
    if (is("amplification_id")) return key.amplification > 1 ? nir_load_view_index(&b) : nir_imm_int(&b, 0);
    if (is("amplification_count")) return key.amplification > 1 ? nir_iadd_imm(&b, nir_ushr_imm(&b, pushConstant(&b, shader::viewsOffset, 1), 31), 1) : nir_imm_int(&b, 1);
    if (entry.stage == shader::Stage::Vertex && key.tessellation.vertices) {
        if (is("position_in_patch")) return nir_trim_vector(&b, nir_load_tess_coord(&b), key.tessellation.vertices == 3 ? 3 : 2);
        if (is("patch_id")) return patchInput(0);
        if (is("instance_id")) return patchInput(1);
    } else if (entry.stage == shader::Stage::Vertex) {
        if (is("vertex_id")) return nir_load_vertex_id(&b);
        if (is("base_vertex")) return addPushed(&b, key, nir_load_base_vertex(&b), shader::baseVertexOffset);
        nir_def *baseInstance = addPushed(&b, key, nir_load_base_instance(&b), shader::baseInstanceOffset);
        if (is("base_instance")) return baseInstance;
        if (is("instance_id")) return loadInstance(&b, baseInstance);
    } else if (entry.stage == shader::Stage::Fragment) {
        if (is("position")) return nir_load_frag_coord(&b);
        if (is("front_facing")) return nir_load_front_face(&b, 1);
        if (is("point_coord")) {
            nir_def *at = nir_load_point_coord(&b);
            return key.flipsPointCoord ? nir_vec2(&b, nir_channel(&b, at, 0), nir_fsub_imm(&b, 1, nir_channel(&b, at, 1))) : at;
        }
        if (is("sample_id")) return nir_load_sample_id(&b);
        if (is("sample_mask_in")) return nir_load_sample_mask_in(&b);
        if (is("primitive_id")) return key.meshed ? meshPrimitive() : nir_load_primitive_id(&b);
        if (is("render_target_array_index")) return nir_load_layer_id(&b);
        if (is("viewport_array_index")) return shaderInput(VARYING_SLOT_VIEWPORT, llvm::Type::getInt32Ty(module.getContext()), nullptr);
    } else {
        if (launchedAt) {
            if (is("threadgroup_position_in_grid")) return launchedAt;
            if (is("threadgroups_per_grid")) return launchedGrid;
            nir_def *size = nir_load_workgroup_size(&b);
            if (is("threads_per_grid")) return nir_imul(&b, launchedGrid, size);
            if (is("thread_position_in_grid")) return nir_iadd(&b, nir_imul(&b, launchedAt, size), nir_load_local_invocation_id(&b));
        }
        if (is("thread_position_in_grid")) return nir_load_global_invocation_id(&b, 32);
        if (is("thread_position_in_threadgroup")) return nir_load_local_invocation_id(&b);
        if (is("thread_index_in_threadgroup")) {
            if (isTile()) return tileThread();
            nir_def *size = sizeHere(), *at = nir_load_local_invocation_id(&b);
            nir_def *row = nir_iadd(&b, nir_imul(&b, nir_channel(&b, at, 2), nir_channel(&b, size, 1)), nir_channel(&b, at, 1));
            return nir_iadd(&b, nir_imul(&b, row, nir_channel(&b, size, 0)), nir_channel(&b, at, 0));
        }
        if (is("threadgroup_position_in_grid")) return nir_load_workgroup_id(&b);
        if (is("threadgroups_per_grid")) return nir_load_num_workgroups(&b);
        if (is("dispatch_threads_per_threadgroup")) return nir_load_workgroup_size(&b);
        if (is("threads_per_grid")) {
            nir_def *threads = grid(offsetof(shader::Grid, threads)), *whole = nir_imul(&b, nir_load_num_workgroups(&b), nir_load_workgroup_size(&b));
            return nir_bcsel(&b, nir_ieq_imm(&b, nir_channel(&b, threads, 0), 0), whole, threads);
        }
        if (is("threads_per_threadgroup")) return sizeHere();
        if (is("stage_in_grid_origin")) return grid(offsetof(shader::Grid, region.origin));
        if (is("stage_in_grid_size")) return grid(offsetof(shader::Grid, region.size));
        if (is("simdgroup_index_in_threadgroup")) return nir_udiv(&b, systemValue("thread_index_in_threadgroup"), nir_load_subgroup_size(&b));
        if (is("simdgroups_per_threadgroup")) return groupsIn(&b, sizeHere(), nir_load_subgroup_size(&b));
        if (is("dispatch_simdgroups_per_threadgroup")) return groupsIn(&b, nir_load_workgroup_size(&b), nir_load_subgroup_size(&b));
        if (is("quadgroup_index_in_threadgroup")) return nir_ushr_imm(&b, systemValue("thread_index_in_threadgroup"), 2);
        if (is("quadgroups_per_threadgroup")) return groupsIn(&b, sizeHere(), nir_imm_int(&b, 4));
        if (is("dispatch_quadgroups_per_threadgroup")) return groupsIn(&b, nir_load_workgroup_size(&b), nir_imm_int(&b, 4));
    }
    return nullptr;
}

// ---- inputs

nir_variable *Translator::inputVariable(unsigned location, bool isFloat, unsigned components, const Item *item, bool isHalf) {
    auto *v = nir_variable_create(shader, nir_var_shader_in, vector(isFloat ? GLSL_TYPE_FLOAT : GLSL_TYPE_UINT, components), "in");
    v->data.location = location;
    if (entry.stage == shader::Stage::Fragment) {
        v->data.interpolation = !isFloat || !item || item->has("flat") ? INTERP_MODE_FLAT : item->has("no_perspective") ? INTERP_MODE_NOPERSPECTIVE : INTERP_MODE_SMOOTH;
        v->data.centroid = item && item->has("centroid");
        v->data.sample = item && item->has("sample");
        // Mark non-flat 16-bit half fragment stage_in varyings as mediump so ir3's
        // nir_lower_mediump_io emits native 16-bit bary.f directly into half registers.
        if (isHalf && v->data.interpolation != INTERP_MODE_FLAT)
            v->data.precision = GLSL_PRECISION_MEDIUM;
    }
    return v;
}

// Interpolated and fetched values are 32 bits wide between the stages, whatever the function declares.
nir_def *Translator::shaderInput(unsigned location, llvm::Type *t, const Item *item) {
    const bool isFloat = t->isFPOrFPVectorTy();
    const bool isHalf = t->getScalarType()->isHalfTy();
    nir_variable *v = inputVariable(location, isFloat, glsl_get_vector_elements(type(t)), item, isHalf);
    nir_def *loaded = nir_load_var(&b, v);
    // Emit nir_f2fmp for mediump fragment half varyings so:
    // - half ALU consumers fold to native 16-bit bary.f (via nir_lower_mediump_io) with zero cov.f32f16, and
    // - float2(uv) texture consumers fold f2f32(f2fmp(load_interpolated_input)) -> load_interpolated_input
    //   instead of f2f32(f2f16(...)), preserving ir3_nir_coord_offset() / SP_FS_PREFETCH.
    if (v->data.precision == GLSL_PRECISION_MEDIUM) {
        // Strict mode preserves overflow to +/-infinity even if a later
        // conversion widens back to float. Keep texture prefetch in compact mode.
        if (key.strictMath) return nir_f2f16_rtne(&b, loaded);
        return nir_f2fmp(&b, loaded);
    }
    return fit(loaded, t);
}

nir_def *Translator::samplePosition(nir_def *sample) {
    stage.arguments.readsPositions = 1;
    nir_def *all = recordWords(stage.arguments.drawOffset() + offsetof(shader::PassArguments, positions), 2);
    nir_def *word = nir_bcsel(&b, nir_ult_imm(&b, sample, 4), nir_channel(&b, all, 0), nir_channel(&b, all, 1));
    nir_def *one = nir_ushr(&b, word, nir_imul_imm(&b, nir_iand_imm(&b, sample, 3), 8));
    return nir_fmul_imm(&b, nir_u2f32(&b, nir_iand_imm(&b, nir_vec2(&b, one, nir_ushr_imm(&b, one, 4)), 15)), 1 / 16.);
}

nir_def *Translator::interpolate(nir_def *interpolant, unsigned components, bool perspective, llvm::function_ref<nir_def *(nir_deref_instr *)> at) {
    nir_def *value = nir_imm_zero(&b, components, 32);
    for (unsigned i = 0; i < interpolants.size(); ++i) {
        nir_variable *v = interpolants[i];
        if (glsl_get_vector_elements(v->type) != components || (v->data.interpolation == INTERP_MODE_SMOOTH) != perspective) continue;
        value = nir_bcsel(&b, nir_ieq_imm(&b, interpolant, i), at(nir_build_deref_var(&b, v)), value);
    }
    return value;
}

// The service numbers what connects the two stages. Where it does not, the fragment function does, and the vertex function follows.
std::optional<unsigned> Translator::varying(const Item &item) {
    const bool numbers = entry.stage == shader::Stage::Fragment;
    auto &names = numbers ? stage.varyings : stage.key.varyings;
    const auto name = uint32_t(llvm::xxHash64(item.semantic()));
    // A mesh function goes by the names in any case.
    if (auto location = item.value("location"); location && entry.stage != shader::Stage::Mesh) {
        if (*location < 0) return std::nullopt;
        if (key.meshed && *location < int64_t(std::size(names))) names[*location] = name;
        return *location;
    }
    auto *found = llvm::find(names, name);
    if (found == std::end(names) && numbers && (found = llvm::find(names, 0u)) != std::end(names)) *found = name;
    return found == std::end(names) ? std::nullopt : std::optional<unsigned>(found - std::begin(names));
}

// Of the last varyings, which stand for what the function asks of the rasterizer.
void Translator::keepFree(unsigned first, const char *what) {
    for (auto &input : entry.inputs)
        if (input.kind() == "fragment_input" && input.value("location").value_or(0) >= int64_t(first))
            throw Refusal(std::string("A fragment function with ") + what + " has more than " + std::to_string(first) + " inputs");
}

// What the mesh function set: the hardware counts the primitives of each of its threadgroups.
nir_def *Translator::meshPrimitive() {
    keepFree(shader::primitiveNumberVarying, "the primitive_id of a mesh");
    stage.varyings[shader::primitiveNumberVarying] = shader::primitiveNumbers;
    return shaderInput(VARYING_SLOT_VAR0 + shader::primitiveNumberVarying, llvm::Type::getInt32Ty(module.getContext()), nullptr);
}

// The rasterizer starts at any corner of a triangle, another one for each, and goes on in the vertices' order. Its weights belong to the
// vertices from there. The corner whose number is the first vertex's says where that is.
nir_def *Translator::vertexWeights(bool perspective) {
    keepFree(shader::vertexNumberVarying, "barycentric coordinates");
    auto numbers = [&](unsigned varying, const glsl_type *g, glsl_interp_mode mode) {
        stage.varyings[varying] = shader::vertexNumbers;
        auto *v = nir_variable_create(shader, nir_var_shader_in, g, "vertex number");
        v->data.location = VARYING_SLOT_VAR0 + varying;
        v->data.interpolation = mode;
        return v;
    };
    nir_def *first = nir_load_var(&b, numbers(shader::vertexNumberVarying, glsl_vec2_type(), INTERP_MODE_FLAT));
    auto *corners = numbers(shader::vertexNumberVarying + 1, glsl_array_type(glsl_vec2_type(), 3, 0), INTERP_MODE_EXPLICIT);
    corners->data.per_vertex = true;
    nir_def *away[3];
    for (unsigned i = 0; i < 3; ++i) {
        nir_def *d = nir_fabs(&b, nir_fsub(&b, nir_load_array_var_imm(&b, corners, i), first));
        away[i] = nir_fadd(&b, nir_channel(&b, d, 0), nir_channel(&b, d, 1));
    }
    const auto mode = perspective ? INTERP_MODE_SMOOTH : INTERP_MODE_NOPERSPECTIVE;
    nir_def *ij = nir_load_barycentric_pixel(&b, 32, .interp_mode = mode), *y = nir_channel(&b, ij, 0), *z = nir_channel(&b, ij, 1);
    nir_def *x = nir_fsub(&b, nir_fsub_imm(&b, 1.0, y), z);
    return nir_bcsel(&b, nir_flt(&b, away[0], nir_fmin(&b, away[1], away[2])), nir_vec3(&b, x, y, z),
                     nir_bcsel(&b, nir_flt(&b, away[1], away[2]), nir_vec3(&b, y, z, x), nir_vec3(&b, z, x, y)));
}

void Translator::numberVertex() {
    nir_def *number;
    if (key.tessellation.vertices) number = nir_trim_vector(&b, nir_load_tess_coord(&b), 2);
    else {
        nir_def *id = nir_load_vertex_id(&b);          // in halves, which a float holds
        number = nir_u2f32(&b, nir_vec2(&b, nir_iand_imm(&b, id, 0xffff), nir_ushr_imm(&b, id, 16)));
    }
    for (unsigned i = 0; i < 2; ++i) outputVariable(VARYING_SLOT_VAR0 + shader::vertexNumberVarying + i, GLSL_TYPE_FLOAT, number);
}

nir_def *Translator::attachment(unsigned index, llvm::Type *t) {
    if (index > 7) throw Refusal("The function reads colour attachment " + std::to_string(index) + ", above Metal's limit");
    const bool multisampled = key.samples > 1;
    const auto dim = multisampled ? GLSL_SAMPLER_DIM_SUBPASS_MS : GLSL_SAMPLER_DIM_SUBPASS;
    const auto type = nir_alu_type(numberOf(index, t) | 32);
    auto *v = nir_variable_create(shader, nir_var_image, glsl_image_type(dim, false, nir_get_glsl_base_type_for_nir_type(type)), "attachment");
    v->data.index = index;
    v->data.access = ACCESS_NON_WRITEABLE;
    nir_def *none = nir_imm_int(&b, 0);
    nir_def *texel = nir_image_deref_input_attachment_load(&b, 4, 32, &nir_build_deref_var(&b, v)->def, nir_imm_ivec2(&b, 0, 0), multisampled ? nir_load_sample_id(&b) : none, none,
                                                          .image_dim = dim, .access = ACCESS_NON_WRITEABLE, .dest_type = type, .base = int(index), .range = 1);
    return fit(decoded(index, texel), t);
}

nir_alu_type Translator::numberOf(unsigned attachment, const llvm::Type *t) const {
    return t->isFPOrFPVectorTy() ? nir_type_float : key.colorCode(attachment) == shader::ColorCode::Signed ? nir_type_int : nir_type_uint;
}

nir_def *Translator::decoded(unsigned attachment, nir_def *texel) {
    const auto code = key.colorCode(attachment);
    if (code == shader::ColorCode::Srgb) return srgbColour(&b, texel, nir_format_srgb_to_linear);
    if (code < shader::ColorCode::Coded) return texel;
    nir_def *colour = nir_fdiv_imm(&b, nir_fadd_imm(&b, nir_trim_vector(&b, texel, 3), -codeOfZero), codesPerUnit);
    return nir_vector_insert_imm(&b, nir_pad_vec4(&b, colour), nir_imm_float(&b, 1), 3);
}
nir_def *Translator::encoded(unsigned attachment, nir_def *color) {
    const auto code = key.colorCode(attachment);
    if (code == shader::ColorCode::Srgb) return srgbColour(&b, nir_f2f32(&b, color), nir_format_linear_to_srgb);
    return code < shader::ColorCode::Coded ? color : encode(&b, color, code);
}

Value Translator::argument(const Input &input) {
    auto kind = input.kind();
    auto *t = input.argument->getType();
    if (isResource(kind)) return slots(input, t, input.location());
    if (kind == "vertex_input" && entry.stage == shader::Stage::Vertex) {
        if (input.location() > 30) throw Refusal("The vertex attribute " + input.name() + " has an index above Metal's limit");
        stage.vertexAttributes |= 1u << input.location();
        if (t->isFPOrFPVectorTy()) stage.floatAttributes |= 1u << input.location();
        return {shaderInput(VERT_ATTRIB_GENERIC0 + input.location(), t, &input)};
    }
    if (kind == "fragment_input") {
        auto slot = varying(input);
        if (!slot) throw Refusal("The fragment input " + input.name() + " has no location");
        if (input.has("interpolation_function")) {
            const auto type = input.text("arg_type_name");                  // float, half2 and so on
            interpolants.push_back(inputVariable(VARYING_SLOT_VAR0 + *slot, true, type.empty() || !isdigit(type.back()) ? 1 : type.back() - '0', &input));
            return {nir_imm_int64(&b, interpolants.size() - 1)};
        }
        return {shaderInput(VARYING_SLOT_VAR0 + *slot, t, &input)};
    }
    if (kind == "buffer_stride") return {fit(bufferWords(stage.arguments.strideOffset(input.location()), 1), t)};
    if (kind == "payload") {
        if (!payload) throw Refusal("The mesh function takes a payload, and the pipeline has no object function");
        return {payload};
    }
    if (kind == "mesh" || kind == "mesh_grid_properties") return zero(t);            // only names what the function sets
    if (kind == "render_target") return {attachment(input.integer(0), t)};
    if (kind == "imageblock") return zero(t);          // only names what the function calls
    if (kind == "render_target_array_index" && isTile()) return zero(t);             // only passes of one layer run it
    if (kind == "imageblock_data" && entry.stage == shader::Stage::Fragment) {
        Value pixel = zero(t);
        eachOfPixel(input, t, [&](unsigned member, llvm::Type *type, nir_deref_instr *place) { pixel.members[member] = load(place, type, 0); });
        return pixel;
    }
    if (kind == "barycentric_coord") return {fit(vertexWeights(!input.has("no_perspective")), t)};
    if (kind == "control_point_index_buffer" && key.tessellation.vertices) {
        const uint32_t pushed = shader::patchOffset + offsetof(shader::PatchConstants, controlPointIndices);
        const uint32_t recorded = stage.arguments.drawOffset() + offsetof(shader::TessellationFactors, controlPointIndices);
        return {nir_pack_64_2x32(&b, key.takesCommands ? pushConstant(&b, pushed, 2) : recordWords(recorded, 2))};
    }
    if (kind == "stage_in" || kind == "patch_input" || kind == "patch_control_point_input")
        throw Refusal("The stage_in arguments of kernels and patches have to be turned into buffer reads first");
    if (nir_def *value = t->isIntOrIntVectorTy() || t->isFPOrFPVectorTy() ? systemValue(kind) : nullptr) return {fit(value, t)};
    throw Refusal("The argument attribute " + kind.str() + " is not supported");
}

// ---- outputs

void Translator::outputVariable(unsigned location, glsl_base_type base, nir_def *x, unsigned index) {
    auto *v = nir_variable_create(shader, nir_var_shader_out, vector(base, x->num_components), "out");
    v->data.location = location;
    v->data.index = index;
    nir_store_var(&b, v, x, nir_component_mask(x->num_components));
}

// Adds the place of the view that this run of the function is for to the layer and the viewport it says. Nobody sees a view that is not there.
void Translator::placeView() {
    nir_def *place = nir_ushr(&b, pushConstant(&b, shader::viewsOffset, 1), nir_imul_imm(&b, nir_load_view_index(&b), 16));
    auto change = [&](gl_varying_slot slot, llvm::function_ref<nir_def *(nir_def *)> changed) {
        nir_variable *said = nir_find_variable_with_location(shader, nir_var_shader_out, slot);
        if (said) nir_store_var(&b, said, changed(nir_load_var(&b, said)), nir_component_mask(glsl_get_vector_elements(said->type)));
        else outputVariable(slot, GLSL_TYPE_INT, changed(nir_imm_int(&b, 0)));
    };
    change(VARYING_SLOT_LAYER, [&](nir_def *layer) { return nir_iadd(&b, layer, nir_iand_imm(&b, place, 0x7ff)); });
    change(VARYING_SLOT_VIEWPORT, [&](nir_def *viewport) { return nir_iadd(&b, viewport, nir_iand_imm(&b, nir_ushr_imm(&b, place, 11), 15)); });
    change(VARYING_SLOT_POS, [&](nir_def *position) { return nir_bcsel(&b, nir_test_mask(&b, place, 1u << 15), position, nir_imm_zero(&b, 4, 32)); });
}

void Translator::output(const Item &item, const Value &value, llvm::Type *t) {
    auto kind = item.kind();
    const bool isFloat = t->isFPOrFPVectorTy();
    auto number = [&](nir_def *x) { return x->bit_size == 32 ? x : nir_f2f32(&b, x); };
    // LLVM's types have no sign. It matters only where the attachment is wider than the function's integers.
    const auto name = item.text("arg_type_name");
    const bool isSigned = name.starts_with("short") || name.starts_with("char");
    auto index = [&](nir_def *x) { return x->bit_size == 1 ? nir_b2i32(&b, x) : isSigned ? nir_i2i32(&b, x) : nir_u2u32(&b, x); };
    if (kind == "clip_distance") {
        std::vector<nir_def *> distances;
        for (auto &member : value.members) distances.push_back(number(member.def));
        if (value.def) for (unsigned i = 0; i < value.def->num_components; ++i) distances.push_back(number(nir_channel(&b, value.def, i)));
        auto *v = nir_variable_create(shader, nir_var_shader_out, glsl_array_type(glsl_float_type(), distances.size(), 0), "clip distances");
        v->data.location = VARYING_SLOT_CLIP_DIST0;
        v->data.compact = true;
        shader->info.clip_distance_array_size = distances.size();
        for (unsigned i = 0; i < distances.size(); ++i) nir_store_deref(&b, nir_build_deref_array_imm(&b, nir_build_deref_var(&b, v), i), distances[i], 1);
        return;
    }
    if (kind == "imageblock_data") {
        refuseAliased(item);
        stage.testsFirst = true;
        return eachOfPixel(item, t, [&](unsigned member, llvm::Type *type, nir_deref_instr *place) { store(place, type, value.members.at(member), 0); });
    }
    nir_def *x = value.def;
    if (!x) throw Refusal("The output attribute " + kind.str() + " is not supported");
    if (kind == "vertex_output" || kind == "mesh_vertex_data" || kind == "mesh_primitive_data") {      // without a location nobody reads it
        if (auto slot = varying(item))
            outputVariable(VARYING_SLOT_VAR0 + *slot, isFloat ? GLSL_TYPE_FLOAT : GLSL_TYPE_UINT, isFloat ? finite(&b, number(x)) : index(x));
    } else if (kind == "position") {
        auto *v = nir_variable_create(shader, nir_var_shader_out, glsl_vec4_type(), "position");
        v->data.location = VARYING_SLOT_POS;
        v->data.invariant = item.has("invariant");
        nir_store_var(&b, v, number(x), 15);
    } else if (kind == "point_size") outputVariable(VARYING_SLOT_PSIZ, GLSL_TYPE_FLOAT, number(x));
    else if (kind == "render_target_array_index") outputVariable(VARYING_SLOT_LAYER, GLSL_TYPE_INT, index(x));
    else if (kind == "viewport_array_index") outputVariable(VARYING_SLOT_VIEWPORT, GLSL_TYPE_INT, index(x));
    else if (kind == "depth") {
        shader->info.fs.depth_layout = item.has("greater") ? FRAG_DEPTH_LAYOUT_GREATER : item.has("less") ? FRAG_DEPTH_LAYOUT_LESS : FRAG_DEPTH_LAYOUT_ANY;
        outputVariable(FRAG_RESULT_DEPTH, GLSL_TYPE_FLOAT, number(x));
    } else if (kind == "stencil") outputVariable(FRAG_RESULT_STENCIL, GLSL_TYPE_INT, index(x));
    else if (kind == "sample_mask") outputVariable(FRAG_RESULT_SAMPLE_MASK, GLSL_TYPE_INT, index(x));
    else if (kind == "render_target") {
        const unsigned target = item.integer(0);
        if (target > 7) throw Refusal("The function writes colour attachment " + std::to_string(target) + ", above Metal's limit");
        stage.writesAttachments |= 1u << target;
        if (isFloat) x = encoded(target, x);
        outputVariable(FRAG_RESULT_DATA0 + target, isFloat ? x->bit_size == 16 ? GLSL_TYPE_FLOAT16 : GLSL_TYPE_FLOAT : GLSL_TYPE_UINT, isFloat ? x : index(x), item.integer(1));
    } else throw Refusal("The output attribute " + kind.str() + " is not supported");
}

}  // namespace compiler
