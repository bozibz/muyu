// SPDX-License-Identifier: BSD-2-Clause-Patent
// Libraries, functions and the ways to make one function into another.
#import "../Gpu.h"
#include <fcntl.h>

// With flags of zero the profile is the text itself, for which the SDK has no name.
extern "C" int sandbox_init(const char *profile, uint64_t flags, char **error);

namespace {

// A kernel's first four words of output.
std::array<uint32_t, 4> outputOf(id<MTLComputePipelineState> state, void (^bind)(id<MTLComputeCommandEncoder>) = nil) {
    id<MTLBuffer> out = buffer(16);
    dispatch(state, MTLSizeMake(1, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:out offset:0 atIndex:0];
        if (bind) bind(encoder);
    });
    return *contents<std::array<uint32_t, 4>>(out);
}

// A pipeline of the kernel "run" with other functions linked into it. Null with an error when it cannot be made.
id<MTLComputePipelineState> linked(id<MTLLibrary> functions, MTLLinkedFunctions *others, NSError **error) {
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function(functions, @"run");
    descriptor.linkedFunctions = others;
    return [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
}

void expectOutput(NSString *what, std::array<uint32_t, 4> got, std::array<uint32_t, 4> want) {
    expect(got == want, @"%@: (%u, %u, %u, %u), not (%u, %u, %u, %u)", what, got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
}

}  // namespace

CASE("function.constants") {
    id<MTLLibrary> functions = library(@R"metal(
constant uint size [[function_constant(0)]];
constant bool twice [[function_constant(1)]];
constant float4 weights [[function_constant(7)]];
constant int optional [[function_constant(12)]];
constant uint set = is_function_constant_defined(optional) ? uint(optional + 100) : 1;
constant bool wantsExtra = twice && size > 2;
kernel void run(device uint4 *out [[buffer(0)]], constant uint &extra [[buffer(1), function_constant(wantsExtra)]]) {
    uint sum = 0;
    for (uint i = 0; i < size; i++) sum += twice ? 2 : 1;
    if (wantsExtra) sum += extra * 1000;
    *out = uint4(sum, uint(weights.x * 10 + weights.w), set, size);
}
)metal");
    auto specialized = [&](uint32_t size, bool twice, const int *optional) {
        MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
        simd_float4 weights = {1.5, 0, 0, 3};
        [values setConstantValue:&size type:MTLDataTypeUInt withName:@"size"];
        [values setConstantValues:&twice type:MTLDataTypeBool withRange:NSMakeRange(1, 1)];
        [values setConstantValue:&weights type:MTLDataTypeFloat4 atIndex:7];
        if (optional) [values setConstantValue:optional type:MTLDataTypeInt atIndex:12];
        return kernel(functions, @"run", values);
    };
    void (^bindExtra)(id<MTLComputeCommandEncoder>) = ^(id<MTLComputeCommandEncoder> encoder) {
        uint32_t extra = 9;
        [encoder setBytes:&extra length:4 atIndex:1];
    };
    int optional = -30;
    expectOutput(@"one set of values", outputOf(specialized(2, false, nullptr)), {2, 18, 1, 2});
    expectOutput(@"another", outputOf(specialized(5, true, &optional), bindExtra), {9010, 18, 70, 5});
    expectOutput(@"the first again", outputOf(specialized(2, true, nullptr)), {4, 18, 1, 2});

    // That constants are missing is an error only to Metal's validation layer.
    NSDictionary<NSString *, MTLFunctionConstant *> *constants = [functions newFunctionWithName:@"run"].functionConstantsDictionary;
    expect(constants.count == 4 && constants[@"weights"].index == 7 && constants[@"weights"].type == MTLDataTypeFloat4,
           @"the function's list of constants is %@", constants);
}

CASE("function.reflection") {
    NSError *error;
    MTLComputePipelineReflection *reflection;
    id<MTLLibrary> functions = library(@R"metal(
struct Uniforms { float4 color; uint counts[3]; };
kernel void run(constant Uniforms &uniforms [[buffer(3)]], device uint *out [[buffer(0)]], texture2d<float> image [[texture(5)]],
                sampler how [[sampler(2)]], threadgroup float *scratch [[threadgroup(1)]]) {
    scratch[0] = image.sample(how, float2(0.5), level(0)).x;
    out[0] = uniforms.counts[1] + uint(scratch[0]);
}
)metal");
    expect([functions.functionNames isEqualToArray:@[@"run"]], @"the library holds %@", functions.functionNames);
    id<MTLFunction> made = function(functions, @"run");
    expect(made.functionType == MTLFunctionTypeKernel && [made.name isEqualToString:@"run"], @"the function is %@", made);
    [device newComputePipelineStateWithFunction:made options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo reflection:&reflection
                                          error:&error];
    struct {
        NSString *name;
        MTLBindingType type;
        NSUInteger index;
    } wanted[] = {{@"uniforms", MTLBindingTypeBuffer, 3}, {@"out", MTLBindingTypeBuffer, 0}, {@"image", MTLBindingTypeTexture, 5},
                  {@"how", MTLBindingTypeSampler, 2}, {@"scratch", MTLBindingTypeThreadgroupMemory, 1}};
    expect(reflection.bindings.count == 5, @"%lu bindings, not 5", reflection.bindings.count);
    for (auto &one : wanted) {
        id<MTLBinding> found;
        for (id<MTLBinding> binding in reflection.bindings)
            if ([binding.name isEqualToString:one.name]) found = binding;
        expect(found.type == one.type && found.index == one.index && found.used, @"%@ is reflected as type %ld, index %lu", one.name, long(found.type),
               found.index);
        if (one.index == 3) {
            id<MTLBufferBinding> uniforms = (id<MTLBufferBinding>)found;
            expect(uniforms.bufferDataSize == 32 && uniforms.bufferStructType.members.count == 2 &&
                       [uniforms.bufferStructType memberByName:@"counts"].offset == 16, @"the structure is reflected wrongly");
        }
    }
}

CASE("function.compile-errors") {
    NSError *error;
    id<MTLLibrary> made = [device newLibraryWithSource:@"kernel void broken( {" options:nil error:&error];
    expect(!made && error && [error.domain isEqualToString:MTLLibraryErrorDomain] && error.localizedDescription.length > 20,
           @"a broken source gives %@ and %@", made, error);
    expect(![library(@"kernel void run() {}") newFunctionWithName:@"missing"], @"a function that is not there is found");
}

CASE("function.compiling-in-a-sandbox") {
    // A process that may write no file has no cache of its own, and compiles all the same.
    char *problem = nullptr;
    require(!sandbox_init("(version 1) (allow default) (deny file-write*)", 0, &problem), @"no sandbox: %s", problem);
    require(open("/tmp/metal-conformance", O_CREAT | O_WRONLY, 0600) < 0, @"the sandbox lets files be written");
    expectOutput(@"compiled without files", outputOf(kernel(@"kernel void run(device uint4 *out [[buffer(0)]]) { *out = uint4(2, 7, 1, 8); }\n")),
                 {2, 7, 1, 8});
}

CASE("function.asynchronous-pipelines") {
    // All of them at once, from the blocks Metal calls when each is ready. The constants are ones that no cache has.
    id<MTLLibrary> functions = library(@R"metal(
constant uint which [[function_constant(0)]];
kernel void run(device uint4 *out [[buffer(0)]]) { *out = uint4(which, which * 2, 0, 0); }
)metal");
    constexpr uint32_t count = 64;
    const uint32_t first = arc4random();
    NSMutableDictionary<NSNumber *, id<MTLComputePipelineState>> *states = [NSMutableDictionary dictionary];
    dispatch_group_t group = dispatch_group_create();
    for (uint32_t i = 0; i < count; i++) {
        MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
        const uint32_t which = first + i;
        [values setConstantValue:&which type:MTLDataTypeUInt atIndex:0];
        dispatch_group_enter(group);
        [functions newFunctionWithName:@"run" constantValues:values completionHandler:^(id<MTLFunction> made, NSError *problem) {
            require(made, @"no function %u: %@", i, problem.localizedDescription);
            [device newComputePipelineStateWithFunction:made completionHandler:^(id<MTLComputePipelineState> state, NSError *trouble) {
                require(state, @"no pipeline %u: %@", i, trouble.localizedDescription);
                @synchronized(states) { states[@(i)] = state; }
                dispatch_group_leave(group);
            }];
        }];
    }
    require(!dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)), @"only %lu of %u pipelines came", states.count, count);
    for (uint32_t i = 0; i < count; i++) expectOutput(@"a pipeline made on the side", outputOf(states[@(i)]), {first + i, (first + i) * 2, 0, 0});

    const NSUInteger compilers = device.maximumConcurrentCompilationTaskCount, cores = NSProcessInfo.processInfo.activeProcessorCount;
    device.shouldMaximizeConcurrentCompilation = YES;
    const NSUInteger most = device.maximumConcurrentCompilationTaskCount;
    expect(compilers > 1 && most >= compilers && most == cores, @"%lu compile at once, at most %lu, on %lu cores", compilers, most, cores);
}

CASE("function.private-links") {
    // Functions linked into a pipeline by name, which needs no support for pointers to them.
    id<MTLLibrary> given = library(@"[[visible]] uint shared(uint x) { return x * 7 + 2; }\n");
    id<MTLLibrary> functions = library(@R"metal(
[[visible]] uint shared(uint x);
kernel void run(device uint4 *out [[buffer(0)]]) { *out = uint4(shared(1), shared(shared(0)), 0, 0); }
)metal");
    MTLLinkedFunctions *others = [MTLLinkedFunctions linkedFunctions];
    others.privateFunctions = @[function(given, @"shared")];
    NSError *error;
    id<MTLComputePipelineState> state = linked(functions, others, &error);
    require(state, @"no pipeline: %@", error.localizedDescription);
    expectOutput(@"linked", outputOf(state), {9, 16, 0, 0});
}

CASE("function.empty-assembly") {
    // What Chromium writes into its loops.
    expectOutput(@"a loop with an empty statement", outputOf(kernel(@R"metal(
kernel void run(device uint4 *out [[buffer(0)]], uint3 size [[threads_per_grid]]) {
    uint turns = 0;
    while (turns < size.x * 5) { __asm__(""); turns++; }
    *out = uint4(turns, 0, 0, 0);
}
)metal")), {5, 0, 0, 0});
}

CASE("function.stitching") {
    // A function drawn as a graph of calls, which SwiftUI and Core Image make their shaders with.
    id<MTLLibrary> pieces = library(@R"metal(
[[stitchable]] uint plus(uint a, uint b) { return a + b; }
[[stitchable]] uint times(uint a, uint b) { return a * b; }
)metal");
    MTLFunctionStitchingInputNode *x = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0];
    MTLFunctionStitchingInputNode *y = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:1];
    MTLFunctionStitchingFunctionNode *sum = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"plus" arguments:@[x, y]
                                                                               controlDependencies:@[]];
    MTLFunctionStitchingFunctionNode *product = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"times" arguments:@[sum, y]
                                                                                   controlDependencies:@[]];
    MTLFunctionStitchingGraph *graph = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"shared" nodes:@[sum] outputNode:product
                                                                                    attributes:@[]];
    MTLStitchedLibraryDescriptor *descriptor = [MTLStitchedLibraryDescriptor new];
    descriptor.functions = @[function(pieces, @"plus"), function(pieces, @"times")];
    descriptor.functionGraphs = @[graph];
    NSError *error;
    id<MTLLibrary> stitched = [device newLibraryWithStitchedDescriptor:descriptor error:&error];
    require(stitched, @"no stitched library: %@", error.localizedDescription);
    id<MTLLibrary> functions = library(@R"metal(
[[visible]] uint shared(uint a, uint b);
kernel void run(device uint4 *out [[buffer(0)]]) { *out = uint4(shared(2, 3), shared(10, 1), 0, 0); }
)metal");
    MTLLinkedFunctions *others = [MTLLinkedFunctions linkedFunctions];
    others.privateFunctions = @[function(stitched, @"shared")];
    id<MTLComputePipelineState> state = linked(functions, others, &error);
    require(state, @"no pipeline: %@", error.localizedDescription);
    expectOutput(@"(a + b) * b", outputOf(state), {15, 11, 0, 0});
}

CASE("function.binary-archives") {
    // A pipeline kept in a file and made again from it, with compiling forbidden.
    NSURL *file = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString]];
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function(library(@R"metal(
kernel void run(device uint4 *out [[buffer(0)]]) { *out = uint4(3, 1, 4, 1); }
)metal"), @"run");
    NSError *error;
    MTLBinaryArchiveDescriptor *empty = [MTLBinaryArchiveDescriptor new];
    id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:empty error:&error];
    require(archive, @"no archive: %@", error.localizedDescription);
    require([archive addComputePipelineFunctionsWithDescriptor:descriptor error:&error], @"nothing is added: %@", error.localizedDescription);
    require([archive serializeToURL:file error:&error], @"nothing is written: %@", error.localizedDescription);
    MTLBinaryArchiveDescriptor *stored = [MTLBinaryArchiveDescriptor new];
    stored.url = file;
    id<MTLBinaryArchive> loaded = [device newBinaryArchiveWithDescriptor:stored error:&error];
    [NSFileManager.defaultManager removeItemAtURL:file error:nil];
    require(loaded, @"the file cannot be read back: %@", error.localizedDescription);
    descriptor.binaryArchives = @[loaded];
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                           reflection:nil error:&error];
    require(state, @"the pipeline is not in the archive: %@", error.localizedDescription);
    expectOutput(@"from the archive", outputOf(state), {3, 1, 4, 1});
}
