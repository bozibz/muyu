// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metal's ray tracing on Mesa's ray queries, which Turnip lowers to loops over the GPU's ray_intersection. An intersector is a query that
// runs to its end where it stands; an intersection_query is one that the function steps itself.
#include "builtins.h"
#include "precise.h"

#include "bvh/tu_bvh_defines.h"
#include "compiler/spirv/spirv.h"

namespace compiler {

using llvm::StringRef;

namespace {

// What an intersector or the reset of a query is given last. The enumerations are masks of bits, but for the winding.
enum Parameter { Winding, TriangleCull, GeometryCull, OpacityCull, ForcedOpacity, GeometryType, CurveBasis, CurveType, ControlPoints, Parameters };
enum : uint32_t { cullsFront = 1, cullsBack = 2 };
enum : uint32_t { forcesOpaque = 1, forcesNonOpaque = 2 };

constexpr unsigned triangleType = 1;                   // of an intersection
constexpr auto constantMemory = gl_access_qualifier(ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
constexpr uint32_t counterclockwise = VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR << 24;       // where Turnip takes a ray's own

struct RayTracing {
    const Call &c;
    Translator &t = c.t;
    nir_builder *b = &t.b;
    StringRef function = c.name.split('.').first;
    const bool callback = function == "intersect_direct_access";             // whose results an intersection_result_ref reads from the query
    nir_def *payload = nullptr;
    // Motion only adds a time: no structure here moves, because the driver builds none that does. Nor does one hold curves.
    bool functionBuffer = false, instancing = false, levels = false, triangleData = false, curveData = false, worldSpaceData = false, userData = false, motion = false;

    explicit RayTracing(const Call &c) : c(c) {
        for (auto [tag, rest] = c.name.split('.').second.split('.'); !tag.empty(); std::tie(tag, rest) = rest.split('.')) {
            if (tag == "intersection_function_buffer") functionBuffer = true;
            else if (tag == "instancing") instancing = true;
            else if (tag == "multi_level_instancing") instancing = levels = true;
            else if (tag == "triangle_data") triangleData = true;
            else if (tag == "curve_data") curveData = true;
            else if (tag == "world_space_data") worldSpaceData = true;
            else if (tag == "user_data") userData = true;
            else if (tag == "primitive_motion" || tag == "instance_motion") motion = true;
            else if (tag != "extended_limits") c.refuse();
        }
    }

    // ---- a query

    nir_def *value(nir_def *query, nir_ray_query_value which, bool committed, unsigned lanes = 1, unsigned bits = 32, unsigned column = 0) const {
        return nir_rq_load(b, lanes, bits, query, .ray_query_value = which, .committed = committed, .column = column);
    }
    nir_def *type(nir_def *query, bool committed) const {
        nir_def *x = value(query, nir_ray_query_value_intersection_type, committed);
        return committed ? x : nir_iadd_imm(b, x, 1);  // a candidate is never none
    }
    nir_def *instanceAt(nir_def *structure, nir_def *id) const {             // the address of its descriptor, after which is the next
        return nir_iadd(b, structure, nir_imul_imm(b, nir_u2u64(b, nir_iadd_imm(b, id, 1)), sizeof(tu_instance_descriptor)));
    }
    nir_def *structureIn(nir_def *instance) const {
        return nir_isub(b, word(instance, offsetof(tu_instance_descriptor, bvh_ptr), 64), nir_u2u64(b, word(instance, offsetof(tu_instance_descriptor, bvh_offset), 32)));
    }

    // Goes down the instances that hold each other to the candidate or the hit. BODY gets the level, from zero, the ID and the address.
    void eachInstance(nir_def *query, bool committed, llvm::function_ref<void(nir_def *, nir_def *, nir_def *)> body) const {
        auto *structure = nir_local_variable_create(b->impl, glsl_uint64_t_type(), "structure");
        nir_store_var(b, structure, value(query, nir_ray_query_value_structure, committed, 1, 64), 1);
        t.repeat(value(query, nir_ray_query_value_intersection_instance_count, committed), [&](nir_def *level) {
            nir_def *id = nir_rq_load_instance(b, query, level, .committed = committed), *instance = instanceAt(nir_load_var(b, structure), id);
            body(level, id, instance);
            nir_store_var(b, structure, structureIn(instance), 1);
        });
    }
    void eachId(nir_def *query, bool committed, bool ofUser, llvm::function_ref<void(nir_def *, nir_def *)> body) const {
        eachInstance(query, committed, [&](nir_def *level, nir_def *id, nir_def *instance) {
            body(level, ofUser ? word(instance, offsetof(tu_instance_descriptor, user_index), 32) : id);
        });
    }

    std::vector<Value> productOfMatrices(nir_def *query, bool toWorld, bool committed) const {
        auto *product = nir_local_variable_create(b->impl, glsl_array_type(glsl_vec_type(3), 4, 0), "transform");
        auto columns = [&] {
            std::array<nir_def *, 4> all;
            for (unsigned i = 0; i < 4; ++i) all[i] = nir_load_array_var_imm(b, product, i);
            return all;
        };
        for (unsigned i = 0; i < 4; ++i) nir_store_array_var_imm(b, product, i, nir_imm_vec3(b, i == 0, i == 1, i == 2), 7);
        eachInstance(query, committed, [&](nir_def *, nir_def *, nir_def *instance) {
            nir_def *rows[3];
            const unsigned at = toWorld ? offsetof(tu_instance_descriptor, otw_matrix) : offsetof(tu_instance_descriptor, wto_matrix);
            for (unsigned r = 0; r < 3; ++r) rows[r] = nir_load_global(b, 4, 32, nir_iadd_imm(b, instance, at + 16 * r), .access = constantMemory, .align_mul = 16);
            std::array<nir_def *, 4> own, before = columns();
            for (unsigned i = 0; i < 4; ++i) own[i] = nir_vec3(b, nir_channel(b, rows[0], i), nir_channel(b, rows[1], i), nir_channel(b, rows[2], i));
            const auto &left = toWorld ? before : own, &right = toWorld ? own : before;
            for (unsigned i = 0; i < 4; ++i) {
                nir_def *column = i == 3 ? left[3] : nir_imm_vec3(b, 0, 0, 0);
                for (unsigned j = 0; j < 3; ++j) column = nir_fadd(b, column, nir_fmul(b, left[j], nir_channel(b, right[i], j)));
                nir_store_array_var_imm(b, product, i, column, 7);
            }
        });
        std::vector<Value> all;
        for (nir_def *column : columns()) all.push_back({column});
        return all;
    }
    std::vector<Value> matrix(nir_def *query, bool toWorld, bool committed) const {
        if (levels) return productOfMatrices(query, toWorld, committed);
        std::vector<Value> columns;
        for (unsigned i = 0; i < 4; ++i)
            columns.push_back({value(query, toWorld ? nir_ray_query_value_intersection_object_to_world : nir_ray_query_value_intersection_world_to_object, committed, 3, 32, i)});
        return columns;
    }

    nir_def *structureOf(nir_def *query, bool committed) const {              // that holds the primitive
        return instancing ? value(query, nir_ray_query_value_intersection_instance_structure, committed, 1, 64) : value(query, nir_ray_query_value_structure, committed, 1, 64);
    }
    nir_def *geometryRecord(nir_def *query, nir_def *structure, bool committed) const {          // the words of a shader::GeometryRecord
        nir_def *geometry = value(query, nir_ray_query_value_intersection_geometry_index, committed);
        nir_def *record = nir_iadd(b, structure, nir_imul_imm(b, nir_u2u64(b, geometry), sizeof(shader::GeometryRecord)));
        static_assert(offsetof(shader::GeometryRecord, dataOffset) == 0 && offsetof(shader::GeometryRecord, dataStride) == 8 &&
                      offsetof(shader::GeometryRecord, functionOffset) == 12);
        return nir_load_global(b, 4, 32, nir_iadd_imm(b, record, shader::geometryRecords), .access = constantMemory, .align_mul = sizeof(shader::GeometryRecord));
    }
    nir_def *primitiveData(nir_def *query, bool committed) const {
        nir_def *structure = structureOf(query, committed), *words = geometryRecord(query, structure, committed);
        nir_def *offset = nir_pack_64_2x32(b, nir_channels(b, words, 3)), *stride = nir_channel(b, words, 2);
        nir_def *place = nir_iadd(b, offset, nir_umul_2x32_64(b, value(query, nir_ray_query_value_intersection_primitive_index, committed), stride));
        return nir_bcsel(b, nir_ieq_imm(b, offset, 0), offset, nir_iadd(b, structure, place));
    }

    // A ray that Metal calls invalid hits nothing, like one through no structure.
    nir_def *validStructure(nir_def *structure, nir_def *origin, nir_def *direction, nir_def *least, nir_def *most) const {
        const Math exact(b, nir_fp_preserve_nan | nir_fp_preserve_inf);
        nir_def *infinity = nir_imm_float(b, INFINITY);
        auto finite = [&](nir_def *x) { return nir_ball(b, nir_flt(b, nir_fabs(b, x), infinity)); };
        nir_def *valid = nir_iand(b, nir_iand(b, finite(origin), finite(direction)), nir_bany(b, nir_fneu_imm(b, direction, 0)));
        valid = nir_iand(b, valid, nir_iand(b, nir_fge_imm(b, least, 0), nir_iand(b, nir_flt(b, least, infinity), nir_fge(b, most, least))));
        return nir_bcsel(b, valid, structure, nir_imm_int64(b, 0));
    }

    // Operands from AT on: origin, direction, least and most distance, structure, then the mask if there are instances and the time if
    // anything moves. Leaves AT at what follows. The parameters start at PARAMETERS.
    void initialize(nir_def *query, unsigned &at, unsigned parameters, uint32_t moreFlags = 0) const {
        auto p = [&](unsigned i) { return c.def(parameters + i); };
        auto move = [&](nir_def *x, uint32_t from, uint32_t to) {
            x = nir_iand_imm(b, x, from);
            return from < to ? nir_ishl_imm(b, x, util_logbase2(to / from)) : nir_ushr_imm(b, x, util_logbase2(from / to));
        };
        nir_def *acceptsAny = c.def(parameters + Parameters + instancing);    // after whether the transforms are the identity
        nir_def *skipped = nir_ior(b, p(GeometryCull), nir_inot(b, p(GeometryType)));
        nir_def *flags[] = {
            moreFlags & SpvRayFlagsOpaqueKHRMask ? nir_imm_int(b, 0) : move(p(ForcedOpacity), forcesOpaque | forcesNonOpaque, SpvRayFlagsOpaqueKHRMask | SpvRayFlagsNoOpaqueKHRMask),
            nir_bcsel(b, acceptsAny, nir_imm_int(b, SpvRayFlagsTerminateOnFirstHitKHRMask), nir_imm_int(b, 0)),
            move(p(TriangleCull), cullsFront, SpvRayFlagsCullFrontFacingTrianglesKHRMask), move(p(TriangleCull), cullsBack, SpvRayFlagsCullBackFacingTrianglesKHRMask),
            move(p(OpacityCull), 3, SpvRayFlagsCullOpaqueKHRMask | SpvRayFlagsCullNoOpaqueKHRMask),
            move(skipped, 3, SpvRayFlagsSkipTrianglesKHRMask | SpvRayFlagsSkipAABBsKHRMask),
            nir_bcsel(b, nir_ieq_imm(b, p(Winding), 0), nir_imm_int(b, 0), nir_imm_int(b, counterclockwise))};
        nir_def *all = nir_imm_int(b, moreFlags);
        for (auto *f : flags) all = nir_ior(b, all, f);

        nir_def *origin = c.def(at++), *direction = c.def(at++), *least = c.def(at++), *most = c.def(at++), *structure = c.def(at++);
        nir_def *mask = instancing ? c.def(at++) : nir_imm_int(b, ~0u);
        at += motion;
        nir_rq_initialize(b, query, validStructure(structure, origin, direction, least, most), all, mask, origin, least, direction, most);
    }

    // ---- intersection functions

    // Operands of an intersector: the ray and structure; the table of intersection functions, or their buffer, its size and stride and the
    // user's data; the payload and its size; how many levels of structures there may be, and, without a callback, where the IDs of the
    // instances and those of the user go; the parameters; and the buffer's base index and the multiplier of the geometry's number.
    unsigned firstOfTable() const { return 5 + instancing + motion; }
    unsigned payloadAt() const { return firstOfTable() + (functionBuffer ? 3 + userData : 1); }
    unsigned levelsAt() const { return payloadAt() + 2; }
    unsigned firstParameter() const { return levelsAt() + (!levels ? 0 : callback ? 1 : 3); }
    unsigned instanceLevels(unsigned operand) const { return levels ? std::max<uint64_t>(c.immediate(operand), 2) - 1 : 1; }
    unsigned end() const { return firstParameter() + Parameters + instancing + 1; }

    nir_def *bufferIndex(nir_def *query, bool committed) const {             // of the candidate's or the hit's function
        nir_def *geometry = value(query, nir_ray_query_value_intersection_geometry_index, committed);
        nir_def *index = nir_iadd(b, nir_iand_imm(b, c.def(end()), 15), nir_imul(b, nir_iand_imm(b, c.def(end() + 1), 15), geometry));
        return instancing ? nir_iadd(b, index, value(query, nir_ray_query_value_intersection_instance_sbt_index, committed)) : index;
    }
    nir_def *geometryOffset(nir_def *query) const { return nir_channel(b, geometryRecord(query, structureOf(query, false), false), 3); }
    nir_def *handleOfCandidate(nir_def *query) const {                       // zero for none
        nir_def *table = c.def(firstOfTable());
        return t.choose(nir_ine_imm(b, table, 0), llvm::Type::getInt32Ty(c.call.getContext()), [&]() -> Value {
            if (functionBuffer) return {word(nir_iadd(b, table, nir_umul_2x32_64(b, bufferIndex(query, false), nir_u2u32(b, c.def(firstOfTable() + 2)))), 0, 32)};
            nir_def *index = geometryOffset(query);
            if (instancing) index = nir_iadd(b, index, value(query, nir_ray_query_value_intersection_instance_sbt_index, false));
            return {word(nir_iadd(b, table, nir_u2u64(b, nir_imul_imm(b, index, sizeof(uint64_t)))), sizeof(shader::FunctionTable), 32)};
        }, {nir_imm_int(b, 0)}).def;
    }

    Value matrixFor(llvm::Type *type, nir_def *query, bool toWorld) const {
        Value value{nullptr, matrix(query, toWorld, false)};
        if (type->isPointerTy()) {
            auto *variable = nir_local_variable_create(b->impl, glsl_array_type(glsl_vec_type(3), 4, 16), "transform");
            for (unsigned i = 0; i < 4; ++i) nir_store_array_var_imm(b, variable, i, value.members[i].def, 7);
            return {&nir_build_deref_var(b, variable)->def};
        }
        for (; type->isStructTy() && type->getStructNumElements() == 1; type = type->getStructElementType(0)) value = {nullptr, {value}};
        return value;
    }

    Value argument(const IntersectionFunction &f, const Input &in, nir_def *query) const {
        const auto kind = in.kind();
        auto *type = in.argument->getType();
        if (levels && (kind == "instance_id_count" || kind == "user_instance_id_count"))
            return {t.fit(value(query, nir_ray_query_value_intersection_instance_count, false), type)};
        if (levels && (kind == "instance_id" || kind == "user_instance_id")) {
            auto *ids = nir_local_variable_create(b->impl, glsl_array_type(glsl_uint_type(), instanceLevels(levelsAt()), 4), "ids");
            eachId(query, false, kind != "instance_id", [&](nir_def *level, nir_def *id) { nir_store_array_var(b, ids, level, id, 1); });
            return {&nir_build_deref_var(b, ids)->def};
        }
        static constexpr struct { const char *kind; nir_ray_query_value value; uint8_t lanes, bits; bool instanced, ofHit; } values[] = {
            {"origin", nir_ray_query_value_intersection_object_ray_origin, 3, 32}, {"direction", nir_ray_query_value_intersection_object_ray_direction, 3, 32},
            {"world_space_origin", nir_ray_query_value_world_ray_origin, 3, 32}, {"world_space_direction", nir_ray_query_value_world_ray_direction, 3, 32},
            {"min_distance", nir_ray_query_value_tmin, 1, 32}, {"max_distance", nir_ray_query_value_intersection_t, 1, 32, false, true},
            {"distance", nir_ray_query_value_intersection_t, 1, 32}, {"primitive_id", nir_ray_query_value_intersection_primitive_index, 1, 32},
            {"geometry_id", nir_ray_query_value_intersection_geometry_index, 1, 32}, {"barycentric_coord", nir_ray_query_value_intersection_barycentrics, 2, 32},
            {"front_facing", nir_ray_query_value_intersection_front_face, 1, 1}, {"opaque_primitive", nir_ray_query_value_intersection_candidate_aabb_opaque, 1, 1},
            {"instance_id", nir_ray_query_value_intersection_instance_id, 1, 32, true}, {"user_instance_id", nir_ray_query_value_intersection_instance_custom_index, 1, 32, true},
            {"instance_intersection_function_table_offset", nir_ray_query_value_intersection_instance_sbt_index, 1, 32, true}};
        for (auto &v : values)
            if (kind == v.kind && (instancing || !v.instanced)) return {t.fit(value(query, v.value, v.ofHit, v.lanes, v.bits), type)};
        if (kind == "geometry_intersection_function_table_offset") return {t.fit(geometryOffset(query), type)};
        if (kind == "primitive_data") return {primitiveData(query, false)};
        if (kind == "payload") return {payload};
        if (kind == "time" && motion) return {t.fit(c.def(5 + instancing), type)};
        if (kind == "object_to_world_transform" && instancing) return matrixFor(type, query, true);
        if (kind == "world_to_object_transform" && instancing) return matrixFor(type, query, false);
        if (kind == "function_id" && functionBuffer) return {t.fit(bufferIndex(query, false), type)};
        if (kind == "user_data_buffer" && functionBuffer) return {userData ? c.def(firstOfTable() + 3) : nir_imm_int64(b, 0)};
        if (type->isPointerTy() && c.t.inBuffers(type->getPointerAddressSpace()) && !functionBuffer)
            return {word(nir_iadd_imm(b, c.def(firstOfTable()), in.location() * sizeof(uint64_t)), 0, 64)};
        throw Refusal("The argument " + in.name() + " of the intersection function " + f.function->getName().str() + " is not supported");
    }

    // Asks the function that the candidate has, one of FUNCTIONS, and does what it says.
    void ask(const std::vector<const llvm::Function *> &functions, nir_def *handle, nir_def *query) const {
        t.dispatch(functions, handle, [&](const llvm::Function &function) {
            auto &f = *llvm::find_if(t.entry.intersections, [&](auto &f) { return f.function == &function; });
            std::vector<Value> arguments;
            for (auto &a : function.args()) arguments.push_back(t.zero(a.getType()));
            for (auto &in : f.inputs)
                if (!in.argument->use_empty()) arguments[in.argument->getArgNo()] = argument(f, in, query);
            const Value said = t.call(function, std::move(arguments));
            auto output = [&](StringRef kind) -> nir_def * {
                for (size_t i = 0; i < f.outputs.size(); ++i)
                    if (f.outputs[i] && f.outputs[i]->kind() == kind) return said.members.empty() ? said.def : said.members.at(i).def;
                return nullptr;
            };
            auto isTrue = [&](nir_def *x) { return x->bit_size == 1 ? x : nir_ine_imm(b, x, 0); };
            nir_def *accepts = output("accept_intersection"), *goesOn = output("continue_search"), *distance = output("distance");
            if (!accepts || (f.ofBoxes && !distance)) throw Refusal("The intersection function " + function.getName().str() + " does not say whether, or where, the ray meets the primitive");
            t.when(isTrue(accepts), [&] {
                if (f.ofBoxes) nir_rq_generate_intersection(b, query, distance);
                else nir_rq_confirm_intersection(b, query);
                if (goesOn) t.when(nir_inot(b, isTrue(goesOn)), [&] { nir_rq_terminate(b, query); });
            });
        });
    }

    // ---- an intersector

    // The payload of a callback is its own, since what was passed may be a constant.
    nir_def *copyOfPayload() const {
        const uint64_t bytes = c.immediate(payloadAt() + 1);
        if (!bytes) return c.def(payloadAt());
        auto *words = llvm::ArrayType::get(llvm::Type::getInt32Ty(c.call.getContext()), DIV_ROUND_UP(bytes, 4));
        nir_deref_instr *from = t.deref(c.operand(payloadAt()), words);
        if (const nir_variable *all = nir_deref_instr_get_variable(from); all && glsl_get_explicit_size(all->type, false) == bytes)
            from = nir_build_deref_var(b, const_cast<nir_variable *>(all));
        nir_deref_instr *copy = nir_build_deref_var(b, nir_local_variable_create(b->impl, from->type, "payload"));
        nir_memcpy_deref(b, copy, from, nir_imm_int(b, bytes));
        return &copy->def;
    }

    Value intersect() {
        const unsigned parameters = firstParameter();
        if (c.count() != end() + (functionBuffer ? 2 : 0)) c.refuse("has a form that is not supported");

        std::vector<const llvm::Function *> ofTriangles, ofBoxes;
        if (!nir_def_is_const(c.def(firstOfTable())))
            for (auto &f : t.entry.intersections)
                if (f.fromBuffer == functionBuffer) (f.ofBoxes ? ofBoxes : ofTriangles).push_back(f.function);

        // Without a function every triangle on the way is a hit and no box is. The GPU decides that alone when it takes all triangles for
        // opaque, which matters only where they are culled by it.
        payload = callback ? copyOfPayload() : c.def(payloadAt());
        const unsigned number = t.newRayQuery(instanceLevels(levelsAt()));
        nir_def *query = nir_imm_int(b, number);
        const bool alone = ofTriangles.empty() && ofBoxes.empty() && c.constant(parameters + OpacityCull) == 0;
        unsigned at = 0;
        initialize(query, at, parameters, (ofBoxes.empty() ? SpvRayFlagsSkipAABBsKHRMask : 0) | (alone ? SpvRayFlagsOpaqueKHRMask : 0));
        if (alone) nir_rq_proceed(b, 1, query);
        else t.repeatWhile([&] { return nir_rq_proceed(b, 1, query); }, [&] {
            if (ofTriangles.empty() && ofBoxes.empty()) {
                nir_rq_confirm_intersection(b, query);
                return;
            }
            nir_def *handle = handleOfCandidate(query), *isTriangle = nir_ieq_imm(b, type(query, false), triangleType);
            nir_def *hasFunction = nir_ugt_imm(b, handle, shader::opaqueCurve);
            t.when(nir_iand(b, isTriangle, nir_inot(b, hasFunction)), [&] { nir_rq_confirm_intersection(b, query); });
            if (!ofTriangles.empty()) t.when(nir_iand(b, isTriangle, hasFunction), [&] { ask(ofTriangles, handle, query); });
            if (!ofBoxes.empty()) t.when(nir_iand(b, nir_inot(b, isTriangle), hasFunction), [&] { ask(ofBoxes, handle, query); });
        });

        if (callback) {
            if (functionBuffer) t.hitFunctions[number] = bufferIndex(query, true);
            return {nullptr, {{query}, {payload}}};
        }

        auto *result = c.call.getType();
        nir_def *found = type(query, true);
        Value miss = t.zero(result);
        miss.members.at(1).def = c.def(3);
        return t.choose(nir_ine_imm(b, found, 0), result, [&]() -> Value {
            auto number = [&](nir_ray_query_value which) -> Value { return {value(query, which, true)}; };
            std::vector<Value> m = {{found}, number(nir_ray_query_value_intersection_t), number(nir_ray_query_value_intersection_primitive_index),
                                    number(nir_ray_query_value_intersection_geometry_index), {primitiveData(query, true)}};
            if (functionBuffer) m.push_back({bufferIndex(query, true)});
            if (levels) {
                m.push_back({nir_u2u8(b, value(query, nir_ray_query_value_intersection_instance_count, true))});
                for (bool ofUser : {false, true})
                    eachId(query, true, ofUser, [&](nir_def *level, nir_def *id) { nir_store_deref(b, wordIn(levelsAt() + 1 + ofUser, level), id, 1); });
            } else if (instancing) m.insert(m.end(), {number(nir_ray_query_value_intersection_instance_id), number(nir_ray_query_value_intersection_instance_custom_index)});
            if (triangleData) m.insert(m.end(), {{value(query, nir_ray_query_value_intersection_barycentrics, true, 2)}, {value(query, nir_ray_query_value_intersection_front_face, true, 1, 1)}});
            if (curveData) m.push_back({nir_imm_float(b, 0)});
            if (worldSpaceData)
                for (bool toWorld : {false, true}) llvm::append_range(m, matrix(query, toWorld, true));
            if (m.size() != miss.members.size()) c.refuse("returns a form that is not supported");
            return {nullptr, std::move(m)};
        }, miss);
    }

    // ---- functions of a query, and of an intersection_result_ref, which is one that is done

    Value ofQuery(StringRef what) const {
        if (what == "allocate") return {nir_imm_int(b, t.newRayQuery(instanceLevels(0)))};
        if (what == "deallocate") return {};
        nir_def *query = c.def(0);
        if (what == "reset") {
            const unsigned parameters = 6 + instancing;
            if (c.count() != parameters + Parameters + instancing + 1) c.refuse("has a form that is not supported");
            unsigned at = 1;
            return initialize(query, at, parameters), Value{};
        }
        if (what == "next") return {nir_rq_proceed(b, 1, query)};
        if (what == "abort") return nir_rq_terminate(b, query), Value{};
        if (what == "commit_triangle_intersection") return nir_rq_confirm_intersection(b, query), Value{};
        if (what == "commit_bounding_box_intersection") return nir_rq_generate_intersection(b, query, c.def(1)), Value{};
        if (what == "commit_curve_intersection") return {};

        if (what == "get_world_space_ray_origin") return {value(query, nir_ray_query_value_world_ray_origin, false, 3)};
        if (what == "get_world_space_ray_direction") return {value(query, nir_ray_query_value_world_ray_direction, false, 3)};
        if (what == "get_ray_min_distance") return {value(query, nir_ray_query_value_tmin, false)};
        const bool committed = what.consume_front("get_committed_") || what.consume_front("is_committed_");
        if (!committed && !what.consume_front("get_candidate_") && !what.consume_front("is_candidate_")) c.refuse();
        return member(query, what, committed);
    }

    Value ofResult(StringRef what) const {
        if (what == "release") return {};
        nir_def *query = c.def(0);
        what.consume_front("get_") || what.consume_front("is_");
        // The ray as it was passed: a miss has no instance to have it in another space.
        if (what == "ray_origin") return {value(query, nir_ray_query_value_world_ray_origin, false, 3)};
        if (what == "ray_direction") return {value(query, nir_ray_query_value_world_ray_direction, false, 3)};
        if (what == "ray_min_distance") return {value(query, nir_ray_query_value_tmin, false)};
        if (what == "function_id" && nir_def_is_const(query))
            if (auto known = t.hitFunctions.find(nir_scalar_as_uint(nir_get_scalar(query, 0))); known != t.hitFunctions.end()) return {known->second};
        return member(query, what == "type" ? "intersection_type" : what, true);
    }

    // WHAT the names of both say after their verbs.
    Value member(nir_def *query, StringRef what, bool committed) const {
        auto *result = c.call.getType();
        if (levels && (what == "instance_id" || what == "user_instance_id") && c.count() == 2) {
            auto *asked = nir_local_variable_create(b->impl, glsl_uint_type(), "id");
            nir_store_var(b, asked, nir_imm_int(b, 0), 1);
            eachId(query, committed, what != "instance_id", [&](nir_def *level, nir_def *id) {
                nir_store_var(b, asked, nir_bcsel(b, nir_ieq(b, level, nir_u2u32(b, c.def(1))), id, nir_load_var(b, asked)), 1);
            });
            return {nir_load_var(b, asked)};
        }
        static constexpr struct { const char *name; nir_ray_query_value value; uint8_t lanes, bits; } values[] = {
            {"distance", nir_ray_query_value_intersection_t, 1, 32}, {"triangle_distance", nir_ray_query_value_intersection_t, 1, 32},
            {"primitive_id", nir_ray_query_value_intersection_primitive_index, 1, 32}, {"geometry_id", nir_ray_query_value_intersection_geometry_index, 1, 32},
            {"instance_id", nir_ray_query_value_intersection_instance_id, 1, 32}, {"instance_count", nir_ray_query_value_intersection_instance_count, 1, 32},
            {"triangle_barycentric_coord", nir_ray_query_value_intersection_barycentrics, 2, 32},
            {"triangle_front_facing", nir_ray_query_value_intersection_front_face, 1, 1}, {"ray_origin", nir_ray_query_value_intersection_object_ray_origin, 3, 32},
            {"ray_direction", nir_ray_query_value_intersection_object_ray_direction, 3, 32}};
        for (auto &v : values)
            if (what == v.name) return {t.fit(value(query, v.value, committed, v.lanes, v.bits), result)};
        if (what == "intersection_type") return {type(query, committed)};
        if (what == "non_opaque_bounding_box") return {nir_inot(b, value(query, nir_ray_query_value_intersection_candidate_aabb_opaque, false, 1, 1))};
        if (what == "curve_parameter") return t.zero(result);

        // The rest lies in the structure, where a function may look before it knows of a hit.
        auto load = [&]() -> Value {
            if (what == "object_to_world_transform") return {nullptr, matrix(query, true, committed)};
            if (what == "world_to_object_transform") return {nullptr, matrix(query, false, committed)};
            if (what == "user_instance_id") return {value(query, nir_ray_query_value_intersection_instance_custom_index, committed)};
            if (what == "primitive_data") return {primitiveData(query, committed)};
            c.refuse();
        };
        return committed ? t.choose(nir_ine_imm(b, type(query, true), 0), result, load, t.zero(result)) : load();
    }

    // ---- structures

    nir_def *word(nir_def *address, unsigned offset, unsigned bits) const {
        return nir_load_global(b, 1, bits, nir_iadd_imm(b, address, offset), .access = constantMemory, .align_mul = bits / 8);
    }
    nir_deref_instr *wordIn(unsigned operand, nir_def *index) const {        // of an array in thread memory
        auto *first = t.deref(c.operand(operand), llvm::Type::getInt32Ty(c.call.getContext()));
        if (first->deref_type == nir_deref_type_array && nir_src_is_const(first->arr.index) && !nir_src_as_uint(first->arr.index))
            return nir_build_deref_array(b, nir_deref_instr_parent(first), nir_u2uN(b, index, first->def.bit_size));
        return nir_build_deref_ptr_as_array(b, first, nir_u2uN(b, index, first->def.bit_size));
    }

    Value emit() {
        if (function == "intersect" || callback) return intersect();
        if (StringRef what = function; what.consume_back("_intersection_query")) return ofQuery(what);
        if (StringRef what = function; what.consume_back("_intersection_result")) return ofResult(what);
        auto *result = c.call.getType();
        if (function.starts_with("get_resource_id_") && function.ends_with("_acceleration_structure")) return {c.def(0)};
        if (function == "get_instance_count_instance_acceleration_structure")
            return t.choose(nir_ine_imm(b, c.def(0), 0), result, [&] { return Value{word(c.def(0), offsetof(tu_accel_struct_header, instance_count), 32)}; }, t.zero(result));
        if (function == "get_primitive_acceleration_structure_instance_acceleration_structure" || function == "get_instance_acceleration_structure_instance_acceleration_structure")
            return {structureIn(instanceAt(c.def(0), c.def(1)))};
        c.refuse();
    }
};

}  // namespace

Value emitRayTracing(const Call &call) { return RayTracing(call).emit(); }

// Until here a query is its number, from 1, that private memory may have held.
void placeRayQueries(nir_shader *shader, nir_function_impl *impl, unsigned count, unsigned levels) {
    auto *queries = nir_local_variable_create(impl, glsl_array_type(glsl_uint_type(), count, 0), "queries");
    queries->data.ray_query = true;
    queries->data.driver_location = levels;            // where Turnip looks for it
    nir_shader_intrinsics_pass(shader, [](nir_builder *b, nir_intrinsic_instr *i, void *queries) {
        if (!nir_intrinsic_is_ray_query(i->intrinsic)) return false;
        b->cursor = nir_before_instr(&i->instr);
        nir_deref_instr *all = nir_build_deref_var(b, static_cast<nir_variable *>(queries));
        nir_def *number = i->src[0].ssa;
        nir_src_rewrite(&i->src[0], &(nir_def_is_const(number) ? nir_build_deref_array_imm(b, all, nir_src_as_uint(i->src[0]) - 1)
                                                               : nir_build_deref_array(b, all, nir_iadd_imm(b, number, -1)))->def);
        return true;
    }, nir_metadata_control_flow, queries);
}

}  // namespace compiler
