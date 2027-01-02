// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the driver uses of Metal.framework beyond its public headers: the _MTL* classes it derives from, macOS 27.3. A base class answers
// most of its protocol, not all of it; tests/metal/driver_contract.py lists what is left to a driver.
#pragma once
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

// In bytes from the start of the surface's memory, also for a surface without a CPU address.
extern "C" size_t IOSurfaceGetOffsetOfPlane(IOSurfaceRef surface, size_t plane);
extern "C" uint32_t IOSurfaceGetCompressionTypeOfPlane(IOSurfaceRef surface, size_t plane);

// Metal's compile-time statistics flag byte, written by __MTLSetCompileTimeStatisticsEnabled.
extern "C" uint8_t _MTLCompilePerformanceStatisticsEnabled(void);

// Clients look these up by name on the objects they are given.
@protocol MTLDeviceSPI <MTLDevice>
@end
@protocol MTLCommandQueueSPI <MTLCommandQueue>
@end
@protocol MTLCommandBufferSPI <MTLCommandBuffer>
@end
@protocol MTLTextureSPI <MTLTexture>
@end
@protocol MTLBufferSPI <MTLBuffer>
@end
@protocol MTLHeapSPI <MTLHeap>
@end
@protocol MTLFunctionHandleSPI <MTLFunctionHandle>
@end
@protocol MTLVisibleFunctionTableSPI <MTLVisibleFunctionTable>
@end
@protocol MTLIntersectionFunctionTableSPI <MTLIntersectionFunctionTable>
@end
@protocol MTLTensorSPI <MTLTensor>
@end
@protocol MTL4CommandQueueSPI <MTL4CommandQueue>
@end
@protocol MTL4CommandBufferSPI <MTL4CommandBuffer>
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value;
@end
@protocol MTL4CommandAllocatorSPI <MTL4CommandAllocator>
@end
@protocol MTL4RenderCommandEncoderSPI <MTL4RenderCommandEncoder>
@end
@protocol MTL4ComputeCommandEncoderSPI <MTL4ComputeCommandEncoder>
@end
@protocol MTL4ArgumentTableSPI <MTL4ArgumentTable>
@end
@protocol MTL4CompilerSPI <MTL4Compiler>
@end

@interface _MTLObjectWithLabel : NSObject
@property (nullable, copy, atomic) NSString *label;
@end

// ---- device

// The structure the base class answers its max* and min* queries from, and which some clients read directly.
typedef struct {
    uint32_t maxFramebufferStorageBits, linearTextureArrayAlignmentBytes, linearTextureArrayAlignmentSlice;
    uint32_t maxTileBuffers, maxTileTextures, maxTileSamplers, maxTileInlineDataSize, minTilePixels;
    uint32_t maxColorAttachments, maxVertexAttributes;
    uint32_t maxVertexBuffers, maxVertexTextures, maxVertexSamplers, maxVertexInlineDataSize, maxInterpolants;
    uint32_t maxFragmentBuffers, maxFragmentTextures, maxFragmentSamplers, maxFragmentInlineDataSize;
    uint32_t maxComputeBuffers, maxComputeTextures, maxComputeSamplers, maxComputeInlineDataSize, maxComputeLocalMemorySizes;
    uint32_t maxTotalComputeThreadsPerThreadgroup, maxComputeThreadgroupMemory;
    float maxLineWidth, maxPointSize;
    uint32_t maxVisibilityQueryOffset, padmaxBufferLength;
    uint32_t minConstantBufferAlignmentBytes, minBufferNoCopyAlignmentBytes;
    uint32_t maxTextureWidth1D, maxTextureWidth2D, maxTextureHeight2D, maxTextureWidth3D, maxTextureHeight3D, maxTextureDepth3D;
    uint32_t maxTextureDimensionCube, maxTextureLayers;
    uint32_t linearTextureAlignmentBytes, iosurfaceTextureAlignmentBytes, iosurfaceReadOnlyTextureAlignmentBytes;
    uint32_t deviceLinearTextureAlignmentBytes, deviceLinearReadOnlyTextureAlignmentBytes;
    uint32_t maxFunctionConstantIndices, maxComputeThreadgroupMemoryAlignmentBytes, maxInterpolatedComponents, maxTessellationFactor;
    uint32_t maxIndirectBuffers, maxIndirectTextures, maxIndirectSamplers, maxIndirectSamplersPerDevice;
    uint32_t maxFenceInstances, maxViewportCount, maxCustomSamplePositions;
    uint32_t maxVertexAmplificationFactor, maxVertexAmplificationCount;
    uint32_t maxTextureBufferWidth, maxComputeAttributes, maxIOCommandsInFlight, maxPredicatedNestingDepth;
    uint32_t maxAccelerationStructureLevels, maxConstantBufferArguments;
    uint64_t maxBufferLength;
} MTLDeviceLimits;

typedef struct {
    unsigned short major;
    unsigned char minor;
    unsigned char update;
} MTLTargetDeviceArchVersion;

typedef struct {
    uint32_t major, minor;
} MTLAccelerationStructureVersion;

@interface MTLTargetDeviceArchitecture : NSObject
@property (nonatomic) unsigned int cpuType;
@property (nonatomic) unsigned int subType;
@property (nonatomic) MTLTargetDeviceArchVersion version;
@property (nonatomic) unsigned long long driverVersion;
@end

@class MTLCompiler;

@interface _MTLDevice : NSObject <MTLDevice>
- (const MTLDeviceLimits *)limits;
- (void)initLimits;
// What FUNCTION imports, and what that imports, in the order in which a name is looked for.
- (nullable NSArray<id<MTLDynamicLibrary>> *)loadDynamicLibrariesForFunction:(id<MTLFunction>)function
                                                             insertLibraries:(nullable NSArray<id<MTLDynamicLibrary>> *)libraries
                                                                     options:(NSUInteger)options
                                                                       error:(NSError **)error;
- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                               completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler;
- (BOOL)validateDynamicLibraryURL:(NSURL *)url error:(NSError **)error;
- (MTLCompiler *)compiler;
@end

// The class the system instantiates for a graphics accelerator, in IOGPU.framework.
@interface IOGPUMetalDevice : NSObject
@end

// ---- commands

typedef struct {
    MTLTensorExtents *__unsafe_unretained origin, *__unsafe_unretained dimensions;
} MTLTensorSlice;

@interface _MTLCommandQueue : _MTLObjectWithLabel <MTLCommandQueue>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLCommandQueueDescriptor *)descriptor;
- (void)commitCommandBuffer:(id<MTLCommandBuffer>)commandBuffer wake:(BOOL)wake;
- (BOOL)_submitAvailableCommandBuffers;
- (BOOL)submitCommandBuffer:(id<MTLCommandBuffer>)commandBuffer;
- (void)submitCommandBuffers:(const id<MTLCommandBuffer> _Nonnull __unsafe_unretained *_Nonnull)commandBuffers count:(NSUInteger)count;
- (void)commandBufferDidComplete:(id<MTLCommandBuffer>)commandBuffer
                       startTime:(uint64_t)start
                  completionTime:(uint64_t)end
                           error:(nullable NSError *)error;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel <MTLCommandBuffer>
- (nullable instancetype)initWithQueue:(id<MTLCommandQueue>)queue retainedReferences:(BOOL)retained;
- (void)didScheduleWithStartTime:(uint64_t)start endTime:(uint64_t)end error:(nullable NSError *)error;
- (void)presentDrawable:(id<MTLDrawable>)drawable options:(nullable NSDictionary *)options;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel <MTLCommandEncoder>
- (nullable instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)commandBuffer;
- (NSUInteger)getType;
@end

@interface _MTLParallelRenderCommandEncoder : _MTLObjectWithLabel <MTLParallelRenderCommandEncoder>
- (nullable instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)commandBuffer renderPassDescriptor:(MTLRenderPassDescriptor *)descriptor;
@end

// ---- counters

@interface MTLCounterInternal : NSObject <MTLCounter>
- (nullable instancetype)initWithName:(NSString *)name description:(NSString *)description;
@end
@interface MTLCounterSetInternal : NSObject <MTLCounterSet>
- (nullable instancetype)initWithName:(NSString *)name description:(NSString *)description counters:(NSArray<id<MTLCounter>> *)counters;
@end

// Null where nothing was set; the subscript would make an attachment there, for every pass.
@interface MTLBlitPassSampleBufferAttachmentDescriptorArray (SPI)
- (nullable MTLBlitPassSampleBufferAttachmentDescriptor *)_descriptorAtIndex:(NSUInteger)index;
@end
@interface MTLComputePassSampleBufferAttachmentDescriptorArray (SPI)
- (nullable MTLComputePassSampleBufferAttachmentDescriptor *)_descriptorAtIndex:(NSUInteger)index;
@end
@interface MTLResourceStatePassSampleBufferAttachmentDescriptorArray (SPI)
- (nullable MTLResourceStatePassSampleBufferAttachmentDescriptor *)_descriptorAtIndex:(NSUInteger)index;
@end
@interface MTLRenderPassSampleBufferAttachmentDescriptorArray (SPI)
- (nullable MTLRenderPassSampleBufferAttachmentDescriptor *)_descriptorAtIndex:(NSUInteger)index;
@end

// ---- resources

@interface _MTLResource : _MTLObjectWithLabel <MTLResource>
@end

@interface MTLTensorAuxiliaryPlaneDescriptorMap : NSObject
@property (nonatomic, readonly) BOOL isEmpty;
@end
@interface MTLTensorDescriptor (SPI)
@property (nonatomic, readonly, nullable) MTLTensorAuxiliaryPlaneDescriptorMap *auxiliaryPlanes;
- (BOOL)validateWithDevice:(id<MTLDevice>)device error:(NSError **)error;
- (BOOL)validateWithBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset error:(NSError **)error;
@end

@interface _MTLHeap : _MTLObjectWithLabel <MTLHeap>
- (nullable instancetype)initWithType:(MTLHeapType)type options:(MTLResourceOptions)options;
@end

@interface _MTLSamplerState : NSObject <MTLSamplerState>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device samplerDescriptor:(MTLSamplerDescriptor *)descriptor;
@end

@interface _MTLDepthStencilState : NSObject <MTLDepthStencilState>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device depthStencilDescriptor:(MTLDepthStencilDescriptor *)descriptor;
@end

// A map that squeezes nothing.
@interface _MTLRasterizationRateMap : NSObject <MTLRasterizationRateMap>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLRasterizationRateMapDescriptor *)descriptor;
@end

@interface _MTLFence : _MTLObjectWithLabel <MTLFence>
@end

@interface MTLSharedEventHandle (SPI)
- (nullable instancetype)initWithSharedEvent:(id<MTLSharedEvent>)event;
- (mach_port_t)eventPort;
- (uint64_t)labelTraceID;
@end

// Metal's own in macOS 27, which the public headers of 26 do not have yet.
@interface MTLTextureViewDescriptor (MinLOD)
@property (nonatomic) float minLOD;                    // among the levels of the texture that is viewed
@end

@interface MTLSharedTextureHandle (SPI)
- (nullable instancetype)initWithIOSurface:(IOSurfaceRef)surface label:(nullable NSString *)label;
@end

// ---- pipelines

@interface MTLFunctionVariant : NSObject
- (nullable instancetype)initWithCompilerOutput:(dispatch_data_t)output;
@end

// What OpenGL's renderer sets and Metal has no public word for. It clips z and picks the vertex of a flat primitive in its shaders.
typedef NS_ENUM(NSUInteger, MTLLogicOperation) {
    MTLLogicOperationClear, MTLLogicOperationSet, MTLLogicOperationCopy, MTLLogicOperationCopyInverted, MTLLogicOperationNoop,
    MTLLogicOperationInvert, MTLLogicOperationAnd, MTLLogicOperationNand, MTLLogicOperationOr, MTLLogicOperationNor, MTLLogicOperationXor,
    MTLLogicOperationEquivalence, MTLLogicOperationAndReverse, MTLLogicOperationAndInverted, MTLLogicOperationOrReverse,
    MTLLogicOperationOrInverted,
};
@interface MTLRenderPipelineDescriptor (SPI)
@property (nonatomic, readonly, getter=isLogicOperationEnabled) BOOL logicOperationEnabled;
@property (nonatomic, readonly) MTLLogicOperation logicOperation;
@property (nonatomic, readonly) NSUInteger sampleMask;
@property (nonatomic, readonly) float sampleCoverage;
@property (nonatomic, readonly) BOOL sampleCoverageInvert;
@property (nonatomic, readonly, getter=isPointCoordLowerLeft) BOOL pointCoordLowerLeft;
@property (nonatomic, readonly) BOOL openGLModeEnabled;
@end

// What Metal makes of an MTLMeshRenderPipelineDescriptor for the driver. It tells neither payloadMemoryLength nor
// maxTotalThreadgroupsPerMeshGrid.
@interface MTLRenderPipelineDescriptor (Mesh)
@property (nullable, nonatomic, readonly) id<MTLFunction> objectFunction, meshFunction;
@property (nullable, nonatomic, readonly) MTLLinkedFunctions *objectLinkedFunctions, *meshLinkedFunctions;
@property (nullable, nonatomic, readonly) NSArray<id<MTLDynamicLibrary>> *objectPreloadedLibraries, *meshPreloadedLibraries;
@property (nonatomic, readonly) NSUInteger maxObjectCallStackDepth, maxMeshCallStackDepth;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerObjectThreadgroup, maxTotalThreadsPerMeshThreadgroup;
@property (nonatomic, readonly) MTLSize requiredThreadsPerObjectThreadgroup, requiredThreadsPerMeshThreadgroup;
@end

@interface MTLMeshRenderPipelineDescriptor (Linking)
@property (nullable, nonatomic, copy) NSArray<id<MTLDynamicLibrary>> *objectPreloadedLibraries, *meshPreloadedLibraries, *fragmentPreloadedLibraries;
@property (nonatomic) NSUInteger maxObjectCallStackDepth, maxMeshCallStackDepth, maxFragmentCallStackDepth;
@end

@interface _MTLRenderPipelineState : NSObject <MTLRenderPipelineState>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device pipelineStateDescriptor:(MTLRenderPipelineDescriptor *)descriptor;
- (nullable instancetype)initWithDeviceAndTileDesc:(id<MTLDevice>)device tilePipelineStateDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor;
@end

@interface _MTLComputePipelineState : NSObject <MTLComputePipelineState>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device pipelineStateDescriptor:(MTLComputePipelineDescriptor *)descriptor;
@end

@interface _MTLFunctionHandle : NSObject <MTLFunctionHandle>
- (nullable instancetype)initWithFunctionType:(MTLFunctionType)type name:(NSString *)name device:(id<MTLDevice>)device;
@end

@interface _MTLDynamicLibrary : NSObject <MTLDynamicLibrary>
// With the driver's compiled form of the library, BINARY.
- (nullable instancetype)initWithLibrary:(id<MTLLibrary>)library
                              binaryData:(dispatch_data_t)binary
                                  device:(id<MTLDevice>)device
                                   error:(NSError **)error;
- (nullable instancetype)initWithURL:(NSURL *)url device:(id<MTLDevice>)device options:(NSUInteger)options error:(NSError **)error;
- (nullable dispatch_data_t)airData NS_RETURNS_RETAINED;                                      // its AIR, a file of its own
- (BOOL)serializeToURL:(NSURL *)url options:(NSUInteger)options error:(NSError **)error;
@end

@interface MTLDynamicLibraryDescriptorSPI : NSObject
@property (nonatomic, readonly) id<MTLLibrary> library;
@end

struct MultiLevelBinaryCache;

@interface MTLCompiler : NSObject
- (nullable instancetype)initWithTargetData:(dispatch_data_t)targetData
                                  cacheUUID:(const uint8_t *)cacheUUID
                                 pluginPath:(NSString *)pluginPath
                                     device:(id<MTLDevice>)device
                              compilerFlags:(NSUInteger)flags;
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                                                    options:(MTLPipelineOption)options
                                                                 reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable *_Nullable)reflection
                                                                      error:(NSError **)error
                                                          completionHandler:(nullable MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler;
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                                                        options:(MTLPipelineOption)options
                                                                     reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable *_Nullable)reflection
                                                                          error:(NSError *_Nullable *_Nullable)error
                                                              completionHandler:(nullable MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler;
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptorInternal:(MTLTileRenderPipelineDescriptor *)descriptor
                                                                                 options:(NSUInteger)options
                                                                              reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable *_Nullable)reflection
                                                                destinationBinaryArchive:(nullable id<MTLBinaryArchive>)archive
                                                                                   error:(NSError **)error
                                                                            compilerTask:(nullable id)compilerTask
                                                                       completionHandler:(nullable MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler;
- (nullable id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptorInternal:(MTLRenderPipelineDescriptor *)descriptor
                                                                             options:(NSUInteger)options
                                                                          reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable *_Nullable)reflection
                                                            destinationBinaryArchive:(nullable id<MTLBinaryArchive>)archive
                                                                               error:(NSError **)error
                                                                        compilerTask:(nullable id)compilerTask
                                                                   completionHandler:(nullable MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler;
- (nullable id<MTLComputePipelineState>)newComputePipelineStateWithDescriptorInternal:(MTLComputePipelineDescriptor *)descriptor
                                                                               options:(NSUInteger)options
                                                                         pipelineCache:(nullable id)cache
                                                              destinationBinaryArchive:(nullable id<MTLBinaryArchive>)archive
                                                                            reflection:(MTLAutoreleasedComputePipelineReflection _Nullable *_Nullable)reflection
                                                                                 error:(NSError **)error
                                                                          compilerTask:(nullable id)compilerTask
                                                                     completionHandler:(nullable MTLNewComputePipelineStateWithReflectionCompletionHandler)handler;
// The parts of a compiled function by their type, those of them that a cache had, and the key of each.
- (void)cacheLegacyCompilerData:(const void *)parts
                     cachedData:(nullable const void *)cached
                        hashMap:(const void *)keys
                    libraryData:(const void *)library
                  functionCache:(std::shared_ptr<MultiLevelBinaryCache>)cache;
@end

// ---- argument buffers

@interface _MTLIndirectArgumentBufferLayout : NSObject
@end

@interface _MTLIndirectArgumentEncoder : _MTLObjectWithLabel <MTLArgumentEncoder>
- (nullable instancetype)initWithLayout:(_MTLIndirectArgumentBufferLayout *)layout device:(id<MTLDevice>)device;
@end

// ---- indirect command buffers

@interface _MTLIndirectRenderCommand : NSObject <MTLIndirectRenderCommand>
@end
@interface _MTLIndirectComputeCommand : NSObject <MTLIndirectComputeCommand>
@end

// ---- Metal 4

// Where a profiler wants its samples; all that is known of it is its size.
typedef union {
    struct { uint32_t first : 8, second : 24, third; uint64_t fourth, fifth; } one, other;
} MTL4SampledProgram;

@interface _MTL4CommitFeedback : NSObject <MTL4CommitFeedback>
- (void)commandBufferComplete:(uint64_t)start completionTime:(uint64_t)end error:(nullable NSError *)error executeHandlers:(BOOL)execute;
@end

@interface _MTL4CommandQueue : _MTLObjectWithLabel <MTL4CommandQueue>
- (nullable instancetype)initWithDescriptor:(MTL4CommandQueueDescriptor *)descriptor device:(id<MTLDevice>)device;
// Null when nobody wants to know how the commit goes.
- (nullable _MTL4CommitFeedback *)preCommit:(const id<MTL4CommandBuffer> _Nonnull __unsafe_unretained *_Nonnull)commandBuffers
                                      count:(NSUInteger)count
                                    options:(nullable MTL4CommitOptions *)options NS_RETURNS_RETAINED;
@end

@interface _MTL4CommandAllocator : _MTLObjectWithLabel <MTL4CommandAllocator>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTL4CommandAllocatorDescriptor *)descriptor;
@end

@interface _MTL4CommandBuffer : _MTLObjectWithLabel <MTL4CommandBuffer>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device;
- (id<MTL4CommandAllocator>)commandAllocator;
- (void)clearMLCommandEncoderList;
@end

@interface _MTL4CommandEncoder : _MTLObjectWithLabel <MTL4CommandEncoder>
- (nullable instancetype)initWithCommandAllocator:(id<MTL4CommandAllocator>)allocator;
- (void)setCommandBuffer:(id<MTL4CommandBuffer>)commandBuffer;
@end
@interface _MTL4RenderCommandEncoder : _MTL4CommandEncoder
@end
@interface _MTL4ComputeCommandEncoder : _MTL4CommandEncoder
@end

// The first network waits for the event's start value, and each signals the next one. The last signals the end value, which grows with them.
@interface _MTL4MachineLearningCommandEncoder : _MTL4CommandEncoder <MTL4MachineLearningCommandEncoder>
- (nullable instancetype)initWithCommandBuffer:(id<MTL4CommandBuffer>)commandBuffer allocator:(id<MTL4CommandAllocator>)allocator;
- (id<MTLSharedEvent>)event;
- (uint64_t)startEventValue;
- (uint64_t)endEventValue;
@end

@interface _MTL4ArgumentTable : _MTLObjectWithLabel <MTL4ArgumentTable>
- (nullable instancetype)initWithDescriptor:(MTL4ArgumentTableDescriptor *)descriptor device:(id<MTLDevice>)device;
@end

@interface _MTLTextureViewPool : _MTLObjectWithLabel <MTLTextureViewPool>
- (nullable instancetype)initWithDescriptor:(MTLResourceViewPoolDescriptor *)descriptor device:(id<MTLDevice>)device;
@end

// Of the system's own object, which notes the descriptors and, if binaries are wanted, has an archive for them.
@protocol MTL4PipelineDataSetSerializerSPI <MTL4PipelineDataSetSerializer>
- (void)addPipelineWithDescriptor:(MTL4PipelineDescriptor *)descriptor;
- (nullable id<MTLBinaryArchive>)destinationBinaryArchive;
@end

@interface _MTL4Compiler : _MTLObjectWithLabel <MTL4Compiler>
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTL4CompilerDescriptor *)descriptor;
@end

@interface _MTL4BinaryFunction : NSObject <MTL4BinaryFunction>
- (nullable instancetype)initWithFunctionDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor;
@end

// A client waits for the block, which it neither copies nor retains, and for the word that no handler is left to run.
@interface _MTL4DispatchBlockCompilerTask : NSObject <MTL4CompilerTask>
- (nullable instancetype)initWithCompiler:(id<MTL4Compiler>)compiler;
- (void)setStatus:(MTL4CompilerTaskStatus)status;
- (void)setBlock:(NS_RELEASES_ARGUMENT id)block;
- (void)setHasNoPendingCompletionHandlers;
@end

NS_ASSUME_NONNULL_END
