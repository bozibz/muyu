// SPDX-License-Identifier: BSD-2-Clause-Patent
// A dynamic library is linked from its source (see LinkedFunctions.h), so there is nothing to compile it to.
#import "Device.h"

// Metal's own would have its compiler pack the AIR with what the driver compiled it to. The AIR alone is a file of a dynamic library too.
@interface AdrenoDynamicLibrary : _MTLDynamicLibrary
@end

@implementation AdrenoDynamicLibrary

- (BOOL)serializeToURL:(NSURL *)url options:(NSUInteger)options error:(NSError **)error {
    return [(NSData *)self.airData writeToURL:url options:NSDataWritingAtomic error:error];
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error { return [self serializeToURL:url options:0 error:error]; }

@end

@implementation AdrenoDevice (DynamicLibraries)

- (id<MTLDynamicLibrary>)_newDynamicLibraryWithDescriptor:(MTLDynamicLibraryDescriptorSPI *)descriptor
                                        computeDescriptor:(MTLComputePipelineDescriptor *)compute
                                                    error:(NSError **)error {
    return [[AdrenoDynamicLibrary alloc] initWithLibrary:descriptor.library binaryData:dispatch_data_empty device:self error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url options:(NSUInteger)options error:(NSError **)error {
    if (![self validateDynamicLibraryURL:url error:error]) return nil;
    return [[AdrenoDynamicLibrary alloc] initWithURL:url device:self options:options error:error];
}

@end
