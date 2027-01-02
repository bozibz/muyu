// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "LinkedFunctions.h"
#import "FunctionTables.h"

namespace {

MTLLinkedFunctions *_Nullable linkedFromSource(MTLLinkedFunctions *_Nullable linked) {
    linked = linkMore(linked, linked.binaryFunctions);
    linked.binaryFunctions = nil;
    return linked;
}

id<MTLFunctionHandle> _Nullable handleOf(NSString *name, MTLLinkedFunctions *linked, uint64_t origin, AdrenoDevice *device) {
    for (id<MTLFunction> one in linked.functions)
        if ([one.name isEqualToString:name]) return [[AdrenoFunctionHandle alloc] initWithFunction:one origin:origin device:device];
    return nil;
}

}  // namespace

MTLLinkedFunctions *linkMore(MTLLinkedFunctions *linked, NSArray<id<MTLFunction>> *binary) {
    if (!binary.count) return linked;
    NSMutableArray<id<MTLFunction>> *functions = [NSMutableArray arrayWithArray:linked.functions ?: @[]];
    for (id<MTLFunction> one in binary)
        if (![functions containsObject:one]) [functions addObject:one];
    linked = [linked copy] ?: [MTLLinkedFunctions linkedFunctions];
    linked.functions = functions;
    return linked;
}

template <class Descriptor> static Descriptor *kernelLinkedFromSource(Descriptor *descriptor) {
    MTLLinkedFunctions *linked = descriptor.linkedFunctions;
    if (!linked.binaryFunctions.count) return descriptor;
    descriptor = [descriptor copy];
    descriptor.linkedFunctions = linkedFromSource(linked);
    return descriptor;
}
MTLComputePipelineDescriptor *linkedFromSource(MTLComputePipelineDescriptor *descriptor) { return kernelLinkedFromSource(descriptor); }
MTLTileRenderPipelineDescriptor *linkedFromSource(MTLTileRenderPipelineDescriptor *descriptor) { return kernelLinkedFromSource(descriptor); }
MTLRenderPipelineDescriptor *linkedFromSource(MTLRenderPipelineDescriptor *descriptor) {
    MTLLinkedFunctions *vertex = descriptor.vertexLinkedFunctions, *fragment = descriptor.fragmentLinkedFunctions;
    if (!vertex.binaryFunctions.count && !fragment.binaryFunctions.count) return descriptor;
    descriptor = [descriptor copy];
    descriptor.vertexLinkedFunctions = linkedFromSource(vertex);
    descriptor.fragmentLinkedFunctions = linkedFromSource(fragment);
    return descriptor;
}

NSData *dynamicLibraries(id<MTLFunction> function, MTLLinkedFunctions *linked, NSArray<id<MTLDynamicLibrary>> *preloaded) {
    NSMutableOrderedSet<id<MTLDynamicLibrary>> *all = [NSMutableOrderedSet orderedSet];
    const auto add = [&](id<MTLFunction> one) {
        NSError *error = nil;
        _MTLDevice *device = (_MTLDevice *)one.device;
        NSArray<id<MTLDynamicLibrary>> *libraries = [device loadDynamicLibrariesForFunction:one insertLibraries:preloaded options:0 error:&error];
        if (error) logRefusal(error.localizedDescription);                                    // and the compiler names what it misses
        if (libraries) [all addObjectsFromArray:libraries];
    };
    if (function) add(function);
    for (id<MTLFunction> one in linked.functions) add(one);
    for (id<MTLFunction> one in linked.privateFunctions) add(one);
    if (!all.count) return nil;
    NSMutableData *files = [NSMutableData data];
    for (_MTLDynamicLibrary *library in all) {
        NSData *file = (NSData *)library.airData;
        const uint32_t size = uint32_t(file.length);
        [files appendBytes:&size length:sizeof size];
        [files appendData:file];
    }
    return files;
}

uint64_t newOrigin() {
    static std::atomic<uint64_t> last = 1;
    return last += 2;
}

@implementation AdrenoBinaryFunction

- (instancetype)initWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor function:(id<MTLFunction>)function {
    if ((self = [super initWithFunctionDescriptor:descriptor])) _function = function;
    return self;
}
- (NSString *)name { return _function.name; }
- (MTLFunctionType)functionType { return _function.functionType; }

@end

NSArray<id<MTLFunction>> *sourcesOf(NSArray<id<MTL4BinaryFunction>> *functions) {
    NSMutableArray<id<MTLFunction>> *sources = [NSMutableArray arrayWithCapacity:functions.count];
    for (id<MTL4BinaryFunction> one in functions) [sources addObject:((AdrenoBinaryFunction *)one)->_function];
    return sources;
}

@implementation AdrenoComputePipeline (LinkedFunctions)

- (id<MTLFunctionHandle>)functionHandleWithName:(NSString *)name { return handleOf(name, _descriptor.linkedFunctions, _origin, _device); }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function { return [self functionHandleWithName:function.name]; }
- (id<MTLFunctionHandle>)functionHandleWithBinaryFunction:(id<MTL4BinaryFunction>)function {
    return [self functionHandleWithFunction:((AdrenoBinaryFunction *)function)->_function];
}

- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor {
    return [[AdrenoFunctionTable alloc] initWithDevice:_device count:descriptor.functionCount origin:_origin];
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor {
    return [[AdrenoFunctionTable alloc] initWithDevice:_device count:descriptor.functionCount origin:_origin];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error {
    MTLComputePipelineDescriptor *descriptor = [_descriptor copy];
    descriptor.linkedFunctions = linkMore(descriptor.linkedFunctions, functions);
    AdrenoComputePipeline *made = (id)[_device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
    if (made) made->_origin = _origin;
    return made;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithBinaryFunctions:(NSArray<id<MTL4BinaryFunction>> *)functions error:(NSError **)error {
    return [self newComputePipelineStateWithAdditionalBinaryFunctions:sourcesOf(functions) error:error];
}

@end

@implementation AdrenoRenderPipeline (LinkedFunctions)

- (uint64_t)originOf:(MTLRenderStages)stage __attribute__((objc_direct)) { return _origin + (stage == MTLRenderStageFragment); }

- (id<MTLFunctionHandle>)functionHandleWithName:(NSString *)name stage:(MTLRenderStages)stage {
    MTLLinkedFunctions *linked = stage == MTLRenderStageTile     ? _tileDescriptor.linkedFunctions
                                 : stage == MTLRenderStageVertex ? _descriptor.vertexLinkedFunctions
                                                                 : _descriptor.fragmentLinkedFunctions;
    return handleOf(name, linked, [self originOf:stage], _device);
}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage {
    return [self functionHandleWithName:function.name stage:stage];
}
- (id<MTLFunctionHandle>)functionHandleWithBinaryFunction:(id<MTL4BinaryFunction>)function stage:(MTLRenderStages)stage {
    return [self functionHandleWithFunction:((AdrenoBinaryFunction *)function)->_function stage:stage];
}

- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage {
    return [[AdrenoFunctionTable alloc] initWithDevice:_device count:descriptor.functionCount origin:[self originOf:stage]];
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor
                                                                         stage:(MTLRenderStages)stage {
    return [[AdrenoFunctionTable alloc] initWithDevice:_device count:descriptor.functionCount origin:[self originOf:stage]];
}

- (id<MTLRenderPipelineState>)pipelineWithVertex:(NSArray<id<MTLFunction>> *)vertex
                                        fragment:(NSArray<id<MTLFunction>> *)fragment
                                            tile:(NSArray<id<MTLFunction>> *)tile
                                           error:(NSError **)error __attribute__((objc_direct)) {
    AdrenoRenderPipeline *made;
    if (_tileDescriptor) {
        MTLTileRenderPipelineDescriptor *descriptor = [_tileDescriptor copy];
        descriptor.linkedFunctions = linkMore(descriptor.linkedFunctions, tile);
        made = (id)[_device newRenderPipelineStateWithTileDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
    } else {
        MTLRenderPipelineDescriptor *descriptor = [_descriptor copy];
        descriptor.vertexLinkedFunctions = linkMore(descriptor.vertexLinkedFunctions, vertex);
        descriptor.fragmentLinkedFunctions = linkMore(descriptor.fragmentLinkedFunctions, fragment);
        made = (id)[_device newRenderPipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
    }
    if (made) made->_origin = _origin;
    return made;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)functions
                                                                            error:(NSError **)error {
    return [self pipelineWithVertex:functions.vertexAdditionalBinaryFunctions
                           fragment:functions.fragmentAdditionalBinaryFunctions
                               tile:functions.tileAdditionalBinaryFunctions
                              error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithBinaryFunctions:(MTL4RenderPipelineBinaryFunctionsDescriptor *)functions
                                                                  error:(NSError **)error {
    return [self pipelineWithVertex:sourcesOf(functions.vertexAdditionalBinaryFunctions)
                           fragment:sourcesOf(functions.fragmentAdditionalBinaryFunctions)
                               tile:sourcesOf(functions.tileAdditionalBinaryFunctions)
                              error:error];
}

@end

@implementation AdrenoDevice (LinkedFunctions)

// Metal has a binary function compiled here, and asks for nothing but the error.
- (void)compileVisibleFunction:(id<MTLFunction>)function withDescriptor:(MTLFunctionDescriptor *)descriptor error:(NSError **)error {}
- (void)compileVisibleFunction:(id<MTLFunction>)function
                withDescriptor:(MTLFunctionDescriptor *)descriptor
      destinationBinaryArchive:(id<MTLBinaryArchive>)archive
                         error:(NSError **)error {}
- (void)compileVisibleFunction:(id<MTLFunction>)function
                withDescriptor:(MTLFunctionDescriptor *)descriptor
             completionHandler:(void (^)(NSError *_Nullable))handler {
    handler(nil);
}

- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function {
    if (!(function.options & MTLFunctionOptionPipelineIndependent)) return nil;
    return [[AdrenoFunctionHandle alloc] initWithFunction:function origin:0 device:self];
}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function resourceIndex:(NSUInteger)index {
    return [self functionHandleWithFunction:function];
}
- (id<MTLFunctionHandle>)functionHandleWithBinaryFunction:(id<MTL4BinaryFunction>)function {
    return [self functionHandleWithFunction:((AdrenoBinaryFunction *)function)->_function];
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor {
    return [[AdrenoFunctionTable alloc] initWithDevice:self count:descriptor.functionCount origin:0];
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor {
    return [[AdrenoFunctionTable alloc] initWithDevice:self count:descriptor.functionCount origin:0];
}

@end
