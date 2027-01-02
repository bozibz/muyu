// SPDX-License-Identifier: BSD-2-Clause-Patent
// Functions that a shader gets as values: the tables that hold them, and the ways to link them into the pipeline that calls them.
#import "../Gpu.h"

namespace {

using Words = std::array<uint32_t, 4>;

// A pipeline of the kernel "run", which CONFIGURE links others with.
id<MTLComputePipelineState> linked(id<MTLLibrary> functions, void (^configure)(MTLComputePipelineDescriptor *)) {
    if (!device.supportsFunctionPointers) refused(@"supportsFunctionPointers is NO");
    MTLComputePipelineDescriptor *descriptor = [MTLComputePipelineDescriptor new];
    descriptor.computeFunction = function(functions, @"run");
    configure(descriptor);
    NSError *error;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                error:&error];
    require(state, @"no pipeline: %@", error.localizedDescription);
    return state;
}
MTLLinkedFunctions *linking(NSArray<id<MTLFunction>> *functions) {
    MTLLinkedFunctions *made = [MTLLinkedFunctions linkedFunctions];
    made.functions = functions;
    return made;
}

MTLVisibleFunctionTableDescriptor *places(NSUInteger count) {
    MTLVisibleFunctionTableDescriptor *descriptor = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
    descriptor.functionCount = count;
    return descriptor;
}
void set(id<MTLVisibleFunctionTable> table, NSUInteger index, id<MTLFunctionHandle> handle) {
    require(handle, @"no handle for function %lu", index);
    [table setFunction:handle atIndex:index];
}
id<MTLVisibleFunctionTable> tableOf(NSArray<id<MTLFunction>> *functions, id<MTLComputePipelineState> state) {
    id<MTLVisibleFunctionTable> table = [state newVisibleFunctionTableWithDescriptor:places(functions.count)];
    require(table, @"no table");
    for (NSUInteger i = 0; i < functions.count; i++) set(table, i, [state functionHandleWithFunction:functions[i]]);
    return table;
}

// Runs one thread, which writes to buffer 0.
void expectRun(NSString *what, id<MTLComputePipelineState> state, Words want, void (^bind)(id<MTLComputeCommandEncoder>)) {
    id<MTLBuffer> out = buffer(16);
    dispatch(state, MTLSizeMake(1, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:out offset:0 atIndex:0];
        bind(encoder);
    });
    const Words got = *contents<Words>(out);
    expect(got == want, @"%@: (%u, %u, %u, %u), not (%u, %u, %u, %u)", what, got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
}

}  // namespace

CASE("function.visible-tables") {
    id<MTLLibrary> functions = library(@R"metal(
[[visible]] uint triple(uint x) { return x * 3; }
[[visible]] uint negate(uint x) { return 1000 - x; }
kernel void run(device uint4 *out [[buffer(0)]], visible_function_table<uint(uint)> table [[buffer(1)]],
                visible_function_table<uint(uint)> none [[buffer(2)]]) {
    uint4 result = 0;
    for (uint i = 0; i < 4; i++) result[i] = table[i % table.size()](i + 5);
    if (is_null_visible_function_table(none) && !is_null_visible_function_table(table)) *out = result;
}
)metal");
    NSArray<id<MTLFunction>> *callable = @[function(functions, @"triple"), function(functions, @"negate")];
    id<MTLComputePipelineState> state = linked(functions, ^(MTLComputePipelineDescriptor *descriptor) { descriptor.linkedFunctions = linking(callable); });
    expect(![state functionHandleWithFunction:function(functions, @"run")], @"a function that is not linked in has a handle");
    id<MTLVisibleFunctionTable> table = tableOf(callable, state);
    void (^bind)(id<MTLComputeCommandEncoder>) = ^(id<MTLComputeCommandEncoder> encoder) { [encoder setVisibleFunctionTable:table atBufferIndex:1]; };
    expectRun(@"through the table", state, {15, 994, 21, 992}, bind);
    [table setFunctions:(id<MTLFunctionHandle>[]){[state functionHandleWithFunction:callable[1]], [state functionHandleWithFunction:callable[0]]}
              withRange:NSMakeRange(0, 2)];
    expectRun(@"with the functions the other way round", state, {995, 18, 993, 24}, bind);
}

CASE("function.tables-of-names") {
    // A handle has to find a function by whatever Metal calls it: in a namespace, and by the names of two specializations of one.
    id<MTLLibrary> functions = library(@R"metal(
constant uint factor [[function_constant(0)]];
namespace inner {
[[visible]] uint plain(uint x) { return x + 1; }
}
[[visible]] uint times(uint x) { return x * factor; }
kernel void run(device uint4 *out [[buffer(0)]], visible_function_table<uint(uint)> table [[buffer(1)]]) {
    *out = uint4(table[0](7), table[1](7), table[2](7), table.size());
}
)metal");
    NSMutableArray<id<MTLFunction>> *callable = [NSMutableArray array];
    for (NSString *name in functions.functionNames)
        if ([name containsString:@"plain"]) [callable addObject:function(functions, name)];
    require(callable.count == 1, @"the library has %@", functions.functionNames);
    for (uint32_t factor : {2u, 5u}) {
        MTLFunctionDescriptor *descriptor = [MTLFunctionDescriptor functionDescriptor];
        descriptor.name = @"times";
        descriptor.specializedName = [NSString stringWithFormat:@"times%u", factor];
        descriptor.constantValues = [MTLFunctionConstantValues new];
        [descriptor.constantValues setConstantValue:&factor type:MTLDataTypeUInt atIndex:0];
        NSError *error;
        id<MTLFunction> one = [functions newFunctionWithDescriptor:descriptor error:&error];
        require(one, @"no specialized function: %@", error.localizedDescription);
        [callable addObject:one];
    }
    id<MTLComputePipelineState> state = linked(functions, ^(MTLComputePipelineDescriptor *descriptor) { descriptor.linkedFunctions = linking(callable); });
    id<MTLVisibleFunctionTable> table = tableOf(callable, state);
    expectRun(@"the plain one and two specializations", state, {8, 14, 35, 3},
              ^(id<MTLComputeCommandEncoder> encoder) { [encoder setVisibleFunctionTable:table atBufferIndex:1]; });
}

CASE("function.tables-in-argument-buffers") {
    id<MTLLibrary> functions = library(@R"metal(
struct Arguments {
    constant uint *numbers [[id(0)]];
    visible_function_table<uint(uint)> table [[id(1)]];
};
[[visible]] uint triple(uint x) { return x * 3; }
[[visible]] uint negate(uint x) { return 1000 - x; }
kernel void run(device uint4 *out [[buffer(0)]], constant Arguments &arguments [[buffer(1)]]) {
    uint (*called)(uint) = arguments.table[1];
    *out = uint4(arguments.table[0](arguments.numbers[0]), called(arguments.numbers[1]), arguments.table.size(), 0);
}
)metal");
    NSArray<id<MTLFunction>> *callable = @[function(functions, @"triple"), function(functions, @"negate")];
    id<MTLComputePipelineState> state = linked(functions, ^(MTLComputePipelineDescriptor *descriptor) { descriptor.linkedFunctions = linking(callable); });
    id<MTLVisibleFunctionTable> table = tableOf(callable, state);
    id<MTLBuffer> numbers = buffer(std::vector<uint32_t>{11, 22});
    auto expectWith = [&](NSString *what, id<MTLBuffer> arguments) {
        expectRun(what, state, {33, 978, 2, 0}, ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setBuffer:arguments offset:0 atIndex:1];
            [encoder useResource:numbers usage:MTLResourceUsageRead];
            [encoder useResource:table usage:MTLResourceUsageRead];
        });
    };
    id<MTLArgumentEncoder> encoder = [function(functions, @"run") newArgumentEncoderWithBufferIndex:1];
    id<MTLBuffer> encoded = buffer(encoder.encodedLength);
    [encoder setArgumentBuffer:encoded offset:0];
    [encoder setBuffer:numbers offset:0 atIndex:0];
    [encoder setVisibleFunctionTable:table atIndex:1];
    expectWith(@"written by an argument encoder", encoded);
    expectWith(@"written by the program", buffer(std::vector<uint64_t>{numbers.gpuAddress, table.gpuResourceID._impl}));
}

CASE("function.binary-functions") {
    // Compiled on their own, linked in without their source being asked for, and added to a pipeline that is there. Its table stays in use.
    id<MTLLibrary> functions = library(@R"metal(
[[visible]] uint triple(uint x) { return x * 3; }
[[visible]] uint negate(uint x) { return 1000 - x; }
kernel void run(device uint4 *out [[buffer(0)]], visible_function_table<uint(uint)> table [[buffer(1)]], constant uint &count [[buffer(2)]]) {
    uint4 result = 0;
    for (uint i = 0; i < count; i++) result[i] = table[i](i + 5);
    *out = result;
}
)metal");
    if (!device.supportsFunctionPointers) refused(@"supportsFunctionPointers is NO");
    MTLFunctionDescriptor *descriptor = [MTLFunctionDescriptor functionDescriptor];
    descriptor.name = @"triple";
    descriptor.options = MTLFunctionOptionCompileToBinary;
    NSError *error;
    id<MTLFunction> triple = [functions newFunctionWithDescriptor:descriptor error:&error];
    require(triple, @"no binary function: %@", error.localizedDescription);
    descriptor.name = @"negate";
    __block id<MTLFunction> negate;
    dispatch_semaphore_t compiled = dispatch_semaphore_create(0);
    [functions newFunctionWithDescriptor:descriptor completionHandler:^(id<MTLFunction> made, NSError *problem) {
        require(made, @"no binary function: %@", problem.localizedDescription);
        negate = made;
        dispatch_semaphore_signal(compiled);
    }];
    require(!dispatch_semaphore_wait(compiled, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)), @"a binary function never comes");

    id<MTLComputePipelineState> first = linked(functions, ^(MTLComputePipelineDescriptor *pipeline) {
        pipeline.linkedFunctions.binaryFunctions = @[triple];
        pipeline.supportAddingBinaryFunctions = YES;
    });
    id<MTLVisibleFunctionTable> table = [first newVisibleFunctionTableWithDescriptor:places(2)];
    set(table, 0, [first functionHandleWithFunction:triple]);
    auto expectCalls = [&](NSString *what, id<MTLComputePipelineState> state, uint32_t count, Words want) {
        expectRun(what, state, want, ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setVisibleFunctionTable:table atBufferIndex:1];
            [encoder setBytes:&count length:4 atIndex:2];
        });
    };
    expectCalls(@"one linked in", first, 1, {15, 0, 0, 0});
    id<MTLComputePipelineState> second = [first newComputePipelineStateWithAdditionalBinaryFunctions:@[negate] error:&error];
    require(second, @"nothing can be added: %@", error.localizedDescription);
    set(table, 1, [second functionHandleWithFunction:negate]);
    expectCalls(@"one added", second, 2, {15, 994, 0, 0});
    expectCalls(@"the first pipeline as before", first, 1, {15, 0, 0, 0});
}

CASE("function.tables-in-draws") {
    if (!device.supportsFunctionPointersFromRender) refused(@"supportsFunctionPointersFromRender is NO");
    id<MTLLibrary> functions = library(@R"metal(
struct Out { float4 position [[position]]; float value [[flat]]; };
[[visible]] float eleven(uint x) { return float(x) + 11; }
[[visible]] float half_of(uint x) { return float(x) / 2; }
[[visible]] float square(uint x) { return float(x * x); }
vertex Out v(uint id [[vertex_id]], visible_function_table<float(uint)> table [[buffer(0)]]) { return {cover(id), table[1](4)}; }
fragment float4 f(Out in [[stage_in]], visible_function_table<float(uint)> table [[buffer(0)]]) {
    uint2 at = uint2(in.position.xy);
    return float4(in.value, table[at.x % 2](at.y), table[1](at.x), 1);
}
)metal");
    id<MTLFunction> eleven = function(functions, @"eleven"), halfOf = function(functions, @"half_of"), square = function(functions, @"square");
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    descriptor.vertexLinkedFunctions = linking(@[eleven, square]);
    descriptor.fragmentLinkedFunctions = linking(@[square, halfOf]);
    id<MTLRenderPipelineState> state = pipeline(descriptor);
    auto tableIn = [&](MTLRenderStages stage, NSArray<id<MTLFunction>> *all) {
        id<MTLVisibleFunctionTable> table = [state newVisibleFunctionTableWithDescriptor:places(all.count) stage:stage];
        require(table, @"no table");
        for (NSUInteger i = 0; i < all.count; i++) set(table, i, [state functionHandleWithFunction:all[i] stage:stage]);
        return table;
    };
    id<MTLVisibleFunctionTable> inVertex = tableIn(MTLRenderStageVertex, @[square, eleven]);
    id<MTLVisibleFunctionTable> inFragment = tableIn(MTLRenderStageFragment, @[square, halfOf]);
    id<MTLTexture> image = target(16, 16);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setVertexVisibleFunctionTable:inVertex atBufferIndex:0];
        [encoder setFragmentVisibleFunctionTable:inFragment atBufferIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(image, @"called by a vertex and a fragment", ^Color(int x, int y) {
        return {15, x % 2 ? float(y) / 2 : float(y * y), float(x) / 2, 1};
    });
}

CASE("function.recursion-through-a-table") {
    id<MTLLibrary> functions = library(@R"metal(
struct Arguments;
struct Arguments { visible_function_table<uint(constant Arguments &, uint)> table; };
[[visible]] uint factorial(constant Arguments &arguments, uint x) { return x < 2 ? 1 : x * arguments.table[0](arguments, x - 1); }
[[visible]] uint alternate(constant Arguments &arguments, uint x) { return x == 0 ? 0 : 1000 - arguments.table[x % 2](arguments, x - 1); }
kernel void run(device uint4 *out [[buffer(0)]], constant Arguments &arguments [[buffer(1)]]) {
    *out = uint4(arguments.table[0](arguments, 6), arguments.table[1](arguments, 1), 0, 0);
}
)metal");
    NSArray<id<MTLFunction>> *callable = @[function(functions, @"factorial"), function(functions, @"alternate")];
    id<MTLComputePipelineState> state = linked(functions, ^(MTLComputePipelineDescriptor *descriptor) {
        descriptor.linkedFunctions = linking(callable);
        descriptor.maxCallStackDepth = 6;
    });
    id<MTLVisibleFunctionTable> table = tableOf(callable, state);
    id<MTLBuffer> arguments = buffer(std::vector<uint64_t>{table.gpuResourceID._impl});
    expectRun(@"six calls deep", state, {720, 1000, 0, 0}, ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setBuffer:arguments offset:0 atIndex:1];
        [encoder useResource:table usage:MTLResourceUsageRead];
    });
}

CASE("function.groups") {
    id<MTLLibrary> functions = library(@R"metal(
[[visible]] uint triple(uint x) { return x * 3; }
[[visible]] uint negate(uint x) { return 1000 - x; }
kernel void run(device uint4 *out [[buffer(0)]], visible_function_table<uint(uint)> table [[buffer(1)]]) {
    [[function_groups("first")]] uint one = table[0](5);
    [[function_groups("first", "second")]] uint other = table[1](5);
    *out = uint4(one, other, 0, 0);
}
)metal");
    NSArray<id<MTLFunction>> *callable = @[function(functions, @"triple"), function(functions, @"negate")];
    id<MTLComputePipelineState> state = linked(functions, ^(MTLComputePipelineDescriptor *descriptor) {
        descriptor.linkedFunctions = linking(callable);
        descriptor.linkedFunctions.groups = @{@"first": @[callable[0]], @"second": @[callable[1]]};
    });
    id<MTLVisibleFunctionTable> table = tableOf(callable, state);
    expectRun(@"each from its group", state, {15, 995, 0, 0},
              ^(id<MTLComputeCommandEncoder> encoder) { [encoder setVisibleFunctionTable:table atBufferIndex:1]; });
}

CASE("function.intersection-tables-bring-buffers") {
    // What a table of intersection functions gives them along, read without a ray.
    id<MTLLibrary> functions = library(@R"metal(
[[visible]] uint triple(uint x) { return x * 3; }
kernel void run(device uint4 *out [[buffer(0)]], raytracing::intersection_function_table<raytracing::triangle_data> table [[buffer(1)]]) {
    device uint *numbers = table.get_buffer<device uint *>(3);
    *out = uint4(table.size(), numbers[0], table.get_visible_function_table<uint(uint)>(30)[0](numbers[1]), 0);
    numbers[1] = 5;
}
)metal");
    if (!device.supportsRaytracing) refused(@"supportsRaytracing is NO");
    NSArray<id<MTLFunction>> *callable = @[function(functions, @"triple")];
    id<MTLComputePipelineState> state = linked(functions, ^(MTLComputePipelineDescriptor *descriptor) { descriptor.linkedFunctions = linking(callable); });
    MTLIntersectionFunctionTableDescriptor *descriptor = [MTLIntersectionFunctionTableDescriptor intersectionFunctionTableDescriptor];
    descriptor.functionCount = 7;
    id<MTLIntersectionFunctionTable> table = [state newIntersectionFunctionTableWithDescriptor:descriptor];
    require(table, @"no table");
    id<MTLBuffer> numbers = buffer(std::vector<uint32_t>{1, 2, 3, 4});
    [table setBuffer:numbers offset:8 atIndex:3];
    [table setVisibleFunctionTable:tableOf(callable, state) atBufferIndex:30];
    expectRun(@"a buffer and a table", state, {7, 3, 12, 0},
              ^(id<MTLComputeCommandEncoder> encoder) { [encoder setIntersectionFunctionTable:table atBufferIndex:1]; });
    expect(contents<uint32_t>(numbers)[3] == 5, @"what is written to the table's buffer is %u, not 5", contents<uint32_t>(numbers)[3]);
}
