// SPDX-License-Identifier: BSD-2-Clause-Patent
// The steps of Gpu.h with the objects of Metal 4.
#pragma once
#import "Gpu.h"

// What a program has one of.
struct Metal4 {
    id<MTL4CommandQueue> queue;
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4Compiler> compiler;
    id<MTLResidencySet> resident;
    id<MTLSharedEvent> done = [device newSharedEvent];
    uint64_t commits = 0;

    Metal4() {
        if (![device supportsFamily:MTLGPUFamilyMetal4]) refused(@"it is not of the family Metal4");
        NSError *error;
        queue = [device newMTL4CommandQueue];
        compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
        resident = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
        require(queue && allocator && compiler && resident && done, @"no queue, allocator, compiler, residency set or event: %@", error);
        [queue addResidencySet:resident];
    }
};
inline Metal4 &metal4() {
    static Metal4 all;
    return all;
}

// The GPU may use it from now on.
template <class T> T used(T resource) {
    [metal4().resident addAllocation:resource];
    [metal4().resident commit];
    return resource;
}
template <class T> id<MTLBuffer> usedBuffer(const std::vector<T> &values) { return used(buffer(values)); }

inline id<MTL4CommandBuffer> recorded(void (^record)(id<MTL4CommandBuffer>), id<MTL4CommandAllocator> allocator = metal4().allocator) {
    id<MTL4CommandBuffer> commands = [device newCommandBuffer];
    require(commands, @"no command buffer");
    [commands beginCommandBufferWithAllocator:allocator];
    record(commands);
    [commands endCommandBuffer];
    return commands;
}

// Commits them together, waits, and requires success.
inline void commit(const std::vector<id<MTL4CommandBuffer>> &all) {
    Metal4 &the = metal4();
    __block NSError *error;
    MTL4CommitOptions *options = [MTL4CommitOptions new];
    dispatch_semaphore_t told = dispatch_semaphore_create(0);
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        error = feedback.error;
        dispatch_semaphore_signal(told);
    }];
    [the.queue commit:all.data() count:all.size() options:options];
    [the.queue signalEvent:the.done value:++the.commits];
    require([the.done waitUntilSignaledValue:the.commits timeoutMS:10000], @"a commit never ends");
    require(!dispatch_semaphore_wait(told, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), @"a commit has no feedback");
    require(!error, @"a commit fails: %@", error);
}
inline void run(void (^record)(id<MTL4CommandBuffer>)) {
    @autoreleasepool { commit({recorded(record)}); }
}

inline id<MTL4ArgumentTable> table(NSUInteger buffers, NSUInteger textures = 0, NSUInteger samplers = 0, bool strides = false) {
    MTL4ArgumentTableDescriptor *descriptor = [MTL4ArgumentTableDescriptor new];
    descriptor.maxBufferBindCount = buffers;
    descriptor.maxTextureBindCount = textures;
    descriptor.maxSamplerStateBindCount = samplers;
    descriptor.supportAttributeStrides = strides;
    NSError *error;
    id<MTL4ArgumentTable> made = [device newArgumentTableWithDescriptor:descriptor error:&error];
    require(made, @"no argument table: %@", error);
    return made;
}

inline MTL4LibraryFunctionDescriptor *named(id<MTLLibrary> library, NSString *name) {
    MTL4LibraryFunctionDescriptor *descriptor = [MTL4LibraryFunctionDescriptor new];
    descriptor.library = library;
    descriptor.name = name;
    return descriptor;
}
inline MTL4RenderPipelineDescriptor *render4(id<MTLLibrary> functions, MTLPixelFormat format = MTLPixelFormatRGBA32Float) {
    MTL4RenderPipelineDescriptor *descriptor = [MTL4RenderPipelineDescriptor new];
    descriptor.vertexFunctionDescriptor = named(functions, @"v");
    descriptor.fragmentFunctionDescriptor = named(functions, @"f");
    descriptor.colorAttachments[0].pixelFormat = format;
    return descriptor;
}
inline id<MTLRenderPipelineState> made(MTL4RenderPipelineDescriptor *descriptor) {
    NSError *error;
    id<MTLRenderPipelineState> state = [metal4().compiler newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    require(state, @"no render pipeline: %@", error);
    return state;
}
inline id<MTLComputePipelineState> made(MTL4FunctionDescriptor *function, void (^configure)(MTL4ComputePipelineDescriptor *) = nil) {
    MTL4ComputePipelineDescriptor *descriptor = [MTL4ComputePipelineDescriptor new];
    descriptor.computeFunctionDescriptor = function;
    if (configure) configure(descriptor);
    NSError *error;
    id<MTLComputePipelineState> state = [metal4().compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];
    require(state, @"no compute pipeline: %@", error);
    return state;
}

inline MTL4RenderPassDescriptor *onto(id<MTLTexture> image, MTLClearColor clear = MTLClearColorMake(-1, -1, -1, -1)) {
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    pass.colorAttachments[0].texture = image;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = clear;
    return pass;
}
