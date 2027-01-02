// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "LinkedFunctions.h"
#include "PipelineVariants.h"
#import "Recording.h"
#include "Hazards.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <math.h>
#include <mutex>

namespace {

// ---- stages

// The machine code of one function on the GPU.
class LoadedStage {
public:
    LoadedStage() = default;
    LoadedStage(const LoadedStage &) = delete;

    bool load(adreno::Device *gpu, NSData *output) {
        _gpu = gpu;
        const auto *compiled = static_cast<const shader::CompiledStage *>(output.bytes);
        const auto *code = reinterpret_cast<const uint8_t *>(compiled + 1);
        size_t left = output.length - sizeof *compiled;
        for (uint32_t bytes : compiled->codeBytes) {
            if (!bytes) break;
            if (bytes > left) return false;
            adreno::ShaderCode *one = adreno::loadShader(gpu, {code, bytes});
            if (!one) return false;
            _code.push_back(one);
            code += bytes;
            left -= bytes;
        }
        for (uint32_t slots = compiled->arguments.samplers >> 16; slots; slots &= slots - 1) {
            const int i = std::countr_zero(slots);
            const uint32_t slot = adreno::reserveSampler(gpu, compiled->constantSampler[i]);
            if (!slot) return false;
            _samplers.push_back(slot);
            _interface.constantSamplers[i] = slot;
        }
        _interface.arguments = compiled->arguments;
        _interface.directTextures = compiled->directTextures;
        _interface.directSamplers = compiled->directSamplers;
        return !_code.empty();
    }
    ~LoadedStage() {
        for (adreno::ShaderCode *one : _code) adreno::freeShader(_gpu, one);
        for (uint32_t slot : _samplers) adreno::releaseSlot(_gpu, slot);
    }

    const StageInterface &interface() const { return _interface; }
    size_t parts() const { return _code.size(); }
    adreno::ShaderLink link(size_t part) const { return adreno::link(_code[part]); }

private:
    adreno::Device *_gpu = nullptr;
    std::vector<adreno::ShaderCode *> _code;
    std::vector<uint32_t> _samplers;
    StageInterface _interface = {};
};

VkPipelineShaderStageCreateInfo stageInfo(const adreno::ShaderLink &link, VkShaderStageFlagBits stage) {
    return {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &link, .stage = stage, .pName = "main"};
}

// Null without memory for it.
VkPipeline makeCompute(adreno::Device *gpu, const adreno::ShaderLink &link) {
    const VkComputePipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
        .stage = stageInfo(link, VK_SHADER_STAGE_COMPUTE_BIT),
        .layout = gpu->layout,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    vkCreateComputePipelines(gpu->handle, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    return pipeline;
}

KernelFunction kernelFunction(adreno::Device *gpu, const LoadedStage &stage, const shader::CompiledStage &compiled) {
    return {
        .pipeline = makeCompute(gpu, stage.link(0)),
        .interface = stage.interface(),
        .requiredThreads = MTLSizeMake(compiled.threads[0], compiled.threads[1], compiled.threads[2]),
        .threadgroupBytes = compiled.threadgroupBytes,
        .mostThreads = compiled.maxTotalThreads,
        .executionWidth = compiled.threadExecutionWidth,
    };
}

// ---- fixed function state

VkBlendFactor blendFactor(MTLBlendFactor factor) {
    static constexpr VkBlendFactor all[] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    return all[factor];
}

VkPipelineColorBlendAttachmentState blendState(MTLRenderPipelineColorAttachmentDescriptor *attachment) {
    const MTLColorWriteMask mask = attachment.writeMask;
    return {
        .blendEnable = attachment.blendingEnabled && format::info(attachment.pixelFormat).values == format::Values::Float,
        .srcColorBlendFactor = blendFactor(attachment.sourceRGBBlendFactor),
        .dstColorBlendFactor = blendFactor(attachment.destinationRGBBlendFactor),
        .colorBlendOp = VkBlendOp(attachment.rgbBlendOperation),      // the two have the same values
        .srcAlphaBlendFactor = blendFactor(attachment.sourceAlphaBlendFactor),
        .dstAlphaBlendFactor = blendFactor(attachment.destinationAlphaBlendFactor),
        .alphaBlendOp = VkBlendOp(attachment.alphaBlendOperation),
        .colorWriteMask = (mask & MTLColorWriteMaskRed ? VK_COLOR_COMPONENT_R_BIT : 0u) |
                          (mask & MTLColorWriteMaskGreen ? VK_COLOR_COMPONENT_G_BIT : 0u) |
                          (mask & MTLColorWriteMaskBlue ? VK_COLOR_COMPONENT_B_BIT : 0u) |
                          (mask & MTLColorWriteMaskAlpha ? VK_COLOR_COMPONENT_A_BIT : 0u),
    };
}
static_assert(int(MTLBlendOperationAdd) == VK_BLEND_OP_ADD && int(MTLBlendOperationReverseSubtract) == VK_BLEND_OP_REVERSE_SUBTRACT &&
              int(MTLBlendOperationMin) == VK_BLEND_OP_MIN && int(MTLBlendOperationMax) == VK_BLEND_OP_MAX);

VkLogicOp logicOp(MTLLogicOperation operation) {
    static constexpr VkLogicOp all[] = {
        VK_LOGIC_OP_CLEAR, VK_LOGIC_OP_SET, VK_LOGIC_OP_COPY, VK_LOGIC_OP_COPY_INVERTED, VK_LOGIC_OP_NO_OP, VK_LOGIC_OP_INVERT,
        VK_LOGIC_OP_AND, VK_LOGIC_OP_NAND, VK_LOGIC_OP_OR, VK_LOGIC_OP_NOR, VK_LOGIC_OP_XOR, VK_LOGIC_OP_EQUIVALENT,
        VK_LOGIC_OP_AND_REVERSE, VK_LOGIC_OP_AND_INVERTED, VK_LOGIC_OP_OR_REVERSE, VK_LOGIC_OP_OR_INVERTED,
    };
    return all[operation];
}

// GL_SAMPLE_COVERAGE and GL_SAMPLE_MASK.
VkSampleMask sampleMask(MTLRenderPipelineDescriptor *descriptor) {
    if (descriptor.sampleCoverage >= 1) return VkSampleMask(descriptor.sampleMask);       // also OpenGL without GL_SAMPLE_COVERAGE, whatever the inversion
    const uint32_t covered = (1u << lroundf(descriptor.sampleCoverage * float(descriptor.rasterSampleCount))) - 1;
    return VkSampleMask(descriptor.sampleMask) & (descriptor.sampleCoverageInvert ? ~covered : covered);
}

struct VertexInput {
    std::vector<VkVertexInputAttributeDescription> attributes;
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputBindingDivisorDescription> divisors;
};

VkFormat attributeFormat(MTLVertexDescriptor *descriptor, const shader::CompiledStage &vertex, unsigned location) {
    return format::vertex(descriptor.attributes[location].format, vertex.floatAttributes >> location & 1);
}

// The attributes that the function fetches. A buffer keeps its Metal index as its first binding.
bool vertexInput(MTLVertexDescriptor *descriptor, const shader::CompiledStage &vertex, VertexInput &input, VertexBuffers &buffers) {
    input = {};
    buffers = {};
    std::vector<turnip_vertex_input::AttributeSpec> specs;
    forEachBit(vertex.vertexAttributes, [&](unsigned location) {
        MTLVertexAttributeDescriptor *attribute = descriptor.attributes[location];
        specs.push_back({location, uint32_t(attribute.bufferIndex), attribute.offset});
    });
    std::vector<turnip_vertex_input::PackedAttribute> packed;
    if (!turnip_vertex_input::packVertexWindows(specs, packed, buffers)) return false;
    input.attributes.reserve(packed.size());
    for (const auto &attr : packed) {
        input.attributes.push_back({attr.location, attr.binding, attributeFormat(descriptor, vertex, attr.location), attr.relativeOffset});
    }
    for (uint32_t used = buffers.used; used; used &= used - 1) {
        const uint32_t binding = std::countr_zero(used);
        MTLVertexBufferLayoutDescriptor *layout = descriptor.layouts[buffers.sources[binding]];
        const bool perVertex = layout.stepFunction == MTLVertexStepFunctionPerVertex;
        // Instances a stride of zero apart all fetch the first element. A divisor of zero would fetch that of the base instance.
        const bool constant = layout.stepFunction == MTLVertexStepFunctionConstant;
        const bool dynamic = layout.stride == MTLBufferLayoutStrideDynamic && !constant;
        const uint32_t stride = dynamic || constant ? 0 : uint32_t(layout.stride);
        input.bindings.push_back({binding, stride, perVertex ? VK_VERTEX_INPUT_RATE_VERTEX : VK_VERTEX_INPUT_RATE_INSTANCE});
        buffers.strides[binding] = stride;
        if (dynamic) buffers.dynamicStrides |= 1u << binding;
        if (!perVertex) input.divisors.push_back({binding, constant ? 1 : uint32_t(layout.stepRate)});
    }
    return true;
}

// Whatever Metal sets on an encoder or in its pass.
constexpr VkDynamicState dynamicStates[] = {
    VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
    VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
    VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT,
    VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_BOUNDS,
    VK_DYNAMIC_STATE_POLYGON_MODE_EXT, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_ENABLE_EXT, VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT,
};

NSString *stageProblem(NSData *output, const shader::CompileKey &key) {
    if (output.length < sizeof(shader::CompiledStage)) return @"the compiler returned no code";
    shader::CompiledStage compiled;
    [output getBytes:&compiled length:sizeof compiled];
    return compiled.key == key ? nil : @"the compiler returned code for another pipeline";
}

// All that can keep compiled code from becoming a pipeline. Metal's error has this text, and the same code as one of the compiler's.
NSString *const noMemory = @"out of memory for the pipeline";

// Commands set no textures and samplers, so the only ones there are come with the function.
std::vector<uint32_t> recordForCommands(const StageInterface &function) {
    const shader::Arguments &arguments = function.arguments;
    std::vector<uint32_t> record(arguments.bytes() / sizeof(uint32_t));
    forEachBit(arguments.samplers >> 16, [&](unsigned i) {
        record[arguments.samplerOffset(16 + i) / sizeof(uint32_t)] = function.constantSamplers[i];
    });
    return record;
}

NSString *const uncoded = @"a texture of video or an extended range that the function cannot be compiled for";
NSString *const tooWide = @"a threadgroup of no threads, or of more than the pipeline allows";

// The variant for what is WANTED of the pipeline that MAKE compiles again for coded TEXTURES; without one RECORDING fails, for the reason
// REFUSAL.
template <typename Pipeline, typename Make>
Pipeline *_Nullable findVariant(PipelineVariants<Pipeline *> &variants, uint64_t wanted, uint64_t textures, NSString *refusal,
                                Recording &recording, Make make) {
    const std::optional<Pipeline *> found = variants.find(wanted, [&]() -> std::optional<Pipeline *> {
        __block NSError *error = nil;
        Pipeline *made = makeForCodedTextures(textures, ^id { return make(&error); });
        if (!made && [error.localizedDescription isEqualToString:noMemory]) return std::nullopt;
        return made;
    });
    if (!found) recording.failWithoutMemoryFor(@"a pipeline");
    else if (!*found) recording.fail(refusal);
    return found.value_or(nil);
}

}  // namespace

// ---- render pipelines

@implementation AdrenoRenderPipeline {
    LoadedStage _objectStage, _vertexStage, _fragmentStage, _tileStage;
    PipelineVariants<AdrenoRenderPipeline *> _coded;
    adreno::Allocation _chosen;                        // with _forCommands
    std::atomic<bool> _known;                          // to shaders, by its ID
    shader::CompiledStage _vertexCode;
    VkPipeline _rated;                                 // see pipelineForRates, once one asked for it
    std::once_flag _ratedOnce;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device
                    descriptor:(MTLRenderPipelineDescriptor *)descriptor
                        object:(AdrenoFunctionVariant *)object
                        vertex:(AdrenoFunctionVariant *)vertex
                      fragment:(AdrenoFunctionVariant *)fragment
                         error:(NSString **)error {
    if (!(self = [super initWithDevice:device pipelineStateDescriptor:descriptor])) return nil;
    _device = device;
    _descriptor = [descriptor copy];
    _origin = newOrigin();
    const bool meshed = descriptor.meshFunction != nil;
    NSString *problem = stageProblem(vertex->_output, meshed ? meshKey(descriptor, fragment) : vertexKey(descriptor, fragment));
    if (!problem && object) problem = stageProblem(object->_output, objectKey(descriptor));
    if (!problem && fragment) {
        // The coded textures were asked for on another thread than this, if Metal chose to.
        shader::CompileKey key = fragmentKey(descriptor);
        key.codedTextures = fragment->_compiled.key.codedTextures;
        problem = stageProblem(fragment->_output, key);
    }
    for (unsigned i = 0; i < 8 && !problem; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *color = descriptor.colorAttachments[i];
        if (!colorCode(color)) problem = @"BGR10_XR cannot be blended with these factors";
        else if (!format::takesSamples(format::info(color.pixelFormat), descriptor.rasterSampleCount))
            problem = [NSString stringWithFormat:@"pixel format %lu does not take %lu samples", color.pixelFormat, descriptor.rasterSampleCount];
    }
    forEachBit(vertex->_compiled.vertexAttributes, [&](unsigned location) {
        if (!problem && !attributeFormat(descriptor.vertexDescriptor, vertex->_compiled, location))
            problem = [NSString stringWithFormat:@"attribute %u cannot be fetched from vertex format %lu", location,
                                                 descriptor.vertexDescriptor.attributes[location].format];
    });
    if (!problem && !meshed) {
        VertexInput checkInput;
        VertexBuffers checkBuffers;
        if (!vertexInput(descriptor.vertexDescriptor, vertex->_compiled, checkInput, checkBuffers))
            problem = @"vertex attributes need more than 32 buffer offset windows";
    }
    _ordered = fragment && (fragment->_compiled.readsAttachments || fragment->_compiled.ordered);
    _vertexCode = vertex->_compiled;
    if (descriptor.maxVertexAmplificationCount > 2) problem = @"vertices of more than two views are not supported";
    if (!problem && (!_vertexStage.load(device->_gpu, vertex->_output) || (fragment && !_fragmentStage.load(device->_gpu, fragment->_output)) ||
                     (object && !_objectStage.load(device->_gpu, object->_output)) ||
                     !(_pipeline = [self makePipelineWithVertex:_vertexCode rated:false])))
        problem = noMemory;
    if (!problem && meshed) {
        _mesh = kernelFunction(device->_gpu, _vertexStage, vertex->_compiled);
        _corners = vertex->_compiled.corners;
        _sharesVertices = vertex->_compiled.sharesVertices;
        if (object) {
            _object = kernelFunction(device->_gpu, _objectStage, object->_compiled);
            _payloadBytes = object->_compiled.meshBytes;
        }
        if (!_mesh.pipeline || (object && !_object.pipeline)) problem = noMemory;
    }
    if (problem) {
        if (error) *error = problem;
        return nil;
    }
    if (!meshed) _vertex = _vertexStage.interface();
    _fragment = _fragmentStage.interface();
    for (unsigned i = 0; i < 8 && fragment; i++) {
        const shader::CompiledStage &compiled = fragment->_compiled;
        const bool writes = compiled.writesAttachments >> i & 1 && descriptor.colorAttachments[i].writeMask != MTLColorWriteMaskNone;
        if (writes || compiled.readsAttachments >> i & 1) _usedColors |= 1 << i;
    }
    _takesCommands = vertex->_compiled.key.takesCommands;
    _amplifies = descriptor.maxVertexAmplificationCount > 1;
    _factorStep = descriptor.tessellationFactorStepFunction;
    _scalesFactors = descriptor.tessellationFactorScaleEnabled;
    _mostFactor = float(descriptor.maxTessellationFactor);
    _imageblockBytes = fragment ? fragment->_compiled.imageblockBytes : 0;
    if (!self.refusalForCommands && ![self makeForCommands]) {
        if (error) *error = noMemory;
        return nil;
    }
    return self;
}

// Metal reads and writes attachments of every format as colours. Here a tile function does that as compute functions do with images.
- (instancetype)initWithDevice:(AdrenoDevice *)device
                tileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                          tile:(AdrenoFunctionVariant *)tile
                         error:(NSString **)error {
    if (!(self = [super initWithDeviceAndTileDesc:device tilePipelineStateDescriptor:descriptor])) return nil;
    _device = device;
    _tileDescriptor = [descriptor copy];
    _origin = newOrigin();
    const shader::CompiledStage &compiled = tile->_compiled;
    NSString *problem = stageProblem(tile->_output, tileKey(descriptor));
    _usedColors = compiled.readsAttachments | compiled.writesAttachments;
    _imageblockBytes = compiled.imageblockBytes;
    forEachBit(_usedColors, [&](unsigned i) {
        const MTLPixelFormat color = descriptor.colorAttachments[i].pixelFormat;
        const VkFormat format = format::info(color).format;
        if (!problem && format && !(format::features(device->_gpu->physical, format) & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT))
            problem = [NSString stringWithFormat:@"compute functions of this GPU, and so tile functions, do not write pixel format %lu", color];
    });
    if (!problem && (!_tileStage.load(device->_gpu, tile->_output) ||
                     !(_tile = kernelFunction(device->_gpu, _tileStage, compiled)).pipeline))
        problem = noMemory;
    if (!problem) return self;
    if (error) *error = problem;
    return nil;
}

- (NSString *)refusalForCommands {
    const auto takesTextures = [](const shader::Arguments &a) { return a.textures[0] || a.textures[1] || uint16_t(a.samplers); };
    if (!_takesCommands) return @"without supportIndirectCommandBuffers, or of patches with strides that it leaves open";
    if (_tessellation.vertices) return @"of patches";
    if (takesTextures(_vertex.arguments) || takesTextures(_fragment.arguments)) return @"with textures or samplers outside argument buffers";
    if (_vertexBuffers.shifted) return @"with vertex attribute offsets over 4095 bytes";
    if (_mapsColors) return @"whose colours the encoder maps";
    if (_amplifies) return @"that amplifies vertices";
    if (_ordered) return @"whose fragments wait for others or read the attachments";
    if (_fragment.arguments.readsPositions) return @"whose fragments ask for the sample positions of the pass";
    return _descriptor.rasterizationEnabled ? nil : @"without rasterization";
}
static std::mutex choosableLock;
static NSHashTable<AdrenoRenderPipeline *> *choosable;                  // those with _forCommands
static std::atomic<bool> copied;                       // whether a kernel copies commands that draw, with the pipelines the CPU chose

- (bool)makeForCommands __attribute__((objc_direct)) {
    const std::vector<uint32_t> records[] = {recordForCommands(_vertex), recordForCommands(_fragment)};
    const auto has = [](MTLPixelFormat format) { return format != MTLPixelFormatInvalid; };
    const adreno::ChosenPipeline chosen = {
        .pipeline = _pipeline,
        .vertexRecord = records[0],
        .fragmentRecord = records[1],
        .strides = _vertexBuffers.strides,
        .ownStrides = _vertexBuffers.used & ~_vertexBuffers.dynamicStrides,
        .onlyStencil = has(_descriptor.stencilAttachmentPixelFormat) && !has(_descriptor.depthAttachmentPixelFormat),
    };
    if (!adreno::makeRenderPipeline(_device->_gpu, chosen, &_chosen)) return false;
    _forCommands = static_cast<const shader::RenderPipeline *>(_chosen.contents);
    std::lock_guard lock(choosableLock);
    if (!choosable) choosable = [NSHashTable weakObjectsHashTable];
    [choosable addObject:self];
    return true;
}
- (uint64_t)addressForCommands {
    NSString *refusal = copied ? self.refusalForCommands : nil;
    if (refusal) logRefusal([@"copies that a kernel makes of commands with a render pipeline " stringByAppendingString:refusal]);
    return _chosen.address;
}

- (MTLResourceID)gpuResourceID {
    if (NSString *refusal = self.refusalForCommands) {
        logRefusal([@"the resource ID of a render pipeline " stringByAppendingString:refusal]);
        return {};
    }
    _known = true;
    return {_chosen.address};
}
AdrenoRenderPipeline *chosenPipeline(AdrenoDevice *device, NSUInteger samples) {
    std::lock_guard lock(choosableLock);
    for (AdrenoRenderPipeline *one in choosable)
        if ((one->_known || copied) && one->_device == device && one->_descriptor.rasterSampleCount == samples) return one;
    return nil;
}
uint32_t disputedStrides(AdrenoDevice *device) {
    std::lock_guard lock(choosableLock);
    uint32_t own = 0, open = 0;
    for (AdrenoRenderPipeline *one in choosable) {
        if (!(one->_known || copied) || one->_device != device) continue;
        open |= one->_vertexBuffers.dynamicStrides;
        own |= one->_vertexBuffers.used & ~one->_vertexBuffers.dynamicStrides;
    }
    return own & open;
}

// Null without memory for it.
- (VkPipeline)makePipelineWithVertex:(const shader::CompiledStage &)vertex rated:(bool)rated {
    MTLRenderPipelineDescriptor *descriptor = _descriptor;
    _tessellation = vertex.key.tessellation;

    static constexpr VkShaderStageFlagBits vertexParts[] = {
        VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
    };
    adreno::ShaderLink links[4];
    VkPipelineShaderStageCreateInfo stages[4];
    uint32_t stageCount = 0;
    const size_t first = vertex.key.stage == shader::Stage::Mesh;       // whose own code is no part of this
    for (size_t part = first; part < _vertexStage.parts(); part++, stageCount++) {
        links[stageCount] = _vertexStage.link(part);
        stages[stageCount] = stageInfo(links[stageCount], vertexParts[part - first]);
    }
    if (_fragmentStage.parts()) {
        links[stageCount] = _fragmentStage.link(0);
        stages[stageCount] = stageInfo(links[stageCount], VK_SHADER_STAGE_FRAGMENT_BIT);
        stageCount++;
    }

    VertexInput input;
    if (!vertexInput(descriptor.vertexDescriptor, vertex, input, _vertexBuffers)) return VK_NULL_HANDLE;
    const VkPipelineVertexInputDivisorStateCreateInfo divisorState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO,
        .vertexBindingDivisorCount = uint32_t(input.divisors.size()),
        .pVertexBindingDivisors = input.divisors.data(),
    };
    const VkPipelineVertexInputStateCreateInfo inputState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = input.divisors.empty() ? nullptr : &divisorState,
        .vertexBindingDescriptionCount = uint32_t(input.bindings.size()),
        .pVertexBindingDescriptions = input.bindings.data(),
        .vertexAttributeDescriptionCount = uint32_t(input.attributes.size()),
        .pVertexAttributeDescriptions = input.attributes.data(),
    };
    const VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = _tessellation.vertices ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    const VkPipelineTessellationStateCreateInfo tessellation = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO,
        .patchControlPoints = 1,                       // the patch's index, see shader::TessellationFactors
    };
    const VkPipelineViewportStateCreateInfo viewport = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    const VkPipelineRasterizationStateCreateInfo rasterization = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .rasterizerDiscardEnable = !descriptor.rasterizationEnabled,
    };
    const VkSampleMask samples = sampleMask(descriptor);
    const VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VkSampleCountFlagBits(descriptor.rasterSampleCount),
        .pSampleMask = &samples,
        .alphaToCoverageEnable = descriptor.alphaToCoverageEnabled,
        .alphaToOneEnable = descriptor.alphaToOneEnabled,
    };
    const VkPipelineDepthStencilStateCreateInfo depthStencil = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};

    VkPipelineColorBlendAttachmentState blend[8];
    VkFormat formats[8];
    uint32_t colors = 0;
    for (uint32_t i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *attachment = descriptor.colorAttachments[i];
        formats[i] = format::info(attachment.pixelFormat).format;
        blend[i] = blendState(attachment);
        if (formats[i] != VK_FORMAT_UNDEFINED) colors = i + 1;
    }
    const VkPipelineColorBlendStateCreateInfo blendInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        // Overlapping fragments take turns, which costs a flush each, so only where one reads what the last one wrote.
        .flags = _ordered ? VkPipelineColorBlendStateCreateFlags(VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT)
                          : 0,
        .logicOpEnable = descriptor.logicOperationEnabled,
        .logicOp = logicOp(descriptor.logicOperation),
        .attachmentCount = colors,
        .pAttachments = blend,
    };
    const VkPipelineDynamicStateCreateInfo dynamic = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = std::size(dynamicStates),
        .pDynamicStates = dynamicStates,
    };
    const format::Info &depth = format::info(descriptor.depthAttachmentPixelFormat), &stencil = format::info(descriptor.stencilAttachmentPixelFormat);
    const VkPipelineRenderingCreateInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = colors,
        .pColorAttachmentFormats = formats,
        .depthAttachmentFormat = depth.aspects & VK_IMAGE_ASPECT_DEPTH_BIT ? depth.format : VK_FORMAT_UNDEFINED,
        .stencilAttachmentFormat = stencil.aspects & VK_IMAGE_ASPECT_STENCIL_BIT ? stencil.format : VK_FORMAT_UNDEFINED,
    };
    const VkPipelineFragmentShadingRateStateCreateInfoKHR rate = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR,
        .pNext = &rendering,
        .fragmentSize = {1, 1},
        .combinerOps = {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR},
    };
    const VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = rated ? static_cast<const void *>(&rate) : &rendering,
        .flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT |
                 (rated ? VkPipelineCreateFlags(VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR) : 0),
        .stageCount = stageCount,
        .pStages = stages,
        .pVertexInputState = &inputState,
        .pInputAssemblyState = &assembly,
        .pTessellationState = &tessellation,
        .pViewportState = &viewport,
        .pRasterizationState = &rasterization,
        .pMultisampleState = &multisample,
        .pDepthStencilState = &depthStencil,
        .pColorBlendState = &blendInfo,
        .pDynamicState = &dynamic,
        .layout = _device->_gpu->layout,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    vkCreateGraphicsPipelines(_device->_gpu->handle, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
    return pipeline;
}

// Fragments that take turns, or that read or write what is kept for their own pixel, stay as large as a pixel. So do all others without
// memory for the pipeline.
- (VkPipeline)pipelineForRates {
    std::call_once(_ratedOnce, [&] {
        if (!_ordered) _rated = [self makePipelineWithVertex:_vertexCode rated:true];
    });
    return _rated ?: _pipeline;
}

- (void)dealloc {
    if (_forCommands) adreno::free(_device->_gpu, _chosen);
    for (VkPipeline pipeline : {_pipeline, _rated, _object.pipeline, _mesh.pipeline, _tile.pipeline})
        if (pipeline) vkDestroyPipeline(_device->_gpu->handle, pipeline, nullptr);
}

- (AdrenoRenderPipeline *)pipelineForCodedTextures:(uint64_t)codedTextures in:(Recording &)recording {
    if (codedTextures == _fragment.arguments.codedTextures) return self;
    return findVariant(_coded, codedTextures, codedTextures, uncoded, recording, [&](NSError **error) {
        AdrenoRenderPipeline *made = (id)[self->_device newRenderPipelineStateWithDescriptor:self->_descriptor options:MTLPipelineOptionNone reflection:nil error:error];
        return made && made->_fragment.arguments.codedTextures == codedTextures ? made : nil;
    });
}

- (NSUInteger)maxTotalThreadsPerThreadgroup { return _tileDescriptor.maxTotalThreadsPerThreadgroup ?: _tile.mostThreads; }
- (MTLSize)requiredThreadsPerTileThreadgroup { return _tile.requiredThreads; }
- (NSUInteger)imageblockSampleLength {
    NSUInteger bytes = _imageblockBytes;
    for (unsigned i = 0; i < 8; i++)
        bytes += format::info(_tileDescriptor ? _tileDescriptor.colorAttachments[i].pixelFormat : _descriptor.colorAttachments[i].pixelFormat).blockBytes;
    return bytes;
}
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)size {
    const NSUInteger samples = _tileDescriptor ? _tileDescriptor.rasterSampleCount : _descriptor.rasterSampleCount;
    return size.width * size.height * size.depth * std::max<NSUInteger>(samples, 1) * self.imageblockSampleLength;
}
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return _descriptor.maxTotalThreadsPerObjectThreadgroup ?: _object.mostThreads; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return _descriptor.maxTotalThreadsPerMeshThreadgroup ?: _mesh.mostThreads; }
- (NSUInteger)objectThreadExecutionWidth { return _object.executionWidth; }
- (NSUInteger)meshThreadExecutionWidth { return _mesh.executionWidth; }
- (MTLSize)requiredThreadsPerObjectThreadgroup { return _object.requiredThreads; }
- (MTLSize)requiredThreadsPerMeshThreadgroup { return _mesh.requiredThreads; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return _object.pipeline ? _mostLaunched ?: 1024 : 0; }      // the Mac family's

- (MTLRenderPipelineReflection *)reflection { return _reflection; }
- (MTL4PipelineDescriptor *)newRenderPipelineDescriptorForSpecialization { return [_unspecialized copy]; }

// What a debugger asks for.
REFUSED_OBJECT(functionReflectionWithFunctionDescriptor:(MTLFunctionDescriptor *)descriptor stage:(MTLRenderStages)stage)
REFUSED_OBJECT(reflectionForFunctionDescriptor:(MTLFunctionDescriptor *)descriptor)
REFUSED_OBJECT(newVertexShaderDebugInfo)
REFUSED_OBJECT(newFragmentShaderDebugInfo)

@end

// ---- compute pipelines

@implementation AdrenoComputePipeline {
    LoadedStage _stage;
    NSUInteger _executionWidth;
    NSUInteger _fitting;                               // the threads this code has registers for
    bool _doubleThreadsize;                            // compiled as THREAD128 (128-lane waves)
    VkPipeline _commandPipeline;                       // the function as commands run it
    adreno::Allocation _chosen;                        // with _forCommands
    PipelineVariants<AdrenoComputePipeline *> _coded, _wide, _commanded;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device
                    descriptor:(MTLComputePipelineDescriptor *)descriptor
                        kernel:(AdrenoFunctionVariant *)kernel
                         error:(NSString **)error {
    if (!(self = [super initWithDevice:device pipelineStateDescriptor:descriptor])) return nil;
    _device = device;
    _descriptor = [descriptor copy];
    _origin = newOrigin();
    const shader::CompiledStage &compiled = kernel->_compiled;
    shader::CompileKey key = compileKey(descriptor);
    key.codedTextures = compiled.key.codedTextures;
    NSString *problem = stageProblem(kernel->_output, key);
    if (!problem && !_stage.load(device->_gpu, kernel->_output)) problem = noMemory;
    if (!problem && !((_pipeline = makeCompute(device->_gpu, _stage.link(0))) && (!key.takesCommands || [self makeForCommands:compiled])))
        problem = noMemory;
    if (problem) {
        if (error) *error = problem;
        return nil;
    }
    _kernel = _stage.interface();
    _requiredThreads = MTLSizeMake(compiled.threads[0], compiled.threads[1], compiled.threads[2]);
    _threadgroupBytes = compiled.threadgroupBytes;
    _imageblockBytes = compiled.imageblockBytes;
    _executionWidth = compiled.threadExecutionWidth;
    _fitting = compiled.maxTotalThreads;
    _doubleThreadsize = compiled.doubleThreadsize;
    if (compiled.copiesDraws) copied = true;
    return self;
}

- (bool)makeForCommands:(const shader::CompiledStage &)compiled __attribute__((objc_direct)) {
    StageInterface interface = _stage.interface();
    const bool bound = interface.arguments.threadgroupBuffers;
    interface.arguments = interface.arguments.ofCommands();
    const std::vector<uint32_t> record = recordForCommands(interface);
    if (!(_commandPipeline = makeCompute(_device->_gpu, _stage.link(1)))) return false;
    if (!adreno::makeKernelPipeline(_device->_gpu, _commandPipeline, compiled.threadgroupBytes, bound, record, &_chosen)) return false;
    _forCommands = static_cast<const shader::KernelPipeline *>(_chosen.contents);
    return true;
}

- (void)dealloc {
    if (_forCommands) adreno::free(_device->_gpu, _chosen);
    for (VkPipeline pipeline : {_pipeline, _commandPipeline})
        if (pipeline) vkDestroyPipeline(_device->_gpu->handle, pipeline, nullptr);
}

- (MTLResourceID)gpuResourceID {
    if (!_forCommands) logRefusal(@"the resource ID of a compute pipeline without supportIndirectCommandBuffers");
    return {_chosen.address};
}
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _descriptor.maxTotalThreadsPerThreadgroup ?: _fitting; }
- (NSUInteger)threadExecutionWidth { return _executionWidth; }
- (NSUInteger)staticThreadgroupMemoryLength { return _threadgroupBytes; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)size { return size.width * size.height * size.depth * _imageblockBytes; }
- (MTLComputePipelineReflection *)reflection { return _reflection; }
- (MTLSize)requiredThreadsPerThreadgroup { return _requiredThreads; }
- (NSInteger)forwardProgressUsage { return 0; }

- (AdrenoComputePipeline *)pipelineForCodedTextures:(uint64_t)codedTextures in:(Recording &)recording {
    if (codedTextures == _kernel.arguments.codedTextures) return self;
    return findVariant(_coded, codedTextures, codedTextures, uncoded, recording, [&](NSError **error) {
        AdrenoComputePipeline *made = [self makeWith:self->_descriptor error:error];
        return made && made->_kernel.arguments.codedTextures == codedTextures ? made : nil;
    });
}
- (AdrenoComputePipeline *)makeWith:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error __attribute__((objc_direct)) {
    return (id)[_device newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
}

- (AdrenoComputePipeline *)pipelineForCommandsIn:(Recording &)recording {
    if (_forCommands) return self;
    static NSString *const refusal = @"a compute function that a command cannot run";
    return findVariant(_commanded, 0, _kernel.arguments.codedTextures, refusal, recording, [&](NSError **error) {
        MTLComputePipelineDescriptor *commanded = [self->_descriptor copy];
        commanded.supportIndirectCommandBuffers = YES;
        return [self makeWith:commanded error:error];
    });
}

- (bool)takesThreadgroup:(MTLSize)size {
    const NSUInteger threads = size.width * size.height * size.depth;
    if (!threads || threads > _fitting) return false;
    return !_doubleThreadsize || _requiredThreads.width != 0 || threads > shader::singleWaveThreads;
}

// A program that does not ask for the maximum may dispatch more threads than the code has registers for. Then the same function is compiled
// for just that size, slower but whole. What does not fit on a core even so would wait at its first barrier for ever.
// Likewise, a variable-size kernel compiled for THREAD128 wastes half of every wave when dispatched with <= 64 threads; specialize it once
// for that size so the compiler emits THREAD64 (falling back to self if optional specialization cannot be created).
- (AdrenoComputePipeline *)pipelineForThreadgroup:(MTLSize)size in:(Recording &)recording {
    if ([self takesThreadgroup:size]) return self;
    const NSUInteger threads = size.width * size.height * size.depth;
    if (!threads || threads > shader::mostThreads) {
        recording.fail(tooWide);
        return nil;
    }
    const uint64_t packed = size.width | size.height << 16 | size.depth << 32;
    auto makeExact = [&](NSError **error) -> AdrenoComputePipeline * {
        MTLComputePipelineDescriptor *exact = [self->_descriptor copy];
        exact.requiredThreadsPerThreadgroup = size;
        exact.supportIndirectCommandBuffers = NO;
        AdrenoComputePipeline *made = [self makeWith:exact error:error];
        return made && threads <= made->_fitting ? made : nil;
    };
    if (threads > _fitting) return findVariant(_wide, packed, _kernel.arguments.codedTextures, tooWide, recording, makeExact);
    static const bool specializeWave64 = [] {
        const char *env = std::getenv("TURNIP_METAL_SPECIALIZE_WAVE64");
        return env && env[0] == '1' && env[1] == '\0';
    }();
    if (!specializeWave64) return self;
    const std::optional<AdrenoComputePipeline *> found = _wide.find(packed, [&]() -> std::optional<AdrenoComputePipeline *> {
        __block NSError *error = nil;
        AdrenoComputePipeline *made = makeForCodedTextures(_kernel.arguments.codedTextures, ^id { return makeExact(&error); });
        if (!made && [error.localizedDescription isEqualToString:noMemory]) return std::nullopt;
        return made;
    });
    return found && *found ? *found : self;
}

REFUSED_OBJECT(functionReflectionWithFunctionDescriptor:(MTLFunctionDescriptor *)descriptor)

@end
