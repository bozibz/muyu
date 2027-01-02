// SPDX-License-Identifier: BSD-2-Clause-Patent
// Object and mesh functions. The images are of 32 x 32 pixels, or 16 cells of 8 x 8.
#import "../Gpu.h"

namespace {

NSString *const cells = @R"metal(
struct Corner { float4 position [[position]]; float4 color [[user(color)]]; };
struct Shaded { float4 color [[user(color)]]; };
// A cell as the NTH pair of triangles of a mesh.
template <class Mesh> void drawCell(Mesh out, uint nth, uint cell, float4 color, float depth = 0) {
    for (uint i = 0; i < 4; i++)
        out.set_vertex(4 * nth + i, Corner{place((float2(cell % 4, cell / 4) + float2(i & 1, i >> 1)) * 8, 32, depth), color});
    for (uint i = 0; i < 6; i++) out.set_index(6 * nth + i, 4 * nth + (i < 3 ? i : i - 2));
}
fragment float4 f(Shaded in [[stage_in]]) { return in.color; }
)metal";
int cellAt(int x, int y) { return y / 8 * 4 + x / 8; }
constexpr Color nothing = {0, 0, 0, 0};
constexpr MTLSize one = {1, 1, 1};

// OBJECT may be null. Draws to RGBA32Float unless configured otherwise.
MTLMeshRenderPipelineDescriptor *meshDescriptor(id<MTLLibrary> functions, NSString *object, NSString *mesh, NSString *fragment) {
    MTLMeshRenderPipelineDescriptor *descriptor = [MTLMeshRenderPipelineDescriptor new];
    if (object) descriptor.objectFunction = function(functions, object);
    descriptor.meshFunction = function(functions, mesh);
    descriptor.fragmentFunction = function(functions, fragment);
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    return descriptor;
}
id<MTLRenderPipelineState> meshPipeline(MTLMeshRenderPipelineDescriptor *descriptor) {
    NSError *error;
    id<MTLRenderPipelineState> made = [device newRenderPipelineStateWithMeshDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                 error:&error];
    require(made, @"no mesh pipeline: %@", error.localizedDescription);
    return made;
}

}  // namespace

CASE("meshes.threads-share-a-mesh") {
    // Four threads make a cell from every kind of argument. Every fifth cell has no primitives.
    id<MTLRenderPipelineState> state = meshPipeline(meshDescriptor(joined({cells, @R"metal(
struct Said { uint first; float added; };
[[mesh]] void m(mesh<Corner, void, 4, 2, topology::triangle> out, uint3 at [[threadgroup_position_in_grid]],
                uint3 grid [[threadgroups_per_grid]], uint i [[thread_index_in_threadgroup]], const device float4 *colors [[buffer(0)]],
                constant Said &said [[buffer(5)]], texture2d<float> image [[texture(2)]], sampler nearest [[sampler(1)]]) {
    uint n = (at.z * grid.y + at.y) * grid.x + at.x, cell = said.first + n;
    if (i == 0) {
        out.set_primitive_count(cell % 5 ? 2 : 0);
        out.set_indices(0, uchar4(0, 1, 2, 1));
        out.set_index(4, 2);
        out.set_index(5, 3);
    }
    float4 color = colors[n] + image.sample(nearest, (float2(at.x, at.y) + 0.5) / 4, level(0)) + float4(0, 0, 0, said.added);
    out.set_vertex(i, Corner{place((float2(cell % 4, cell / 4) + float2(i & 1, i >> 1)) * 8, 32), color});
}
)metal"}), nil, @"m", @"f"));
    std::vector<Color> values, places;
    for (int i = 0; i < 16; i++) {
        values.push_back({float(i), float(3 * i), 1, 1});
        places.push_back({0, 0, float(i % 4), float(i / 4)});
    }
    id<MTLBuffer> colorsOf = buffer(values);
    id<MTLTexture> texels = target(4, 4), image = target(32, 32);
    fill(texels, places.data(), 16);
    id<MTLSamplerState> nearest = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        struct { uint32_t first; float added; } said = {0, 0.5};
        [encoder setRenderPipelineState:state];
        [encoder setMeshBuffer:colorsOf offset:0 atIndex:0];
        [encoder setMeshBytes:&said length:sizeof said atIndex:5];
        [encoder setMeshTexture:texels atIndex:2];
        [encoder setMeshSamplerState:nearest atIndex:1];
        [encoder drawMeshThreadgroups:MTLSizeMake(4, 2, 1) threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:MTLSizeMake(4, 1, 1)];
        said = {8, 0.25};
        [encoder setMeshBytes:&said length:sizeof said atIndex:5];
        [encoder setMeshBufferOffset:8 * sizeof(Color) atIndex:0];
        [encoder drawMeshThreads:MTLSizeMake(4, 2, 4) threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:MTLSizeMake(2, 2, 1)];
    });
    expectPixels(image, @"cells", ^Color(int x, int y) {
        const int cell = cellAt(x, y), n = cell % 8, width = cell < 8 ? 4 : 2, height = cell < 8 ? 2 : 1;
        if (cell % 5 == 0) return nothing;
        return {float(cell), float(3 * cell), 1 + float(n % width), 1 + float(n / width % height) + (cell < 8 ? 0.5f : 0.25f)};
    });
}

CASE("meshes.primitives-with-data-of-their-own") {
    // The triangles share the vertices of a lattice and differ in all else: colour, number, layer, viewport, and whether they are there.
    id<MTLRenderPipelineState> state = meshPipeline(meshDescriptor(joined({cells, @R"metal(
struct Face {
    float4 tint [[user(tint)]];
    uint number [[primitive_id]];
    uint layer [[render_target_array_index]];
    uint port [[viewport_array_index]];
    bool hidden [[primitive_culled]];
};
[[mesh]] void m(mesh<Corner, Face, 25, 32, topology::triangle> out) {
    for (uint i = 0; i < 25; i++) {
        float2 at = float2(i % 5, i / 5) * 8;
        out.set_vertex(i, Corner{place(at, 32), float4(at, 0, 1)});
    }
    for (uint n = 0; n < 32; n++) {
        uint cell = n / 2, first = cell / 4 * 5 + cell % 4;
        uint3 corners = n % 2 ? uint3(1, 5, 6) : uint3(0, 1, 5);
        for (uint i = 0; i < 3; i++) out.set_index(3 * n + i, first + corners[i]);
        out.set_primitive(n, Face{float4(cell, 0, 0, 0), 100 + cell, cell % 2, cell / 8, cell % 3 == 2});
    }
    out.set_primitive_count(32);
}
struct Seen { float4 at [[position]]; float4 color [[user(color)]]; float4 tint [[user(tint)]]; };
fragment float4 g(Seen in [[stage_in]], uint number [[primitive_id]]) {
    return float4(in.color.x, in.color.y, in.tint.x + in.at.z, number);
}
)metal"}), nil, @"m", @"g"));
    MTLTextureDescriptor *layers = textureDescriptor(MTLPixelFormatRGBA32Float, 32, 32);
    layers.textureType = MTLTextureType2DArray;
    layers.arrayLength = 2;
    id<MTLTexture> image = texture(layers);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.renderTargetArrayLength = 2;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        const MTLViewport ports[] = {{0, 0, 32, 32, 0, 1}, {0, 0, 32, 32, 0.5, 1}};
        [encoder setRenderPipelineState:state];
        [encoder setViewports:ports count:2];
        [encoder drawMeshThreadgroups:one threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
    });
    for (int layer = 0; layer < 2; layer++)
        expectPixels(colors(image, 0, NSUInteger(layer)), 32, [NSString stringWithFormat:@"layer %d", layer], ^Color(int x, int y) {
            const int cell = cellAt(x, y);
            if (cell % 2 != layer || cell % 3 == 2) return nothing;
            return {float(x) + 0.5f, float(y) + 0.5f, float(cell) + (cell < 8 ? 0 : 0.5f), float(100 + cell)};
        }, 0.001f);
}

CASE("meshes.objects-launch-them-in-order") {
    // Each of 64 object threadgroups launches none to eight meshes, over what the ones before it drew: the last one's colour stays.
    MTLMeshRenderPipelineDescriptor *descriptor = meshDescriptor(joined({cells, @R"metal(
struct Work { uint number, sum; uint cells[4]; };
[[object]] void o(object_data Work &work [[payload]], mesh_grid_properties grid, uint3 at [[threadgroup_position_in_grid]],
                  uint i [[thread_index_in_threadgroup]], threadgroup uint *terms [[threadgroup(0)]], constant uint &factor [[buffer(3)]]) {
    uint n = at.y * 8 + at.x;
    terms[i] = (i + 1) * factor;
    work.cells[i] = (n * 3 + i) % 16;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (i) return;
    work.number = n;
    work.sum = terms[0] + terms[1] + terms[2] + terms[3];
    grid.set_threadgroups_per_grid(uint3(n * 7 % 5, 1 + n % 2, 1));
}
[[mesh]] void m(mesh<Corner, void, 4, 2, topology::triangle> out, const object_data Work &work [[payload]],
                uint3 at [[threadgroup_position_in_grid]], uint3 grid [[threadgroups_per_grid]]) {
    out.set_primitive_count(2);
    drawCell(out, 0, work.cells[at.x], float4(work.number, at.y * grid.x + at.x, grid.x, work.sum));
}
struct Painted { float4 last [[color(0)]]; float4 count [[color(1)]]; };
fragment Painted g(Shaded in [[stage_in]]) { return Painted{in.color, float4(1)}; }
)metal"}), @"o", @"m", @"g");
    MTLRenderPipelineColorAttachmentDescriptor *counted = descriptor.colorAttachments[1];
    counted.pixelFormat = MTLPixelFormatRGBA16Float;
    counted.blendingEnabled = YES;
    counted.destinationRGBBlendFactor = counted.destinationAlphaBlendFactor = MTLBlendFactorOne;
    id<MTLRenderPipelineState> state = meshPipeline(descriptor);

    Color last[16] = {}, count[16] = {};
    for (uint32_t n = 0; n < 64; n++)
        for (uint32_t i = 0, width = n * 7 % 5; i < width * (1 + n % 2); i++) {
            const uint32_t cell = (n * 3 + i % width) % 16;
            last[cell] = {float(n), float(i), float(width), 30};
            for (float &one : count[cell]) one++;
        }
    id<MTLTexture> image = target(32, 32), counts = target(32, 32, MTLPixelFormatRGBA16Float);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.colorAttachments[1] = passTo(counts).colorAttachments[0];
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
        const uint32_t factor = 3;
        [encoder setRenderPipelineState:state];
        [encoder setObjectBytes:&factor length:4 atIndex:3];
        [encoder setObjectThreadgroupMemoryLength:16 atIndex:0];
        [encoder drawMeshThreadgroups:MTLSizeMake(8, 8, 1) threadsPerObjectThreadgroup:MTLSizeMake(4, 1, 1) threadsPerMeshThreadgroup:one];
    });
    const Color *lasts = last, *all = count;
    expectPixels(image, @"the last mesh of a cell", ^Color(int x, int y) { return lasts[cellAt(x, y)]; });
    expectPixels(counts, @"how many it had", ^Color(int x, int y) { return all[cellAt(x, y)]; });
}

CASE("meshes.object-threads-of-a-grid") {
    // 10 x 3 threads in threadgroups of 4 x 2, of which those at the end are smaller.
    id<MTLRenderPipelineState> state = meshPipeline(meshDescriptor(joined({cells, @R"metal(
struct Work { uint number, threads, all; };
[[object]] void o(object_data Work &work [[payload]], mesh_grid_properties grid, device atomic_uint *seen [[buffer(0)]],
                  uint3 at [[thread_position_in_grid]], uint3 size [[threads_per_grid]], uint3 mine [[threads_per_threadgroup]],
                  uint3 group [[threadgroup_position_in_grid]], uint3 groups [[threadgroups_per_grid]],
                  uint i [[thread_index_in_threadgroup]]) {
    atomic_fetch_add_explicit(seen + at.y * size.x + at.x, 1, memory_order_relaxed);
    if (i) return;
    work.number = group.y * groups.x + group.x;
    work.threads = mine.x * mine.y * mine.z;
    work.all = groups.x * groups.y * groups.z;
    grid.set_threadgroups_per_grid(uint3(1, 1, 1));
}
[[mesh]] void m(mesh<Corner, void, 4, 2, topology::triangle> out, const object_data Work &work [[payload]]) {
    out.set_primitive_count(2);
    drawCell(out, 0, work.number, float4(work.number, work.threads, work.all, 1));
}
)metal"}), @"o", @"m", @"f"));
    id<MTLBuffer> seen = buffer(32 * 4);
    id<MTLTexture> image = target(32, 32);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setObjectBuffer:seen offset:0 atIndex:0];
        [encoder drawMeshThreads:MTLSizeMake(10, 3, 1) threadsPerObjectThreadgroup:MTLSizeMake(4, 2, 1) threadsPerMeshThreadgroup:one];
    });
    for (uint32_t i = 0; i < 32; i++) expect(contents<uint32_t>(seen)[i] == (i < 30), @"thread %u ran %u times", i, contents<uint32_t>(seen)[i]);
    expectPixels(image, @"threadgroups", ^Color(int x, int y) {
        const int number = cellAt(x, y);
        if (number >= 6) return nothing;
        return {float(number), float((number % 3 == 2 ? 2 : 4) * (number < 3 ? 2 : 1)), 6, 1};
    });
}

CASE("meshes.between-other-passes") {
    // A slow kernel writes how many there are and their colours; a kernel after the pass reads what they wrote.
    id<MTLLibrary> functions = joined({cells, @R"metal(
kernel void before(device uint *sizes [[buffer(0)]], device float4 *colors [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    uint spun = i;
    for (uint k = 0; k < 20000; k++) spun = spun * 1664525 + 1013904223;
    if (spun == 1) return;
    if (i < 9) sizes[4 + i] = i == 0 ? 4 : i == 1 || i == 6 ? 2 : i == 3 ? 0 : 1;      // 4 x 2, none, and 2
    colors[i] = float4(i, 2 * i, 3, 4);
}
kernel void after(const device uint *told [[buffer(0)]], device uint *doubled [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    doubled[i] = 2 * told[i];
}
using One = mesh<Corner, void, 4, 2, topology::triangle>;
void make(One out, uint cell, const device float4 *colors, device uint *told) {
    out.set_primitive_count(2);
    drawCell(out, 0, cell, colors[cell]);
    told[cell] = 100 + cell;
}
[[mesh]] void alone(One out, uint3 at [[threadgroup_position_in_grid]], const device float4 *colors [[buffer(0)]],
                    device uint *told [[buffer(1)]]) {
    make(out, at.y * 4 + at.x, colors, told);
}
struct Work { uint first; };
[[object]] void o(object_data Work &work [[payload]], mesh_grid_properties grid, uint3 at [[threadgroup_position_in_grid]]) {
    work.first = 8 + 4 * at.x;
    grid.set_threadgroups_per_grid(uint3(2, 2, 1));
}
[[mesh]] void launched(One out, const object_data Work &work [[payload]], uint3 at [[threadgroup_position_in_grid]],
                       const device float4 *colors [[buffer(0)]], device uint *told [[buffer(1)]]) {
    make(out, work.first + at.y * 2 + at.x, colors, told);
}
)metal"});
    id<MTLRenderPipelineState> alone = meshPipeline(meshDescriptor(functions, nil, @"alone", @"f"));
    id<MTLRenderPipelineState> launching = meshPipeline(meshDescriptor(functions, @"o", @"launched", @"f"));
    id<MTLComputePipelineState> before = kernel(functions, @"before"), after = kernel(functions, @"after");
    id<MTLBuffer> sizes = buffer(64), values = buffer(16 * sizeof(Color)), told = buffer(64), doubled = buffer(64);
    id<MTLTexture> image = target(32, 32);
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLComputeCommandEncoder> first = [commands computeCommandEncoder];
        [first setComputePipelineState:before];
        [first setBuffer:sizes offset:0 atIndex:0];
        [first setBuffer:values offset:0 atIndex:1];
        [first dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [first endEncoding];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:passTo(image)];
        [encoder setRenderPipelineState:alone];
        [encoder setMeshBuffer:values offset:0 atIndex:0];
        [encoder setMeshBuffer:told offset:0 atIndex:1];
        for (NSUInteger offset : {16, 28})
            [encoder drawMeshThreadgroupsWithIndirectBuffer:sizes indirectBufferOffset:offset threadsPerObjectThreadgroup:one
                                  threadsPerMeshThreadgroup:one];
        [encoder setRenderPipelineState:launching];
        [encoder drawMeshThreadgroupsWithIndirectBuffer:sizes indirectBufferOffset:40 threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
        [encoder endEncoding];
        id<MTLComputeCommandEncoder> last = [commands computeCommandEncoder];
        [last setComputePipelineState:after];
        [last setBuffer:told offset:0 atIndex:0];
        [last setBuffer:doubled offset:0 atIndex:1];
        [last dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [last endEncoding];
    });
    expectPixels(image, @"cells", ^Color(int x, int y) {
        const float cell = float(cellAt(x, y));
        return {cell, 2 * cell, 3, 4};
    });
    for (uint32_t i = 0; i < 16; i++) expect(contents<uint32_t>(doubled)[i] == 2 * (100 + i), @"mesh %u told %u", i, contents<uint32_t>(doubled)[i]);
}

CASE("meshes.waiting-for-each-other") {
    // Each draw reads what the meshes of the one before it wrote, and at last the fragments do.
    id<MTLRenderPipelineState> state = meshPipeline(meshDescriptor(joined({cells, @R"metal(
[[mesh]] void m(mesh<Corner, void, 4, 2, topology::triangle> out, uint cell [[threadgroup_position_in_grid]],
                device uint *words [[buffer(0)]], constant uint &round [[buffer(1)]]) {
    uint spun = words[16 * round + (cell + 5) % 16];
    for (uint k = 0; k < 20000; k++) spun = spun * 1664525 + 1013904223;
    if (spun != 1) words[16 * (round + 1) + cell] = words[16 * round + (cell + 5) % 16] + 1;
    out.set_primitive_count(round == 3 ? 2 : 0);
    drawCell(out, 0, cell, float4(cell, 0, 0, 0));
}
fragment float4 g(Shaded in [[stage_in]], const device uint *words [[buffer(0)]]) { return float4(words[64 + uint(in.color.x)]); }
)metal"}), nil, @"m", @"g"));
    std::vector<uint32_t> start(80);
    for (uint32_t i = 0; i < 16; i++) start[i] = i * i;
    id<MTLBuffer> words = buffer(start);
    id<MTLTexture> image = target(32, 32);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setMeshBuffer:words offset:0 atIndex:0];
        [encoder setFragmentBuffer:words offset:0 atIndex:0];
        for (uint32_t round = 0; round < 4; round++) {
            if (round) [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageMesh beforeStages:MTLRenderStageMesh];
            if (round == 3) [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageMesh beforeStages:MTLRenderStageFragment];
            [encoder setMeshBytes:&round length:4 atIndex:1];
            [encoder drawMeshThreadgroups:MTLSizeMake(16, 1, 1) threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
        }
    });
    expectPixels(image, @"after four rounds", ^Color(int x, int y) {
        const int from = (cellAt(x, y) + 20) % 16;
        const float value = float(from * from + 4);
        return {value, value, value, value};
    });
}

CASE("meshes.more-than-there-is-memory-for") {
    // 4000 meshes of 20 KB. Whatever the memory for them is, a command buffer draws every one or fails, and does not fail for ever.
    id<MTLRenderPipelineState> state = meshPipeline(meshDescriptor(joined({cells, @R"metal(
struct Large {
    float4 position [[position]];
    float4 a [[user(a)]], b [[user(b)]], c [[user(c)]], d [[user(d)]];
};
struct Read { float4 a [[user(a)]], b [[user(b)]], c [[user(c)]], d [[user(d)]]; };
[[mesh]] void m(mesh<Large, void, 256, 128, topology::triangle> out, uint at [[threadgroup_position_in_grid]]) {
    out.set_primitive_count(128);
    for (uint n = 0; n < 64; n++) {
        for (uint i = 0; i < 4; i++) {
            float2 corner = float2(n % 4, n / 4 % 4) + float2(i & 1, i >> 1);
            out.set_vertex(4 * n + i, Large{place(corner, 4), float4(at), float4(n), float4(1), float4(2)});
        }
        for (uint i = 0; i < 6; i++) out.set_index(6 * n + i, 4 * n + (i < 3 ? i : i - 2));
    }
}
fragment float4 g(Read in [[stage_in]]) { return in.a + in.b + in.c + in.d; }
)metal"}), nil, @"m", @"g"));
    constexpr uint64_t meshes = 4000, samples = meshes * 64 * 64;
    id<MTLBuffer> passed = buffer(8);
    for (int attempt = 0; attempt < 4; attempt++) {
        MTLRenderPassDescriptor *pass = passTo(target(32, 32));
        pass.visibilityResultBuffer = passed;
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:state];
        [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        [encoder drawMeshThreadgroups:MTLSizeMake(meshes, 1, 1) threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status == MTLCommandBufferStatusCompleted) {
            const uint64_t drawn = *contents<uint64_t>(passed);
            expect(drawn == samples, @"attempt %d draws %llu samples of %llu", attempt, drawn, samples);
            return;
        }
        expect([commands.error.domain isEqualToString:MTLCommandBufferErrorDomain] && commands.error.code == MTLCommandBufferErrorOutOfMemory,
               @"it fails with %@", commands.error);
    }
    fail(@"four command buffers in a row have no memory for them");
}

CASE("meshes.a-thousand-of-every-size") {
    // Whatever the draws are made of: meshes of no to 64 cells, 256 empty ones in a row, vertex 255 of mesh 255, and all in order.
    id<MTLLibrary> functions = joined({cells, @R"metal(
uint cellsOf(uint mesh) { return mesh / 256 == 1 ? 0 : mesh % 256 == 255 ? 64 : mesh % 4; }
struct Tint { float4 color [[user(color)]]; };
struct Place { float4 position [[position]]; };
[[mesh]] void shared(mesh<Corner, void, 256, 128, topology::triangle> out, constant uint &first [[buffer(0)]],
                     uint at [[threadgroup_position_in_grid]]) {
    uint number = first + at, count = cellsOf(number);
    for (uint i = 0; i < count; i++) drawCell(out, i, (number + i) % 16, float4(number, i, 0, 1));
    out.set_primitive_count(2 * count);
}
[[mesh]] void apart(mesh<Place, Tint, 256, 128, topology::triangle> out, constant uint &first [[buffer(0)]],
                    uint at [[threadgroup_position_in_grid]]) {
    uint number = first + at, count = cellsOf(number);
    for (uint i = 0; i < count; i++) {
        uint cell = (number + i) % 16;
        for (uint n = 0; n < 4; n++) out.set_vertex(4 * i + n, Place{place((float2(cell % 4, cell / 4) + float2(n & 1, n >> 1)) * 8, 32)});
        for (uint n = 0; n < 6; n++) out.set_index(6 * i + n, 4 * i + (n < 3 ? n : n - 2));
        for (uint n = 0; n < 2; n++) out.set_primitive(2 * i + n, Tint{float4(number, i, 0, 1)});
    }
    out.set_primitive_count(2 * count);
}
struct Painted { float4 last [[color(0)]]; float4 count [[color(1)]]; };
fragment Painted g(Shaded in [[stage_in]]) { return Painted{in.color, float4(1)}; }
)metal"});
    struct Draw {
        uint32_t first, meshes;
        uint64_t samples = 0;
    } draws[3] = {{0, 4}, {256, 256}, {0, 1024}};
    Color last[16] = {}, count[16] = {};
    for (Draw &draw : draws)
        for (uint32_t number = draw.first; number < draw.first + draw.meshes; number++)
            for (uint32_t i = 0; i < (number / 256 == 1 ? 0 : number % 256 == 255 ? 64 : number % 4); i++, draw.samples += 64) {
                const uint32_t cell = (number + i) % 16;
                last[cell] = {float(number), float(i), 0, 1};
                for (float &one : count[cell]) one++;
            }
    const Draw *drawn = draws;
    const Color *lasts = last, *counts = count;
    for (NSString *mesh in @[@"shared", @"apart"]) {
        MTLMeshRenderPipelineDescriptor *descriptor = meshDescriptor(functions, nil, mesh, @"g");
        MTLRenderPipelineColorAttachmentDescriptor *counted = descriptor.colorAttachments[1];
        counted.pixelFormat = MTLPixelFormatRGBA16Float;
        counted.blendingEnabled = YES;
        counted.destinationRGBBlendFactor = counted.destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> state = meshPipeline(descriptor);
        id<MTLTexture> image = target(32, 32), times = target(32, 32, MTLPixelFormatRGBA16Float);
        id<MTLBuffer> passed = buffer(8 * 3);
        MTLRenderPassDescriptor *pass = passTo(image);
        pass.colorAttachments[1] = passTo(times).colorAttachments[0];
        pass.visibilityResultBuffer = passed;
        render(pass, ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            for (NSUInteger i = 0; i < 3; i++) {
                [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8 * i];
                [encoder setMeshBytes:&drawn[i].first length:4 atIndex:0];
                [encoder drawMeshThreadgroups:MTLSizeMake(drawn[i].meshes, 1, 1) threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
            }
        });
        expectPixels(image, [mesh stringByAppendingString:@": the last mesh of a cell"], ^Color(int x, int y) { return lasts[cellAt(x, y)]; });
        expectPixels(times, [mesh stringByAppendingString:@": how many it had"], ^Color(int x, int y) { return counts[cellAt(x, y)]; });
        for (size_t i = 0; i < 3; i++) {
            const uint64_t samples = contents<uint64_t>(passed)[i];
            expect(samples == draws[i].samples, @"%@: draw %zu has %llu samples of %llu", mesh, i, samples, draws[i].samples);
        }
    }
}

CASE("meshes.points-lines-and-clip-distances") {
    id<MTLLibrary> functions = joined({cells, @R"metal(
struct Dot { float4 position [[position]]; float size [[point_size]]; float4 color [[user(color)]]; };
[[mesh]] void dots(mesh<Dot, void, 16, 16, topology::point> out) {
    for (uint n = 0; n < 16; n++) {
        out.set_vertex(n, Dot{place((float2(n % 4, n / 4) + 0.5) * 8, 32), 4, float4(n)});
        out.set_index(n, n);
    }
    out.set_primitive_count(16);
}
[[mesh]] void rows(mesh<Corner, void, 8, 4, topology::line> out) {
    for (uint n = 0; n < 8; n++) {
        out.set_vertex(n, Corner{place(float2(n % 2 ? 40 : -8, n / 2 * 8 + 1.5), 32), float4(n / 2)});
        out.set_index(n, n);
    }
    out.set_primitive_count(4);
}
struct Cut { float4 position [[position]]; float distances [[clip_distance]][2]; float4 color [[user(color)]]; };
[[mesh]] void cut(mesh<Cut, void, 4, 2, topology::triangle> out) {
    for (uint i = 0; i < 4; i++) {
        float2 at = float2(i & 1, i >> 1) * 32;
        out.set_vertex(i, Cut{place(at, 32), {at.x - 4, 20 - at.y}, float4(7)});
    }
    for (uint i = 0; i < 6; i++) out.set_index(i, i < 3 ? i : i - 2);
    out.set_primitive_count(2);
}
)metal"});
    void (^expectDrawn)(NSString *, Expected) = ^(NSString *mesh, Expected expected) {
        id<MTLRenderPipelineState> state = meshPipeline(meshDescriptor(functions, nil, mesh, @"f"));
        id<MTLTexture> image = target(32, 32);
        render(passTo(image, MTLClearColorMake(-1, -1, -1, -1)), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder drawMeshThreadgroups:one threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
        });
        expectPixels(image, mesh, expected);
    };
    Color (^all)(bool, int) = ^Color(bool drawn, int value) {
        const float one = drawn ? float(value) : -1;
        return {one, one, one, one};
    };
    expectDrawn(@"dots", ^Color(int x, int y) { return all(abs(2 * (x % 8) - 7) < 4 && abs(2 * (y % 8) - 7) < 4, cellAt(x, y)); });
    expectDrawn(@"rows", ^Color(int, int y) { return all(y % 8 == 1, y / 8); });
    expectDrawn(@"cut", ^Color(int x, int y) { return all(x >= 4 && y < 20, 7); });
}

CASE("meshes.among-other-draws") {
    // Draws of vertices and of meshes take turns in a pass, each with the arguments of its own stages and the same depth buffer.
    id<MTLLibrary> functions = joined({cells, @R"metal(
vertex float4 v(uint id [[vertex_id]], constant float &depth [[buffer(0)]]) { return cover(id, depth); }
fragment float4 plain(constant float4 &color [[buffer(0)]]) { return color; }
[[mesh]] void m(mesh<Corner, void, 64, 32, topology::triangle> out, constant uint &first [[buffer(0)]], constant float2 &depths [[buffer(1)]]) {
    for (uint n = first; n < 16; n++) drawCell(out, n - first, n, float4(n, 0, 0, 1), depths[n % 2]);
    out.set_primitive_count(2 * (16 - first));
}
)metal"});
    MTLMeshRenderPipelineDescriptor *withMeshes = meshDescriptor(functions, nil, @"m", @"f");
    withMeshes.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    MTLRenderPipelineDescriptor *withVertices = renderDescriptor(functions);
    withVertices.fragmentFunction = function(functions, @"plain");
    withVertices.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> meshes = meshPipeline(withMeshes), vertices = pipeline(withVertices);
    id<MTLTexture> image = target(32, 32);
    render(withDepth(passTo(image), target(32, 32, MTLPixelFormatDepth32Float), 1), ^(id<MTLRenderCommandEncoder> encoder) {
        void (^drawVertices)(float) = ^(float depth) {
            const Color color = {depth, 100, 0, 1};
            [encoder setRenderPipelineState:vertices];
            [encoder setVertexBytes:&depth length:4 atIndex:0];
            [encoder setFragmentBytes:&color length:16 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        };
        void (^drawMeshes)(uint32_t, Float2) = ^(uint32_t first, Float2 depths) {
            [encoder setRenderPipelineState:meshes];
            [encoder setMeshBytes:&first length:4 atIndex:0];
            [encoder setMeshBytes:&depths length:8 atIndex:1];
            [encoder drawMeshThreadgroups:one threadsPerObjectThreadgroup:one threadsPerMeshThreadgroup:one];
        };
        [encoder setDepthStencilState:depthTest(MTLCompareFunctionLess, true)];
        drawVertices(0.5);
        drawMeshes(0, {0.75, 0.25});                       // of which the even ones are hidden
        [encoder setScissorRect:{8, 8, 8, 8}];             // cell 5
        drawVertices(0.125);
        [encoder setScissorRect:{0, 0, 32, 32}];
        drawMeshes(14, {0.0625, 0.0625});
    });
    expectPixels(image, @"cells", ^Color(int x, int y) {
        const int cell = cellAt(x, y);
        if (cell == 5) return {0.125, 100, 0, 1};
        if (cell % 2 == 0 && cell < 14) return {0.5, 100, 0, 1};
        return {float(cell), 0, 0, 1};
    });
}

CASE("meshes.what-pipelines-answer") {
    id<MTLLibrary> functions = joined({cells, @R"metal(
struct Work { uint launched; };
[[object, max_total_threadgroups_per_mesh_grid(4)]] void o(object_data Work &work [[payload]], mesh_grid_properties grid,
                                                            device atomic_uint &objects [[buffer(1)]], uint i [[thread_index_in_threadgroup]]) {
    atomic_fetch_add_explicit(&objects, 1, memory_order_relaxed);
    if (i) return;
    work.launched = 1;
    grid.set_threadgroups_per_grid(uint3(1, 1, 1));
}
[[mesh]] void m(mesh<Corner, void, 4, 2, topology::triangle> out, const object_data Work &work [[payload]],
                device atomic_uint &meshes [[buffer(2)]], uint i [[thread_index_in_threadgroup]]) {
    atomic_fetch_add_explicit(&meshes, work.launched, memory_order_relaxed);
    if (i) return;
    out.set_primitive_count(2);
    drawCell(out, 0, 0, float4(1));
}
)metal"});
    MTLMeshRenderPipelineDescriptor *descriptor = meshDescriptor(functions, @"o", @"m", @"f");
    descriptor.maxTotalThreadgroupsPerMeshGrid = 4;
    __block id<MTLRenderPipelineState> state;
    __block MTLRenderPipelineReflection *reflection;
    __block NSError *problem;
    dispatch_semaphore_t made = dispatch_semaphore_create(0);
    [device newRenderPipelineStateWithMeshDescriptor:descriptor options:MTLPipelineOptionBindingInfo
                                   completionHandler:^(id<MTLRenderPipelineState> pipeline, MTLRenderPipelineReflection *its, NSError *error) {
        state = pipeline;
        reflection = its;
        problem = error;
        dispatch_semaphore_signal(made);
    }];
    require(!dispatch_semaphore_wait(made, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)), @"it is never made");
    require(state, @"no mesh pipeline: %@", problem);
    NSString *(^names)(NSArray<id<MTLBinding>> *) = ^(NSArray<id<MTLBinding>> *bindings) {
        NSMutableArray<NSString *> *buffers = [NSMutableArray array];
        for (id<MTLBinding> binding in bindings)
            if (binding.type == MTLBindingTypeBuffer) [buffers addObject:[NSString stringWithFormat:@"%@ at %lu", binding.name, binding.index]];
        return [buffers componentsJoinedByString:@", "];
    };
    expect([names(reflection.objectBindings) isEqualToString:@"objects at 1"], @"the object function's buffers are %@", names(reflection.objectBindings));
    expect([names(reflection.meshBindings) isEqualToString:@"meshes at 2"], @"the mesh function's buffers are %@", names(reflection.meshBindings));
    expect(state.maxTotalThreadgroupsPerMeshGrid == 4, @"an object launches %lu meshes at most", state.maxTotalThreadgroupsPerMeshGrid);

    // As many threads as it says do run, and more are an error.
    const NSUInteger objects = state.maxTotalThreadsPerObjectThreadgroup, meshes = state.maxTotalThreadsPerMeshThreadgroup;
    expect(objects >= state.objectThreadExecutionWidth && state.objectThreadExecutionWidth, @"object threadgroups of up to %lu threads", objects);
    expect(meshes >= state.meshThreadExecutionWidth && state.meshThreadExecutionWidth, @"mesh threadgroups of up to %lu threads", meshes);
    id<MTLBuffer> objectThreads = buffer(4), meshThreads = buffer(4);
    id<MTLCommandBuffer> (^draw)(NSUInteger) = ^(NSUInteger more) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:passTo(target(32, 32))];
        [encoder setRenderPipelineState:state];
        [encoder setObjectBuffer:objectThreads offset:0 atIndex:1];
        [encoder setMeshBuffer:meshThreads offset:0 atIndex:2];
        [encoder drawMeshThreadgroups:MTLSizeMake(3, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(objects, 1, 1)
            threadsPerMeshThreadgroup:MTLSizeMake(meshes + more, 1, 1)];
        [encoder endEncoding];
        return commands;
    };
    finish(draw(0));
    const uint32_t ran[] = {*contents<uint32_t>(objectThreads), *contents<uint32_t>(meshThreads)};
    expect(ran[0] == 3 * objects && ran[1] == 3 * meshes, @"%u object and %u mesh threads ran", ran[0], ran[1]);
    id<MTLCommandBuffer> wide = draw(1);
    [wide commit];
    [wide waitUntilCompleted];
    expect(wide.status == MTLCommandBufferStatusError && wide.error.localizedDescription.length, @"%lu mesh threads ran together", meshes + 1);
}
