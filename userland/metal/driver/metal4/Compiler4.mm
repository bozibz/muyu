// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Archive4.h"
#import "Compiler4.h"
#import "../LinkedFunctions.h"

#include <algorithm>

namespace {

id _Nullable fail(NSError **error, NSString *text) {
    if (error) *error = driverError(text);
    return nil;
}

// ---- functions

id<MTLFunction> stitchedFunction(MTL4StitchedFunctionDescriptor *descriptor, id<MTLDevice> device, NSError **error);

// Specialized with CONSTANTS and called NAME then, unless they are null.
id<MTLFunction> functionOf(MTL4FunctionDescriptor *descriptor, MTLFunctionConstantValues *constants, NSString *name, MTLFunctionOptions options,
                           id<MTLDevice> device, NSError **error) {
    if ([descriptor isKindOfClass:MTL4SpecializedFunctionDescriptor.class]) {
        auto *one = (MTL4SpecializedFunctionDescriptor *)descriptor;
        return functionOf(one.functionDescriptor, one.constantValues, one.specializedName ?: name, options, device, error);
    }
    if ([descriptor isKindOfClass:MTL4StitchedFunctionDescriptor.class] && !constants)
        return stitchedFunction((MTL4StitchedFunctionDescriptor *)descriptor, device, error);
    if (![descriptor isKindOfClass:MTL4LibraryFunctionDescriptor.class]) return fail(error, @"a function descriptor of an unknown kind");
    auto *one = (MTL4LibraryFunctionDescriptor *)descriptor;
    MTLFunctionDescriptor *wanted = [MTLFunctionDescriptor functionDescriptor];
    wanted.name = one.name;
    wanted.constantValues = constants;
    wanted.specializedName = name;
    wanted.options = options;
    id<MTLFunction> function = [one.library newFunctionWithDescriptor:wanted error:error];
    if (!function && error && !*error) fail(error, [NSString stringWithFormat:@"the library has no function %@", one.name]);
    return function;
}

NSArray<id<MTLFunction>> *functionsOf(NSArray<MTL4FunctionDescriptor *> *descriptors, id<MTLDevice> device, NSError **error) {
    NSMutableArray<id<MTLFunction>> *functions = [NSMutableArray array];
    for (MTL4FunctionDescriptor *one in descriptors) {
        id<MTLFunction> function = functionOf(one, nil, nil, MTLFunctionOptionNone, device, error);
        if (!function) return nil;
        [functions addObject:function];
    }
    return functions;
}

id<MTLFunction> stitchedFunction(MTL4StitchedFunctionDescriptor *descriptor, id<MTLDevice> device, NSError **error) {
    MTLStitchedLibraryDescriptor *wanted = [MTLStitchedLibraryDescriptor new];
    wanted.functions = functionsOf(descriptor.functionDescriptors, device, error);
    if (!wanted.functions) return nil;
    wanted.functionGraphs = @[descriptor.functionGraph];
    return [[device newLibraryWithStitchedDescriptor:wanted error:error] newFunctionWithName:descriptor.functionGraph.functionName];
}

// Null, without an error, for a function that calls no others.
MTLLinkedFunctions *linkedFunctions(MTL4StaticLinkingDescriptor *descriptor, MTL4PipelineStageDynamicLinkingDescriptor *linking,
                                    id<MTLDevice> device, NSError **error) {
    NSArray<id<MTLFunction>> *binary = sourcesOf(linking.binaryLinkedFunctions);
    if (!descriptor.functionDescriptors.count && !descriptor.privateFunctionDescriptors.count) return linkMore(nil, binary);
    MTLLinkedFunctions *linked = [MTLLinkedFunctions linkedFunctions];
    if (!(linked.functions = functionsOf(descriptor.functionDescriptors, device, error))) return nil;
    if (!(linked.privateFunctions = functionsOf(descriptor.privateFunctionDescriptors, device, error))) return nil;
    NSMutableDictionary<NSString *, NSArray<id<MTLFunction>> *> *groups = [NSMutableDictionary dictionary];
    for (NSString *name in descriptor.groups)
        if (!(groups[name] = functionsOf(descriptor.groups[name], device, error))) return nil;
    linked.groups = groups;
    return linkMore(linked, binary);
}

// One function of a pipeline, and what is linked to it.
struct Stage {
    id<MTLFunction> function = nil;
    MTLLinkedFunctions *linked = nil;
    NSArray<id<MTLDynamicLibrary>> *libraries = @[];
    NSUInteger callStackDepth = 1;
};
// Does nothing once there is a PROBLEM.
Stage stageOf(MTL4FunctionDescriptor *descriptor, MTL4StaticLinkingDescriptor *linked, MTL4PipelineStageDynamicLinkingDescriptor *linking,
              id<MTLDevice> device, NSError **problem) {
    Stage stage;
    if (!*problem) stage.function = functionOf(descriptor, nil, nil, MTLFunctionOptionNone, device, problem);
    if (!*problem) stage.linked = linkedFunctions(linked, linking, device, problem);
    stage.libraries = linking.preloadedLibraries ?: @[];
    stage.callStackDepth = std::max<NSUInteger>(linking.maxCallStackDepth, 1);
    return stage;
}

// ---- pipelines

MTLPipelineOption reflectionOf(MTL4PipelineOptions *options) {
    static_assert(MTLPipelineOptionBindingInfo == int(MTL4ShaderReflectionBindingInfo) &&
                  MTLPipelineOptionBufferTypeInfo == int(MTL4ShaderReflectionBufferTypeInfo));
    return MTLPipelineOption(options.shaderReflection);
}

bool isUnspecialized(MTL4RenderPipelineColorAttachmentDescriptor *one) {
    return one.pixelFormat == MTLPixelFormatUnspecialized || one.blendingState == MTL4BlendStateUnspecialized ||
           one.writeMask == MTLColorWriteMaskUnspecialized || one.rgbBlendOperation == MTLBlendOperationUnspecialized ||
           one.alphaBlendOperation == MTLBlendOperationUnspecialized || one.sourceRGBBlendFactor == MTLBlendFactorUnspecialized ||
           one.destinationRGBBlendFactor == MTLBlendFactorUnspecialized || one.sourceAlphaBlendFactor == MTLBlendFactorUnspecialized ||
           one.destinationAlphaBlendFactor == MTLBlendFactorUnspecialized;
}
template <class Descriptor> bool isUnspecialized(Descriptor *descriptor) {
    for (unsigned i = 0; i < 8; i++)
        if (isUnspecialized(descriptor.colorAttachments[i])) return true;
    return false;
}

// What `one` leaves open is as in `other`. With the state of blending so are the factors and operations nobody set: Apple's own example leaves
// open only the state.
void settle(MTL4RenderPipelineColorAttachmentDescriptor *one, MTL4RenderPipelineColorAttachmentDescriptor *other) {
    const bool blending = one.blendingState == MTL4BlendStateUnspecialized;
    const auto factor = [=](MTLBlendFactor own, MTLBlendFactor initial, MTLBlendFactor others) {
        return own == MTLBlendFactorUnspecialized || (blending && own == initial) ? others : own;
    };
    const auto operation = [=](MTLBlendOperation own, MTLBlendOperation others) {
        return own == MTLBlendOperationUnspecialized || (blending && own == MTLBlendOperationAdd) ? others : own;
    };
    if (one.pixelFormat == MTLPixelFormatUnspecialized) one.pixelFormat = other.pixelFormat;
    if (one.writeMask == MTLColorWriteMaskUnspecialized) one.writeMask = other.writeMask;
    if (blending) one.blendingState = other.blendingState;
    one.sourceRGBBlendFactor = factor(one.sourceRGBBlendFactor, MTLBlendFactorOne, other.sourceRGBBlendFactor);
    one.destinationRGBBlendFactor = factor(one.destinationRGBBlendFactor, MTLBlendFactorZero, other.destinationRGBBlendFactor);
    one.rgbBlendOperation = operation(one.rgbBlendOperation, other.rgbBlendOperation);
    one.sourceAlphaBlendFactor = factor(one.sourceAlphaBlendFactor, MTLBlendFactorOne, other.sourceAlphaBlendFactor);
    one.destinationAlphaBlendFactor = factor(one.destinationAlphaBlendFactor, MTLBlendFactorZero, other.destinationAlphaBlendFactor);
    one.alphaBlendOperation = operation(one.alphaBlendOperation, other.alphaBlendOperation);
}

void describeAttachment(MTL4RenderPipelineColorAttachmentDescriptor *from, MTLRenderPipelineColorAttachmentDescriptor *to) {
    to.pixelFormat = from.pixelFormat;
    to.writeMask = from.writeMask;
    to.blendingEnabled = from.blendingState == MTL4BlendStateEnabled;
    to.sourceRGBBlendFactor = from.sourceRGBBlendFactor;
    to.destinationRGBBlendFactor = from.destinationRGBBlendFactor;
    to.rgbBlendOperation = from.rgbBlendOperation;
    to.sourceAlphaBlendFactor = from.sourceAlphaBlendFactor;
    to.destinationAlphaBlendFactor = from.destinationAlphaBlendFactor;
    to.alphaBlendOperation = from.alphaBlendOperation;
}

template <class Descriptor> Descriptor *settled(Descriptor *open, Descriptor *_Nullable with) {
    Descriptor *whole = [open copy];
    MTL4RenderPipelineColorAttachmentDescriptor *defaults = [MTL4RenderPipelineColorAttachmentDescriptor new];
    for (unsigned i = 0; i < 8; i++) {
        if (with) settle(whole.colorAttachments[i], with.colorAttachments[i]);
        settle(whole.colorAttachments[i], defaults);
    }
    return whole;
}

}  // namespace

@implementation AdrenoCompiler4 {
    AdrenoDevice *__unsafe_unretained _device;
    dispatch_queue_t _tasks;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTL4CompilerDescriptor *)descriptor {
    if (!(self = [super initWithDevice:device descriptor:descriptor])) return nil;
    _device = device;
    dispatch_queue_attr_t concurrent = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0);
    _tasks = dispatch_queue_create("Metal compiler tasks", concurrent);
    return self;
}
- (void)cancel {}

- (id<MTL4CompilerTask>)start:(void (^)(void))compile {
    _MTL4DispatchBlockCompilerTask *task = [[_MTL4DispatchBlockCompilerTask alloc] initWithCompiler:self];
    __weak _MTL4DispatchBlockCompilerTask *running = task;              // which has the block
    dispatch_block_t block = dispatch_block_create(dispatch_block_flags_t(0), ^{
        [running setStatus:MTL4CompilerTaskStatusCompiling];
        compile();
        [running setStatus:MTL4CompilerTaskStatusFinished];
        [running setHasNoPendingCompletionHandlers];
    });
    [task setStatus:MTL4CompilerTaskStatusScheduled];
    [task setBlock:block];
    dispatch_async(_tasks, block);
    return task;
}

// ---- archives

- (nullable NSArray<id<MTLBinaryArchive>> *)archivesOf:(MTL4CompilerTaskOptions *)options __attribute__((objc_direct)) {
    if (_only) return @[_only];
    if (!options.lookupArchives.count) return nil;
    NSMutableArray<id<MTLBinaryArchive>> *archives = [NSMutableArray array];
    for (AdrenoArchive4 *one in options.lookupArchives) [archives addObject:one->_binaries];
    return archives;
}
- (MTLPipelineOption)optionsOf:(MTL4PipelineDescriptor *)descriptor __attribute__((objc_direct)) {
    return reflectionOf(descriptor.options) | (_only ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone);
}
// What was compiled goes into the data set that the client gave this compiler. ADD puts its binaries into an archive.
- (void)record:(MTL4PipelineDescriptor *)descriptor add:(BOOL (^)(id<MTLBinaryArchive>, NSError **))add __attribute__((objc_direct)) {
    auto *set = (id<MTL4PipelineDataSetSerializerSPI>)self.pipelineDataSetSerializer;
    if (!set) return;
    [set addPipelineWithDescriptor:descriptor];
    NSError *error = nil;
    if (set.destinationBinaryArchive && !add(set.destinationBinaryArchive, &error))
        logRefusal([NSString stringWithFormat:@"a pipeline in an archive (%@)", error.localizedDescription]);
}

// ---- render pipelines

static id<MTLRenderPipelineState> make(AdrenoDevice *device, MTLRenderPipelineDescriptor *descriptor, MTLPipelineOption options,
                                       MTLRenderPipelineReflection **reflection, NSError **error) {
    return [device newRenderPipelineStateWithDescriptor:descriptor options:options reflection:reflection error:error];
}
static id<MTLRenderPipelineState> make(AdrenoDevice *device, MTLMeshRenderPipelineDescriptor *descriptor, MTLPipelineOption options,
                                       MTLRenderPipelineReflection **reflection, NSError **error) {
    return [device newRenderPipelineStateWithMeshDescriptor:descriptor options:options reflection:reflection error:error];
}
static BOOL add(id<MTLBinaryArchive> archive, MTLRenderPipelineDescriptor *descriptor, NSError **error) {
    return [archive addRenderPipelineFunctionsWithDescriptor:descriptor error:error];
}
static BOOL add(id<MTLBinaryArchive> archive, MTLMeshRenderPipelineDescriptor *descriptor, NSError **error) {
    return [archive addMeshRenderPipelineFunctionsWithDescriptor:descriptor error:error];
}

// Makes the pipeline of TO, which has the functions of GIVEN, after all that both kinds of descriptors call alike.
template <class From, class To>
static id<MTLRenderPipelineState> newPipeline(AdrenoCompiler4 *self, From *given, To *to, MTL4CompilerTaskOptions *task, NSError **error) {
    if (given.label) to.label = given.label;
    to.rasterSampleCount = std::max<NSUInteger>(given.rasterSampleCount, 1);
    to.alphaToCoverageEnabled = given.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
    to.alphaToOneEnabled = given.alphaToOneState == MTL4AlphaToOneStateEnabled;
    to.rasterizationEnabled = given.rasterizationEnabled;
    to.maxVertexAmplificationCount = std::max<NSUInteger>(given.maxVertexAmplificationCount, 1);
    to.supportIndirectCommandBuffers = given.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
    to.shaderValidation = given.options.shaderValidation;
    From *const open = isUnspecialized(given) ? [given copy] : nil, *const from = open ? settled<From>(open, nil) : given;
    for (unsigned i = 0; i < 8; i++) describeAttachment(from.colorAttachments[i], to.colorAttachments[i]);
    // Metal 4 leaves these to the pass, and so does the GPU: only a pipeline that never has any does without its fragment function.
    to.depthAttachmentPixelFormat = to.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    to.binaryArchives = [self archivesOf:task];
    MTLRenderPipelineReflection *reflection = nil;
    AdrenoRenderPipeline *made = (id)make((AdrenoDevice *)self.device, to, [self optionsOf:given], &reflection, error);
    if (!made) return nil;
    [self record:given add:^(id<MTLBinaryArchive> archive, NSError **e) { return add(archive, to, e); }];
    made->_unspecialized = open;
    made->_mapsColors = given.colorAttachmentMappingState == MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
    if (given.options.shaderReflection) made->_reflection = reflection;
    return made;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                           dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)linking
                                                compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                                              error:(NSError **)error {
    if ([descriptor isKindOfClass:MTL4MeshRenderPipelineDescriptor.class])
        return [self newMeshPipeline:(MTL4MeshRenderPipelineDescriptor *)descriptor linking:linking options:options error:error];
    if ([descriptor isKindOfClass:MTL4TileRenderPipelineDescriptor.class])
        return [self newTilePipeline:(MTL4TileRenderPipelineDescriptor *)descriptor linking:linking.tileLinkingDescriptor options:options error:error];
    auto *from = (MTL4RenderPipelineDescriptor *)descriptor;
    NSError *problem = nil;
    const Stage vertex = stageOf(from.vertexFunctionDescriptor, from.vertexStaticLinkingDescriptor, linking.vertexLinkingDescriptor, _device,
                                 &problem);
    Stage fragment;
    if (MTL4FunctionDescriptor *function = from.fragmentFunctionDescriptor)
        fragment = stageOf(function, from.fragmentStaticLinkingDescriptor, linking.fragmentLinkingDescriptor, _device, &problem);
    if (problem) {
        if (error) *error = problem;
        return nil;
    }
    MTLRenderPipelineDescriptor *to = [MTLRenderPipelineDescriptor new];
    to.vertexFunction = vertex.function;
    to.vertexLinkedFunctions = vertex.linked;
    to.vertexPreloadedLibraries = vertex.libraries;
    to.maxVertexCallStackDepth = vertex.callStackDepth;
    to.fragmentFunction = fragment.function;
    to.fragmentLinkedFunctions = fragment.linked;
    to.fragmentPreloadedLibraries = fragment.libraries;
    to.maxFragmentCallStackDepth = fragment.callStackDepth;
    to.vertexDescriptor = from.vertexDescriptor;
    to.inputPrimitiveTopology = from.inputPrimitiveTopology;
    return newPipeline(self, from, to, options, error);
}
- (id<MTLRenderPipelineState>)newMeshPipeline:(MTL4MeshRenderPipelineDescriptor *)from
                                       linking:(MTL4RenderPipelineDynamicLinkingDescriptor *)linking
                                       options:(MTL4CompilerTaskOptions *)options
                                         error:(NSError **)error __attribute__((objc_direct)) {
    NSError *problem = nil;
    Stage object, fragment;
    if (MTL4FunctionDescriptor *function = from.objectFunctionDescriptor)
        object = stageOf(function, from.objectStaticLinkingDescriptor, linking.objectLinkingDescriptor, _device, &problem);
    const Stage mesh = stageOf(from.meshFunctionDescriptor, from.meshStaticLinkingDescriptor, linking.meshLinkingDescriptor, _device, &problem);
    if (MTL4FunctionDescriptor *function = from.fragmentFunctionDescriptor)
        fragment = stageOf(function, from.fragmentStaticLinkingDescriptor, linking.fragmentLinkingDescriptor, _device, &problem);
    if (problem) {
        if (error) *error = problem;
        return nil;
    }
    MTLMeshRenderPipelineDescriptor *to = [MTLMeshRenderPipelineDescriptor new];
    to.objectFunction = object.function;
    to.objectLinkedFunctions = object.linked;
    to.objectPreloadedLibraries = object.libraries;
    to.maxObjectCallStackDepth = object.callStackDepth;
    to.meshFunction = mesh.function;
    to.meshLinkedFunctions = mesh.linked;
    to.meshPreloadedLibraries = mesh.libraries;
    to.maxMeshCallStackDepth = mesh.callStackDepth;
    to.fragmentFunction = fragment.function;
    to.fragmentLinkedFunctions = fragment.linked;
    to.fragmentPreloadedLibraries = fragment.libraries;
    to.maxFragmentCallStackDepth = fragment.callStackDepth;
    to.maxTotalThreadsPerObjectThreadgroup = from.maxTotalThreadsPerObjectThreadgroup;
    to.maxTotalThreadsPerMeshThreadgroup = from.maxTotalThreadsPerMeshThreadgroup;
    to.requiredThreadsPerObjectThreadgroup = from.requiredThreadsPerObjectThreadgroup;
    to.requiredThreadsPerMeshThreadgroup = from.requiredThreadsPerMeshThreadgroup;
    to.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = from.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth;
    to.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = from.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth;
    to.payloadMemoryLength = from.payloadMemoryLength;
    to.maxTotalThreadgroupsPerMeshGrid = from.maxTotalThreadgroupsPerMeshGrid;
    return newPipeline(self, from, to, options, error);
}
- (id<MTLRenderPipelineState>)newTilePipeline:(MTL4TileRenderPipelineDescriptor *)from
                                      linking:(MTL4PipelineStageDynamicLinkingDescriptor *)linking
                                      options:(MTL4CompilerTaskOptions *)options
                                        error:(NSError **)error __attribute__((objc_direct)) {
    NSError *problem = nil;
    const Stage tile = stageOf(from.tileFunctionDescriptor, from.staticLinkingDescriptor, linking, _device, &problem);
    if (problem) {
        if (error) *error = problem;
        return nil;
    }
    MTLTileRenderPipelineDescriptor *to = [MTLTileRenderPipelineDescriptor new];
    if (from.label) to.label = from.label;
    to.tileFunction = tile.function;
    to.linkedFunctions = tile.linked;
    to.preloadedLibraries = tile.libraries;
    to.maxCallStackDepth = tile.callStackDepth;
    to.rasterSampleCount = std::max<NSUInteger>(from.rasterSampleCount, 1);
    for (unsigned i = 0; i < 8; i++) to.colorAttachments[i].pixelFormat = from.colorAttachments[i].pixelFormat;
    to.threadgroupSizeMatchesTileSize = from.threadgroupSizeMatchesTileSize;
    to.maxTotalThreadsPerThreadgroup = from.maxTotalThreadsPerThreadgroup;
    to.requiredThreadsPerThreadgroup = from.requiredThreadsPerThreadgroup;
    to.shaderValidation = from.options.shaderValidation;
    to.binaryArchives = [self archivesOf:options];
    MTLRenderPipelineReflection *reflection = nil;
    AdrenoRenderPipeline *made = (id)[_device newRenderPipelineStateWithTileDescriptor:to options:[self optionsOf:from] reflection:&reflection
                                                                                 error:error];
    if (!made) return nil;
    [self record:from add:^(id<MTLBinaryArchive> archive, NSError **e) { return [archive addTileRenderPipelineFunctionsWithDescriptor:to error:e]; }];
    if (from.options.shaderReflection) made->_reflection = reflection;
    return made;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                                compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                                              error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                                                          pipeline:(id<MTLRenderPipelineState>)pipeline
                                                                             error:(NSError **)error {
    MTL4PipelineDescriptor *open = ((AdrenoRenderPipeline *)pipeline)->_unspecialized;
    if ([open isKindOfClass:MTL4RenderPipelineDescriptor.class] && [descriptor isKindOfClass:MTL4RenderPipelineDescriptor.class])
        open = settled((MTL4RenderPipelineDescriptor *)open, (MTL4RenderPipelineDescriptor *)descriptor);
    else if ([open isKindOfClass:MTL4MeshRenderPipelineDescriptor.class] && [descriptor isKindOfClass:MTL4MeshRenderPipelineDescriptor.class])
        open = settled((MTL4MeshRenderPipelineDescriptor *)open, (MTL4MeshRenderPipelineDescriptor *)descriptor);
    else
        return fail(error, @"the pipeline has nothing to specialize");
    return [self newRenderPipelineStateWithDescriptor:open compilerTaskOptions:nil error:error];
}

- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                         compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options completionHandler:handler];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                    dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)linking
                                         compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    descriptor = [descriptor copy];
    linking = [linking copy];
    return [self start:^{
        NSError *error = nil;
        id<MTLRenderPipelineState> pipeline = [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:linking
                                                                     compilerTaskOptions:options error:&error];
        handler(pipeline, error);
    }];
}
- (id<MTL4CompilerTask>)newRenderPipelineStateBySpecializationWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                                                    pipeline:(id<MTLRenderPipelineState>)pipeline
                                                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    descriptor = [descriptor copy];
    return [self start:^{
        NSError *error = nil;
        id<MTLRenderPipelineState> made = [self newRenderPipelineStateBySpecializationWithDescriptor:descriptor pipeline:pipeline error:&error];
        handler(made, error);
    }];
}

// ---- compute pipelines

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)from
                                            dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)linking
                                                 compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                                               error:(NSError **)error {
    NSError *problem = nil;
    const Stage kernel = stageOf(from.computeFunctionDescriptor, from.staticLinkingDescriptor, linking, _device, &problem);
    if (problem) {
        if (error) *error = problem;
        return nil;
    }
    MTLComputePipelineDescriptor *to = [MTLComputePipelineDescriptor new];
    if (from.label) to.label = from.label;
    to.computeFunction = kernel.function;
    to.linkedFunctions = kernel.linked;
    to.preloadedLibraries = kernel.libraries;
    to.maxCallStackDepth = kernel.callStackDepth;
    to.threadGroupSizeIsMultipleOfThreadExecutionWidth = from.threadGroupSizeIsMultipleOfThreadExecutionWidth;
    to.maxTotalThreadsPerThreadgroup = from.maxTotalThreadsPerThreadgroup;
    to.requiredThreadsPerThreadgroup = from.requiredThreadsPerThreadgroup;
    to.supportIndirectCommandBuffers = from.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
    to.shaderValidation = from.options.shaderValidation;
    to.binaryArchives = [self archivesOf:options];
    MTLComputePipelineReflection *reflection = nil;
    AdrenoComputePipeline *made = (id)[_device newComputePipelineStateWithDescriptor:to options:[self optionsOf:from] reflection:&reflection
                                                                               error:error];
    if (!made) return nil;
    [self record:from add:^(id<MTLBinaryArchive> archive, NSError **e) { return [archive addComputePipelineFunctionsWithDescriptor:to error:e]; }];
    if (from.options.shaderReflection) made->_reflection = reflection;
    return made;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                                                 compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                                               error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options error:error];
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                                          compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil compilerTaskOptions:options completionHandler:handler];
}
- (id<MTL4CompilerTask>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                                     dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)linking
                                          compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    descriptor = [descriptor copy];
    linking = [linking copy];
    return [self start:^{
        NSError *error = nil;
        id<MTLComputePipelineState> pipeline = [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:linking
                                                                      compilerTaskOptions:options error:&error];
        handler(pipeline, error);
    }];
}

// ---- functions and libraries to link

- (id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
                                      compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                                    error:(NSError **)error {
    static_assert(MTL4BinaryFunctionOptionPipelineIndependent << 2 == int(MTLFunctionOptionPipelineIndependent));
    const auto wanted = MTLFunctionOptionCompileToBinary |
                        MTLFunctionOptions((descriptor.options & MTL4BinaryFunctionOptionPipelineIndependent) << 2);
    id<MTLFunction> function = functionOf(descriptor.functionDescriptor, nil, descriptor.name, wanted, _device, error);
    return function ? [[AdrenoBinaryFunction alloc] initWithDescriptor:descriptor function:function] : nil;
}
- (id<MTL4CompilerTask>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
                                    compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                      completionHandler:(MTL4NewBinaryFunctionCompletionHandler)handler {
    descriptor = [descriptor copy];
    return [self start:^{
        NSError *error = nil;
        id<MTL4BinaryFunction> function = [self newBinaryFunctionWithDescriptor:descriptor compilerTaskOptions:options error:&error];
        handler(function, error);
    }];
}
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error {
    return [_device newDynamicLibrary:library error:error];
}
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error { return [_device newDynamicLibraryWithURL:url error:error]; }
- (id<MTL4CompilerTask>)newDynamicLibrary:(id<MTLLibrary>)library completionHandler:(MTLNewDynamicLibraryCompletionHandler)handler {
    return [self start:^{
        NSError *error = nil;
        id<MTLDynamicLibrary> made = [self newDynamicLibrary:library error:&error];
        handler(made, error);
    }];
}
- (id<MTL4CompilerTask>)newDynamicLibraryWithURL:(NSURL *)url completionHandler:(MTLNewDynamicLibraryCompletionHandler)handler {
    return [self start:^{
        NSError *error = nil;
        id<MTLDynamicLibrary> made = [self newDynamicLibraryWithURL:url error:&error];
        handler(made, error);
    }];
}
- (id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
                                             functionType:(MTLFunctionType)type
                                      compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                                    error:(NSError **)error {
    return [self newBinaryFunctionWithDescriptor:descriptor compilerTaskOptions:options error:error];
}
- (id<MTL4CompilerTask>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
                                           functionType:(MTLFunctionType)type
                                    compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                      completionHandler:(MTL4NewBinaryFunctionCompletionHandler)handler {
    return [self newBinaryFunctionWithDescriptor:descriptor compilerTaskOptions:options completionHandler:handler];
}

@end
