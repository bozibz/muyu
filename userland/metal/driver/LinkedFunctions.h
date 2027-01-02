// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which functions the stages of a pipeline may call. The GPU has no call that leaves a program, so a stage is compiled together with all it
// may call. A "binary" function, which an application had compiled on its own, keeps its source: linking one in is linking its source in.
#pragma once
#import "Pipeline.h"

NS_ASSUME_NONNULL_BEGIN

// One of Metal 4.
@interface AdrenoBinaryFunction : _MTL4BinaryFunction {
@public
    id<MTLFunction> _function;
}
- (instancetype)initWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor function:(id<MTLFunction>)function;
@end
NSArray<id<MTLFunction>> *_Nullable sourcesOf(NSArray<id<MTL4BinaryFunction>> *_Nullable functions);

// LINKED with BINARY functions too, if there are any.
MTLLinkedFunctions *_Nullable linkMore(MTLLinkedFunctions *_Nullable linked, NSArray<id<MTLFunction>> *_Nullable binary);
// DESCRIPTOR, or a copy in which the binary functions are among those to link from source.
MTLComputePipelineDescriptor *linkedFromSource(MTLComputePipelineDescriptor *descriptor);
MTLRenderPipelineDescriptor *linkedFromSource(MTLRenderPipelineDescriptor *descriptor);
MTLTileRenderPipelineDescriptor *linkedFromSource(MTLTileRenderPipelineDescriptor *descriptor);

// What FUNCTION and those linked with it import, PRELOADED before the libraries they were made with, as it follows a shader::CompileKey.
NSData *_Nullable dynamicLibraries(id<MTLFunction> _Nullable function, MTLLinkedFunctions *_Nullable linked,
                                   NSArray<id<MTLDynamicLibrary>> *_Nullable preloaded);

uint64_t newOrigin();                                  // of a pipeline's kernel or vertex function; the next one is its fragment function's

@interface AdrenoComputePipeline (LinkedFunctions)
@end
@interface AdrenoRenderPipeline (LinkedFunctions)
@end
@interface AdrenoDevice (LinkedFunctions)
@end

NS_ASSUME_NONNULL_END
