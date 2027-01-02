// SPDX-License-Identifier: BSD-2-Clause-Patent
// Functions that a shader finds in a library of its own file when its pipeline is made.
#import "../Gpu.h"

namespace {

using Words = std::array<uint32_t, 4>;

MTLCompileOptions *importing(NSArray<id<MTLDynamicLibrary>> *libraries) {
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.libraries = libraries;
    return options;
}
NSString *placeFor(NSString *name) { return [NSTemporaryDirectory() stringByAppendingPathComponent:name]; }

// Under its install name there is a file of it too, as for one that another program made.
id<MTLDynamicLibrary> dynamicLibrary(NSString *source, NSString *name, NSArray<id<MTLDynamicLibrary>> *libraries = nil) {
    if (!device.supportsDynamicLibraries) refused(@"supportsDynamicLibraries is NO");
    MTLCompileOptions *options = importing(libraries);
    options.libraryType = MTLLibraryTypeDynamic;
    options.installName = placeFor(name);
    NSError *error;
    id<MTLDynamicLibrary> made = [device newDynamicLibrary:library(source, options) error:&error];
    require(made, @"no dynamic library: %@", error.localizedDescription);
    expect([made.installName isEqualToString:options.installName], @"its install name is %@", made.installName);
    require([made serializeToURL:[NSURL fileURLWithPath:options.installName] error:&error], @"it is not written: %@", error.localizedDescription);
    return made;
}

void expectRun(NSString *what, id<MTLLibrary> functions, Words want, void (^configure)(MTLComputePipelineDescriptor *) = nil,
               void (^bind)(id<MTLComputeCommandEncoder>, id<MTLComputePipelineState>) = nil) {
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function(functions, @"run");
    if (configure) configure(descriptor);
    NSError *error;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                error:&error];
    require(state, @"%@: no pipeline: %@", what, error.localizedDescription);
    id<MTLBuffer> out = buffer(16);
    dispatch(state, MTLSizeMake(4, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:out offset:0 atIndex:0];
        if (bind) bind(encoder, state);
    });
    const Words got = *contents<Words>(out);
    expect(got == want, @"%@: (%u, %u, %u, %u), not (%u, %u, %u, %u)", what, got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
}

// "both" adds two entries of a table that is in another library.
id<MTLDynamicLibrary> lookups() {
    return dynamicLibrary(@R"metal(
constant uint entries[4] = {10, 20, 30, 40};
static uint entry(uint x) { return entries[x & 3]; }
extern uint lookup(uint x);
uint lookup(uint x) { return entry(x) + 1; }
)metal", @"lookups.metallib");
}
id<MTLDynamicLibrary> sums(id<MTLDynamicLibrary> lookups) {
    return dynamicLibrary(@R"metal(
extern uint lookup(uint x);
extern uint both(uint x);
uint both(uint x) { return lookup(x) + lookup(x + 1); }
)metal", @"sums.metallib", @[lookups]);
}
id<MTLDynamicLibrary> otherSums(NSString *name) {
    return dynamicLibrary(@R"metal(
extern uint both(uint x);
uint both(uint x) { return 100 * x + 7; }
)metal", name);
}

}  // namespace

CASE("library.dynamic") {
    id<MTLDynamicLibrary> first = lookups(), second = sums(first), other = otherSums(@"other-sums.metallib");
    id<MTLLibrary> functions = library(@R"metal(
extern uint both(uint x);
kernel void run(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = both(i); }
)metal", importing(@[second]));
    expectRun(@"by the install names", functions, {32, 52, 72, 52});
    expectRun(@"with another library in front", functions, {7, 107, 207, 307}, ^(MTLComputePipelineDescriptor *descriptor) {
        descriptor.preloadedLibraries = @[other];
    });
    expectRun(@"as before", functions, {32, 52, 72, 52});
}

CASE("library.dynamic-from-files") {
    // Nothing but the file knows what this library has.
    NSURL *file = [NSURL fileURLWithPath:placeFor(@"moved-sums.metallib")];
    @autoreleasepool {
        id<MTLDynamicLibrary> written = otherSums(@"written-sums.metallib");
        [NSFileManager.defaultManager removeItemAtURL:file error:nil];
        NSError *error;
        require([NSFileManager.defaultManager moveItemAtPath:written.installName toPath:file.path error:&error], @"%@", error.localizedDescription);
    }
    NSError *error;
    id<MTLDynamicLibrary> loaded = [device newDynamicLibraryWithURL:file error:&error];
    require(loaded, @"it cannot be read: %@", error.localizedDescription);
    expect([loaded.installName isEqualToString:placeFor(@"written-sums.metallib")], @"its install name is %@", loaded.installName);
    id<MTLLibrary> functions = library(@R"metal(
extern uint both(uint x);
kernel void run(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = both(i) + 1; }
)metal", importing(@[sums(lookups())]));
    expectRun(@"from the file", functions, {8, 108, 208, 308}, ^(MTLComputePipelineDescriptor *descriptor) {
        descriptor.preloadedLibraries = @[loaded];
    });
    expectRun(@"by the install names", functions, {33, 53, 73, 53});
}

CASE("library.dynamic-under-a-table") {
    // It is the linked function that imports, not the kernel.
    if (!device.supportsFunctionPointers) refused(@"supportsFunctionPointers is NO");
    id<MTLLibrary> functions = library(@R"metal(
extern uint both(uint x);
[[visible]] uint imported(uint x) { return both(x) * 2; }
kernel void run(device uint *out [[buffer(0)]], visible_function_table<uint(uint)> table [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    out[i] = table[0](i);
}
)metal", importing(@[sums(lookups())]));
    id<MTLFunction> imported = function(functions, @"imported");
    expectRun(@"through the table", functions, {64, 104, 144, 104}, ^(MTLComputePipelineDescriptor *descriptor) {
        descriptor.linkedFunctions = [MTLLinkedFunctions linkedFunctions];
        descriptor.linkedFunctions.functions = @[imported];
    }, ^(id<MTLComputeCommandEncoder> encoder, id<MTLComputePipelineState> state) {
        MTLVisibleFunctionTableDescriptor *places = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        places.functionCount = 1;
        id<MTLVisibleFunctionTable> table = [state newVisibleFunctionTableWithDescriptor:places];
        [table setFunction:[state functionHandleWithFunction:imported] atIndex:0];
        [encoder setVisibleFunctionTable:table atBufferIndex:1];
    });
}

CASE("library.dynamic-in-draws") {
    // The library's sampler comes along: half-way between two texels only a linear one gives their mean.
    if (!device.supportsRenderDynamicLibraries) refused(@"supportsRenderDynamicLibraries is NO");
    id<MTLDynamicLibrary> looks = dynamicLibrary(@R"metal(
constexpr sampler smooth(filter::linear, address::clamp_to_edge);
extern float height();
extern float4 look(texture2d<float> image, float2 at);
float height() { return 0.25; }
float4 look(texture2d<float> image, float2 at) { return image.sample(smooth, at); }
)metal", @"looks.metallib");
    id<MTLDynamicLibrary> higher = dynamicLibrary(@R"metal(
extern float height();
float height() { return 0.75; }
)metal", @"higher.metallib");
    id<MTLLibrary> functions = library(@R"metal(
extern float height();
extern float4 look(texture2d<float> image, float2 at);
struct Out { float4 position [[position]]; float height [[flat]]; };
vertex Out v(uint id [[vertex_id]]) { return {cover(id), height()}; }
fragment float4 f(Out in [[stage_in]], texture2d<float> image [[texture(0)]]) { return float4(look(image, 0.5).xy, in.height, height()); }
)metal", importing(@[looks]));
    id<MTLTexture> image = target(2, 1), from = target(2, 1);
    fill(from, std::array<Color, 2>{{{0, 8, 0, 0}, {2, 0, 0, 0}}}.data(), sizeof(Color));
    for (bool moved : {false, true}) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        if (moved) descriptor.vertexPreloadedLibraries = @[higher];
        id<MTLRenderPipelineState> state = pipeline(descriptor);
        render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setFragmentTexture:from atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        expectPixels(image, moved ? @"with another library for the vertex function" : @"with one library", ^Color(int, int) {
            return {1, 4, moved ? 0.75f : 0.25f, 0.25f};
        });
    }
}
