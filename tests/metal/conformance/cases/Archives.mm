// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compiled pipelines in files, and what is made of them where compiling is forbidden.
#import "../Metal4.h"

namespace {

NSURL *newFile() { return [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString]]; }

id<MTLBinaryArchive> archive(NSURL *file) {
    MTLBinaryArchiveDescriptor *descriptor = [MTLBinaryArchiveDescriptor new];
    descriptor.url = file;
    NSError *error;
    id<MTLBinaryArchive> made = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
    require(made, @"no archive: %@", error.localizedDescription);
    return made;
}
NSURL *written(id<MTLBinaryArchive> archive) {
    NSURL *file = newFile();
    NSError *error;
    require([archive serializeToURL:file error:&error], @"nothing is written: %@", error.localizedDescription);
    return file;
}

id<MTLRenderPipelineState> only(id<MTLBinaryArchive> archive, MTLRenderPipelineDescriptor *descriptor, NSError **error) {
    descriptor = [descriptor copy];
    descriptor.binaryArchives = @[archive];
    return [device newRenderPipelineStateWithDescriptor:descriptor options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:error];
}

NSString *const pictures = @R"metal(
constant float4 tint [[function_constant(0)]];
vertex float4 v(uint id [[vertex_id]]) { return cover(id, 0.5); }
fragment float4 f(constant float4 &added [[buffer(0)]]) { return tint + added; }
)metal";
MTLFunctionConstantValues *tint(Color color) {
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    [values setConstantValue:color.data() type:MTLDataTypeFloat4 atIndex:0];
    return values;
}

}  // namespace

CASE("archives.render") {
    // Two pipelines, the second added to a file that has the first, and one that nobody added. Metal keeps what it compiles in a cache of its
    // own: an archive gets the same whether the cache has nothing of a pipeline, all of it, or its functions in a pipeline of another kind.
    id<MTLLibrary> functions = library(pictures);
    const auto describe = [&](Color color) {
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
        descriptor.fragmentFunction = function(functions, @"f", tint(color));
        return descriptor;
    };
    const Color added = {0.5, 0.25, 0, 0};
    for (NSString *known in @[@"nothing", @"the pipeline", @"the function"]) {
        const float fresh = arc4random_uniform(1 << 20);                        // which no cache has seen
        const Color colors[] = {{fresh, 2, 3, 4}, {fresh, 6, 7, 8}, {fresh, 10, 11, 12}};
        for (const Color &color : colors) {
            MTLRenderPipelineDescriptor *before = describe(color);
            if ([known isEqual:@"the function"]) before.rasterSampleCount = 4;
            if (![known isEqual:@"nothing"]) pipeline(before);
        }
        NSError *error;
        id<MTLBinaryArchive> all = archive(nil);
        for (int i = 0; i < 2; i++) {
            require([all addRenderPipelineFunctionsWithDescriptor:describe(colors[i]) error:&error], @"%@ is known: pipeline %d is not added: %@",
                    known, i, error.localizedDescription);
            NSURL *file = written(all);
            all = archive(file);
            id<MTLBinaryArchive> searched = archive(file);                      // a search changes what an archive has loaded
            for (int k = 0; k <= i; k++)
                require(only(searched, describe(colors[k]), &error), @"%@ is known: pipeline %d is not in file %d: %@", known, k, i,
                        error.localizedDescription);
            [NSFileManager.defaultManager removeItemAtURL:file error:nil];
        }
        for (int i = 0; i < 2; i++) {
            id<MTLRenderPipelineState> state = only(all, describe(colors[i]), &error);
            id<MTLTexture> image = target(8, 8);
            render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
                [encoder setRenderPipelineState:state];
                [encoder setFragmentBytes:&added length:sizeof added atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            });
            const Color expected = {colors[i][0] + 0.5f, colors[i][1] + 0.25f, colors[i][2], colors[i][3]};
            expectPixels(image, @"from the archive", ^Color(int, int) { return expected; });
        }
        error = nil;
        expect(!only(all, describe(colors[2]), &error) && error, @"%@ is known: a pipeline that nobody added is in the archive", known);
    }
}

CASE("archives.metal4") {
    // What a compiler kept in a data set comes back from the file, and only that.
    Metal4 &the = metal4();
    MTL4PipelineDataSetSerializerDescriptor *binaries = [MTL4PipelineDataSetSerializerDescriptor new];
    binaries.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
    id<MTL4PipelineDataSetSerializer> kept = [device newPipelineDataSetSerializerWithDescriptor:binaries];
    require(kept, @"no serializer");
    MTL4CompilerDescriptor *keeping = [MTL4CompilerDescriptor new];
    keeping.pipelineDataSetSerializer = kept;
    NSError *error;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:keeping error:&error];
    require(compiler && compiler.pipelineDataSetSerializer == kept, @"no compiler with that serializer: %@", error);

    id<MTLLibrary> functions = library([pictures stringByAppendingString:@R"metal(
constant uint base [[function_constant(1)]];
kernel void run(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = base + i; }
)metal"]);
    const auto numbers = [&](uint32_t base) {
        MTL4SpecializedFunctionDescriptor *function = [MTL4SpecializedFunctionDescriptor new];
        function.functionDescriptor = named(functions, @"run");
        function.constantValues = [MTLFunctionConstantValues new];
        [function.constantValues setConstantValue:&base type:MTLDataTypeUInt atIndex:1];
        MTL4ComputePipelineDescriptor *descriptor = [MTL4ComputePipelineDescriptor new];
        descriptor.computeFunctionDescriptor = function;
        return descriptor;
    };
    MTL4SpecializedFunctionDescriptor *painting = [MTL4SpecializedFunctionDescriptor new];
    painting.functionDescriptor = named(functions, @"f");
    painting.constantValues = tint({1, 2, 3, 4});
    MTL4RenderPipelineDescriptor *picture = render4(functions);
    picture.fragmentFunctionDescriptor = painting;
    require([compiler newComputePipelineStateWithDescriptor:numbers(100) compilerTaskOptions:nil error:&error], @"no compute pipeline: %@", error);
    require([compiler newRenderPipelineStateWithDescriptor:picture compilerTaskOptions:nil error:&error], @"no render pipeline: %@", error);

    NSURL *file = newFile();
    require([kept serializeAsArchiveAndFlushToURL:file error:&error], @"nothing is written: %@", error.localizedDescription);
    id<MTL4Archive> archive = [device newArchiveWithURL:file error:&error];
    [NSFileManager.defaultManager removeItemAtURL:file error:nil];
    require(archive, @"the file cannot be read back: %@", error.localizedDescription);
    require([archive newRenderPipelineStateWithDescriptor:picture error:&error], @"the render pipeline is not in the archive: %@", error.localizedDescription);
    id<MTLComputePipelineState> found = [archive newComputePipelineStateWithDescriptor:numbers(100) error:&error];
    require(found, @"the compute pipeline is not in the archive: %@", error.localizedDescription);
    error = nil;
    expect(![archive newComputePipelineStateWithDescriptor:numbers(200) error:&error] && error, @"a pipeline that nobody kept is in the archive");

    // A compiler that is told to look there compiles what is not.
    MTL4CompilerTaskOptions *looking = [MTL4CompilerTaskOptions new];
    looking.lookupArchives = @[archive];
    for (const uint32_t base : {100u, 200u}) {
        id<MTLComputePipelineState> state = [the.compiler newComputePipelineStateWithDescriptor:numbers(base) compilerTaskOptions:looking error:&error];
        require(state, @"no pipeline of %u: %@", base, error);
        id<MTLBuffer> out = used(buffer(16));
        for (id<MTLComputePipelineState> each in base == 100 ? @[found, state] : @[state]) {
            memset(out.contents, 0, 16);
            run(^(id<MTL4CommandBuffer> commands) {
                id<MTL4ArgumentTable> arguments = table(1);
                [arguments setAddress:out.gpuAddress atIndex:0];
                id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
                [encoder setComputePipelineState:each];
                [encoder setArgumentTable:arguments];
                [encoder dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
                [encoder endEncoding];
            });
            for (uint32_t i = 0; i < 4; i++) expect(contents<uint32_t>(out)[i] == base + i, @"word %u of %u is %u", i, base, contents<uint32_t>(out)[i]);
        }
    }
    error = nil;
    expect(![device newArchiveWithURL:newFile() error:&error] && error, @"a file that does not exist is an archive");
}

CASE("archives.script") {
    // The descriptors as JSON, which Apple's tools compile offline.
    if (![device supportsFamily:MTLGPUFamilyMetal4]) refused(@"it is not of the family Metal4");
    MTL4PipelineDataSetSerializerDescriptor *descriptors = [MTL4PipelineDataSetSerializerDescriptor new];
    descriptors.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureDescriptors;
    MTL4CompilerDescriptor *keeping = [MTL4CompilerDescriptor new];
    keeping.pipelineDataSetSerializer = [device newPipelineDataSetSerializerWithDescriptor:descriptors];
    NSError *error;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:keeping error:&error];
    require(compiler && keeping.pipelineDataSetSerializer, @"no serializer, or no compiler with it: %@", error);
    MTL4ComputePipelineDescriptor *descriptor = [MTL4ComputePipelineDescriptor new];
    descriptor.computeFunctionDescriptor = named(library(@R"metal(
kernel void very_much_wanted(device uint *out [[buffer(0)]]) { *out = 1; }
)metal"), @"very_much_wanted");
    require([compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error], @"no pipeline: %@", error);
    NSData *script = [keeping.pipelineDataSetSerializer serializeAsPipelinesScriptWithError:&error];
    require(script, @"no script: %@", error.localizedDescription);
    expect([NSJSONSerialization JSONObjectWithData:script options:0 error:&error], @"the script is no JSON: %@", error.localizedDescription);
    NSString *text = [[NSString alloc] initWithData:script encoding:NSUTF8StringEncoding];
    expect([text containsString:@"very_much_wanted"], @"the script does not have the kernel: %@", text);
}
