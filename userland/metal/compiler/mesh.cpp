// SPDX-License-Identifier: BSD-2-Clause-Patent
// Object and mesh functions, which run as compute functions, and the vertex function that draws what a mesh function made. How they fit
// together is said at shader::MeshDraw. A mesh threadgroup keeps its vertices and primitives in threadgroup memory until it is known how many
// there are, and then takes as much of the heap as they need.
#include "../nir_commands.h"
#include "builtins.h"

namespace compiler {

using llvm::cast, llvm::dyn_cast;
using shader::MeshDraw, shader::MeshGrid, shader::MeshHeap, shader::Meshlet;

namespace {

constexpr auto unchanging = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
constexpr uint32_t unit = shader::meshUnitBytes;

// What the threadgroup knows of its mesh, at the start of its memory. The vertices and then the primitives follow.
struct Made {
    uint32_t primitives, vertices;                     // how many
    uint32_t place;                                    // in the heap, or nowhere
    uint32_t unused;
};
static_assert(sizeof(Made) == unit);
constexpr uint32_t nowhere = ~0u;

nir_def *offsetBy(nir_builder *b, nir_def *address, nir_def *bytes) { return nir_iadd(b, address, nir_u2u64(b, bytes)); }
nir_def *product(nir_builder *b, nir_def *three) { return nir_imul(b, nir_imul(b, nir_channel(b, three, 0), nir_channel(b, three, 1)), nir_channel(b, three, 2)); }
nir_def *unitsOf(nir_builder *b, nir_def *count, uint32_t bytes) { return nir_ushr_imm(b, nir_iadd_imm(b, nir_imul_imm(b, count, bytes), unit - 1), std::countr_zero(unit)); }

void waitForThreadgroup(nir_builder *b, nir_variable_mode memory) {
    nir_barrier(b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP, .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = memory);
}

// What AIR's functions call the thing they set, which is its kind.
llvm::StringRef nameOf(const Item &item) {
    auto kind = item.kind();
    kind.consume_front("mesh_");
    return kind;
}
bool isData(llvm::StringRef name) { return name.ends_with("_data"); }

// The type in which the function sets ITEM, null when it never does.
llvm::Type *typeOf(const Item &item, const llvm::Module &module) {
    const auto name = nameOf(item);
    for (auto &f : module)
        if (f.getName().starts_with(("air.set_" + name + "_mesh").str()))
            for (auto *user : f.users()) {
                auto *call = dyn_cast<llvm::CallInst>(user);
                auto *which = call ? dyn_cast<llvm::ConstantInt>(call->getArgOperand(1)) : nullptr;
                if (!call || (isData(name) && !(which && which->getSExtValue() == item.integer(0)))) continue;
                auto *t = call->getArgOperand(call->arg_size() - 1)->getType();
                return name == "clip_distance" ? llvm::ArrayType::get(t, item.value("clip_distance_array_size").value_or(1)) : t;
            }
    return nullptr;
}

}  // namespace

uint32_t MeshPart::units(unsigned count) const { return llvm::divideCeil(uint64_t(count) * bytes, unit); }

const MeshPart::Field *MeshPart::find(llvm::StringRef name, int64_t data) const {
    auto found = llvm::find_if(fields, [&](const Field &f) { return nameOf(*f.item) == name && (!isData(name) || f.item->integer(0) == data); });
    return found == fields.end() ? nullptr : &*found;
}

// Leaves out what nobody reads.
MeshPart Translator::arrange(const std::vector<Item> &items, uint32_t start) {
    MeshPart part{.bytes = start};
    for (auto &item : items) {
        const auto name = nameOf(item);
        if (isData(name) ? !varying(item) : name == "primitive_id" && !asksPrimitives()) continue;
        auto *t = typeOf(item, module);
        if (!t) continue;
        part.bytes = llvm::alignTo(part.bytes, std::max(8u, t->isArrayTy() ? 32u : heldBits(t->getScalarSizeInBits())) / 8);
        part.fields.push_back({&item, t, part.bytes});
        part.bytes += layout.getTypeStoreSize(t);
    }
    if (!part.fields.empty()) part.bytes = llvm::alignTo(part.bytes, 4);
    return part;
}

// ---- the threadgroup

nir_def *Translator::drawWords(uint32_t offset, unsigned words) { return loadPushed(&b, shader::meshDrawOffset, offset, words); }
nir_def *Translator::drawAddress(uint32_t offset) { return nir_pack_64_2x32(&b, drawWords(offset, 2)); }
nir_def *Translator::isFirstThread() { return nir_ieq_imm(&b, systemValue("thread_index_in_threadgroup"), 0); }

// The last object threadgroup before which no more mesh threadgroups are than before this one.
nir_def *Translator::launchingObject(nir_def *grids, nir_def *objects) {
    auto variable = [&](nir_def *value) {
        auto *v = nir_local_variable_create(impl, glsl_uint_type(), "object");
        nir_store_var(&b, v, value, 1);
        return v;
    };
    auto *low = variable(nir_imm_int(&b, 0)), *high = variable(objects);
    repeatWhile([&] { return nir_ugt_imm(&b, nir_isub(&b, nir_load_var(&b, high), nir_load_var(&b, low)), 1); }, [&] {
        nir_def *from = nir_load_var(&b, low), *to = nir_load_var(&b, high), *middle = nir_ushr_imm(&b, nir_iadd(&b, from, to), 1);
        nir_def *own = offsetBy(&b, grids, nir_imul_imm(&b, middle, sizeof(MeshGrid)));
        nir_def *first = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, own, offsetof(MeshGrid, first)), .access = unchanging, .align_mul = 4);
        nir_def *beyond = nir_ult(&b, threadgroup, first);
        nir_store_var(&b, low, nir_bcsel(&b, beyond, from, middle), 1);
        nir_store_var(&b, high, nir_bcsel(&b, beyond, middle, to), 1);
    });
    return nir_load_var(&b, low);
}

void Translator::beginThreadgroup() {
    nir_def *at = nir_load_workgroup_id(&b), *counts = nir_load_num_workgroups(&b);
    nir_def *row = nir_iadd(&b, nir_imul(&b, nir_channel(&b, at, 2), nir_channel(&b, counts, 1)), nir_channel(&b, at, 1));
    threadgroup = nir_iadd(&b, nir_imul(&b, row, nir_channel(&b, counts, 0)), nir_channel(&b, at, 0));
    const bool isMesh = entry.stage == shader::Stage::Mesh;
    if (!isMesh || key.meshed) {
        nir_def *grids = drawAddress(offsetof(MeshDraw, objects.memory)), *objects = drawWords(offsetof(MeshDraw, objects.count), 1);
        nir_def *object = isMesh ? launchingObject(grids, objects) : threadgroup;
        nir_def *payloads = offsetBy(&b, grids, nir_imul_imm(&b, objects, sizeof(MeshGrid)));
        payload = offsetBy(&b, payloads, nir_imul(&b, object, drawWords(offsetof(MeshDraw, payloadBytes), 1)));
        grid = offsetBy(&b, grids, nir_imul_imm(&b, object, sizeof(MeshGrid)));
    }
    if (!isMesh) {
        for (auto &input : entry.inputs)
            if (input.kind() == "payload") stage.meshBytes = input.value("arg_type_size").value_or(0);
        when(isFirstThread(), [&] { nir_store_global(&b, nir_imm_zero(&b, 3, 32), grid, .align_mul = 16); });      // it need not launch any
        return waitForThreadgroup(&b, nir_var_mem_global);
    }
    if (grid) {
        nir_def *own = nir_load_global(&b, 4, 32, grid, .access = unchanging, .align_mul = 16);
        nir_def *nth = nir_isub(&b, threadgroup, nir_channel(&b, own, 3)), *width = nir_channel(&b, own, 0), *height = nir_channel(&b, own, 1);
        nir_def *line = nir_udiv(&b, nth, width);
        launchedGrid = nir_trim_vector(&b, own, 3);
        launchedAt = nir_vec3(&b, nir_umod(&b, nth, width), nir_umod(&b, line, height), nir_udiv(&b, line, height));
    }
    const MeshType &mesh = entry.mesh;
    vertexPart = arrange(mesh.vertex, 0);
    primitivePart = arrange(mesh.primitive, mesh.corners);
    primitivesAt = unit * (1 + vertexPart.units(mesh.vertices));
    shader->info.shared_size = primitivesAt + unit * primitivePart.units(mesh.primitives);
    stage.meshBytes = shader->info.shared_size - unit;
    stage.corners = mesh.corners;
    stage.sharesVertices = sharesVertices();
    verticesSet = nir_local_variable_create(impl, glsl_uint_type(), "vertices");
    nir_store_var(&b, verticesSet, nir_imm_int(&b, 0), 1);
    when(isFirstThread(), [&] { nir_store_shared(&b, nir_imm_zero(&b, 2, 32), nir_imm_int(&b, 0), .align_mul = unit); });
    waitForThreadgroup(&b, nir_var_mem_shared);
}

// ---- what the functions set

void Translator::launch(nir_def *threadgroups) {
    if (entry.stage != shader::Stage::Object) throw Refusal("Only an object function launches mesh threadgroups");
    nir_store_global(&b, threadgroups, grid, .align_mul = 16);
}

void Translator::setPrimitives(nir_def *count) {
    nir_store_shared(&b, nir_umin_imm(&b, count, entry.mesh.primitives), nir_imm_int(&b, offsetof(Made, primitives)), .align_mul = 4);
}

// So many corners from CORNER on.
void Translator::setCorners(nir_def *corner, nir_def *vertices) {
    const unsigned corners = entry.mesh.corners;
    for (unsigned i = 0; i < vertices->num_components; ++i) {
        nir_def *n = nir_umin_imm(&b, nir_iadd_imm(&b, corner, i), corners * entry.mesh.primitives - 1), *offset = n;
        if (primitivePart.bytes != corners) {
            nir_def *primitive = nir_udiv_imm(&b, n, corners);
            offset = nir_iadd(&b, nir_imul_imm(&b, primitive, primitivePart.bytes), nir_isub(&b, n, nir_imul_imm(&b, primitive, corners)));
        }
        nir_store_shared(&b, nir_u2u8(&b, nir_channel(&b, vertices, i)), nir_iadd_imm(&b, offset, primitivesAt), .align_mul = 1);
    }
}

// ELEMENT is for the clip distances, which come one at a time.
void Translator::setMesh(llvm::StringRef name, int64_t data, nir_def *element, nir_def *number, const llvm::Value *value) {
    if (entry.stage != shader::Stage::Mesh) throw Refusal("Only a mesh function sets vertices and primitives");
    if (name == "position") nir_store_var(&b, verticesSet, nir_umax(&b, nir_load_var(&b, verticesSet), nir_iadd_imm(&b, nir_umin_imm(&b, number, entry.mesh.vertices - 1), 1)), 1);
    const auto *vertex = vertexPart.find(name, data), *field = vertex ? vertex : primitivePart.find(name, data);
    if (!field) return;                                // the fragment function does not read it
    const MeshPart &part = vertex ? vertexPart : primitivePart;
    nir_def *offset = nir_imul_imm(&b, nir_umin_imm(&b, number, (vertex ? entry.mesh.vertices : entry.mesh.primitives) - 1), part.bytes);
    offset = nir_iadd_imm(&b, offset, (vertex ? unit : primitivesAt) + field->offset);
    if (element) offset = nir_iadd(&b, offset, nir_imul_imm(&b, nir_umin_imm(&b, element, field->type->getArrayNumElements() - 1), sizeof(float)));
    auto *t = value->getType();
    store(nir_build_deref_cast_with_alignment(&b, offset, nir_var_mem_shared, stored(t), 0, std::max(1u, t->getScalarSizeInBits() / 8), 0), t, get(value), 0);
}

static nir_def *word(const Call &c, unsigned i) { return nir_u2u32(c.b(), c.def(i)); }

// (mesh, count)
Value setPrimitiveCount(const Call &c) { return c.t.setPrimitives(word(c, 1)), Value{}; }
// (mesh, corner, the number of a vertex or a vector of such)
Value setIndices(const Call &c) { return c.t.setCorners(word(c, 1), c.def(2)), Value{}; }
// (properties of the mesh grid, threadgroups)
Value setMeshThreadgroups(const Call &c) { return c.t.launch(c.t.fit(c.def(1), llvm::FixedVectorType::get(llvm::Type::getInt32Ty(c.call.getContext()), 3))), Value{}; }
// (mesh, which data or clip distance, the vertex or the primitive, value), and only the data and the distances have the second
Value setMeshOutput(const Call &c) {
    auto name = c.name.drop_front(strlen("set_"));
    name = name.take_front(name.find("_mesh"));
    const bool clips = name == "clip_distance";
    if (isData(name) || clips) c.t.setMesh(name, clips ? 0 : c.immediate(1), clips ? word(c, 1) : nullptr, word(c, 2), c.operand(3));
    else c.t.setMesh(name, 0, nullptr, word(c, 1), c.operand(2));
    return {};
}

// ---- the end of a mesh threadgroup

void Translator::endMesh() {
    nir_shared_atomic(&b, 32, nir_imm_int(&b, offsetof(Made, vertices)), nir_load_var(&b, verticesSet), .atomic_op = nir_atomic_op_umax);
    waitForThreadgroup(&b, nir_var_mem_shared);
    nir_def *made = nir_load_shared(&b, 2, 32, nir_imm_int(&b, 0), .align_mul = unit), *count = nir_channel(&b, made, offsetof(Made, primitives) / 4);
    nir_def *any = nir_ine_imm(&b, count, 0);
    nir_def *vertexUnits = nir_bcsel(&b, any, unitsOf(&b, nir_channel(&b, made, offsetof(Made, vertices) / 4), vertexPart.bytes), nir_imm_int(&b, 0));
    nir_def *units = nir_iadd(&b, vertexUnits, unitsOf(&b, count, primitivePart.bytes));
    nir_def *memory = drawAddress(offsetof(MeshDraw, memory));
    const auto unitAt = [&](nir_def *n) { return nir_iadd(&b, memory, nir_imul_imm(&b, nir_u2u64(&b, n), unit)); };

    when(isFirstThread(), [&] {
        nir_def *heap = drawAddress(offsetof(MeshDraw, heap));
        nir_def *size = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, heap, offsetof(MeshHeap, units)), .access = unchanging, .align_mul = 4);
        nir_def *place = nir_global_atomic(&b, 32, nir_iadd_imm(&b, heap, offsetof(MeshHeap, used)), units, .atomic_op = nir_atomic_op_iadd);
        nir_def *fits = nir_iand(&b, any, nir_uge(&b, size, nir_iadd(&b, place, units)));
        nir_store_shared(&b, nir_bcsel(&b, fits, place, nir_imm_int(&b, nowhere)), nir_imm_int(&b, offsetof(Made, place)), .align_mul = 4);

        nir_def *meshlet = nir_vec3(&b, place, nir_iadd(&b, place, vertexUnits), nir_bcsel(&b, fits, count, nir_imm_int(&b, 0)));
        nir_def *own = nir_imul_imm(&b, threadgroup, sizeof(Meshlet));
        nir_store_global(&b, meshlet, offsetBy(&b, drawAddress(offsetof(MeshDraw, meshes.memory)), own), .align_mul = sizeof(Meshlet));
    });
    waitForThreadgroup(&b, nir_var_mem_shared);

    // All threads copy, each its share.
    nir_def *place = nir_load_shared(&b, 1, 32, nir_imm_int(&b, offsetof(Made, place)), .align_mul = 4);
    nir_def *thread = systemValue("thread_index_in_threadgroup"), *threads = product(&b, nir_load_workgroup_size(&b));
    when(nir_ine_imm(&b, place, nowhere), [&] {
        nir_def *share = nir_udiv(&b, nir_iadd(&b, nir_usub_sat(&b, units, thread), nir_iadd_imm(&b, threads, -1)), threads);
        nir_def *toPrimitives = nir_isub(&b, nir_imm_int(&b, primitivesAt / unit), vertexUnits);
        repeat(share, [&](nir_def *n) {
            n = nir_iadd(&b, thread, nir_imul(&b, n, threads));
            nir_def *from = nir_iadd(&b, n, nir_bcsel(&b, nir_ult(&b, n, vertexUnits), nir_imm_int(&b, 1), toPrimitives));
            nir_store_global(&b, nir_load_shared(&b, 4, 32, nir_imul_imm(&b, from, unit), .align_mul = unit), unitAt(nir_iadd(&b, place, n)), .align_mul = unit);
        });
    });
}

// ---- the vertex function

nir_shader *Translator::meshVertices(const nir_shader_compiler_options *options) {
    const MeshType &mesh = entry.mesh;
    b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "mesh");
    shader = b.shader;
    impl = b.impl;
    const auto addressOf = [&](uint32_t offset) { return nir_pack_64_2x32(&b, loadRecord(&b, shader::Stage::Vertex, offset, 2)); };
    // What an index says, see Meshlet.
    const unsigned half = Meshlet::indexBits(sharesVertices()) / 2;
    nir_def *index = nir_load_vertex_id(&b), *vertex = nir_iand_imm(&b, index, BITFIELD_MASK(half));
    nir_def *which = nir_iadd(&b, pushConstant(&b, shader::baseVertexOffset, 1), nir_ushr_imm(&b, index, half));
    nir_def *own = offsetBy(&b, addressOf(offsetof(MeshDraw, meshes.memory)), nir_imul_imm(&b, which, sizeof(Meshlet)));
    nir_def *meshlet = nir_load_global(&b, 2, 32, own, .access = unchanging, .align_mul = sizeof(Meshlet));
    nir_def *memory = addressOf(offsetof(MeshDraw, memory));
    const auto address = [&](unsigned part, nir_def *n, uint32_t bytes) {
        nir_def *start = nir_imul_imm(&b, nir_u2u64(&b, nir_channel(&b, meshlet, part)), unit);
        return offsetBy(&b, nir_iadd(&b, memory, start), nir_imul_imm(&b, n, bytes));
    };
    const auto read = [&](const MeshPart::Field &field, nir_def *start) {
        const unsigned alignment = std::max<unsigned>(1, layout.getTypeStoreSize(field.type->getScalarType()->isArrayTy() ? field.type->getArrayElementType() : field.type->getScalarType()));
        return load(nir_build_deref_cast_with_alignment(&b, nir_iadd_imm(&b, start, field.offset), nir_var_mem_global, stored(field.type), 0, alignment, 0), field.type, unchanging);
    };
    nir_def *number = nullptr, *primitive = nullptr, *culled = nullptr;
    if (!sharesVertices()) {
        number = nir_udiv_imm(&b, vertex, mesh.corners);
        primitive = address(1, number, primitivePart.bytes);
        nir_def *corner = nir_isub(&b, vertex, nir_imul_imm(&b, number, mesh.corners));
        vertex = nir_u2u32(&b, nir_load_global(&b, 1, 8, offsetBy(&b, primitive, corner), .access = unchanging, .align_mul = 1));
    }
    for (auto &field : primitivePart.fields) {
        const auto name = nameOf(*field.item);
        Value value = read(field, primitive);
        if (name == "primitive_culled") culled = nir_i2b(&b, value.def);
        else if (name == "primitive_id") number = nir_u2u32(&b, value.def);
        else output(*field.item, value, field.type);
    }
    nir_def *start = address(0, vertex, vertexPart.bytes);
    for (auto &field : vertexPart.fields) {
        Value value = read(field, start);
        // A culled primitive has no area, and lies where not even a point would reach the target.
        if (culled && field.item->kind() == "position") value.def = nir_bcsel(&b, culled, nir_imm_vec4(&b, 16, 16, 0, 1), value.def);
        output(*field.item, value, field.type);
    }
    if (asksPrimitives()) outputVariable(VARYING_SLOT_VAR0 + shader::primitiveNumberVarying, GLSL_TYPE_UINT, number);
    if (asksVertices()) numberVertex();
    nir_shader_gather_info(shader, impl);
    return std::exchange(shader, nullptr);
}

}  // namespace compiler
