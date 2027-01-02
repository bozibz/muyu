// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Compiler.h"
#import "LinkedFunctions.h"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <cstdlib>
#include <cstring>
#include <sys/sysctl.h>

namespace {

// Cap concurrent MTLCompilerService XPC workers on 12 GB unified-memory devices
// (default 4 instead of 8 saves ~47 MB RAM per app under multi-app pressure while
// preserving ~70% parallel speedup; up to 6 when shouldMaximizeConcurrentCompilation is set).
constexpr int kDefaultCompilerProcessCap = 4;
constexpr int kMaxCompilerProcessCap = 6;

thread_local uint64_t wantedCodedTextures;             // see makeForCodedTextures

void *copyKey(const shader::CompileKey &key, NSData *libraries, NSUInteger *size) {
    *size = sizeof key + libraries.length;
    void *copy = malloc(*size);
    memcpy(copy, &key, sizeof key);
    [libraries getBytes:static_cast<uint8_t *>(copy) + sizeof key length:libraries.length];
    return copy;
}

// A call stack of one has room for a call through a table, and for none inside of it.
uint8_t deeperCalls(NSUInteger callStackDepth) {
    static_assert(shader::endlessCalls == 63u);
    return uint8_t(std::clamp<NSUInteger>(callStackDepth, 1, shader::endlessCalls + 1) - 1);
}

// Put the choice in the bytes sent to the compiler service. A worker process
// must never consult its own environment to interpret another app's request.
bool strictMathRequested() {
    static const bool enabled = [] {
        const char *value = std::getenv("TURNIP_METAL_MATH");
        return value && std::strcmp(value, "strict") == 0;
    }();
    return enabled;
}

}  // namespace

// ---- the key

std::optional<shader::ColorCode> colorCode(MTLRenderPipelineColorAttachmentDescriptor *attachment) {
    if (format::info(attachment.pixelFormat).values == format::Values::Signed) return shader::ColorCode::Signed;
    if (attachment.pixelFormat != MTLPixelFormatBGR10_XR) return shader::ColorCode::Plain;
    if (!attachment.blendingEnabled) return shader::ColorCode::Coded;
    const MTLBlendFactor source = attachment.sourceRGBBlendFactor, destination = attachment.destinationRGBBlendFactor;
    // The code of the blended colour is the source's and the destination's codes blended, if the constant is weighted to add up to one.
    if (attachment.rgbBlendOperation != MTLBlendOperationAdd) return std::nullopt;
    if (source == MTLBlendFactorOne && destination == MTLBlendFactorZero) return shader::ColorCode::Coded;
    if (source == MTLBlendFactorSourceAlpha && destination == MTLBlendFactorOneMinusSourceAlpha) return shader::ColorCode::Coded;
    if (source == MTLBlendFactorOne && destination == MTLBlendFactorOneMinusSourceAlpha) return shader::ColorCode::CodedTimesAlpha;
    if (source == MTLBlendFactorOne && destination == MTLBlendFactorOne) return shader::ColorCode::CodedWithoutConstant;
    return std::nullopt;
}

static shader::CompileKey stageKey(shader::Stage stage, MTLRenderPipelineDescriptor *descriptor, NSUInteger callStackDepth) {
    // A command says the strides of vertex buffers to the hardware, which does not fetch the control points of patches.
    bool takesCommands = descriptor.vertexFunction != nil;
    for (unsigned i = 0; i < 31 && descriptor.vertexFunction.patchType != MTLPatchTypeNone; i++)
        if (descriptor.vertexDescriptor.layouts[i].stride == MTLBufferLayoutStrideDynamic) takesCommands = false;
    return {
        .stage = stage,
        .amplification = uint8_t(std::clamp<NSUInteger>(descriptor.maxVertexAmplificationCount, 1, 2)),
        .takesCommands = descriptor.supportIndirectCommandBuffers && takesCommands,
        .deeperCalls = deeperCalls(callStackDepth),
        .strictMath = strictMathRequested(),
    };
}

shader::CompileKey fragmentKey(MTLRenderPipelineDescriptor *descriptor) {
    auto key = stageKey(shader::Stage::Fragment, descriptor, descriptor.maxFragmentCallStackDepth);
    key.meshed = descriptor.meshFunction != nil;
    key.samples = uint8_t(descriptor.rasterSampleCount);
    key.flipsPointCoord = descriptor.pointCoordLowerLeft;
    for (unsigned i = 0; i < 8; i++)
        key.setColorCode(i, colorCode(descriptor.colorAttachments[i]).value_or(shader::ColorCode::Plain));
    key.codedTextures = wantedCodedTextures;
    return key;
}

shader::CompileKey vertexKey(MTLRenderPipelineDescriptor *descriptor, AdrenoFunctionVariant *fragment) {
    auto key = stageKey(shader::Stage::Vertex, descriptor, descriptor.maxVertexCallStackDepth);
    if (fragment) std::ranges::copy(fragment->_compiled.varyings, key.varyings);
    id<MTLFunction> function = descriptor.vertexFunction;
    if (function.patchType == MTLPatchTypeNone) return key;
    key.tessellation = {
        .vertices = function.patchType == MTLPatchTypeTriangle ? uint8_t(3) : uint8_t(4),
        .partition = uint8_t(descriptor.tessellationPartitionMode),
        .clockwise = descriptor.tessellationOutputWindingOrder == MTLWindingClockwise,
        .controlPoints = uint8_t(std::max<NSInteger>(function.patchControlPointCount, 0)),
    };
    return key;
}

static void setThreads(shader::CompileKey &key, MTLSize threads) {
    const NSUInteger sides[] = {threads.width, threads.height, threads.depth};
    std::ranges::copy(sides, key.threads);
}

shader::CompileKey objectKey(MTLRenderPipelineDescriptor *descriptor) {
    auto key = stageKey(shader::Stage::Object, descriptor, descriptor.maxObjectCallStackDepth);
    setThreads(key, descriptor.requiredThreadsPerObjectThreadgroup);
    return key;
}

shader::CompileKey meshKey(MTLRenderPipelineDescriptor *descriptor, AdrenoFunctionVariant *fragment) {
    auto key = stageKey(shader::Stage::Mesh, descriptor, descriptor.maxMeshCallStackDepth);
    key.meshed = descriptor.objectFunction != nil;
    setThreads(key, descriptor.requiredThreadsPerMeshThreadgroup);
    if (fragment) std::ranges::copy(fragment->_compiled.varyings, key.varyings);
    return key;
}

shader::CompileKey tileKey(MTLTileRenderPipelineDescriptor *descriptor) {
    shader::CompileKey key = {
        .stage = shader::Stage::Compute,
        .samples = uint8_t(std::max<NSUInteger>(descriptor.rasterSampleCount, 1)),
        .deeperCalls = deeperCalls(descriptor.maxCallStackDepth),
        .strictMath = strictMathRequested(),
    };
    setThreads(key, descriptor.requiredThreadsPerThreadgroup);
    for (unsigned i = 0; i < 8; i++) {
        const MTLPixelFormat color = descriptor.colorAttachments[i].pixelFormat;
        const bool srgb = format::twin(color) < color;                      // of the two, Metal counts sRGB last
        key.setColorCode(i, format::info(color).values == format::Values::Signed ? shader::ColorCode::Signed : srgb ? shader::ColorCode::Srgb
                            : color == MTLPixelFormatBGR10_XR ? shader::ColorCode::Coded : shader::ColorCode::Plain);
    }
    return key;
}

shader::CompileKey compileKey(MTLComputePipelineDescriptor *descriptor) {
    const MTLSize threads = descriptor.requiredThreadsPerThreadgroup;
    return {
        .stage = shader::Stage::Compute,
        .threads = {uint16_t(threads.width), uint16_t(threads.height), uint16_t(threads.depth)},
        .takesCommands = descriptor.supportIndirectCommandBuffers,
        .deeperCalls = deeperCalls(descriptor.maxCallStackDepth),
        .strictMath = strictMathRequested(),
        .codedTextures = wantedCodedTextures,
    };
}

id makeForCodedTextures(uint64_t textures, NS_NOESCAPE id (^make)(void)) {
    wantedCodedTextures = textures;
    id made = make();
    wantedCodedTextures = 0;
    return made;
}

// ---- Metal's calls

// Every way to a pipeline comes through here.
@interface AdrenoCompiler : MTLCompiler
@end

namespace {

struct ArchiveFillGuard {
    std::atomic<uint32_t> *counter;
    std::atomic<bool> active;
    explicit ArchiveFillGuard(std::atomic<uint32_t> *c) : counter(c), active(c != nullptr) {
        if (counter) counter->fetch_add(1, std::memory_order_acq_rel);
    }
    void release() {
        if (active.exchange(false, std::memory_order_acq_rel)) counter->fetch_sub(1, std::memory_order_acq_rel);
    }
    ~ArchiveFillGuard() { release(); }
    ArchiveFillGuard(const ArchiveFillGuard &) = delete;
};

}  // namespace

@implementation AdrenoCompiler {
    std::atomic<uint32_t> _fillingArchives;            // non-zero only while populating a destinationBinaryArchive
}

- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptorInternal:(MTLRenderPipelineDescriptor *)descriptor
                                                                             options:(NSUInteger)options
                                                                          reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable *_Nullable)reflection
                                                            destinationBinaryArchive:(nullable id<MTLBinaryArchive>)archive
                                                                               error:(NSError **)error
                                                                        compilerTask:(nullable id)compilerTask
                                                                   completionHandler:(nullable MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    // Metal sets this option for compute and tile pipelines when MTL_LOG_COMPILE_STATS is on, but not for render pipelines, whose
    // completion then uses a freed dictionary (27.3.1).
    if (_MTLCompilePerformanceStatisticsEnabled() != 0) options |= 1u << 22;
    ArchiveFillGuard syncFill(archive && !handler ? &_fillingArchives : nullptr);
    MTLNewRenderPipelineStateWithReflectionCompletionHandler wrapped = handler;
    if (archive && handler) {
        auto asyncFill = std::make_shared<ArchiveFillGuard>(&_fillingArchives);
        wrapped = ^(id<MTLRenderPipelineState> state, MTLRenderPipelineReflection *refl, NSError *err) {
            asyncFill->release();
            handler(state, refl, err);
        };
    }
    return [super newRenderPipelineStateWithDescriptorInternal:linkedFromSource(descriptor) options:options reflection:reflection
                                      destinationBinaryArchive:archive error:error compilerTask:compilerTask completionHandler:wrapped];
}

- (nullable id<MTLComputePipelineState>)newComputePipelineStateWithDescriptorInternal:(MTLComputePipelineDescriptor *)descriptor
                                                                               options:(NSUInteger)options
                                                                         pipelineCache:(nullable id)cache
                                                              destinationBinaryArchive:(nullable id<MTLBinaryArchive>)archive
                                                                            reflection:(MTLAutoreleasedComputePipelineReflection _Nullable *_Nullable)reflection
                                                                                 error:(NSError **)error
                                                                          compilerTask:(nullable id)compilerTask
                                                                     completionHandler:(nullable MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    ArchiveFillGuard syncFill(archive && !handler ? &_fillingArchives : nullptr);
    MTLNewComputePipelineStateWithReflectionCompletionHandler wrapped = handler;
    if (archive && handler) {
        auto asyncFill = std::make_shared<ArchiveFillGuard>(&_fillingArchives);
        wrapped = ^(id<MTLComputePipelineState> state, MTLComputePipelineReflection *refl, NSError *err) {
            asyncFill->release();
            handler(state, refl, err);
        };
    }
    return [super newComputePipelineStateWithDescriptorInternal:linkedFromSource(descriptor) options:options pipelineCache:cache
                                       destinationBinaryArchive:archive reflection:reflection error:error compilerTask:compilerTask
                                              completionHandler:wrapped];
}

- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptorInternal:(MTLTileRenderPipelineDescriptor *)descriptor
                                                                                 options:(NSUInteger)options
                                                                              reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable *_Nullable)reflection
                                                                destinationBinaryArchive:(nullable id<MTLBinaryArchive>)archive
                                                                                   error:(NSError **)error
                                                                            compilerTask:(nullable id)compilerTask
                                                                       completionHandler:(nullable MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    ArchiveFillGuard syncFill(archive && !handler ? &_fillingArchives : nullptr);
    MTLNewRenderPipelineStateWithReflectionCompletionHandler wrapped = handler;
    if (archive && handler) {
        auto asyncFill = std::make_shared<ArchiveFillGuard>(&_fillingArchives);
        wrapped = ^(id<MTLRenderPipelineState> state, MTLRenderPipelineReflection *refl, NSError *err) {
            asyncFill->release();
            handler(state, refl, err);
        };
    }
    return [super newRenderPipelineStateWithTileDescriptorInternal:linkedFromSource(descriptor) options:options reflection:reflection
                                          destinationBinaryArchive:archive error:error compilerTask:compilerTask completionHandler:wrapped];
}

// Metal leaves out what a cache had when an archive is to be filled, so only drop cachedData while populating a destinationBinaryArchive;
// normal PSO compilation preserves cachedData so Metal's shader/PSO cache hits cleanly.
- (void)cacheLegacyCompilerData:(const void *)parts
                     cachedData:(nullable const void *)cached
                        hashMap:(const void *)keys
                    libraryData:(const void *)library
                  functionCache:(std::shared_ptr<MultiLevelBinaryCache>)cache {
    const void *const forwarded = _fillingArchives.load(std::memory_order_acquire) ? nullptr : cached;
    [super cacheLegacyCompilerData:parts cachedData:forwarded hashMap:keys libraryData:library functionCache:std::move(cache)];
}

@end

@implementation AdrenoDevice (Compiler)

- (MTLCompiler *)newCompilerWithFlags:(uint64_t)flags {
    NSBundle *bundle = [NSBundle bundleForClass:AdrenoDevice.class];
    NSString *plugin = [bundle pathForResource:@"libAdrenoCompiler" ofType:@"dylib"];
    // Metal's cache key covers the function, the pipeline and the driver's key; this identity covers the compiler. See metal_driver.py.
    NSData *identity = [NSData dataWithContentsOfURL:[bundle URLForResource:@"compiler" withExtension:@"identity"]];
    if (!plugin || identity.length != CC_SHA256_DIGEST_LENGTH) return nil;
    static constexpr uint32_t chip = shader::chipID;
    dispatch_data_t target = dispatch_data_create(&chip, sizeof chip, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [[AdrenoCompiler alloc] initWithTargetData:target
                                            cacheUUID:static_cast<const uint8_t *>(identity.bytes)
                                           pluginPath:plugin
                                               device:self
                                        compilerFlags:flags];
}

- (int)llvmVersion { return shader::bitcodeVersion; }

// A process of Metal's compiler service works on many requests for Apple's GPUs at a time, but on one of any other driver. Metal starts
// the next process when those before it are busy. Cap concurrent compiler workers for 12 GB unified-memory devices so multi-app shader
// compilation does not trigger memory pressure (default 4, up to 6 when shouldMaximizeConcurrentCompilation is set).
- (int)threadsPerCompilerProcess { return 1; }
- (int)maximumCompilerProcessesCount {
    const int active = std::max(1, int(NSProcessInfo.processInfo.activeProcessorCount));
    return std::min(active, kMaxCompilerProcessCap);
}
- (int)defaultCompilerProcessesCount {
    int cores = 0;
    size_t size = sizeof cores;
    const bool twoKinds = sysctlbyname("hw.perflevel1.logicalcpu", &cores, &size, nullptr, 0) == 0 && cores > 0;
    const int maxWorkers = self.maximumCompilerProcessesCount;
    const int base = twoKinds ? cores : maxWorkers;
    return std::clamp(base, 1, std::min(kDefaultCompilerProcessCap, maxWorkers));
}

// What the driver's part of a universal file goes by. AIR has the same type and one of a few small numbers: with one of those, Metal would
// make and read that part as AIR.
- (MTLTargetDeviceArchitecture *)targetDeviceArchitecture {
    MTLTargetDeviceArchitecture *architecture = [MTLTargetDeviceArchitecture new];
    architecture.cpuType = 0x01000017;
    architecture.subType = shader::chipID;
    architecture.version = {1, 0, 0};
    architecture.driverVersion = 1;
    return architecture;
}

- (void *)vertexFunctionKeyWithRenderPipelineDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                options:(NSUInteger)options
                                       nextStageVariant:(MTLFunctionVariant *)next
                                          vertexKeySize:(NSUInteger *)size {
    NSData *libraries = dynamicLibraries(descriptor.vertexFunction, descriptor.vertexLinkedFunctions, descriptor.vertexPreloadedLibraries);
    return copyKey(vertexKey(descriptor, (AdrenoFunctionVariant *)next), libraries, size);
}
- (void)freeVertexFunctionKey:(void *)key vertexKeySize:(NSUInteger)size { free(key); }

- (void *)fragmentFunctionKeyWithRenderPipelineDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                  options:(NSUInteger)options
                                     previousStateVariant:(MTLFunctionVariant *)previous
                                          fragmentKeySize:(NSUInteger *)size {
    NSData *libraries = dynamicLibraries(descriptor.fragmentFunction, descriptor.fragmentLinkedFunctions, descriptor.fragmentPreloadedLibraries);
    return copyKey(fragmentKey(descriptor), libraries, size);
}
- (void)freeFragmentFunctionKey:(void *)key fragmentKeySize:(NSUInteger)size { free(key); }

- (void *)objectFunctionKeyWithRenderPipelineDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                options:(NSUInteger)options
                                       nextStageVariant:(MTLFunctionVariant *)next
                                          objectKeySize:(NSUInteger *)size {
    NSData *libraries = dynamicLibraries(descriptor.objectFunction, descriptor.objectLinkedFunctions, descriptor.objectPreloadedLibraries);
    return copyKey(objectKey(descriptor), libraries, size);
}
- (void)freeObjectFunctionKey:(void *)key objectKeySize:(NSUInteger)size { free(key); }

- (void *)meshFunctionKeyWithRenderPipelineDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                              options:(NSUInteger)options
                                     nextStageVariant:(MTLFunctionVariant *)next
                                          meshKeySize:(NSUInteger *)size {
    NSData *libraries = dynamicLibraries(descriptor.meshFunction, descriptor.meshLinkedFunctions, descriptor.meshPreloadedLibraries);
    return copyKey(meshKey(descriptor, (AdrenoFunctionVariant *)next), libraries, size);
}
- (void)freeMeshFunctionKey:(void *)key meshKeySize:(NSUInteger)size { free(key); }

- (void *)tileFunctionKeyWithTilePipelineDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                            options:(NSUInteger)options
                                            keySize:(NSUInteger *)size {
    NSData *libraries = dynamicLibraries(descriptor.tileFunction, descriptor.linkedFunctions, descriptor.preloadedLibraries);
    return copyKey(tileKey(descriptor), libraries, size);
}
- (void)freeTileFunctionKey:(void *)key keySize:(NSUInteger)size { free(key); }

- (void *)computeFunctionKeyWithComputePipelineDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                  options:(NSUInteger)options
                                                  keySize:(NSUInteger *)size {
    NSData *libraries = dynamicLibraries(descriptor.computeFunction, descriptor.linkedFunctions, descriptor.preloadedLibraries);
    return copyKey(compileKey(descriptor), libraries, size);
}
- (void)freeComputeFunctionKey:(void *)key keySize:(NSUInteger)size { free(key); }

- (MTLFunctionVariant *)newVertexVariantWithCompilerOutput:(dispatch_data_t)output pipelineStatisticsOutput:(dispatch_data_t)statistics {
    return [[AdrenoFunctionVariant alloc] initWithCompilerOutput:output];
}
- (MTLFunctionVariant *)newFragmentVariantWithCompilerOutput:(dispatch_data_t)output pipelineStatisticsOutput:(dispatch_data_t)statistics {
    return [[AdrenoFunctionVariant alloc] initWithCompilerOutput:output];
}
- (MTLFunctionVariant *)newObjectVariantWithCompilerOutput:(dispatch_data_t)output pipelineStatisticsOutput:(dispatch_data_t)statistics {
    return [[AdrenoFunctionVariant alloc] initWithCompilerOutput:output];
}
- (MTLFunctionVariant *)newMeshVariantWithCompilerOutput:(dispatch_data_t)output pipelineStatisticsOutput:(dispatch_data_t)statistics {
    return [[AdrenoFunctionVariant alloc] initWithCompilerOutput:output];
}
- (MTLFunctionVariant *)newTileVariantWithCompilerOutput:(dispatch_data_t)output
                                pipelineStatisticsOutput:(dispatch_data_t)statistics
                                            functionType:(MTLFunctionType)type {
    return [[AdrenoFunctionVariant alloc] initWithCompilerOutput:output];
}
- (MTLFunctionVariant *)newComputeVariantWithCompilerOutput:(dispatch_data_t)output pipelineStatisticsOutput:(dispatch_data_t)statistics {
    return [[AdrenoFunctionVariant alloc] initWithCompilerOutput:output];
}

- (id<MTLRenderPipelineState>)newRenderPipelineWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                vertexVariant:(AdrenoFunctionVariant *)vertex
                                              fragmentVariant:(AdrenoFunctionVariant *)fragment
                                                 errorMessage:(NSString *__autoreleasing *)message {
    return [[AdrenoRenderPipeline alloc] initWithDevice:self descriptor:descriptor object:nil vertex:vertex fragment:fragment error:message];
}
- (id<MTLRenderPipelineState>)newRenderPipelineWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                objectVariant:(AdrenoFunctionVariant *)object
                                                  meshVariant:(AdrenoFunctionVariant *)mesh
                                              fragmentVariant:(AdrenoFunctionVariant *)fragment
                                                 errorMessage:(NSString *__autoreleasing *)message {
    return [[AdrenoRenderPipeline alloc] initWithDevice:self descriptor:descriptor object:object vertex:mesh fragment:fragment error:message];
}
- (id<MTLRenderPipelineState>)newRenderPipelineWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                                      tileVariant:(AdrenoFunctionVariant *)tile
                                                     errorMessage:(NSString *__autoreleasing *)message {
    return [[AdrenoRenderPipeline alloc] initWithDevice:self tileDescriptor:descriptor tile:tile error:message];
}
- (id<MTLComputePipelineState>)newComputePipelineWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                        variant:(AdrenoFunctionVariant *)kernel
                                                   errorMessage:(NSString *__autoreleasing *)message {
    return [[AdrenoComputePipeline alloc] initWithDevice:self descriptor:descriptor kernel:kernel error:message];
}

@end

// Metal makes an ordinary descriptor of a mesh pipeline's, and leaves two numbers out that only DESCRIPTOR has.
static void (^completionOf(MTLMeshRenderPipelineDescriptor *descriptor))(id<MTLRenderPipelineState>) {
    const uint32_t payloadBytes = uint32_t(descriptor.payloadMemoryLength);
    const NSUInteger mostLaunched = descriptor.maxTotalThreadgroupsPerMeshGrid;
    return ^(id<MTLRenderPipelineState> state) {
        AdrenoRenderPipeline *pipeline = (AdrenoRenderPipeline *)state;
        if (!pipeline) return;
        pipeline->_payloadBytes = std::max(pipeline->_payloadBytes, payloadBytes);
        pipeline->_mostLaunched = mostLaunched;
    };
}

@interface AdrenoDevice (MeshPipelines)
@end

@implementation AdrenoDevice (MeshPipelines)

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError **)error {
    id<MTLRenderPipelineState> state = [super newRenderPipelineStateWithMeshDescriptor:descriptor options:options reflection:reflection error:error];
    completionOf(descriptor)(state);
    return state;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor error:(NSError **)error {
    return [self newRenderPipelineStateWithMeshDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
}
- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    const auto complete = completionOf(descriptor);
    [super newRenderPipelineStateWithMeshDescriptor:descriptor
                                            options:options
                                  completionHandler:^(id<MTLRenderPipelineState> state, MTLRenderPipelineReflection *reflection, NSError *error) {
        complete(state);
        handler(state, reflection, error);
    }];
}
- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                               completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    const auto complete = completionOf(descriptor);
    [super newRenderPipelineStateWithMeshDescriptor:descriptor completionHandler:^(id<MTLRenderPipelineState> state, NSError *error) {
        complete(state);
        handler(state, error);
    }];
}

@end

@interface AdrenoDevice (TilePipelines)
@end

// The base class refuses these.
@implementation AdrenoDevice (TilePipelines)

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError **)error {
    return [self.compiler newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:reflection error:error completionHandler:nil];
}
- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    [self.compiler newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:nil error:nil completionHandler:handler];
}

@end

@implementation AdrenoFunctionVariant

- (instancetype)initWithCompilerOutput:(dispatch_data_t)output {
    if (!(self = [super initWithCompilerOutput:output])) return nil;
    _output = [(NSData *)output copy];
    [_output getBytes:&_compiled length:std::min<NSUInteger>(_output.length, sizeof _compiled)];
    return self;
}

@end
