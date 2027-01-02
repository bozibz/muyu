// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ray tracing against a caster that tries every primitive in turn, in double precision, and says how far off single precision may be. A ray
// that this could turn, for it passes an edge or meets two things at nearly one distance, is left out.
#import "../Gpu.h"
#include <cmath>
#include <functional>

namespace {

using V = simd_double3;
using Corners = std::array<V, 3>;
using Cloud = std::vector<Corners>;

// ---- a scene, as the caster knows it

struct Primitive {
    Corners at;                                            // of a box the least and the greatest corner
    bool box, opaque;
    uint32_t geometry, number;
};
struct Model {
    std::vector<Primitive> primitives;
    std::vector<uint32_t> offsets;                         // of each geometry in a table of functions
    id<MTLAccelerationStructure> structure;
};
struct Instance {
    const Model *model;
    simd_double4x4 matrix = matrix_identity_double4x4;
    MTLAccelerationStructureInstanceOptions options = 0;
    uint32_t mask = ~0u, user = 0, offset = 0;
};
using Scene = std::vector<Instance>;

// These three are in the shaders, too.
struct Ray { float origin[3], least, direction[3], most; };
struct Settings { uint32_t mask = ~0u, cull = 0, counterclockwise = 0, opacityCull = 0, forced = 0, any = 0; };       // 1 front or opaque, 2 not
struct Hit {
    uint32_t type;
    float distance;
    uint32_t primitive, geometry, instance, user;
    float weights[2];
    uint32_t front, data;
};

// What an intersection function says of a triangle that is not opaque or of a box: the distance, or less than zero for no hit.
struct Candidate { const Instance &instance; const Primitive &primitive; V origin, direction; double distance, u, v; bool front; };
using Judge = std::function<double(const Candidate &)>;

struct Want {
    bool hit = false, unsure = false;
    double distance = INFINITY, u = 0, v = 0;
    double slack = 0, skew = 0;                            // of the distance, and of u and v
    bool front = false;
    const Instance *instance = nullptr;
    const Primitive *primitive = nullptr;
};

// A single precision result of numbers up to REACH that went through a dozen operations or two: thrice the worst in random triangles that were
// moved and met in single precision by the textbook's formulas.
double roundingOf(double reach) { return 16 * 0x1p-24 * reach; }

Want cast(const Scene &scene, const std::vector<simd_double4x4> &inverses, const Ray &ray, const Settings &s, const Judge &judge) {
    Want best;
    double rival = INFINITY;                               // where something else may be, at the nearest
    const V origin = {ray.origin[0], ray.origin[1], ray.origin[2]}, direction = {ray.direction[0], ray.direction[1], ray.direction[2]};
    for (size_t i = 0; i < scene.size(); i++) {
        const Instance &instance = scene[i];
        if (!(instance.mask & s.mask)) continue;
        const V o = simd_mul(inverses[i], simd_make_double4(origin, 1)).xyz, d = simd_mul(inverses[i], simd_make_double4(direction, 0)).xyz;
        for (const Primitive &p : instance.model->primitives) {
            bool opaque = p.opaque;
            if (instance.options & MTLAccelerationStructureInstanceOptionOpaque) opaque = true;
            if (instance.options & MTLAccelerationStructureInstanceOptionNonOpaque) opaque = false;
            if (s.forced) opaque = s.forced == 1;
            if (s.opacityCull == (opaque ? 1 : 2)) continue;
            Candidate c = {instance, p, o, d, -1, 0, 0, false};
            double slack = 1e-3, skew = 0;                 // a box's function has the distance from more than the ray and the box
            bool doubtful = false;
            if (!p.box) {
                const V e = p.at[1] - p.at[0], f = p.at[2] - p.at[0], normal = simd_cross(e, f), from = o - p.at[0], q = simd_cross(from, d);
                const double facing = simd_dot(d, normal);
                if (!facing) continue;
                c.u = -simd_dot(f, q) / facing, c.v = simd_dot(e, q) / facing, c.distance = -simd_dot(from, normal) / facing;
                // The rounded point lies off the ray by as much, and along the plane by that over the sine of the angle between the two. The
                // normal of a sliver is as uncertain as its longest side is longer than its height.
                const double longest = std::max({simd_length(e), simd_length(f), simd_length(e - f)}), height = simd_length(normal) / longest;
                const double reach = simd_length(o) + simd_length(inverses[i].columns[3].xyz) + simd_length(p.at[0]) + longest * longest / height;
                const double sine = std::fabs(facing) / simd_length(normal) / simd_length(d), off = roundingOf(reach) / sine;
                slack = off / simd_length(d), skew = off / height;
                const double inside = std::min({c.u, c.v, 1 - c.u - c.v}), before = std::min(c.distance - ray.least, ray.most - c.distance);
                if (inside < -skew || before < -slack) continue;
                doubtful = inside < skew || before < slack;
                c.front = (facing < 0) != (s.counterclockwise != 0 ||
                                           instance.options & MTLAccelerationStructureInstanceOptionTriangleFrontFacingWindingCounterClockwise);
                if (!doubtful && s.cull == (c.front ? 1 : 2) && !(instance.options & MTLAccelerationStructureInstanceOptionDisableTriangleCulling))
                    continue;
            }
            if (p.box || (judge && !opaque)) c.distance = judge ? judge(c) : -1;
            if (c.distance < 0) continue;
            if (doubtful || c.distance >= best.distance) rival = std::min(rival, c.distance - slack);
            else {
                rival = std::min(rival, best.distance - best.slack);
                best = {true, false, c.distance, c.u, c.v, slack, skew, c.front, &instance, &p};
            }
        }
    }
    best.unsure = rival <= best.distance + best.slack && rival < INFINITY;
    return best;
}

// Compares what the shader found; at least one ray in twenty has to hit, and as many to miss.
void expectHits(NSString *what, const Scene &scene, const std::vector<Ray> &rays, const Hit *got, Settings s = {}, const Judge &judge = nullptr) {
    std::vector<simd_double4x4> inverses;
    for (const Instance &instance : scene) inverses.push_back(simd_inverse(instance.matrix));
    size_t hits = 0, misses = 0, wrong = 0;
    for (size_t i = 0; i < rays.size(); i++) {
        const Want want = cast(scene, inverses, rays[i], s, judge);
        const Hit &g = got[i];
        if (want.unsure) continue;
        (want.hit ? hits : misses)++;
        if (!want.hit) {
            if (g.type || g.distance != rays[i].most)
                mismatch(@"%@: ray %zu meets something at %g, and there is nothing", what, i, g.distance), wrong++;
        } else {
            const uint32_t instance = uint32_t(want.instance - scene.data());
            const bool same = g.type == (want.primitive->box ? 2 : 1) && g.primitive == want.primitive->number &&
                              g.geometry == want.primitive->geometry &&
                              (g.instance == ~0u || (g.instance == instance && g.user == want.instance->user)) &&
                              std::fabs(g.distance - want.distance) <= want.slack &&
                              (want.primitive->box || (std::fabs(g.weights[0] - want.u) <= want.skew &&
                                                       std::fabs(g.weights[1] - want.v) <= want.skew && g.front == want.front));
            if (!same) {
                mismatch(@"%@: ray %zu meets %u at %g: primitive %u of geometry %u of instance %d (user's %u) at (%g, %g), front %u; it should meet "
                          "%u at %g: primitive %u of geometry %u of instance %u (user's %u) at (%g, %g), front %u, give or take %.2g and %.2g",
                         what, i, g.type, g.distance, g.primitive, g.geometry, int(g.instance), g.user, g.weights[0], g.weights[1], g.front,
                         want.primitive->box ? 2 : 1, want.distance, want.primitive->number, want.primitive->geometry, instance, want.instance->user,
                         want.u, want.v, want.front, want.slack, want.skew);
                wrong++;
            }
        }
        if (wrong > 4) return;
    }
    expect(hits * 20 > rays.size() && misses * 20 > rays.size(), @"%@: of %zu rays %zu hit and %zu miss, which shows little", what, rays.size(), hits,
           misses);
}

// ---- random scenes

float between(std::mt19937 &rng, double least, double most) { return float(std::uniform_real_distribution<double>(least, most)(rng)); }
V somewhere(std::mt19937 &rng, double reach) { return {between(rng, -reach, reach), between(rng, -reach, reach), between(rng, -reach, reach)}; }

// Triangles of random sizes up to SIZE, turned at random, in the cube of -4 to 4.
Cloud cloud(std::mt19937 &rng, size_t count, double size) {
    Cloud all(count);
    for (Corners &corners : all) {
        const V center = somewhere(rng, 4);
        const double reach = size * std::pow(between(rng, 0.05, 1), 2);
        for (V &corner : corners) {
            const V at = center + somewhere(rng, reach);
            corner = {float(at.x), float(at.y), float(at.z)};
        }
    }
    return all;
}
// From around the scene to somewhere in it.
std::vector<Ray> aim(std::mt19937 &rng, size_t count, double at = 3) {
    std::vector<Ray> rays(count);
    for (Ray &ray : rays) {
        const V from = simd_normalize(somewhere(rng, 1)) * 12, to = somewhere(rng, at) - from;
        ray = {{float(from.x), float(from.y), float(from.z)}, 0, {float(to.x), float(to.y), float(to.z)}, 100};
    }
    return rays;
}
// Every other one goes through one of these triangles, however few they are.
std::vector<Ray> aim(std::mt19937 &rng, size_t count, const Cloud &at) {
    std::vector<Ray> rays = aim(rng, count);
    for (size_t i = 0; i < count; i += 2) {
        const Corners &corners = at[rng() % at.size()];
        const double u = between(rng, 0.1, 0.8), v = between(rng, 0.1, 0.9 - u);
        const V to = corners[0] + (corners[1] - corners[0]) * u + (corners[2] - corners[0]) * v;
        for (int c = 0; c < 3; c++) rays[i].direction[c] = float(to[c] - rays[i].origin[c]);
    }
    return rays;
}
// A turn, a scale for each axis and a move.
simd_double4x4 placed(std::mt19937 &rng, double least, double most) {
    const simd_double4x4 turn = simd_matrix4x4(simd_quaternion(double(between(rng, 0, 2 * M_PI)), simd_normalize(somewhere(rng, 1))));
    simd_double4x4 matrix = matrix_identity_double4x4;
    for (int c = 0; c < 4; c++) {
        const double scale = between(rng, least, most);
        const V move = somewhere(rng, 3);
        const V column = c == 3 ? move : turn.columns[c].xyz * scale;
        matrix.columns[c] = simd_make_double4(float(column.x), float(column.y), float(column.z), c == 3);
    }
    return matrix;
}

// ---- structures

void needsRayTracing() {
    if (!device.supportsRaytracing) refused(@"supportsRaytracing is NO");
}

void encodeBuilds(void (^encode)(id<MTLAccelerationStructureCommandEncoder>)) {
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLAccelerationStructureCommandEncoder> encoder = [commands accelerationStructureCommandEncoder];
        encode(encoder);
        [encoder endEncoding];
    });
}
id<MTLBuffer> scratch(NSUInteger bytes) { return buffer(bytes, MTLResourceStorageModePrivate); }

id<MTLAccelerationStructure> built(MTLAccelerationStructureDescriptor *descriptor) {
    needsRayTracing();
    const MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:descriptor];
    require(sizes.accelerationStructureSize && sizes.buildScratchBufferSize, @"a structure that takes no memory");
    id<MTLAccelerationStructure> structure = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
    require(structure && structure.size >= sizes.accelerationStructureSize, @"no structure of %lu bytes", sizes.accelerationStructureSize);
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder buildAccelerationStructure:structure descriptor:descriptor scratchBuffer:scratch(sizes.buildScratchBufferSize)
                        scratchBufferOffset:0];
    });
    return structure;
}

// Built while each primitive is where another will be, made as small as it can be, and then refitted to what is in INPUTS now.
id<MTLAccelerationStructure> refitted(MTLPrimitiveAccelerationStructureDescriptor *descriptor, const std::vector<id<MTLBuffer>> &inputs) {
    descriptor.usage = MTLAccelerationStructureUsageRefit;
    std::vector<std::vector<float>> now;
    for (id<MTLBuffer> input : inputs) {
        now.emplace_back(contents<float>(input), contents<float>(input) + input.length / 4);
        constexpr size_t primitives = 126;                 // floats of 14 triangles or 21 boxes
        std::rotate_copy(now.back().begin(), now.back().begin() + primitives, now.back().end(), contents<float>(input));
    }
    id<MTLAccelerationStructure> whole = built(descriptor);
    id<MTLBuffer> size = buffer(8);
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder writeCompactedAccelerationStructureSize:whole toBuffer:size offset:0 sizeDataType:MTLDataTypeULong];
    });
    const uint64_t bytes = *contents<uint64_t>(size);
    require(bytes && bytes < whole.size, @"%llu bytes are left of %lu", bytes, whole.size);
    id<MTLAccelerationStructure> small = [device newAccelerationStructureWithSize:bytes];
    for (size_t i = 0; i < inputs.size(); i++) memcpy(inputs[i].contents, now[i].data(), inputs[i].length);
    id<MTLBuffer> boxes = scratch([device accelerationStructureSizesWithDescriptor:descriptor].refitScratchBufferSize);
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder copyAndCompactAccelerationStructure:whole toAccelerationStructure:small];
        [encoder refitAccelerationStructure:small descriptor:descriptor destination:nil scratchBuffer:boxes scratchBufferOffset:0];
    });
    return small;
}

std::vector<MTLPackedFloat3> packed(const Cloud &cloud) {
    std::vector<MTLPackedFloat3> all;
    for (const Corners &corners : cloud)
        for (V corner : corners) all.push_back(MTLPackedFloat3Make(float(corner.x), float(corner.y), float(corner.z)));
    return all;
}
MTLAccelerationStructureTriangleGeometryDescriptor *triangles(const Cloud &cloud, bool opaque = true) {
    MTLAccelerationStructureTriangleGeometryDescriptor *geometry = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    geometry.vertexBuffer = buffer(packed(cloud));
    geometry.vertexStride = sizeof(MTLPackedFloat3);
    geometry.triangleCount = cloud.size();
    geometry.opaque = opaque;
    return geometry;
}
MTLPrimitiveAccelerationStructureDescriptor *of(NSArray<MTLAccelerationStructureGeometryDescriptor *> *geometries) {
    MTLPrimitiveAccelerationStructureDescriptor *descriptor = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    descriptor.geometryDescriptors = geometries;
    return descriptor;
}
void add(Model &model, const Cloud &cloud, bool opaque, bool boxes = false) {
    for (uint32_t i = 0; i < cloud.size(); i++) model.primitives.push_back({cloud[i], boxes, opaque, uint32_t(model.offsets.size()), i});
    model.offsets.push_back(0);
}
Model modelOf(const std::vector<Cloud> &clouds, bool (^isOpaque)(size_t) = nil) {
    Model model;
    NSMutableArray *geometries = [NSMutableArray array];
    for (size_t i = 0; i < clouds.size(); i++) {
        const bool opaque = !isOpaque || isOpaque(i);
        add(model, clouds[i], opaque);
        [geometries addObject:triangles(clouds[i], opaque)];
    }
    model.structure = built(of(geometries));
    return model;
}

MTLPackedFloat4x3 packed(simd_double4x4 matrix) {
    MTLPackedFloat4x3 all;
    for (int c = 0; c < 4; c++)
        all.columns[c] = MTLPackedFloat3Make(float(matrix.columns[c].x), float(matrix.columns[c].y), float(matrix.columns[c].z));
    return all;
}
MTLInstanceAccelerationStructureDescriptor *of(const Scene &scene) {
    NSMutableArray<id<MTLAccelerationStructure>> *structures = [NSMutableArray array];
    std::vector<MTLAccelerationStructureUserIDInstanceDescriptor> all;
    for (const Instance &instance : scene) {
        if (![structures containsObject:instance.model->structure]) [structures addObject:instance.model->structure];
        all.push_back({packed(instance.matrix), instance.options, instance.mask, instance.offset,
                       uint32_t([structures indexOfObject:instance.model->structure]), instance.user});
    }
    MTLInstanceAccelerationStructureDescriptor *descriptor = [MTLInstanceAccelerationStructureDescriptor descriptor];
    descriptor.instancedAccelerationStructures = structures;
    descriptor.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
    descriptor.instanceDescriptorBuffer = buffer(all);
    descriptor.instanceDescriptorStride = sizeof(MTLAccelerationStructureUserIDInstanceDescriptor);
    descriptor.instanceCount = scene.size();
    return descriptor;
}

// ---- rays

NSString *const tracing = @R"metal(
using namespace metal::raytracing;

struct Ray { packed_float3 origin; float least; packed_float3 direction; float most; };
struct Settings { uint mask, cull, counterclockwise, opacityCull, forced, any; };
struct Hit { uint type; float distance; uint primitive, geometry, instance, user; packed_float2 weights; uint front, data; };

ray made(Ray r) { return ray(r.origin, r.direction, r.least, r.most); }
template <typename Intersector> void set(thread Intersector &i, constant Settings &s) {
    i.set_triangle_cull_mode(s.cull == 1 ? triangle_cull_mode::front : s.cull == 2 ? triangle_cull_mode::back : triangle_cull_mode::none);
    i.set_triangle_front_facing_winding(s.counterclockwise ? winding::counterclockwise : winding::clockwise);
    i.set_opacity_cull_mode(s.opacityCull == 1   ? opacity_cull_mode::opaque
                            : s.opacityCull == 2 ? opacity_cull_mode::non_opaque
                                                 : opacity_cull_mode::none);
    i.force_opacity(s.forced == 1 ? forced_opacity::opaque : s.forced == 2 ? forced_opacity::non_opaque : forced_opacity::none);
    i.accept_any_intersection(s.any != 0);
}
template <typename Result> Hit hitOf(Result r) {
    if (r.type == intersection_type::none) return {0, r.distance, 0, 0, ~0u, 0, float2(0), 0, 0};
    uint data = r.primitive_data ? *(const device uint *)r.primitive_data : ~0u;
    return {r.type == intersection_type::triangle ? 1u : 2u, r.distance, r.primitive_id, r.geometry_id, ~0u, 0,
            r.triangle_barycentric_coord, r.triangle_front_facing, data};
}

kernel void onPrimitives(primitive_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                         constant Settings &s [[buffer(3)]], uint at [[thread_position_in_grid]]) {
    intersector<triangle_data> i;
    set(i, s);
    hits[at] = hitOf(i.intersect(made(rays[at]), scene));
}
kernel void onInstances(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                        constant Settings &s [[buffer(3)]], uint at [[thread_position_in_grid]]) {
    intersector<triangle_data, instancing> i;
    set(i, s);
    auto r = i.intersect(made(rays[at]), scene, s.mask);
    hits[at] = hitOf(r);
    if (hits[at].type) hits[at].instance = r.instance_id, hits[at].user = r.user_instance_id;
}
)metal";

id<MTLComputePipelineState> onPrimitives() { return kernel(joined({tracing}), @"onPrimitives"); }
id<MTLComputePipelineState> onInstances() { return kernel(joined({tracing}), @"onInstances"); }

id<MTLBuffer> trace(id<MTLComputePipelineState> state, id<MTLAccelerationStructure> structure, const std::vector<Ray> &rays, Settings s = {},
                    void (^bind)(id<MTLComputeCommandEncoder>) = nil) {
    id<MTLBuffer> hits = buffer(rays.size() * sizeof(Hit)), all = buffer(rays);
    dispatch(state, MTLSizeMake(rays.size(), 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setAccelerationStructure:structure atBufferIndex:0];
        [encoder setBuffer:all offset:0 atIndex:1];
        [encoder setBuffer:hits offset:0 atIndex:2];
        [encoder setBytes:&s length:sizeof s atIndex:3];
        if (bind) bind(encoder);
    });
    return hits;
}
// A scene of one model where it is.
void expectModel(NSString *what, const Model &model, const std::vector<Ray> &rays, Settings s = {}) {
    expectHits(what, {{.model = &model}}, rays, contents<Hit>(trace(onPrimitives(), model.structure, rays, s)), s);
}
void useAll(id<MTLComputeCommandEncoder> encoder, const std::vector<Model> &models) {
    for (const Model &model : models) [encoder useResource:model.structure usage:MTLResourceUsageRead];
}

}  // namespace

CASE("ray-tracing.triangles", 60) {
    needsRayTracing();
    std::mt19937 rng(1);
    for (size_t count : {1, 7, 5000}) {
        const Cloud most = cloud(rng, count, count == 5000 ? 0.5 : 6);
        const Model model = modelOf({most, cloud(rng, 3, 3)});
        expectModel([NSString stringWithFormat:@"%zu triangles", count], model, aim(rng, 4096, most));
    }
}

CASE("ray-tracing.distances") {
    needsRayTracing();
    std::mt19937 rng(2);
    const Model model = modelOf({cloud(rng, 400, 2)});
    std::vector<Ray> rays = aim(rng, 4096);
    for (Ray &ray : rays) {
        ray.least = between(rng, 0, 1.2);
        ray.most = ray.least + between(rng, 0, 1);
    }
    expectModel(@"parts of rays", model, rays);

    // Whatever a ray that may stop anywhere finds is on its way, and it finds something if there is anything.
    rays = aim(rng, 4096);
    const Hit *some = contents<Hit>(trace(onPrimitives(), model.structure, rays, {.any = 1}));
    for (size_t i = 0; i < rays.size(); i++) {
        const Want nearest = cast({{.model = &model}}, {matrix_identity_double4x4}, rays[i], {}, nullptr);
        if (nearest.unsure) continue;
        if (nearest.hit != (some[i].type == 1)) fail(@"any hit: ray %zu says %u, and there is %s", i, some[i].type, nearest.hit ? "one" : "none");
        if (!nearest.hit) continue;
        Model one;
        one.primitives = {model.primitives.at(some[i].primitive)};
        const Want it = cast({{.model = &one}}, {matrix_identity_double4x4}, rays[i], {}, nullptr);
        expect(it.unsure || (it.hit && std::fabs(it.distance - some[i].distance) <= it.slack), @"any hit: ray %zu does not meet triangle %u at %g", i,
               some[i].primitive, some[i].distance);
    }
}

CASE("ray-tracing.facing-and-opacity") {
    needsRayTracing();
    std::mt19937 rng(3);
    const Model model = modelOf({cloud(rng, 200, 2), cloud(rng, 200, 2)}, ^bool(size_t geometry) { return geometry == 0; });
    const std::vector<Ray> rays = aim(rng, 2048);
    for (Settings s : {Settings{.cull = 1}, {.cull = 2}, {.counterclockwise = 1}, {.cull = 1, .counterclockwise = 1},
                       {.opacityCull = 1}, {.opacityCull = 2}, {.forced = 1}, {.forced = 2}, {.cull = 2, .opacityCull = 1}})
        expectModel([NSString stringWithFormat:@"cull %u, counterclockwise %u, cull opacity %u, force opacity %u", s.cull, s.counterclockwise,
                                               s.opacityCull, s.forced],
                    model, rays, s);
}

CASE("ray-tracing.invalid-rays") {
    needsRayTracing();
    Model model = modelOf({{Corners{V{-9, -9, 5}, V{0, 9, 5}, V{9, -9, 5}}}});
    const float inf = INFINITY, nan = NAN;
    const std::vector<Ray> valid = {{{0, 0, 0}, 0, {0, 0, 1}, 100}, {{0, 0, 0}, 0, {0, 0, 1}, inf},
                                    {{0, 0, 0}, 4, {0, 0, 1}, 6}, {{0, 0, 0}, 0, {0, 0, 0.001f}, inf}};
    const std::vector<Ray> invalid = {{{nan, 0, 0}, 0, {0, 0, 1}, 100}, {{0, inf, 0}, 0, {0, 0, 1}, 100}, {{0, 0, 0}, 0, {0, 0, 0}, 100},
                                      {{0, 0, 0}, 0, {0, nan, 1}, 100}, {{0, 0, 0}, 0, {0, 0, inf}, 100}, {{0, 0, 0}, nan, {0, 0, 1}, 100},
                                      {{0, 0, 0}, 0, {0, 0, 1}, nan}, {{0, 0, 0}, 6, {0, 0, 1}, 4},
                                      {{0, 0, 0}, -1, {0, 0, 1}, 100}, {{0, 0, 0}, inf, {0, 0, 1}, inf}};
    const Hit *hits = contents<Hit>(trace(onPrimitives(), model.structure, valid));
    for (size_t i = 0; i < valid.size(); i++) expect(hits[i].type == 1, @"valid ray %zu meets nothing", i);
    hits = contents<Hit>(trace(onPrimitives(), model.structure, invalid));
    for (size_t i = 0; i < invalid.size(); i++) expect(!hits[i].type, @"invalid ray %zu meets something", i);
}

CASE("ray-tracing.instances", 90) {
    needsRayTracing();
    std::mt19937 rng(4);
    const std::vector<Model> models = {modelOf({cloud(rng, 60, 3), cloud(rng, 60, 3)}, ^bool(size_t geometry) { return geometry == 1; }),
                                       modelOf({cloud(rng, 5, 5)}), modelOf({cloud(rng, 300, 1)})};
    const MTLAccelerationStructureInstanceOptions options[] = {
        0, 0, MTLAccelerationStructureInstanceOptionDisableTriangleCulling, MTLAccelerationStructureInstanceOptionOpaque,
        MTLAccelerationStructureInstanceOptionTriangleFrontFacingWindingCounterClockwise, MTLAccelerationStructureInstanceOptionNonOpaque};
    Scene scene;
    for (int i = 0; i < 150; i++)
        scene.push_back({&models[rng() % models.size()], placed(rng, 0.1, 0.4), options[rng() % std::size(options)],
                         1u << rng() % 32 | 1u << rng() % 32, uint32_t(rng())});
    id<MTLAccelerationStructure> structure = built(of(scene));
    const std::vector<Ray> rays = aim(rng, 2048, 5.0);
    // The masks are of 32 bits: an instance of bit 3 is not met by a ray of bit 11.
    for (Settings s : {Settings{}, {.mask = 0xff}, {.mask = 0xff00}, {.mask = 0x80000001}, {.cull = 1}, {.cull = 2, .counterclockwise = 1},
                       {.opacityCull = 1}, {.opacityCull = 2}, {.forced = 2}}) {
        id<MTLBuffer> hits = trace(onInstances(), structure, rays, s, ^(id<MTLComputeCommandEncoder> encoder) { useAll(encoder, models); });
        expectHits([NSString stringWithFormat:@"mask %x, cull %u, cull opacity %u, force opacity %u", s.mask, s.cull, s.opacityCull, s.forced], scene,
                   rays, contents<Hit>(hits), s);
    }
}

CASE("ray-tracing.transforms") {
    needsRayTracing();
    std::mt19937 rng(5);
    const std::vector<Model> models = {modelOf({cloud(rng, 40, 4)})};
    Scene scene;
    for (int i = 0; i < 20; i++) scene.push_back({.model = &models[0], .matrix = placed(rng, 0.2, 0.6)});
    id<MTLAccelerationStructure> structure = built(of(scene));
    id<MTLComputePipelineState> state = kernel(joined({tracing, @R"metal(
struct Found { uint instance; packed_float3 toObject[4], toWorld[4]; };
kernel void run(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Found *found [[buffer(2)]],
                uint at [[thread_position_in_grid]]) {
    intersector<triangle_data, instancing, world_space_data> i;
    auto r = i.intersect(made(rays[at]), scene);
    found[at].instance = r.type == intersection_type::none ? ~0u : r.instance_id;
    for (uint c = 0; c < 4; c++) found[at].toObject[c] = r.world_to_object_transform[c], found[at].toWorld[c] = r.object_to_world_transform[c];
}
)metal"}));
    struct Found { uint32_t instance; MTLPackedFloat3 toObject[4], toWorld[4]; };
    static_assert(sizeof(Found) == 100);
    const std::vector<Ray> rays = aim(rng, 1024);
    id<MTLBuffer> all = buffer(rays.size() * sizeof(Found)), from = buffer(rays);
    dispatch(state, MTLSizeMake(rays.size(), 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setAccelerationStructure:structure atBufferIndex:0];
        [encoder setBuffer:from offset:0 atIndex:1];
        [encoder setBuffer:all offset:0 atIndex:2];
        useAll(encoder, models);
    });
    size_t hits = 0;
    for (size_t i = 0; i < rays.size(); i++) {
        const Found &found = contents<Found>(all)[i];
        if (found.instance == ~0u) continue;
        require(found.instance < scene.size(), @"ray %zu meets instance %u", i, found.instance);
        hits++;
        const simd_double4x4 toWorld = scene[found.instance].matrix, toObject = simd_inverse(toWorld);
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 3; r++)
                expect(std::fabs(found.toWorld[c].elements[r] - toWorld.columns[c][r]) < 1e-4 &&
                           std::fabs(found.toObject[c].elements[r] - toObject.columns[c][r]) < 1e-3 * (1 + std::fabs(toObject.columns[c][r])),
                       @"ray %zu: element %d of column %d of the matrices of instance %u: %g and %g, not %g and %g", i, r, c, found.instance,
                       found.toWorld[c].elements[r], found.toObject[c].elements[r], toWorld.columns[c][r], toObject.columns[c][r]);
    }
    expect(hits > 50, @"only %zu rays hit", hits);
}

// Structures of instances in structures of instances, against the same scene without them. An instance's number from the user is that of the
// first model inside it, so that the numbers on the way to a model add up to its own.
namespace {

// Structures in structures: a group has models and the groups before it, and the last one is all.
struct Nested {
    struct Group { Scene flat; std::vector<std::vector<uint32_t>> ways; Model model; };         // the numbers of the instances on the way
    std::vector<Model> models;
    std::vector<Group> groups{3};

    Nested(std::mt19937 &rng) {
        const auto notOpaque = ^bool(size_t) { return false; };
        models = {modelOf({cloud(rng, 40, 4)}, notOpaque), modelOf({cloud(rng, 10, 5), cloud(rng, 20, 4)}, notOpaque)};
        for (size_t g = 0; g < groups.size(); g++) {
            Scene direct;
            for (uint32_t i = 0; i < 8; i++) {
                const uint32_t first = uint32_t(groups[g].flat.size());
                const Group *inner = g && i % 2 ? &groups[g - 1 - (g > 1 && i % 4 == 1)] : nullptr;
                const Model *model = inner ? &inner->model : &models[i / 2 % 2];
                const Instance instance = {.model = model, .matrix = placed(rng, 0.4, 0.8), .mask = 1 + i % 3, .user = first};
                direct.push_back(instance);
                for (size_t n = 0; n < (inner ? inner->flat.size() : 1); n++) {
                    Instance one = inner ? inner->flat[n] : instance;
                    std::vector<uint32_t> way = inner ? inner->ways[n] : std::vector<uint32_t>{};
                    if (inner) one.matrix = simd_mul(instance.matrix, one.matrix), one.mask &= instance.mask;
                    one.user = first + uint32_t(n);
                    way.insert(way.begin(), i);
                    groups[g].flat.push_back(one);
                    groups[g].ways.push_back(way);
                }
            }
            groups[g].model.structure = built(of(direct));
        }
    }
    // Traces with a kernel "run" that writes a Way for each ray, too, and gives as the instance and the user's ID the sum of the user's IDs.
    void check(id<MTLComputePipelineState> state, const std::vector<Ray> &rays, const Judge &judge = nullptr,
               void (^bind)(id<MTLComputeCommandEncoder>) = nil) const {
        struct Way { uint32_t count, ids[3]; float point[3]; };
        const Group &all = groups.back();
        for (uint32_t mask : {1u, 2u}) {
            id<MTLBuffer> ways = buffer(rays.size() * sizeof(Way));
            id<MTLBuffer> hits = trace(state, all.model.structure, rays, {.mask = mask}, ^(id<MTLComputeCommandEncoder> encoder) {
                [encoder setBuffer:ways offset:0 atIndex:4];
                useAll(encoder, models);
                for (const Group &group : groups) [encoder useResource:group.model.structure usage:MTLResourceUsageRead];
                if (bind) bind(encoder);
            });
            expectHits([NSString stringWithFormat:@"mask %u", mask], all.flat, rays, contents<Hit>(hits), {.mask = mask}, judge);
            size_t deep = 0;
            for (size_t i = 0; i < rays.size(); i++) {
                const Hit &hit = contents<Hit>(hits)[i];
                if (!hit.type) continue;
                require(hit.user < all.flat.size(), @"ray %zu meets model %u", i, hit.user);
                const Way &way = contents<Way>(ways)[i];
                const std::vector<uint32_t> &want = all.ways[hit.user];
                expect(way.count == want.size() && std::equal(want.begin(), want.end(), way.ids),
                       @"ray %zu: %u instances, %u %u %u, lead to model %u", i, way.count, way.ids[0], way.ids[1], way.ids[2], hit.user);
                deep += want.size() == 3;
                simd_double4 point = {0, 0, 0, 1};
                for (int c = 0; c < 3; c++) point[c] = rays[i].origin[c] + double(hit.distance) * rays[i].direction[c];
                point = simd_mul(simd_inverse(all.flat[hit.user].matrix), point);
                for (int c = 0; c < 3; c++)
                    expect(std::fabs(way.point[c] - point[c]) < 1e-2, @"ray %zu: coordinate %d is %g in model %u, not %g", i, c, way.point[c],
                           hit.user, point[c]);
            }
            expect(deep > 20, @"%zu rays meet a model behind three instances", deep);
        }
    }
    // Every other triangle, as the way to it has it.
    bool takes(const Candidate &c) const { return (groups.back().ways[c.instance.user].back() + c.instance.user + c.primitive.number) % 2; }
};
NSString *const nesting = @R"metal(
struct Way { uint count, ids[3]; packed_float3 point; };
)metal";

}  // namespace

CASE("ray-tracing.levels", 60) {
    needsRayTracing();
    std::mt19937 rng(16);
    const Nested nested(rng);
    nested.check(kernel(joined({tracing, nesting, @R"metal(
kernel void run(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                constant Settings &s [[buffer(3)]], device Way *ways [[buffer(4)]], uint at [[thread_position_in_grid]]) {
    intersector<triangle_data, instancing, world_space_data, max_levels<4>> i;
    set(i, s);
    ray along = made(rays[at]);
    auto r = i.intersect(along, scene, s.mask);
    Hit hit = hitOf(r);
    Way way = {r.instance_count, {}, r.world_to_object_transform * float4(along.origin + along.direction * r.distance, 1)};
    if (hit.type) {
        hit.user = 0;
        for (uint n = 0; n < r.instance_count; n++) way.ids[n] = r.instance_id[n], hit.user += r.user_instance_id[n];
        hit.instance = hit.user;
    }
    hits[at] = hit;
    ways[at] = way;
}
)metal"})), aim(rng, 2048));
}

CASE("ray-tracing.levels-in-a-query", 60) {
    needsRayTracing();
    std::mt19937 rng(17);
    const Nested nested(rng);
    nested.check(kernel(joined({tracing, nesting, @R"metal(
kernel void run(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                constant Settings &s [[buffer(3)]], device Way *ways [[buffer(4)]], uint at [[thread_position_in_grid]]) {
    intersection_params params;
    intersection_query<triangle_data, instancing, max_levels<4>> q;
    ray along = made(rays[at]);
    q.reset(along, scene, s.mask, params);
    while (q.next()) {
        uint count = q.get_candidate_instance_count(), sum = q.get_candidate_instance_id(count - 1) + q.get_candidate_primitive_id();
        for (uint n = 0; n < count; n++) sum += q.get_candidate_user_instance_id(n);
        if (sum % 2) q.commit_triangle_intersection();
    }
    Hit hit = {0, along.max_distance, 0, 0, 0, 0, float2(0), 0, 0};
    Way way = {0, {}, float3(0)};
    if (q.get_committed_intersection_type() != intersection_type::none) {
        way.count = q.get_committed_instance_count();
        for (uint n = 0; n < way.count; n++) way.ids[n] = q.get_committed_instance_id(n), hit.user += q.get_committed_user_instance_id(n);
        hit = {1, q.get_committed_distance(), q.get_committed_primitive_id(), q.get_committed_geometry_id(), hit.user, hit.user,
               q.get_committed_triangle_barycentric_coord(), q.is_committed_triangle_front_facing(), 0};
        way.point = q.get_committed_world_to_object_transform() * float4(along.origin + along.direction * hit.distance, 1);
    }
    hits[at] = hit;
    ways[at] = way;
}
)metal"})), aim(rng, 2048), [&](const Candidate &c) { return nested.takes(c) ? c.distance : -1; });
}

// The same triangles by indices, with room between the vertices, in every format that keeps them as they are, and moved by a matrix.
CASE("ray-tracing.vertices", 60) {
    needsRayTracing();
    std::mt19937 rng(6);
    Cloud all = cloud(rng, 200, 2);
    for (Corners &corners : all)
        for (V &corner : corners)
            corner = {std::round(corner.x * 64) / 64, std::round(corner.y * 64) / 64, std::round(corner.z * 64) / 64}; // exact in a half
    const std::vector<Ray> rays = aim(rng, 2048);
    const std::vector<MTLPackedFloat3> plain = packed(all);

    for (bool wide : {false, true}) {
        const size_t stride = 28, offset = 8;
        id<MTLBuffer> vertices = buffer(offset + stride * plain.size()), indices = buffer(64 + plain.size() * 4);
        for (uint32_t i = 0; i < plain.size(); i++) {
            const uint32_t to = uint32_t(plain.size()) - 1 - i;                          // the other way round
            memcpy(contents<char>(vertices) + offset + stride * to, &plain[i], sizeof plain[i]);
            if (wide) contents<uint32_t>(indices)[1 + i] = to;
            else contents<uint16_t>(indices)[2 + i] = uint16_t(to);
        }
        MTLAccelerationStructureTriangleGeometryDescriptor *geometry = triangles(all);
        geometry.vertexBuffer = vertices;
        geometry.vertexBufferOffset = offset;
        geometry.vertexStride = stride;
        geometry.indexBuffer = indices;
        geometry.indexBufferOffset = 4;
        geometry.indexType = wide ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
        Model model;
        add(model, all, true);
        model.structure = built(of(@[geometry]));
        expectModel(wide ? @"indices of 32 bits" : @"indices of 16 bits", model, rays);
    }

    struct Format { MTLAttributeFormat format; NSString *name; uint32_t stride; void (^write)(void *, simd_float3); };
    const float scale = 1 / 16.0f;                                                       // into the range of the normalized ones
    const Format formats[] = {
        {MTLAttributeFormatFloat4, @"float4", 16, ^(void *to, simd_float3 at) { const float x[] = {at.x, at.y, at.z, 7}; memcpy(to, x, 16); }},
        {MTLAttributeFormatHalf3, @"half3", 8,
         ^(void *to, simd_float3 at) { const _Float16 x[] = {_Float16(at.x), _Float16(at.y), _Float16(at.z)}; memcpy(to, x, 6); }},
        {MTLAttributeFormatHalf4, @"half4", 8,
         ^(void *to, simd_float3 at) { const _Float16 x[] = {_Float16(at.x), _Float16(at.y), _Float16(at.z), 7}; memcpy(to, x, 8); }},
        {MTLAttributeFormatShort4Normalized, @"short4Normalized", 8, ^(void *to, simd_float3 at) {
            const simd_float3 whole = simd::rint(at * scale * 32767);
            const int16_t x[] = {int16_t(whole.x), int16_t(whole.y), int16_t(whole.z), 7};
            memcpy(to, x, 8);
        }},
    };
    for (const Format &format : formats) {
        Cloud held = all;                                                                // as the format has them
        if (format.format == MTLAttributeFormatShort4Normalized)
            for (Corners &corners : held)
                for (V &corner : corners) corner = simd::rint(corner * scale * 32767) / 32767 / scale;
        const std::vector<MTLPackedFloat3> plain = packed(held);
        id<MTLBuffer> vertices = buffer(format.stride * plain.size());
        for (size_t i = 0; i < plain.size(); i++)
            format.write(contents<char>(vertices) + i * format.stride, simd_make_float3(plain[i].x, plain[i].y, plain[i].z));
        MTLAccelerationStructureTriangleGeometryDescriptor *geometry = triangles(held);
        geometry.vertexBuffer = vertices;
        geometry.vertexFormat = format.format;
        geometry.vertexStride = format.stride;
        if (format.format == MTLAttributeFormatShort4Normalized) {
            MTLPackedFloat4x3 back = packed(simd_double4x4(matrix_identity_double4x4));
            for (int i = 0; i < 3; i++) back.columns[i].elements[i] = 1 / scale;
            geometry.transformationMatrixBuffer = buffer(std::vector<MTLPackedFloat4x3>{back});
        }
        Model model;
        add(model, held, true);
        model.structure = built(of(@[geometry]));
        expectModel(format.name, model, rays);
    }

    for (MTLMatrixLayout layout : {MTLMatrixLayoutColumnMajor, MTLMatrixLayoutRowMajor}) {
        const simd_double4x4 matrix = placed(rng, 0.5, 1);
        std::vector<float> rows = {0, 0, 0, 0};                                          // sixteen bytes that are not of it
        for (int i = 0; i < 12; i++)
            rows.push_back(float(layout == MTLMatrixLayoutColumnMajor ? matrix.columns[i / 3][i % 3] : matrix.columns[i % 4][i / 4]));
        MTLAccelerationStructureTriangleGeometryDescriptor *geometry = triangles(all);
        geometry.transformationMatrixBuffer = buffer(rows);
        geometry.transformationMatrixBufferOffset = 16;
        geometry.transformationMatrixLayout = layout;
        Cloud moved = all;
        for (Corners &corners : moved)
            for (V &corner : corners) corner = simd_mul(matrix, simd_make_double4(corner, 1)).xyz;
        Model model;
        add(model, moved, true);
        model.structure = built(of(@[geometry]));
        expectModel(layout == MTLMatrixLayoutColumnMajor ? @"moved by columns" : @"moved by rows", model, rays);
        model.structure = refitted(of(@[geometry]), {geometry.vertexBuffer});
        expectModel(layout == MTLMatrixLayoutColumnMajor ? @"moved by columns and refitted" : @"moved by rows and refitted", model, rays);
    }
}

CASE("ray-tracing.primitive-data") {
    needsRayTracing();
    std::mt19937 rng(7);
    const std::vector<Cloud> clouds = {cloud(rng, 100, 2), cloud(rng, 50, 2), cloud(rng, 70, 2)};
    NSMutableArray<MTLAccelerationStructureTriangleGeometryDescriptor *> *geometries = [NSMutableArray array];
    std::vector<id<MTLBuffer>> vertices;
    for (uint32_t g = 0; g < 3; g++) {
        MTLAccelerationStructureTriangleGeometryDescriptor *geometry = triangles(clouds[g]);
        if (g != 1) {                                                                    // the second has none
            const uint32_t stride = g ? 20 : 8;
            std::vector<uint32_t> data(4 + clouds[g].size() * stride / 4, 0xdead);
            for (uint32_t i = 0; i < clouds[g].size(); i++) data[4 + i * stride / 4] = 1000 * g + i;
            geometry.primitiveDataBuffer = buffer(data);
            geometry.primitiveDataBufferOffset = 16;
            geometry.primitiveDataStride = stride;
            geometry.primitiveDataElementSize = g ? 12 : 8;
            memset(contents<char>(geometry.primitiveDataBuffer), 0xee, 16);
        }
        vertices.push_back(geometry.vertexBuffer);
        [geometries addObject:geometry];
    }
    Model model;
    for (const Cloud &cloud : clouds) add(model, cloud, true);
    model.structure = built(of(geometries));
    const std::vector<Ray> rays = aim(rng, 2048);
    const auto check = [&](NSString *what, uint32_t more = 0) {
        const Hit *hits = contents<Hit>(trace(onPrimitives(), model.structure, rays));
        expectHits(what, {{.model = &model}}, rays, hits);
        for (size_t i = 0; i < rays.size(); i++) {
            const uint32_t want = hits[i].geometry == 1 ? ~0u : 1000 * hits[i].geometry + hits[i].primitive + more;
            if (hits[i].type && hits[i].data != want)
                fail(@"%@: the data of primitive %u of geometry %u is %u", what, hits[i].primitive, hits[i].geometry, hits[i].data);
        }
    };
    check(@"built");
    id<MTLAccelerationStructure> copy = [device newAccelerationStructureWithSize:model.structure.size];
    encodeBuilds(
        ^(id<MTLAccelerationStructureCommandEncoder> encoder) { [encoder copyAccelerationStructure:model.structure toAccelerationStructure:copy]; });
    model.structure = copy;
    check(@"copied");

    // A refit leaves the data alone, or takes it alone.
    MTLPrimitiveAccelerationStructureDescriptor *descriptor = of(geometries);
    model.structure = refitted(descriptor, vertices);
    check(@"refitted");
    for (uint32_t g : {0, 2})
        for (uint32_t i = 0; i < clouds[g].size(); i++) contents<uint32_t>(geometries[g].primitiveDataBuffer)[4 + i * (g ? 5 : 2)] += 500;
    for (id<MTLBuffer> buffer : vertices) memset(buffer.contents, 0, buffer.length);
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder refitAccelerationStructure:model.structure descriptor:descriptor destination:nil scratchBuffer:nil scratchBufferOffset:0
                                    options:MTLAccelerationStructureRefitOptionPerPrimitiveData];
    });
    check(@"with other data", 500);
}

CASE("ray-tracing.refit", 60) {
    needsRayTracing();
    std::mt19937 rng(8);
    const Cloud before = cloud(rng, 1000, 1), after = cloud(rng, 1000, 1), later = cloud(rng, 1000, 1);
    MTLAccelerationStructureTriangleGeometryDescriptor *geometry = triangles(before);
    MTLPrimitiveAccelerationStructureDescriptor *descriptor = of(@[geometry]);
    descriptor.usage = MTLAccelerationStructureUsageRefit;
    Model model;
    add(model, before, true);
    model.structure = built(descriptor);
    const std::vector<Ray> rays = aim(rng, 2048);
    expectModel(@"built", model, rays);
    id<MTLBuffer> space = scratch(std::max<NSUInteger>([device accelerationStructureSizesWithDescriptor:descriptor].refitScratchBufferSize, 16));

    Model moved;
    add(moved, after, true);
    moved.structure = model.structure;
    const Scene scene = {{.model = &moved}, {.model = &moved, .matrix = placed(rng, 0.3, 0.5)}};
    memcpy(geometry.vertexBuffer.contents, packed(after).data(), geometry.vertexBuffer.length);
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder refitAccelerationStructure:model.structure descriptor:descriptor destination:nil scratchBuffer:space scratchBufferOffset:0];
    });
    expectModel(@"refitted in place", moved, rays);
    const std::vector<Model> models = {moved};
    expectHits(@"refitted in place, in instances", scene, rays,
               contents<Hit>(trace(onInstances(), built(of(scene)), rays, {}, ^(id<MTLComputeCommandEncoder> encoder) { useAll(encoder, models); })));

    // Into another, which leaves the first alone.
    Model other;
    add(other, later, true);
    other.structure = [device newAccelerationStructureWithSize:model.structure.size];
    memcpy(geometry.vertexBuffer.contents, packed(later).data(), geometry.vertexBuffer.length);
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder refitAccelerationStructure:moved.structure descriptor:descriptor destination:other.structure scratchBuffer:space
                      scratchBufferOffset:0];
    });
    expectModel(@"refitted into another", other, rays);
    expectModel(@"the one it was refitted from", moved, rays);
}

// Everything in one encoder, which orders it by what each command touches.
CASE("ray-tracing.compaction") {
    needsRayTracing();
    std::mt19937 rng(9);
    Model model;
    const Cloud all = cloud(rng, 3000, 0.7);
    add(model, all, true);
    MTLPrimitiveAccelerationStructureDescriptor *descriptor = of(@[triangles(all)]);
    const MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:descriptor];
    model.structure = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
    id<MTLBuffer> size = buffer(32);
    memset(size.contents, 0xff, 32);
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder buildAccelerationStructure:model.structure descriptor:descriptor scratchBuffer:scratch(sizes.buildScratchBufferSize)
                      scratchBufferOffset:0];
        [encoder writeCompactedAccelerationStructureSize:model.structure toBuffer:size offset:4];
        [encoder writeCompactedAccelerationStructureSize:model.structure toBuffer:size offset:16 sizeDataType:MTLDataTypeULong];
    });
    const uint32_t bytes = contents<uint32_t>(size)[1];
    expect(contents<uint64_t>(size)[2] == bytes, @"the size is %u and %llu", bytes, contents<uint64_t>(size)[2]);
    expect(contents<uint32_t>(size)[0] == ~0u && contents<uint32_t>(size)[2] == ~0u && contents<uint32_t>(size)[6] == ~0u,
           @"the size is written beside its place");
    require(bytes && bytes <= sizes.accelerationStructureSize, @"%u bytes are left of %lu", bytes, sizes.accelerationStructureSize);

    const std::vector<Ray> rays = aim(rng, 2048);
    Model compacted = model;
    compacted.structure = [device newAccelerationStructureWithSize:bytes];
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder copyAndCompactAccelerationStructure:model.structure toAccelerationStructure:compacted.structure];
    });
    // Nothing leads from the copy to where it was made.
    MTLPrimitiveAccelerationStructureDescriptor *little = of(@[triangles(cloud(rng, 5, 1))]);
    encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
        [encoder buildAccelerationStructure:model.structure descriptor:little scratchBuffer:scratch(sizes.buildScratchBufferSize)
                      scratchBufferOffset:0];
    });
    expectModel(@"compacted", compacted, rays);
}

CASE("ray-tracing.heaps") {
    needsRayTracing();
    std::mt19937 rng(10);
    const std::vector<Cloud> clouds = {cloud(rng, 100, 3), cloud(rng, 300, 2)};
    NSMutableArray<MTLAccelerationStructureDescriptor *> *descriptors = [NSMutableArray array];
    MTLHeapDescriptor *room = [MTLHeapDescriptor new];
    room.storageMode = MTLStorageModePrivate;
    for (const Cloud &cloud : clouds) {
        [descriptors addObject:of(@[triangles(cloud)])];
        const MTLSizeAndAlign needed = [device heapAccelerationStructureSizeAndAlignWithDescriptor:descriptors.lastObject];
        require(needed.size && needed.align, @"a structure takes no room in a heap");
        room.size += needed.size + needed.align;
    }
    id<MTLHeap> heap = [device newHeapWithDescriptor:room];
    require(heap, @"no heap of %lu bytes", room.size);
    std::vector<Model> models(clouds.size());
    Scene scene;
    for (size_t i = 0; i < clouds.size(); i++) {
        add(models[i], clouds[i], true);
        models[i].structure = [heap newAccelerationStructureWithDescriptor:descriptors[i]];
        require(models[i].structure && models[i].structure.heap == heap, @"the heap makes no structure");
        const NSUInteger bytes = [device accelerationStructureSizesWithDescriptor:descriptors[i]].buildScratchBufferSize;
        encodeBuilds(^(id<MTLAccelerationStructureCommandEncoder> encoder) {
            [encoder buildAccelerationStructure:models[i].structure descriptor:descriptors[i] scratchBuffer:scratch(bytes) scratchBufferOffset:0];
        });
        scene.push_back({.model = &models[i], .matrix = placed(rng, 0.4, 0.6), .user = uint32_t(i + 5)});
    }
    const std::vector<Ray> rays = aim(rng, 2048);
    id<MTLBuffer> hits = trace(onInstances(), built(of(scene)), rays, {}, ^(id<MTLComputeCommandEncoder> encoder) { [encoder useHeap:heap]; });
    expectHits(@"in a heap", scene, rays, contents<Hit>(hits));
}

// The GPU writes the instances and how many there are; they name their structures by resource ID.
CASE("ray-tracing.indirect-instances") {
    needsRayTracing();
    std::mt19937 rng(11);
    const std::vector<Model> models = {modelOf({cloud(rng, 100, 3)}), modelOf({cloud(rng, 30, 4)})};
    constexpr uint32_t most = 40, there = 25;
    Scene scene;
    std::vector<MTLIndirectAccelerationStructureInstanceDescriptor> all;
    for (uint32_t i = 0; i < most; i++) {
        scene.push_back({.model = &models[i % 2], .matrix = placed(rng, 0.2, 0.5), .mask = 0x10101u << i % 8, .user = i * 7});
        all.push_back({packed(scene[i].matrix), 0, scene[i].mask, 0, scene[i].user, models[i % 2].structure.gpuResourceID});
    }
    scene.resize(there);
    id<MTLBuffer> given = buffer(all), written = buffer(most * sizeof all[0], MTLResourceStorageModePrivate), count = buffer(8);
    MTLIndirectInstanceAccelerationStructureDescriptor *descriptor = [MTLIndirectInstanceAccelerationStructureDescriptor descriptor];
    descriptor.maxInstanceCount = most;
    descriptor.instanceCountBuffer = count;
    descriptor.instanceCountBufferOffset = 4;
    descriptor.instanceDescriptorBuffer = written;
    descriptor.instanceDescriptorStride = sizeof all[0];
    descriptor.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
    const MTLAccelerationStructureSizes sizes = [device accelerationStructureSizesWithDescriptor:descriptor];
    id<MTLAccelerationStructure> structure = [device newAccelerationStructureWithSize:sizes.accelerationStructureSize];
    require(structure, @"no structure of %lu bytes", sizes.accelerationStructureSize);
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLBlitCommandEncoder> copies = [commands blitCommandEncoder];
        [copies copyFromBuffer:given sourceOffset:0 toBuffer:written destinationOffset:0 size:written.length];
        [copies fillBuffer:count range:NSMakeRange(4, 1) value:there];
        [copies endEncoding];
        id<MTLAccelerationStructureCommandEncoder> encoder = [commands accelerationStructureCommandEncoder];
        for (const Model &model : models) [encoder useResource:model.structure usage:MTLResourceUsageRead];
        [encoder buildAccelerationStructure:structure descriptor:descriptor scratchBuffer:scratch(sizes.buildScratchBufferSize)
                        scratchBufferOffset:0];
        [encoder endEncoding];
    });
    const std::vector<Ray> rays = aim(rng, 2048);
    for (Settings s : {Settings{}, {.mask = 0x20000}})
        expectHits(s.mask == ~0u ? @"all" : @"by mask", scene, rays,
                   contents<Hit>(trace(onInstances(), structure, rays, s, ^(id<MTLComputeCommandEncoder> encoder) { useAll(encoder, models); })), s);
}

namespace {

// Balls in boxes: the caster and the shaders find the ball in the box.
struct Balls {
    std::vector<simd_float4> all;                          // center and radius
    Cloud boxes;

    Balls(std::mt19937 &rng, size_t count, double least, double most) {
        for (size_t i = 0; i < count; i++) {
            const V center = somewhere(rng, 3);
            const float radius = between(rng, least, most);
            all.push_back(simd_make_float4(float(center.x), float(center.y), float(center.z), radius));
            boxes.push_back({center - radius, center + radius, V{}});
        }
    }
    MTLAccelerationStructureBoundingBoxGeometryDescriptor *geometry(bool opaque) const {
        std::vector<MTLAxisAlignedBoundingBox> bounds;
        for (simd_float4 ball : all)
            bounds.push_back({MTLPackedFloat3Make(ball.x - ball.w, ball.y - ball.w, ball.z - ball.w),
                              MTLPackedFloat3Make(ball.x + ball.w, ball.y + ball.w, ball.z + ball.w)});
        MTLAccelerationStructureBoundingBoxGeometryDescriptor *geometry = [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];
        geometry.boundingBoxBuffer = buffer(bounds);
        geometry.boundingBoxStride = sizeof(MTLAxisAlignedBoundingBox);
        geometry.boundingBoxCount = bounds.size();
        geometry.opaque = opaque;
        return geometry;
    }
    double meet(const Candidate &c) const {
        const simd_float4 ball = all[c.primitive.number];
        const V to = simd_double(ball.xyz) - c.origin;
        const double a = simd_dot(c.direction, c.direction), h = simd_dot(to, c.direction),
                     rest = h * h - a * (simd_dot(to, to) - double(ball.w) * ball.w);
        return rest < 0 ? -1 : (h - std::sqrt(rest)) / a;
    }
};
NSString *const meeting = @R"metal(
float meet(float4 ball, float3 origin, float3 direction) {
    float3 to = ball.xyz - origin;
    float a = dot(direction, direction), h = dot(to, direction), rest = h * h - a * (dot(to, to) - ball.w * ball.w);
    return rest < 0 ? -1 : (h - sqrt(rest)) / a;
}
)metal";

}  // namespace

// A kernel that takes every second triangle and the balls itself.
CASE("ray-tracing.queries") {
    needsRayTracing();
    std::mt19937 rng(12);
    const Balls balls(rng, 60, 0.3, 1);
    const Cloud some = cloud(rng, 100, 3);
    std::vector<Model> models(2);
    add(models[0], balls.boxes, false, true);
    MTLAccelerationStructureBoundingBoxGeometryDescriptor *boxes = balls.geometry(false);
    models[0].structure = refitted(of(@[boxes]), {boxes.boundingBoxBuffer});
    add(models[1], some, false);
    models[1].structure = built(of(@[triangles(some, false)]));
    Scene scene;
    for (uint32_t i = 0; i < 12; i++) scene.push_back({.model = &models[i % 2], .matrix = placed(rng, 0.2, 0.6), .user = 100 + i});
    id<MTLAccelerationStructure> structure = built(of(scene));
    id<MTLComputePipelineState> state = kernel(joined({tracing, meeting, @R"metal(
kernel void run(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                constant float4 *balls [[buffer(4)]], uint at [[thread_position_in_grid]]) {
    intersection_params params;
    intersection_query<triangle_data, instancing> q;
    q.reset(made(rays[at]), scene, 0xffffffff, params);
    while (q.next()) {
        if (q.get_candidate_intersection_type() == intersection_type::triangle) {
            if (q.get_candidate_primitive_id() % 2) q.commit_triangle_intersection();
        } else {
            float t = meet(balls[q.get_candidate_primitive_id()], q.get_candidate_ray_origin(), q.get_candidate_ray_direction());
            if (t >= 0 && t <= q.get_committed_distance()) q.commit_bounding_box_intersection(t);
        }
    }
    Hit hit = {0, rays[at].most, 0, 0, 0, 0, float2(0), 0, 0};
    intersection_type type = q.get_committed_intersection_type();
    if (type != intersection_type::none) {
        hit = {type == intersection_type::triangle ? 1u : 2u, q.get_committed_distance(), q.get_committed_primitive_id(),
               q.get_committed_geometry_id(), q.get_committed_instance_id(), q.get_committed_user_instance_id(), float2(0), 0, 0};
        if (hit.type == 1) hit.weights = q.get_committed_triangle_barycentric_coord(), hit.front = q.is_committed_triangle_front_facing();
    }
    hits[at] = hit;
}
)metal"}));
    const std::vector<Ray> rays = aim(rng, 2048);
    id<MTLBuffer> all = buffer(balls.all);
    id<MTLBuffer> hits = trace(state, structure, rays, {}, ^(id<MTLComputeCommandEncoder> encoder) {
        useAll(encoder, models);
        [encoder setBuffer:all offset:0 atIndex:4];
    });
    expectHits(@"a query", scene, rays, contents<Hit>(hits), {}, [&](const Candidate &c) {
        return c.primitive.box ? balls.meet(c) : c.primitive.number % 2 ? c.distance : -1;
    });
}

namespace {

// The kernel NAME of LIBRARY with these functions linked in.
id<MTLComputePipelineState> calling(id<MTLLibrary> library, NSArray<id<MTLFunction>> *functions, NSString *name = @"run") {
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function(library, name);
    descriptor.linkedFunctions = [MTLLinkedFunctions linkedFunctions];
    descriptor.linkedFunctions.functions = functions;
    NSError *error;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                error:&error];
    require(state, @"no pipeline: %@", error.localizedDescription);
    return state;
}
// A table of eight places, the first of which hold these of the FUNCTIONS that STATE was linked with, or none for a number below zero.
id<MTLIntersectionFunctionTable> table(id<MTLComputePipelineState> state, NSArray<id<MTLFunction>> *functions, const std::vector<int> &held) {
    MTLIntersectionFunctionTableDescriptor *places = [MTLIntersectionFunctionTableDescriptor intersectionFunctionTableDescriptor];
    places.functionCount = 8;
    id<MTLIntersectionFunctionTable> table = [state newIntersectionFunctionTableWithDescriptor:places];
    require(table, @"no table");
    for (NSUInteger i = 0; i < held.size(); i++) {
        id<MTLFunctionHandle> handle = held[i] < 0 ? nil : [state functionHandleWithFunction:functions[held[i]]];
        require(handle || held[i] < 0, @"no handle for function %d", held[i]);
        [table setFunction:handle atIndex:i];
    }
    return table;
}

// The same as the query by intersection functions from a table, which an instance's and a geometry's offset choose, and which count into the
// payload, for the kernel of this NAME.
void expectChosen(NSString *name) {
    needsRayTracing();
    std::mt19937 rng(13);
    const Balls balls(rng, 40, 0.3, 1);
    const std::vector<Cloud> clouds = {cloud(rng, 80, 3), cloud(rng, 80, 3), cloud(rng, 40, 3)};
    std::vector<Model> models(2);
    MTLAccelerationStructureBoundingBoxGeometryDescriptor *boxes = balls.geometry(true);
    boxes.intersectionFunctionTableOffset = 1;
    add(models[0], balls.boxes, true, true);
    models[0].offsets = {1};
    models[0].structure = built(of(@[boxes]));
    NSMutableArray *geometries = [NSMutableArray array];
    for (uint32_t g = 0; g < 3; g++) {
        const bool opaque = g == 2;                                                      // these run no function
        add(models[1], clouds[g], opaque);
        models[1].offsets[g] = g;
        MTLAccelerationStructureTriangleGeometryDescriptor *geometry = triangles(clouds[g], opaque);
        geometry.intersectionFunctionTableOffset = g;
        [geometries addObject:geometry];
    }
    models[1].structure = built(of(geometries));
    Scene scene;                                                                         // the last ones find nothing in the table
    for (uint32_t i = 0; i < 16; i++)
        scene.push_back({.model = &models[i % 2], .matrix = placed(rng, 0.2, 0.6), .user = 100 + i, .offset = i > 11 ? 4u : i % 2 ? 0u : 2u});
    id<MTLAccelerationStructure> structure = built(of(scene));

    id<MTLLibrary> functions = joined({tracing, meeting, @R"metal(
struct Payload { uint odd, calls; };
[[intersection(triangle, triangle_data, instancing)]]
bool half_(uint number [[primitive_id]], ray_data Payload &payload [[payload]]) {
    payload.calls++;
    return number % 2 == payload.odd;
}
[[intersection(triangle, triangle_data, instancing)]]
bool corner(float2 weights [[barycentric_coord]], uint instance [[instance_id]], constant float4 *more [[buffer(1)]]) {
    return weights.x < more[0].x && instance < 100;
}
struct Met { bool accept [[accept_intersection]]; float distance [[distance]]; };
[[intersection(bounding_box, triangle_data, instancing)]]
Met ball(float3 origin [[origin]], float3 direction [[direction]], float least [[min_distance]], float most [[max_distance]],
         uint number [[primitive_id]], constant float4 *balls [[buffer(0)]]) {
    float t = meet(balls[number], origin, direction);
    return {t >= least && t <= most, t};
}
kernel void run(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                constant Settings &s [[buffer(3)]], intersection_function_table<triangle_data, instancing> table [[buffer(4)]],
                device atomic_uint &calls [[buffer(5)]], uint at [[thread_position_in_grid]]) {
    intersector<triangle_data, instancing> i;
    set(i, s);
    Payload payload = {1, 0};
    auto r = i.intersect(made(rays[at]), scene, 0xffffffff, table, payload);
    hits[at] = hitOf(r);
    if (hits[at].type) hits[at].instance = r.instance_id, hits[at].user = r.user_instance_id;
    atomic_fetch_add_explicit(&calls, payload.calls, memory_order_relaxed);
}
kernel void callback(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                     constant Settings &s [[buffer(3)]], intersection_function_table<triangle_data, instancing> table [[buffer(4)]],
                     device atomic_uint &calls [[buffer(5)]], uint at [[thread_position_in_grid]]) {
    intersector<triangle_data, instancing> i;
    set(i, s);
    const ray along = made(rays[at]);
    const Payload payload = {1, 0};
    i.intersect(along, scene, 0xffffffff, table, payload,
                [&](intersection_result_ref<triangle_data, instancing> found, const ray_data Payload &last) {
        const intersection_type type = found.get_type();
        const bool same = all(found.get_ray_origin() == along.origin) && all(found.get_ray_direction() == along.direction) &&
                          found.get_ray_min_distance() == along.min_distance && last.odd == 1;
        Hit hit = {0, found.get_distance(), 0, 0, 0, 0, float2(0), 0, 0};
        if (type != intersection_type::none)
            hit = {type == intersection_type::triangle ? 1u : 2u, found.get_distance(), found.get_primitive_id(), found.get_geometry_id(),
                   found.get_instance_id(), found.get_user_instance_id(), float2(0), 0, 0};
        if (type == intersection_type::triangle)
            hit.weights = found.get_triangle_barycentric_coord(), hit.front = found.is_triangle_front_facing();
        if (!same) hit.type = 9;
        hits[at] = hit;
        atomic_fetch_add_explicit(&calls, last.calls, memory_order_relaxed);
    });
    if (payload.odd != 1 || payload.calls) hits[at].type = 8;
}
)metal"});
    NSArray<id<MTLFunction>> *callable = @[function(functions, @"half_"), function(functions, @"corner"), function(functions, @"ball")];
    id<MTLComputePipelineState> state = calling(functions, callable, name);
    const std::vector<int> held = {0, 1, 1, 2, -1, -1, -1, -1};
    id<MTLIntersectionFunctionTable> table = ::table(state, callable, held);
    [table setBuffer:buffer(balls.all) offset:0 atIndex:0];
    [table setBuffer:buffer(std::vector<simd_float4>{simd_make_float4(0.4f, 0, 0, 0)}) offset:0 atIndex:1];

    const std::vector<Ray> rays = aim(rng, 2048);
    const auto check = [&](NSString *what, id<MTLIntersectionFunctionTable> table, bool runs, const Judge &judge) {
        id<MTLBuffer> calls = buffer(4);
        for (Settings s : {Settings{}, {.forced = 1}}) {
            id<MTLBuffer> hits = trace(state, structure, rays, s, ^(id<MTLComputeCommandEncoder> encoder) {
                useAll(encoder, models);
                [encoder setIntersectionFunctionTable:table atBufferIndex:4];
                [encoder setBuffer:calls offset:0 atIndex:5];
            });
            expectHits(s.forced ? [what stringByAppendingString:@", all opaque"] : what, scene, rays, contents<Hit>(hits), s, judge);
            const uint32_t count = std::exchange(*contents<uint32_t>(calls), 0);
            expect((count > 0) == (runs && !s.forced), @"%@: the functions count %u calls", what, count);
        }
    };
    check(@"a table", table, true, [&](const Candidate &c) {
        const int which = held[c.instance.offset + c.instance.model->offsets[c.primitive.geometry]];
        if (c.primitive.box) return which == 2 ? balls.meet(c) : -1;
        return which < 0 || (which == 0 ? c.primitive.number % 2 == 1 : c.u < 0.4) ? c.distance : -1;
    });
    // Without a table every triangle is a hit, and no box is.
    check(@"no table", nil, false, [&](const Candidate &c) { return c.primitive.box ? -1 : c.distance; });
    [table setOpaqueTriangleIntersectionFunctionWithSignature:MTLIntersectionFunctionSignatureTriangleData |
                                                              MTLIntersectionFunctionSignatureInstancing
                                                     withRange:NSMakeRange(0, 8)];
    check(@"opaque functions", table, false, [&](const Candidate &c) { return c.primitive.box ? -1 : c.distance; });
}

}  // namespace

CASE("ray-tracing.intersection-functions") { expectChosen(@"run"); }
// Which reads the hit where it is, and has a payload of its own.
CASE("ray-tracing.callbacks") { expectChosen(@"callback"); }

CASE("ray-tracing.levels-in-a-function", 60) {
    needsRayTracing();
    std::mt19937 rng(18);
    const Nested nested(rng);
    id<MTLLibrary> functions = joined({tracing, nesting, @R"metal(
[[intersection(triangle, triangle_data, instancing, world_space_data, max_levels<4>)]]
bool half_(array_ref<uint> ids [[instance_id]], array_ref<uint> users [[user_instance_id]], uint number [[primitive_id]],
           ray_data uint &most [[payload]]) {
    uint sum = ids[ids.size() - 1] + number;
    for (uint n = 0; n < users.size(); n++) sum += users[n];
    most = max(most, uint(ids.size()));
    return ids.size() == users.size() && sum % 2;
}
kernel void run(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                constant Settings &s [[buffer(3)]], device Way *ways [[buffer(4)]],
                intersection_function_table<triangle_data, instancing, world_space_data, max_levels<4>> table [[buffer(5)]],
                uint at [[thread_position_in_grid]]) {
    intersector<triangle_data, instancing, world_space_data, max_levels<4>> i;
    const ray along = made(rays[at]);
    i.intersect(along, scene, s.mask, table, 0u,
                [&](intersection_result_ref<triangle_data, instancing, world_space_data, max_levels<4>> found, const ray_data uint &most) {
        Hit hit = {0, along.max_distance, 0, 0, 0, 0, float2(0), 0, 0};
        Way way = {0, {}, float3(0)};
        if (found.get_type() != intersection_type::none) {
            way.count = found.get_instance_count();
            for (uint n = 0; n < way.count; n++) way.ids[n] = found.get_instance_id(n), hit.user += found.get_user_instance_id(n);
            hit = {most < way.count ? 9u : 1u, found.get_distance(), found.get_primitive_id(), found.get_geometry_id(), hit.user, hit.user,
                   found.get_triangle_barycentric_coord(), found.is_triangle_front_facing(), 0};
            way.point = found.get_world_to_object_transform() * float4(along.origin + along.direction * hit.distance, 1);
        }
        hits[at] = hit;
        ways[at] = way;
    });
}
)metal"});
    NSArray<id<MTLFunction>> *callable = @[function(functions, @"half_")];
    id<MTLComputePipelineState> state = calling(functions, callable);
    id<MTLIntersectionFunctionTable> table = ::table(state, callable, {0});
    nested.check(state, aim(rng, 2048), [&](const Candidate &c) { return nested.takes(c) ? c.distance : -1; },
                 ^(id<MTLComputeCommandEncoder> encoder) { [encoder setIntersectionFunctionTable:table atBufferIndex:5]; });
}

// Functions by their handles in a buffer: the function at first + step * geometry + the instance's offset judges a triangle.
CASE("ray-tracing.function-buffers") {
    needsRayTracing();
    std::mt19937 rng(15);
    const std::vector<Cloud> clouds = {cloud(rng, 80, 2), cloud(rng, 80, 2), cloud(rng, 80, 2)};
    std::vector<Model> models = {modelOf(clouds, ^bool(size_t) { return false; })};
    Scene scene;
    for (uint32_t i = 0; i < 12; i++) scene.push_back({.model = &models[0], .matrix = placed(rng, 0.2, 0.6), .user = 100 + i, .offset = i % 4});
    id<MTLAccelerationStructure> structure = built(of(scene));

    id<MTLLibrary> functions = joined({tracing, @R"metal(
[[intersection(triangle, triangle_data, instancing, intersection_function_buffer, user_data)]]
bool divided(uint number [[primitive_id]], uint which [[function_id]], const device uint *divisors [[user_data_buffer]],
             ray_data uint &calls [[payload]]) {
    calls++;
    return number % divisors[which] == 0;
}
[[intersection(triangle, triangle_data, instancing, intersection_function_buffer, user_data)]]
bool left(float2 weights [[barycentric_coord]], ray_data uint &calls [[payload]]) {
    calls++;
    return weights.x < 0.4f;
}
struct Places { uint first, step; ulong stride; };
kernel void run(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                constant Settings &s [[buffer(3)]], const device void *handles [[buffer(4)]], const device uint *divisors [[buffer(5)]],
                constant Places &places [[buffer(6)]], device atomic_uint &calls [[buffer(7)]], uint at [[thread_position_in_grid]]) {
    intersector<triangle_data, instancing, intersection_function_buffer, user_data> i;
    set(i, s);
    i.set_base_id(places.first);
    i.set_geometry_multiplier(places.step);
    uint count = 0;
    intersection_function_buffer_arguments arguments;
    arguments.intersection_function_buffer = handles;
    arguments.intersection_function_buffer_size = 16 * places.stride;
    arguments.intersection_function_stride = places.stride;
    auto r = i.intersect(made(rays[at]), scene, arguments, divisors, count);
    hits[at] = hitOf(r);
    if (hits[at].type) hits[at].instance = r.instance_id, hits[at].user = r.user_instance_id;
    atomic_fetch_add_explicit(&calls, count, memory_order_relaxed);
}
)metal"});
    NSArray<id<MTLFunction>> *callable = @[function(functions, @"divided"), function(functions, @"left")];
    id<MTLComputePipelineState> state = calling(functions, callable);
    const std::vector<Ray> rays = aim(rng, 2048);
    std::vector<uint32_t> divisors;
    for (uint32_t i = 0; i < 16; i++) divisors.push_back(1 + i % 5);
    const struct Places { uint32_t first, step; uint64_t stride; } all[] = {{0, 1, 8}, {3, 4, 24}, {5, 0, 8}};
    for (const Places &places : all) {
        id<MTLBuffer> handles = buffer(16 * places.stride), calls = buffer(4);
        for (NSUInteger i = 0; i < 16; i++) {
            const MTLResourceID one = [state functionHandleWithFunction:callable[i % 3 == 1]].gpuResourceID;
            memcpy(contents<char>(handles) + i * places.stride, &one, sizeof one);
        }
        id<MTLBuffer> hits = trace(state, structure, rays, {}, ^(id<MTLComputeCommandEncoder> encoder) {
            useAll(encoder, models);
            [encoder setBuffer:handles offset:0 atIndex:4];
            [encoder setBuffer:buffer(divisors) offset:0 atIndex:5];
            [encoder setBytes:&places length:sizeof places atIndex:6];
            [encoder setBuffer:calls offset:0 atIndex:7];
        });
        expectHits([NSString stringWithFormat:@"first %u, step %u, stride %llu", places.first, places.step, places.stride], scene, rays,
                   contents<Hit>(hits), {}, [&](const Candidate &c) {
                       const uint32_t which = places.first + places.step * c.primitive.geometry + c.instance.offset;
                       return (which % 3 == 1 ? c.u < 0.4 : c.primitive.number % divisors[which] == 0) ? c.distance : -1;
                   });
        expect(contents<uint32_t>(calls)[0] > 0, @"no function is called");
    }
}

// Each command traces its part of the rays. They have the structure from an argument buffer, or from the encoder with everything else.
CASE("ray-tracing.in-indirect-commands") {
    needsRayTracing();
    std::mt19937 rng(19);
    const std::vector<Model> models = {modelOf({cloud(rng, 200, 2)})};
    Scene scene;
    for (uint32_t i = 0; i < 10; i++) scene.push_back({.model = &models[0], .matrix = placed(rng, 0.2, 0.5), .user = i + 1});
    id<MTLAccelerationStructure> structure = built(of(scene));
    id<MTLLibrary> functions = joined({tracing, @R"metal(
struct Scene { instance_acceleration_structure structure; };
Hit traced(ray along, instance_acceleration_structure scene) {
    intersector<triangle_data, instancing> i;
    auto r = i.intersect(along, scene);
    Hit hit = hitOf(r);
    if (hit.type) hit.instance = r.instance_id, hit.user = r.user_instance_id;
    return hit;
}
kernel void own(constant Scene &scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                uint at [[thread_position_in_grid]]) {
    hits[at] = traced(made(rays[at]), scene.structure);
}
kernel void inherited(instance_acceleration_structure scene [[buffer(0)]], const device Ray *rays [[buffer(1)]], device Hit *hits [[buffer(2)]],
                      uint at [[thread_position_in_grid]]) {
    hits[at] = traced(made(rays[at]), scene);
}
)metal"});
    constexpr NSUInteger count = 2048, parts = 4;
    const std::vector<Ray> rays = aim(rng, count);
    id<MTLBuffer> all = buffer(rays), argument = buffer(std::vector<MTLResourceID>{structure.gpuResourceID});
    for (bool inherits : {false, true}) {
        MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
        descriptor.computeFunction = function(functions, inherits ? @"inherited" : @"own");
        descriptor.supportIndirectCommandBuffers = YES;
        NSError *error;
        id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone
                                                                               reflection:nil error:&error];
        require(state, @"no pipeline: %@", error.localizedDescription);
        MTLIndirectCommandBufferDescriptor *what = [MTLIndirectCommandBufferDescriptor new];
        what.commandTypes = MTLIndirectCommandTypeConcurrentDispatchThreads;
        what.inheritPipelineState = NO;
        what.inheritBuffers = inherits;
        what.maxKernelBufferBindCount = 3;
        what.supportRayTracing = YES;
        const NSUInteger commands = inherits ? 1 : parts, each = count / commands;
        id<MTLIndirectCommandBuffer> buffer = [device newIndirectCommandBufferWithDescriptor:what maxCommandCount:commands options:0];
        require(buffer, @"no indirect command buffer");
        id<MTLBuffer> hits = ::buffer(count * sizeof(Hit));
        for (NSUInteger i = 0; i < commands; i++) {
            id<MTLIndirectComputeCommand> command = [buffer indirectComputeCommandAtIndex:i];
            [command setComputePipelineState:state];
            if (!inherits) {
                [command setKernelBuffer:argument offset:0 atIndex:0];
                [command setKernelBuffer:all offset:i * each * sizeof(Ray) atIndex:1];
                [command setKernelBuffer:hits offset:i * each * sizeof(Hit) atIndex:2];
            }
            [command concurrentDispatchThreads:MTLSizeMake(each, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        compute(^(id<MTLComputeCommandEncoder> encoder) {
            [encoder useResource:structure usage:MTLResourceUsageRead];
            useAll(encoder, models);
            for (id<MTLBuffer> read : {argument, all}) [encoder useResource:read usage:MTLResourceUsageRead];
            [encoder useResource:hits usage:MTLResourceUsageWrite];
            if (inherits) {
                [encoder setAccelerationStructure:structure atBufferIndex:0];
                [encoder setBuffer:all offset:0 atIndex:1];
                [encoder setBuffer:hits offset:0 atIndex:2];
            }
            [encoder executeCommandsInBuffer:buffer withRange:NSMakeRange(0, commands)];
        });
        expectHits(inherits ? @"the encoder's buffers" : @"buffers of the commands", scene, rays, contents<Hit>(hits));
    }
}

// A picture of the scene by a fragment function, whose structure lies in an argument buffer, in a draw of the encoder's and in a command.
CASE("ray-tracing.in-a-fragment-function") {
    needsRayTracing();
    expect(device.supportsRaytracingFromRender, @"it is not supported in render passes");
    std::mt19937 rng(14);
    const std::vector<Model> models = {modelOf({cloud(rng, 200, 2)})};
    Scene scene;
    for (uint32_t i = 0; i < 10; i++) scene.push_back({.model = &models[0], .matrix = placed(rng, 0.2, 0.5), .user = i + 1});
    id<MTLAccelerationStructure> structure = built(of(scene));
    id<MTLLibrary> functions = joined({tracing, @R"metal(
struct Scene { instance_acceleration_structure structure [[id(3)]]; };
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 at [[position]], constant Scene &scene [[buffer(0)]]) {
    intersector<triangle_data, instancing> i;
    auto r = i.intersect(ray(float3(at.x / 8 - 4, at.y / 8 - 4, -20), float3(0, 0, 1)), scene.structure);
    return r.type == intersection_type::none ? float4(0) : float4(r.distance, r.primitive_id, r.user_instance_id, 1);
}
)metal"});
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    id<MTLArgumentEncoder> arguments = [descriptor.fragmentFunction newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> encoded = buffer(arguments.encodedLength);
    [arguments setArgumentBuffer:encoded offset:0];
    [arguments setAccelerationStructure:structure atIndex:3];
    descriptor.supportIndirectCommandBuffers = YES;
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    MTLIndirectCommandBufferDescriptor *what = [MTLIndirectCommandBufferDescriptor new];
    what.commandTypes = MTLIndirectCommandTypeDraw;
    what.inheritPipelineState = NO;
    what.inheritBuffers = NO;
    what.maxFragmentBufferBindCount = 1;
    what.supportRayTracing = YES;
    id<MTLIndirectCommandBuffer> commands = [device newIndirectCommandBufferWithDescriptor:what maxCommandCount:1 options:0];
    require(commands, @"no indirect command buffer");
    id<MTLIndirectRenderCommand> command = [commands indirectRenderCommandAtIndex:0];
    [command setRenderPipelineState:state];
    [command setFragmentBuffer:encoded offset:0 atIndex:0];
    [command drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    std::vector<simd_double4x4> inverses;
    for (const Instance &instance : scene) inverses.push_back(simd_inverse(instance.matrix));
    for (bool commanded : {false, true}) {
        id<MTLTexture> image = target(64, 64);
        render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
            for (id<MTLResource> read : {(id<MTLResource>)encoded, (id<MTLResource>)structure, (id<MTLResource>)models[0].structure})
                [encoder useResource:read usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            if (commanded) return [encoder executeCommandsInBuffer:commands withRange:NSMakeRange(0, 1)];
            [encoder setRenderPipelineState:state];
            [encoder setFragmentBuffer:encoded offset:0 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        const std::vector<Color> pixels = read<Color>(image);
        size_t seen = 0;
        for (size_t i = 0; i < pixels.size(); i++) {
            const Ray ray = {{(float(i % 64) + 0.5f) / 8 - 4, (float(i / 64) + 0.5f) / 8 - 4, -20}, 0, {0, 0, 1}, INFINITY};
            const Want want = cast(scene, inverses, ray, {}, nullptr);
            if (want.unsure) continue;
            seen += want.hit;
            const Color &p = pixels[i];
            const bool same = want.hit ? p[3] == 1 && std::fabs(p[0] - want.distance) < 0.01 && p[1] == want.primitive->number &&
                                             p[2] == want.instance->user
                                       : p[3] == 0;
            if (!same) fail(@"%s: pixel (%zu, %zu) is %@", commanded ? "a command" : "a draw", i % 64, i / 64, text(p));
        }
        expect(seen > 200, @"only %zu pixels show anything", seen);
    }
}
