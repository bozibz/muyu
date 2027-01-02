// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Archive4.h"
#import "Compiler4.h"

@implementation AdrenoArchive4 {
    AdrenoCompiler4 *_compiler;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device url:(NSURL *)url error:(NSError **)error {
    if (!(self = [super init])) return nil;
    MTLBinaryArchiveDescriptor *descriptor = [MTLBinaryArchiveDescriptor new];
    descriptor.url = url;
    if (!(_binaries = [device newBinaryArchiveWithDescriptor:descriptor error:error])) return nil;
    _compiler = [[AdrenoCompiler4 alloc] initWithDevice:device descriptor:[MTL4CompilerDescriptor new]];
    _compiler->_only = _binaries;
    return self;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor
                                            dynamicLinkingDescriptor:(MTL4PipelineStageDynamicLinkingDescriptor *)linking
                                                               error:(NSError **)error {
    return [_compiler newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:linking compilerTaskOptions:nil error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTL4ComputePipelineDescriptor *)descriptor error:(NSError **)error {
    return [_compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor
                                          dynamicLinkingDescriptor:(MTL4RenderPipelineDynamicLinkingDescriptor *)linking
                                                             error:(NSError **)error {
    return [_compiler newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:linking compilerTaskOptions:nil error:error];
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTL4PipelineDescriptor *)descriptor error:(NSError **)error {
    return [_compiler newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:error];
}
// Which is its source, see LinkedFunctions.h: there is nothing to look for.
- (id<MTL4BinaryFunction>)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor error:(NSError **)error {
    return [_compiler newBinaryFunctionWithDescriptor:descriptor compilerTaskOptions:nil error:error];
}

@end
