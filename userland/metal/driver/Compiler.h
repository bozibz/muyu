// SPDX-License-Identifier: BSD-2-Clause-Patent
// How functions get compiled: Metal asks the device for a key, looks the function up under it in its cache, and has its compiler
// service run the plug-in in this bundle when it is not there.
#pragma once
#import "Device.h"

#include <optional>

NS_ASSUME_NONNULL_BEGIN

// One function as the compiler plug-in returned it.
@interface AdrenoFunctionVariant : MTLFunctionVariant {
@public
    shader::CompiledStage _compiled;                   // what _output begins with
    NSData *_output;
}
@end

// Everything the machine code of a stage depends on outside its function. These bytes are the driver's part of Metal's cache key.
shader::CompileKey vertexKey(MTLRenderPipelineDescriptor *descriptor, AdrenoFunctionVariant *_Nullable fragment);
shader::CompileKey fragmentKey(MTLRenderPipelineDescriptor *descriptor);
shader::CompileKey objectKey(MTLRenderPipelineDescriptor *descriptor);
shader::CompileKey meshKey(MTLRenderPipelineDescriptor *descriptor, AdrenoFunctionVariant *_Nullable fragment);
shader::CompileKey tileKey(MTLTileRenderPipelineDescriptor *descriptor);
shader::CompileKey compileKey(MTLComputePipelineDescriptor *descriptor);

// How ATTACHMENT holds what is written to it; nothing when blending leaves no way to.
std::optional<shader::ColorCode> colorCode(MTLRenderPipelineColorAttachmentDescriptor *attachment);

// Runs MAKE, which makes a pipeline whose TEXTURES hold codes. Metal asks for keys on the thread that makes a pipeline.
id _Nullable makeForCodedTextures(uint64_t textures, NS_NOESCAPE id _Nullable (^make)(void));

NS_ASSUME_NONNULL_END
