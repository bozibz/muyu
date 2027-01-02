// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifdef TURNIP_METAL_HOST_TRANSFER_HOST_TEST
#include <stdint.h>
#include <vulkan/vulkan_core.h>
#else
#import "Texture.h"
#import "Buffer.h"
#import "Heap.h"
#import "Sparse.h"
#include "TextureFormats.h"
#include "../../../drivers/common/include/SurfacePixels.h"

#include <algorithm>
#include <os/lock.h>
#include <vector>
#endif

namespace turnip_texture_policy {

// On Adreno 735 (Mesa Turnip tu_image.cc:402, 599-602, 757-760), setting VK_IMAGE_USAGE_HOST_TRANSFER_BIT
// disables UBWC across ALL formats (2x DRAM bandwidth waste on large mipmapped sampled textures such as
// 1024x1024 WebGL2/3D textures) and forces TILE6_LINEAR on swapped/RG8 formats.
// Keep HOST_TRANSFER_BIT enabled for small flat UI textures, small mipmapped icons (<256), and 2D-Array
// glyph atlases (CoreText/SwiftUI) so frequent CPU replaceRegion:/getBytes: stays zero-submit, while
// omitting it on large/mipmapped/compute-written/3D sampled Shared textures (and RenderTarget, IOSurface/Buffer,
// Private, MSAA, Sparse) so they retain TILE6_3 + UBWC 4.0 and Texture+Bytes.mm safely uses its GPU staging path.
inline bool hostTransferForcesLinearOnA735(VkFormat format) {
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SRGB:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT:
        return true;
    default:
        return false;
    }
}

inline bool shouldEnableHostTransfer(VkFormat format, bool allowGpuOptimized, bool hasExplicitLayout, bool copied,
                                     bool sharedCpuAccessible, bool mayRenderTarget, bool mayShaderWrite,
                                     uint32_t mipLevels, uint32_t arrayLayers, uint32_t depth, uint32_t samples,
                                     VkFormatFeatureFlags2 features, uint32_t width = 0, uint32_t height = 0) {
    if (hasExplicitLayout || copied || !sharedCpuAccessible || mayRenderTarget || samples != 1) return false;
    if (!(features & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT)) return false;
    if (!allowGpuOptimized) return true;
    const bool largeMipmapped = mipLevels > 1 && (width >= 256 || height >= 256);
    const bool largeShaderWrite = mayShaderWrite && (width >= 256 || height >= 256);
    const bool largeFlat2D = mipLevels == 1 && arrayLayers == 1 && depth == 1 && width >= 512 && height >= 512;
    if (largeMipmapped || largeShaderWrite || largeFlat2D) return false;
    if (depth > 1 && (hostTransferForcesLinearOnA735(format) || width >= 256 || height >= 256)) return false;
    return true;
}

// NMV3-proven A735 UBWC skip rule: avoid small 4 KiB flag-plane BLIT_FILL + WFI storms on
// < 32768 px heap/transient RTs and <= 512x512 compute-only storage textures.
inline bool shouldSkipUbwcOnA735(bool isHeapOrTransient, bool mayRenderTarget, bool mayShaderWrite,
                                 uint32_t width, uint32_t height, uint32_t samples = 1) {
    if (samples != 1) return false;
    const uint64_t pixels = uint64_t(width) * uint64_t(height);
    if (isHeapOrTransient && mayRenderTarget && pixels > 0 && pixels < 32768ull) return true;
    if (!mayRenderTarget && mayShaderWrite && width <= 512 && height <= 512) return true;
    return false;
}

// QuartzCore's Apple4 compute backdrop capture binds single-sample color render targets with private
// usage bit 0x10000 (e.g. usage = 0x10005 = 0x10000 | ShaderRead | RenderTarget, without ShaderWrite)
// for compute texture.write(). Grant VK_IMAGE_USAGE_STORAGE_BIT / _shadersWrite when the resolved
// Vulkan format supports VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT (A735 has supports_uav_ubwc == true).
inline bool allowsShaderStorageWrite(uint64_t usage, bool isColor, uint32_t samples, bool isMemoryless,
                                     VkFormatFeatureFlags2 features) {
    if (isMemoryless || !(features & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT)) return false;
    constexpr uint64_t kShaderWrite = 0x2ull;        // MTLTextureUsageShaderWrite
    constexpr uint64_t kRenderTarget = 0x4ull;       // MTLTextureUsageRenderTarget
    constexpr uint64_t kShaderAtomic = 0x20ull;      // MTLTextureUsageShaderAtomic
    constexpr uint64_t kPrivateBackdrop = 0x10000ull;
    if (usage & (kShaderWrite | kShaderAtomic)) return true;
    return isColor && samples == 1 && (usage & kPrivateBackdrop) != 0 && (usage & kRenderTarget) != 0;
}

inline bool reportsWritableDrawableUsage(bool usageIsUnknown, bool hasParent, bool hasBuffer, bool hasCodes,
                                         bool shadersWrite, bool hasSurface, VkImageUsageFlags imageUsage) {
    return usageIsUnknown && !hasParent && !hasBuffer && !hasCodes && shadersWrite && hasSurface &&
           (imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
}

}  // namespace turnip_texture_policy

#ifndef TURNIP_METAL_HOST_TRANSFER_HOST_TEST

namespace {

bool isWindowServerTextureProc() {
    static const bool ws = [] {
        const char *prog = getprogname();
        return prog && strcmp(prog, "WindowServer") == 0;
    }();
    return ws;
}

constexpr uint64_t linearModifier = 0, compressedModifier = 5ull << 56 | 1;     // DRM_FORMAT_MOD_LINEAR and _QCOM_COMPRESSED
constexpr MTLTextureUsage writtenByShaders = MTLTextureUsageShaderWrite | MTLTextureUsageShaderAtomic, written = MTLTextureUsageRenderTarget | writtenByShaders;
static_assert(MTLTextureUsageShaderWrite == 0x2ull && MTLTextureUsageRenderTarget == 0x4ull && MTLTextureUsageShaderAtomic == 0x20ull);

VkImageViewType viewType(MTLTextureType type, bool storage) {
    switch (type) {
    case MTLTextureType1D: return VK_IMAGE_VIEW_TYPE_1D;
    case MTLTextureType1DArray: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case MTLTextureTypeTextureBuffer:
    case MTLTextureType2D:
    case MTLTextureType2DMultisample: return VK_IMAGE_VIEW_TYPE_2D;
    case MTLTextureType2DArray:
    case MTLTextureType2DMultisampleArray: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case MTLTextureTypeCube: return storage ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    case MTLTextureTypeCubeArray: return storage ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case MTLTextureType3D: return VK_IMAGE_VIEW_TYPE_3D;
    }
}

VkComponentSwizzle component(MTLTextureSwizzle swizzle) {
    static constexpr VkComponentSwizzle all[] = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R,
                                                 VK_COMPONENT_SWIZZLE_G,    VK_COMPONENT_SWIZZLE_B,   VK_COMPONENT_SWIZZLE_A};
    return swizzle < std::size(all) ? all[swizzle] : VK_COMPONENT_SWIZZLE_IDENTITY;
}

// SWIZZLE applied to what a texture with FIRST already shows.
MTLTextureSwizzleChannels compose(MTLTextureSwizzleChannels swizzle, MTLTextureSwizzleChannels first) {
    auto through = [&](MTLTextureSwizzle one) {
        switch (one) {
        case MTLTextureSwizzleRed: return first.red;
        case MTLTextureSwizzleGreen: return first.green;
        case MTLTextureSwizzleBlue: return first.blue;
        case MTLTextureSwizzleAlpha: return first.alpha;
        default: return one;
        }
    };
    return {through(swizzle.red), through(swizzle.green), through(swizzle.blue), through(swizzle.alpha)};
}

bool isPlain(MTLTextureSwizzleChannels swizzle) {
    const MTLTextureSwizzleChannels plain = MTLTextureSwizzleChannelsDefault;
    return !memcmp(&swizzle, &plain, sizeof plain);
}

// As Metal's own check of a descriptor takes a usage that is left open. A swizzled texture is only read.
MTLTextureUsage usageOf(MTLTextureDescriptor *descriptor) {
    if (descriptor.usage != MTLTextureUsageUnknown) return descriptor.usage;
    const MTLTextureUsage read = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    return isPlain(descriptor.swizzle) ? read | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget : read;
}

format::YCbCrMatrix matrixOf(IOSurfaceRef surface) {
    CFTypeRef value = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));
    NSString *name = CFBridgingRelease(value);
    if (![name isKindOfClass:NSString.class]) return format::YCbCrMatrix::BT601;
    if ([name isEqualToString:@"ITU_R_709_2"] || [name isEqualToString:@"SMPTE_240M_1995"]) return format::YCbCrMatrix::BT709;
    if ([name isEqualToString:@"ITU_R_2020"]) return format::YCbCrMatrix::BT2020;
    if ([name isEqualToString:@"DCI_P3"] || [name isEqualToString:@"P3_D65"]) return format::YCbCrMatrix::Codes;
    return format::YCbCrMatrix::BT601;
}

bool isFullRange(IOSurfaceRef surface) {
    static constexpr OSType full[] = {'420f', '422f', '444f', 'xf20', 'xf22', 'xf44', 'pf20', 'pf22', 'pf44'};
    return std::ranges::find(full, IOSurfaceGetPixelFormat(surface)) != std::end(full);
}

SurfacePixels pixelsOf(IOSurfaceRef surface, NSUInteger plane) {
    return surfacePixels({
        .offset = IOSurfaceGetOffsetOfPlane(surface, plane),
        .width = IOSurfaceGetWidthOfPlane(surface, plane),
        .height = IOSurfaceGetHeightOfPlane(surface, plane),
        .bytesPerRow = IOSurfaceGetBytesPerRowOfPlane(surface, plane),
        .bytesPerElement = uint32_t(IOSurfaceGetBytesPerElementOfPlane(surface, plane)),
        .elementPixels = uint32_t(IOSurfaceGetElementWidthOfPlane(surface, plane) * IOSurfaceGetElementHeightOfPlane(surface, plane)),
        .compressionType = IOSurfaceGetPlaneCount(surface) ? IOSurfaceGetCompressionTypeOfPlane(surface, plane) : 0,
        .planes = uint32_t(IOSurfaceGetPlaneCount(surface)),
        .surfaceBytes = IOSurfaceGetAllocSize(surface),
    });
}

adreno::CodedRows::Layout layoutOf(const format::Coded &coded) {
    using Layout = adreno::CodedRows::Layout;
    if (coded.codes == format::Codes::Extended) return Layout::Packed;
    return coded.codes == format::Codes::ExtendedWords ? Layout::Words : Layout::Planes;
}

// Compressed, the pixels lie in the GPU's order of channels and not the surface's, so only the surface's own format shows them right.
bool isOwnFormat(VkFormat format, IOSurfaceRef surface) {
    switch (IOSurfaceGetPixelFormat(surface)) {
    case '&BGA': return format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
    case '&RGA': return format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_R8G8B8A8_SRGB;
    case '&w3r': return format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    default: return false;
    }
}

// From OFFSET, where a plane begins, to the next plane or the end of the surface.
NSUInteger bytesBehind(uint64_t offset, IOSurfaceRef surface) {
    uint64_t end = IOSurfaceGetAllocSize(surface);
    for (size_t plane = 0; plane < IOSurfaceGetPlaneCount(surface); plane++)
        if (const uint64_t next = IOSurfaceGetOffsetOfPlane(surface, plane); next > offset) end = std::min(end, next);
    return end - std::min(end, offset);
}

struct AttachmentView {
    NSUInteger level, slice, layers;
    VkImageView view;
};

}  // namespace

MTLSize TextureShape::sizeOfLevel(NSUInteger level) const {
    return MTLSizeMake(std::max<NSUInteger>(width >> level, 1), std::max<NSUInteger>(height >> level, 1),
                       std::max<NSUInteger>(depth >> level, 1));
}

TextureShape shapeOf(MTLTextureDescriptor *descriptor) {
    return {
        .type = descriptor.textureType,
        .pixelFormat = descriptor.pixelFormat,
        .width = descriptor.width,
        .height = descriptor.height,
        .depth = descriptor.textureType == MTLTextureType3D ? descriptor.depth : 1,
        .levels = descriptor.mipmapLevelCount,
        .samples = descriptor.sampleCount,
        .layers = descriptor.arrayLength,
        .tileBytes = bytesOf(descriptor.placementSparsePageSize),
        .usage = usageOf(descriptor),
        .explicitPixelFormatView = (descriptor.usage & MTLTextureUsagePixelFormatView) != 0,
        .swizzle = descriptor.swizzle,
        .optimizedContents = descriptor.allowGPUOptimizedContents,
    };
}

NSUInteger textureBufferBytes(MTLTextureDescriptor *descriptor) { return descriptor.width * format::info(descriptor.pixelFormat).blockBytes; }

@implementation AdrenoTexture {
    bool _ownsImage;
    os_unfair_lock _lock;
    std::vector<AttachmentView> _attachments;
    MTLSizeAndAlign _imageSize;

    AdrenoTexture *_parent;
    AdrenoBuffer *_buffer;                             // the client made this over
    AdrenoBuffer *_source;                             // this is a copy of
    NSUInteger _bufferOffset;                          // of the texels in either
    NSUInteger _texelBytes, _plane;
    bool _compressed;                                  // a surface's pixels are, see SurfacePixels.h
    format::MutableFormatList _formatList;             // compatible view formats declared at vkCreateImage
    AdrenoBuffer *_codedRows;                          // adreno::CodedRows: the copy is of colours, and the surface holds codes
    uint32_t _conversionSlot;
}

// ---- making the image

- (instancetype)initWithDevice:(AdrenoDevice *)device
                        memory:(nullable AdrenoMemory *)memory
                         shape:(const TextureShape &)shape
                       options:(MTLResourceOptions)options {
    if (!(self = [super initWithDevice:device memory:memory options:options])) return nil;
    const format::Info &info = format::info(shape.pixelFormat);
    _shape = shape;
    _format = info.format;
    _aspects = info.aspects;
    _lock = OS_UNFAIR_LOCK_INIT;
    return self;
}

- (VkImageUsageFlags)imageUsage {
    const MTLTextureUsage usage = _shape.usage;
    const bool depth = _aspects & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    VkImageUsageFlags flags = 0;
    if (usage & MTLTextureUsageRenderTarget) {
        if (depth) flags |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        else if (_features & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT)
            flags |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    }
    if (self.storageMode == MTLStorageModeMemoryless)  // read by nobody, but by the step that resolves a depth of several samples
        return flags | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT | (depth && _shape.samples > 1 ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
    flags |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (turnip_texture_policy::allowsShaderStorageWrite(usage, _aspects == VK_IMAGE_ASPECT_COLOR_BIT,
                                                        uint32_t(_shape.samples), false, _features))
        flags |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (_codedRows) flags |= VK_IMAGE_USAGE_STORAGE_BIT;
    return flags;
}

// LAYOUT places an image over memory that has a layout already.
- (bool)createImage:(const VkSubresourceLayout *)layout {
    _features = format::features(_device->_gpu->physical, _format);
    if (!(_features & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT)) {
        logRefusal([NSString stringWithFormat:@"texture of pixel format %lu", _shape.pixelFormat]);
        return false;
    }
    if (!format::takesSamples(format::info(_shape.pixelFormat), _shape.samples)) {
        logRefusal([NSString stringWithFormat:@"texture of pixel format %lu with %lu samples", _shape.pixelFormat, _shape.samples]);
        return false;
    }
    if (_shape.tileBytes && (!_device->_gpu->limits.sparse || !sparseTileSize(_shape.type, _shape.pixelFormat, _shape.samples, _shape.tileBytes).width)) {
        logRefusal([NSString stringWithFormat:@"a sparse texture of type %lu and pixel format %lu", _shape.type, _shape.pixelFormat]);
        return false;
    }
    const VkImageDrmFormatModifierExplicitCreateInfoEXT placed = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .drmFormatModifier = _compressed ? compressedModifier : linearModifier,
        .drmFormatModifierPlaneCount = 1,
        .pPlaneLayouts = layout,
    };
    const MTLPixelFormat twin = format::twin(_shape.pixelFormat);
    VkFormat twinFormat = twin == _shape.pixelFormat ? _format : format::info(twin).format;
    // Atomic operations of 64 bits take such texels, but not compressed; Turnip knows them by this format.
    const bool atomicRG32 = _shape.pixelFormat == MTLPixelFormatRG32Uint && (_shape.usage & MTLTextureUsageShaderAtomic);
    if (atomicRG32) twinFormat = VK_FORMAT_R64_UINT;
    const bool preferUbwc =
        format::shouldPreferUbwc(isWindowServerTextureProc(), _shape.explicitPixelFormatView,
                                 (_shape.usage & MTLTextureUsageRenderTarget) != 0);
    format::MutableFormatList fmtList =
        format::mutableFormatList(_format, twinFormat, (_shape.usage & MTLTextureUsagePixelFormatView) != 0, _compressed, preferUbwc);
    if (atomicRG32 && !fmtList.contains(VK_FORMAT_R64_UINT)) {
        if (!fmtList.count && fmtList.count < std::size(fmtList.formats)) fmtList.formats[fmtList.count++] = _format;
        if (fmtList.count < std::size(fmtList.formats)) fmtList.formats[fmtList.count++] = VK_FORMAT_R64_UINT;
        fmtList.isMutable = true;
    }
    _formatList = fmtList;
    const VkImageFormatListCreateInfo list = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .pNext = layout ? &placed : nullptr,
        .viewFormatCount = fmtList.count,
        .pViewFormats = fmtList.formats,
    };
    const bool is3D = _shape.type == MTLTextureType3D;
    const bool is1D = _shape.type == MTLTextureType1D || _shape.type == MTLTextureType1DArray;
    VkImageUsageFlags usage = self.imageUsage;
    const bool sharedCpuAccessible = self.storageMode != MTLStorageModePrivate && self.storageMode != MTLStorageModeMemoryless && !_shape.tileBytes;
    _hostTransfer = turnip_texture_policy::shouldEnableHostTransfer(
        _format, _shape.optimizedContents, layout != nullptr, _copied, sharedCpuAccessible,
        (_shape.usage & MTLTextureUsageRenderTarget) != 0, (_shape.usage & writtenByShaders) != 0,
        uint32_t(_shape.levels), uint32_t(_shape.slices()), uint32_t(_shape.depth), uint32_t(_shape.samples),
        _features, uint32_t(_shape.width), uint32_t(_shape.height));
    if (_hostTransfer) usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
    // Skip UBWC on small heap/transient RTs (< 32768 px) and small compute-only storage textures (<= 512x512)
    // via VK_EXT_image_compression_control (VK_IMAGE_COMPRESSION_DISABLED_EXT), preserving TILE6_3 on all
    // formats without setting HOST_TRANSFER_BIT (which forces Turnip tu_image_bind to CPU-map Private BOs -> -5).
    const bool isHeapOrTransient = (!_copied && _memory != _device.noMemory) || self.storageMode == MTLStorageModeMemoryless;
    const bool skipUbwc = !layout && !_shape.tileBytes && _aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
                          !(usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) &&
                          turnip_texture_policy::shouldSkipUbwcOnA735(
                              isHeapOrTransient, (_shape.usage & MTLTextureUsageRenderTarget) != 0,
                              (_shape.usage & writtenByShaders) != 0, uint32_t(_shape.width),
                              uint32_t(_shape.height), uint32_t(_shape.samples));
    const void *imagePNext = fmtList.isMutable && fmtList.count ? static_cast<const void *>(&list) : list.pNext;
    const VkImageCompressionControlEXT noUbwc = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT,
        .pNext = imagePNext,
        .flags = VK_IMAGE_COMPRESSION_DISABLED_EXT,
    };
    if (skipUbwc) imagePNext = &noUbwc;
    const VkImageCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        // Always pass an explicit same-family format list for mutable images so A735 (ubwc_all_formats_compatible == false)
        // retains TILE6_3 + UBWC 4.0 instead of hitting tu_image.cc force_linear_tile.
        .pNext = imagePNext,
        .flags = (fmtList.isMutable ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u) |
                 (_shape.isCube() ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u) |
                 (_shape.tileBytes ? VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT : 0u) |
                 (is3D && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0u),
        .imageType = is3D ? VK_IMAGE_TYPE_3D : is1D ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        .format = _format,
        .extent = {uint32_t(_shape.width), uint32_t(_shape.height), uint32_t(_shape.depth)},
        .mipLevels = uint32_t(_shape.levels),
        .arrayLayers = uint32_t(_shape.slices()),
        .samples = VkSampleCountFlagBits(_shape.samples),
        .tiling = layout ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
    };
    const VkResult result = vkCreateImage(_device->_gpu->handle, &info, nullptr, &_image);
    _ownsImage = result == VK_SUCCESS;
    if (!_ownsImage) {
        logRefusal([NSString stringWithFormat:@"%lux%lux%lu texture of type %lu, pixel format %lu, usage %#lx, %lu levels, %lu samples: %d",
                                              _shape.width, _shape.height, _shape.depth, _shape.type, _shape.pixelFormat, _shape.usage,
                                              _shape.levels, _shape.samples, result]);
        return false;
    }
    VkMemoryRequirements needs;
    vkGetImageMemoryRequirements(_device->_gpu->handle, _image, &needs);
    _imageSize = {needs.size, needs.alignment};
    return true;
}

- (instancetype)initInHeapOf:(AdrenoDevice *)device memory:(AdrenoMemory *)memory descriptor:(MTLTextureDescriptor *)descriptor {
    self = [self initWithDevice:device memory:memory shape:shapeOf(descriptor) options:descriptor.resourceOptions];
    return [self createImage:nullptr] ? self : nil;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLTextureDescriptor *)descriptor {
    if (!(self = [self initInHeapOf:device memory:device.noMemory descriptor:descriptor])) return nil;
    if (_shape.tileBytes) return [self findAddresses] ? self : nil;
    if (self.storageMode == MTLStorageModeMemoryless) return self;
    _memory = [AdrenoMemory allocate:_imageSize.size
                           alignment:_imageSize.align
                             options:_options
                             tracked:isTracked(_options)
                              device:device
                              zeroed:self.storageMode != MTLStorageModePrivate];
    return _memory && [self bindAtOffset:0] ? self : nil;
}

- (bool)findAddresses __attribute__((objc_direct)) {
    _memory = [AdrenoMemory allocateAddresses:_imageSize.size tracked:isTracked(_options) device:_device];
    if (!_memory || ![self bindAtOffset:0]) return false;
    _sparse = std::make_shared<SparseTiles>(_memory, _image, _shape);
    return true;
}

- (std::vector<adreno::Tile>)tilesOf:(const MTLRegion &)region level:(NSUInteger)level slice:(NSUInteger)slice {
    return _sparse->within(region, _firstLevel + level, _firstSlice + slice);
}

- (bool)findMemory {
    if (_parent) {
        if (![_parent findMemory]) return false;
        _memory = _parent->_memory;
        return true;
    }
    os_unfair_lock_lock(&_lock);
    bool found = _memory != _device.noMemory;
    if (!found)
        if (AdrenoMemory *memory = [_device takeMemoryless:_imageSize]) {
            _memory = memory;
            found = [self bindAtOffset:0];
        }
    os_unfair_lock_unlock(&_lock);
    return found;
}

- (bool)isMemoryless { return !_heap && _memory && _memory->_memoryless; }

- (bool)bindAtOffset:(NSUInteger)offset {
    const adreno::Allocation &memory = _memory->_allocation;
    const VkResult result = vkBindImageMemory(_device->_gpu->handle, _image, memory.memory, memory.offset + offset);
    if (result != VK_SUCCESS)
        logRefusal([NSString stringWithFormat:@"memory for a %lux%lu texture of pixel format %lu, usage %#lx: %d", _shape.width, _shape.height,
                                              _shape.pixelFormat, _shape.usage, result]);
    return result == VK_SUCCESS && [self describe];
}

+ (MTLSizeAndAlign)imageSizeOf:(MTLTextureDescriptor *)descriptor device:(AdrenoDevice *)device {
    AdrenoTexture *texture = [[self alloc] initInHeapOf:device memory:nil descriptor:descriptor];
    return texture ? texture->_imageSize : MTLSizeAndAlign{0, 0};
}

// ---- over memory with a layout of its own

- (bool)showImageAt:(const VkSubresourceLayout &)layout {
    return [self createImage:&layout] && vkBindImageMemory(_device->_gpu->handle, _image, _memory->_allocation.memory, 0) == VK_SUCCESS &&
           [self describe];
}

// Shows the rows of BUFFER, or of the surface: in place, or as a copy where the GPU cannot reach them there. BYTES from the first texel on
// are the texture's: writing whole tiles, the GPU leaves the rest alone (mesa/0015).
- (bool)showRowsOf:(nullable AdrenoBuffer *)buffer bytes:(NSUInteger)bytes {
    adreno::Device *gpu = _device->_gpu;
    const uint64_t address = (buffer ? buffer->_address : _memory->_allocation.address) + _bufferOffset;
    if (_bytesPerRow % gpu->limits.linearTextureAlignment == 0 && address % gpu->limits.linearTextureAlignment == 0) {
        return [self showImageAt:{
            .offset = (buffer ? buffer->_memoryOffset : 0) + _bufferOffset,
            .size = bytes,
            .rowPitch = _bytesPerRow,
        }];
    }
    if (_bytesPerRow % _texelBytes) {
        logRefusal([NSString stringWithFormat:@"linear texture of pixel format %lu with %lu bytes per row, usage %#lx",
                                              _shape.pixelFormat, _bytesPerRow, _shape.usage]);
        return false;
    }
    _source = buffer ?: [[AdrenoBuffer alloc] initWithSurface:_memory];
    return _source && [self makeCopy];
}

// The image of what is in _source, for refreshIn: and writeBackIn:.
- (bool)makeCopy {
    _copied = true;
    if (![self createImage:nullptr]) return false;
    _memory = [AdrenoMemory allocate:_imageSize.size
                           alignment:_imageSize.align
                             options:MTLResourceStorageModePrivate
                             tracked:true
                              device:_device];
    return _memory && [self bindAtOffset:0];
}

- (instancetype)initWithBuffer:(AdrenoBuffer *)buffer
                    descriptor:(MTLTextureDescriptor *)descriptor
                        offset:(NSUInteger)offset
                   bytesPerRow:(NSUInteger)bytesPerRow {
    const TextureShape shape = shapeOf(descriptor);
    const format::Info &info = format::info(shape.pixelFormat);
    const bool texelBuffer = shape.type == MTLTextureTypeTextureBuffer;
    const NSUInteger rowBytes = shape.width * info.blockBytes, bytes = texelBuffer ? rowBytes : bytesPerRow * (shape.height - 1) + rowBytes;
    if (info.format == VK_FORMAT_UNDEFINED || !info.blockBytes || info.blockWidth != 1 || shape.levels != 1 || shape.samples != 1 ||
        (texelBuffer ? (buffer->_address + offset) % buffer->_device->_gpu->limits.linearTextureAlignment != 0 : shape.type != MTLTextureType2D) ||
        offset + bytes > buffer->_length) {
        logRefusal([NSString stringWithFormat:@"texture over a buffer: type %lu, pixel format %lu, offset %lu, %lu bytes per row",
                                              shape.type, shape.pixelFormat, offset, bytesPerRow]);
        return nil;
    }
    self = [self initWithDevice:buffer->_device memory:buffer->_memory shape:shape options:buffer->_options];
    _buffer = buffer;
    _bufferOffset = offset;
    _texelBytes = info.blockBytes;
    _bytesPerRow = bytesPerRow;
    if (char *contents = static_cast<char *>(buffer.contents)) _rows = contents + offset;
    const bool shown = texelBuffer ? [self describe] : [self showRowsOf:buffer bytes:bytes];
    return shown ? self : nil;
}

- (instancetype)initWithSurface:(AdrenoMemory *)surface plane:(NSUInteger)plane descriptor:(MTLTextureDescriptor *)descriptor {
    const IOSurfaceRef ref = surface->_surface;
    const size_t planes = IOSurfaceGetPlaneCount(ref);
    const SurfacePixels pixels = plane < std::max<size_t>(planes, 1) ? pixelsOf(ref, plane) : SurfacePixels{};
    const NSUInteger room = bytesBehind(pixels.offset, ref);
    TextureShape shape = shapeOf(descriptor);
    const format::Coded *coded = format::coded(shape.pixelFormat);
    const format::Info &info = format::info(shape.pixelFormat);
    const VkFormat format = coded ? coded->format : info.format;
    const bool drawn = format != info.format && (shape.usage & written);              // as colours, see showColorsOf:second:
    const NSUInteger texelBytes = coded ? coded->texelBytes : info.blockBytes, texelsPerBlock = coded ? 1 : info.blockWidth;
    const bool flat = shape.type == MTLTextureType2D || (shape.type == MTLTextureType2DArray && shape.layers == 1);
    const NSUInteger rowBytes = (shape.width + texelsPerBlock - 1) / texelsPerBlock * texelBytes;
    const bool compressed = pixels.flagsBytesPerRow != 0;
    const uint64_t ubwcMetaOffset = compressed && pixels.offset >= pixels.flagsBytes ? pixels.offset - pixels.flagsBytes : 0;
    const uint64_t ubwcTilesBytes = compressed ? surfaceAlign(pixels.bytesPerRow * surfaceAlign(shape.height, 16), 4096) : 0;
    const uint64_t allocSize = IOSurfaceGetAllocSize(ref);
    const bool ubwcValid = compressed &&
                           pixels.flagsBytes > 0 &&
                           pixels.offset >= pixels.flagsBytes &&
                           shape.width >= 64 && shape.height > 0 &&
                           shape.width <= 8192 && shape.height <= 8192 &&
                           pixels.bytesPerRow <= 0xffff && pixels.flagsBytesPerRow <= 0xffff &&
                           (pixels.bytesPerRow % 256) == 0 && (pixels.flagsBytesPerRow % 64) == 0 &&
                           (ubwcMetaOffset % 4096) == 0 && (pixels.offset % 4096) == 0 &&
                           pixels.offset <= allocSize && ubwcTilesBytes <= allocSize - pixels.offset;
    const bool fits = compressed ? ubwcValid &&
                                       shape.width == IOSurfaceGetWidthOfPlane(ref, plane) &&
                                       shape.height == IOSurfaceGetHeightOfPlane(ref, plane) &&
                                       isOwnFormat(format, ref)
                                 : pixels.bytesPerRow >= rowBytes && room >= pixels.bytesPerRow * (shape.height - 1) + rowBytes;
    const bool drawnApart = drawn && coded->second != MTLPixelFormatInvalid && plane + 1 < planes;
    const SurfacePixels second = drawnApart ? pixelsOf(ref, plane + 1) : SurfacePixels{};
    const NSUInteger secondRowBytes = drawnApart ? shape.width * format::info(coded->second).blockBytes : 0;
    const bool secondFits = drawnApart ? second.bytesPerRow >= secondRowBytes &&
                                             bytesBehind(second.offset, ref) >= second.bytesPerRow * (shape.height - 1) + secondRowBytes
                                       : !drawn || layoutOf(*coded) != adreno::CodedRows::Layout::Planes;
    if (format == VK_FORMAT_UNDEFINED || !texelBytes || !flat || shape.levels != 1 || shape.samples != 1 || !fits || !secondFits ||
        (drawn && (info.format == VK_FORMAT_UNDEFINED || compressed))) {
        const uint32_t code = CFSwapInt32HostToBig(IOSurfaceGetPixelFormat(ref));
        logRefusal([NSString stringWithFormat:@"texture over a surface: pixel format %lu, type %lu, usage %#lx, %lux%lu on plane %lu of %zu of "
                                              @"'%.4s', %zux%zu, %s, %llu bytes per row, %lu in all", shape.pixelFormat, shape.type, shape.usage,
                                              shape.width, shape.height, plane, planes, reinterpret_cast<const char *>(&code),
                                              IOSurfaceGetWidth(ref), IOSurfaceGetHeight(ref), compressed ? "compressed" : "plain",
                                              pixels.bytesPerRow, room]);
        return nil;
    }
    self = [self initWithDevice:surface->_device memory:surface shape:shape options:MTLResourceStorageModeShared];
    _plane = plane;
    _texelBytes = texelBytes;
    _format = drawn ? info.format : format;
    _aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    _bytesPerRow = pixels.bytesPerRow;
    _bufferOffset = pixels.offset;
    _compressed = compressed;
    if (char *contents = static_cast<char *>(surface->_allocation.contents); contents && !compressed) _rows = contents + pixels.offset;
    if (drawn) return [self showColorsOf:*coded second:second] ? self : nil;
    if (coded) {
        _codes = std::make_unique<shader::TextureCodes>(format::decoding(*coded, matrixOf(ref), isFullRange(ref)));
        if (coded->second != MTLPixelFormatInvalid && plane + 1 < planes) {
            MTLTextureDescriptor *second = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:coded->second
                                                                                              width:(shape.width + coded->secondX - 1) / coded->secondX
                                                                                             height:(shape.height + coded->secondY - 1) / coded->secondY
                                                                                          mipmapped:NO];
            _second = [[AdrenoTexture alloc] initWithSurface:surface plane:plane + 1 descriptor:second];
            if (!_second) return nil;
            _codes->plane = _second->_slot;
            _copied = _second->_copied;
        }
    }
    const bool shown = compressed ? [self showImageAt:{.offset = pixels.offset - pixels.flagsBytes, .rowPitch = pixels.bytesPerRow}]
                                  : [self showRowsOf:nil bytes:room];
    return shown ? self : nil;
}

// Codes do not blend, and some lie in a plane of their own: what is drawn to is a copy of the colours, converted both ways.
- (bool)showColorsOf:(const format::Coded &)coded second:(const SurfacePixels &)second __attribute__((objc_direct)) {
    adreno::Device *gpu = _device->_gpu;
    const MTLResourceOptions onlyWritten = MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined;
    _codedRows = [[AdrenoBuffer alloc] initWithDevice:_device length:sizeof(adreno::CodedRows) options:onlyWritten];
    _source = [[AdrenoBuffer alloc] initWithSurface:_memory];
    _conversionSlot = adreno::reserveTexture(gpu, 1);
    if (!_codedRows || !_source || !_conversionSlot) return false;
    const adreno::CodedRows rows = {
        .first = _source->_address + _bufferOffset,
        .second = second.bytesPerRow ? _source->_address + second.offset : 0,
        .firstBytesPerRow = uint32_t(_bytesPerRow),
        .secondBytesPerRow = uint32_t(second.bytesPerRow),
        .layout = layoutOf(coded),
        .srgb = coded.srgb,
        .texture = _conversionSlot,
    };
    memcpy(_codedRows.contents, &rows, sizeof rows);
    if (![self makeCopy]) return false;
    const VkImageSubresourceRange whole = {_aspects, 0, 1, 0, 1};
    const auto view = [&](VkImageUsageFlags usage) {
        return [self viewWithType:VK_IMAGE_VIEW_TYPE_2D range:whole swizzle:MTLTextureSwizzleChannelsDefault usage:usage];
    };
    const VkImageView sampled = view(VK_IMAGE_USAGE_SAMPLED_BIT), stored = view(VK_IMAGE_USAGE_STORAGE_BIT);
    if (sampled && stored) adreno::writeTexture(gpu, _conversionSlot, sampled, {&stored, 1});
    vkDestroyImageView(gpu->handle, sampled, nullptr);
    vkDestroyImageView(gpu->handle, stored, nullptr);
    return sampled && stored;
}

- (VkBufferImageCopy)wholeCopy {
    return {
        .bufferRowLength = uint32_t(_bytesPerRow / _texelBytes),
        .imageSubresource = [self layersOfLevel:0 slice:0 count:1],
        .imageExtent = {uint32_t(_shape.width), uint32_t(_shape.height), 1},
    };
}

- (void)convert:(adreno::Step)step in:(Recording &)recording __attribute__((objc_direct)) {
    AdrenoMemory *rows = _source->_memory;
    const bool decodes = step == adreno::Step::Decode;
    recording.hazards.beginScope();
    recording.step(step, _codedRows->_address, uint32_t(_shape.width), uint32_t(_shape.height), {decodes ? rows : _memory}, decodes ? _memory : rows);
}

- (void)refreshIn:(Recording &)recording {
    if (_second) [_second refreshIn:recording];
    if (!_source) return;
    if (_codedRows) return [self convert:adreno::Step::Decode in:recording];
    recording.hazards.beginScope();
    recording.hazards.access(_source->_memory, bit(UnitTransfer), 0);
    recording.hazards.access(_memory, 0, bit(UnitTransfer));
    recording.recordBarrier();
    adreno::copy(recording.commands(), _source->_address + _bufferOffset, _image, self.wholeCopy);
}

- (void)writeBackIn:(Recording &)recording {
    if (!_source) return;
    if (_codedRows) return [self convert:adreno::Step::Encode in:recording];
    recording.hazards.beginScope();
    recording.hazards.access(_memory, bit(UnitTransfer), 0);
    recording.hazards.access(_source->_memory, 0, bit(UnitTransfer));
    recording.recordBarrier();
    adreno::copy(recording.commands(), _image, _source->_address + _bufferOffset, self.wholeCopy);
}

// ---- showing it to shaders and render passes

- (VkImageView)viewWithType:(VkImageViewType)type
                      range:(VkImageSubresourceRange)range
                    swizzle:(MTLTextureSwizzleChannels)swizzle
                      usage:(VkImageUsageFlags)usage {
    const float first = range.baseMipLevel, last = first + range.levelCount - 1, texture = _parent ? _parent->_firstLevel : 0;
    const VkImageViewMinLodCreateInfoEXT clamp = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_MIN_LOD_CREATE_INFO_EXT,
        .minLod = std::clamp(texture + _shape.minLOD, first, last),
    };
    const VkImageViewUsageCreateInfo only = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .pNext = usage == VK_IMAGE_USAGE_SAMPLED_BIT && clamp.minLod > first ? &clamp : nullptr,
        .usage = usage,
    };
    const VkImageViewCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &only,
        .image = _image,
        .viewType = type,
        .format = _format,
        .components = {component(swizzle.red), component(swizzle.green), component(swizzle.blue), component(swizzle.alpha)},
        .subresourceRange = range,
    };
    VkImageView view = VK_NULL_HANDLE;
    vkCreateImageView(_device->_gpu->handle, &info, nullptr, &view);
    return view;
}

// Puts the texture in the heap. Shaders sample textures which were made without MTLTextureUsageShaderRead as well: the usage tells
// Metal what to optimize for, and Vulkan drivers over it depend on that.
- (bool)describe {
    if (_shape.type == MTLTextureTypeTextureBuffer) {
        _shadersWrite = [self reserveSlotForLevels:1];
        if (_shadersWrite) adreno::writeTexelBuffer(_device->_gpu, _slot, _buffer->_address + _bufferOffset, _shape.width * _texelBytes, _format);
        return _shadersWrite;
    }
    const format::Coded *coded = format::coded(_shape.pixelFormat);
    if (coded && coded->format == _format && !_codes) _codes = std::make_unique<shader::TextureCodes>(format::decoding(*coded, {}, false));
    if (self.storageMode == MTLStorageModeMemoryless && !_parent) return true;
    VkImageSubresourceRange range = {
        _aspects, uint32_t(_firstLevel), uint32_t(_shape.levels), uint32_t(_firstSlice), uint32_t(_shape.slices()),
    };
    // A shader sees one aspect: depth, unless the format is a view of the stencil.
    if (_aspects & VK_IMAGE_ASPECT_DEPTH_BIT) range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    std::vector<VkImageView> views = {
        [self viewWithType:viewType(_shape.type, false) range:range swizzle:_shape.swizzle usage:VK_IMAGE_USAGE_SAMPLED_BIT],
    };
    _shadersWrite = turnip_texture_policy::allowsShaderStorageWrite(
        _shape.usage, _aspects == VK_IMAGE_ASPECT_COLOR_BIT, uint32_t(_shape.samples),
        self.storageMode == MTLStorageModeMemoryless, _features);
    if (_shadersWrite) {
        range.levelCount = 1;
        for (NSUInteger level = 0; level < _shape.levels; level++, range.baseMipLevel++)
            views.push_back([self viewWithType:viewType(_shape.type, true)
                                         range:range
                                       swizzle:MTLTextureSwizzleChannelsDefault
                                         usage:VK_IMAGE_USAGE_STORAGE_BIT]);
    }
    const bool made = std::ranges::none_of(views, [](VkImageView view) { return view == VK_NULL_HANDLE; });
    if (!made) logRefusal([NSString stringWithFormat:@"a texture of type %lu and pixel format %lu in a shader", _shape.type, _shape.pixelFormat]);
    const bool described = made && [self reserveSlotForLevels:views.size() - 1];
    if (described) adreno::writeTexture(_device->_gpu, _slot, views[0], std::span(views).subspan(1));
    for (VkImageView view : views) vkDestroyImageView(_device->_gpu->handle, view, nullptr);
    return described;
}

- (bool)reserveSlotForLevels:(NSUInteger)writable {
    _slot = adreno::reserveTexture(_device->_gpu, uint32_t(writable));
    if (!_slot) logRefusal(@"out of memory for descriptors");
    return _slot;
}

- (VkImageView)attachmentViewOfLevel:(NSUInteger)level slice:(NSUInteger)slice layers:(NSUInteger)layers {
    os_unfair_lock_lock(&_lock);
    auto found = std::ranges::find_if(_attachments, [&](const AttachmentView &one) {
        return one.level == level && one.slice == slice && one.layers == layers;
    });
    VkImageView view = found == _attachments.end() ? VK_NULL_HANDLE : found->view;
    if (!view) {
        const bool depth = _aspects & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        view = [self viewWithType:layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D
                            range:{_aspects, uint32_t(_firstLevel + level), 1, uint32_t(_firstSlice + slice), uint32_t(layers)}
                          swizzle:MTLTextureSwizzleChannelsDefault
                            usage:VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                                  (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)];
        _attachments.push_back({level, slice, layers, view});
    }
    os_unfair_lock_unlock(&_lock);
    return view;
}

- (VkImageSubresourceLayers)layersOfLevel:(NSUInteger)level slice:(NSUInteger)slice count:(NSUInteger)count {
    const bool is3D = _shape.type == MTLTextureType3D;
    return {_aspects, uint32_t(_firstLevel + level), uint32_t(_firstSlice + (is3D ? 0 : slice)), uint32_t(is3D ? 1 : count)};
}

- (void)dealloc {
    if (!_device) return;                              // refused before it was a resource
    const VkDevice device = _device->_gpu->handle;
    if (_slot) adreno::releaseSlot(_device->_gpu, _slot);
    if (_conversionSlot) adreno::releaseSlot(_device->_gpu, _conversionSlot);
    for (const AttachmentView &one : _attachments) vkDestroyImageView(device, one.view, nullptr);
    if (_ownsImage) vkDestroyImage(device, _image, nullptr);
    if (!_parent && self.isMemoryless && _memory != _device.noMemory) [_device giveMemoryless:_memory];
    if (!_parent) [(AdrenoHeap *)_heap vacate:self];
    if (!_parent && _sparse) [(AdrenoHeap *)_heap takeBackTilesOf:*_sparse];
}

// ---- views

- (instancetype)initAsViewOf:(AdrenoTexture *)parent shape:(const TextureShape &)shape level:(NSUInteger)level slice:(NSUInteger)slice {
    self = [self initWithDevice:parent->_device memory:parent->_memory shape:shape options:parent->_options];
    _parent = parent;
    _image = parent->_image;
    _heap = parent->_heap;
    _heapOffset = parent->_heapOffset;
    _heapBytes = parent->_heapBytes;
    _firstLevel = parent->_firstLevel + level;
    _firstSlice = parent->_firstSlice + slice;
    _plane = parent->_plane;
    _buffer = parent->_buffer;
    _source = parent->_source;
    _codedRows = parent->_codedRows;
    _copied = parent->_copied;
    _bufferOffset = parent->_bufferOffset;
    _rows = parent->_rows;
    _bytesPerRow = parent->_bytesPerRow;
    _texelBytes = parent->_texelBytes;
    _compressed = parent->_compressed;
    _formatList = parent->_formatList;
    _hostTransfer = parent->_hostTransfer;
    _sparse = parent->_sparse;
    bool formatAllowed = true;
    const format::Coded *coded = parent->_codes ? format::coded(shape.pixelFormat) : nullptr;
    if (coded && coded->format == parent->_format) {
        _format = parent->_format;
        _aspects = parent->_aspects;
        _second = parent->_second;
        _codes = std::make_unique<shader::TextureCodes>(*parent->_codes);
        _codes->srgb = coded->srgb;
    } else if (_image != VK_NULL_HANDLE) {
        const format::ResolvedViewFormat resolved = format::resolveImageViewFormat(parent->_format, _format, _formatList);
        if (!resolved.allowed) {
            formatAllowed = false;
        } else {
            _format = resolved.format;
            if (resolved.swapRB) {
                constexpr MTLTextureSwizzleChannels swapRB = {
                    MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha,
                };
                _shape.swizzle = compose(_shape.swizzle, swapRB);
            }
        }
    }
    _features = formatAllowed ? format::features(_device->_gpu->physical, _format) : 0;
    if (formatAllowed && _features && (!_compressed || isOwnFormat(_format, _memory->_surface)) && [self describe]) return self;
    logRefusal([NSString stringWithFormat:@"pixel format %lu as a view of %lu", shape.pixelFormat, parent->_shape.pixelFormat]);
    return nil;
}

- (AdrenoTexture *)viewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                  type:(MTLTextureType)type
                                levels:(NSRange)levels
                                slices:(NSRange)slices
                               swizzle:(MTLTextureSwizzleChannels)swizzle
                                minLOD:(float)minLOD __attribute__((objc_direct)) {
    const bool isTexels = _shape.type == MTLTextureTypeTextureBuffer;
    const bool fits = isTexels ? type == _shape.type && format::info(pixelFormat).blockBytes == _texelBytes && isPlain(swizzle) : _image != VK_NULL_HANDLE;
    if (!fits || !levels.length || !slices.length || NSMaxRange(levels) > _shape.levels || NSMaxRange(slices) > _shape.slices()) {
        logRefusal([NSString stringWithFormat:@"a view of type %lu and pixel format %lu of a texture of type %lu and pixel format %lu", type, pixelFormat,
                                              _shape.type, _shape.pixelFormat]);
        return nil;
    }
    if (_codedRows && pixelFormat != _shape.pixelFormat) {                         // to which the codes are other colours
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixelFormat
                                                                                              width:_shape.width
                                                                                             height:_shape.height
                                                                                          mipmapped:NO];
        descriptor.usage = _shape.usage;
        descriptor.swizzle = compose(swizzle, _shape.swizzle);
        return [[AdrenoTexture alloc] initWithSurface:_source->_memory plane:_plane descriptor:descriptor];
    }
    TextureShape shape = _shape;
    const MTLSize size = _shape.sizeOfLevel(levels.location);
    shape.type = type;
    shape.pixelFormat = pixelFormat;
    shape.width = size.width;
    shape.height = size.height;
    shape.depth = size.depth;
    shape.levels = levels.length;
    shape.layers = slices.length / shape.faces();
    shape.swizzle = compose(swizzle, _shape.swizzle);
    shape.minLOD = minLOD;
    return [[AdrenoTexture alloc] initAsViewOf:self shape:shape level:levels.location slice:slices.location];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)type
                                         levels:(NSRange)levels
                                         slices:(NSRange)slices
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    return [self viewWithPixelFormat:pixelFormat type:type levels:levels slices:slices swizzle:swizzle minLOD:0];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)type
                                         levels:(NSRange)levels
                                         slices:(NSRange)slices {
    return [self newTextureViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices swizzle:MTLTextureSwizzleChannelsDefault];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:_shape.type
                                        levels:NSMakeRange(0, _shape.levels)
                                        slices:NSMakeRange(0, _shape.slices())];
}

- (id<MTLTexture>)newTextureViewWithDescriptor:(MTLTextureViewDescriptor *)descriptor {
    return [self viewWithPixelFormat:descriptor.pixelFormat
                                type:descriptor.textureType
                              levels:descriptor.levelRange
                              slices:descriptor.sliceRange
                             swizzle:descriptor.swizzle
                              minLOD:descriptor.minLOD];
}

// ---- the CPU's access, see Texture+Bytes.mm

- (void)getBytes:(void *)bytes
      bytesPerRow:(NSUInteger)bytesPerRow
    bytesPerImage:(NSUInteger)bytesPerImage
       fromRegion:(MTLRegion)region
      mipmapLevel:(NSUInteger)level
            slice:(NSUInteger)slice {
    [self copy:static_cast<char *>(bytes) bytesPerRow:bytesPerRow bytesPerImage:bytesPerImage region:region level:level slice:slice toTexture:false];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    char *source = static_cast<char *>(const_cast<void *>(bytes));
    [self copy:source bytesPerRow:bytesPerRow bytesPerImage:bytesPerImage region:region level:level slice:slice toTexture:true];
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0];
}
- (void)didModifyData {}

// ---- what it is

- (MTLSizeAndAlign)imageSize { return _imageSize; }
- (MTLTextureType)textureType { return _shape.type; }
- (MTLPixelFormat)pixelFormat { return _shape.pixelFormat; }
- (NSUInteger)width { return _shape.width; }
- (NSUInteger)height { return _shape.height; }
- (NSUInteger)depth { return _shape.depth; }
- (NSUInteger)mipmapLevelCount { return _shape.levels; }
- (NSUInteger)sampleCount { return _shape.samples; }
- (NSUInteger)arrayLength { return _shape.layers; }
- (NSUInteger)numFaces { return _shape.faces(); }
- (MTLTextureUsage)usage { return _shape.usage; }
- (MTLTextureSwizzleChannels)swizzle { return _shape.swizzle; }
- (float)minLOD { return _shape.minLOD; }
- (BOOL)allowGPUOptimizedContents { return _shape.optimizedContents; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (BOOL)isCompressed { return NO; }                    // as another process would have to know to read it
- (NSInteger)compressionFeedback { return 0; }
- (NSUInteger)rotation { return 0; }
- (NSUInteger)sparseSurfaceDefaultValue { return 0; }
- (MTLTextureSparseTier)sparseTextureTier { return _sparse ? MTLTextureSparseTier1 : MTLTextureSparseTierNone; }
- (BOOL)isSparse { return _sparse != nullptr; }
- (NSUInteger)firstMipmapInTail { return _sparse ? std::max<NSUInteger>(_sparse->tail.firstLevel, _firstLevel) - _firstLevel : 0; }
- (NSUInteger)tailSizeInBytes { return _sparse ? _sparse->tail.tiles * _sparse->tileBytes : 0; }
- (NSUInteger)allocatedSize {
    if (!_sparse) return super.allocatedSize;
    std::lock_guard lock(_device->_sparseLock);
    return _sparse->bytes();
}

- (AdrenoTexture *)rootTexture {
    AdrenoTexture *root = self;
    while (root->_parent) root = root->_parent;
    return root;
}
- (id<MTLResource>)rootResource {
    AdrenoTexture *root = self.rootTexture;
    return root->_buffer ?: root;
}
- (id<MTLTexture>)parentTexture { return _parent; }
- (NSUInteger)parentRelativeLevel { return _parent ? _firstLevel - _parent->_firstLevel : 0; }
- (NSUInteger)parentRelativeSlice { return _parent ? _firstSlice - _parent->_firstSlice : 0; }
- (id<MTLBuffer>)buffer { return _buffer; }
- (NSUInteger)bufferOffset { return _buffer ? _bufferOffset : 0; }
- (NSUInteger)bufferBytesPerRow { return _buffer ? _bytesPerRow : 0; }
- (void)makeAliasable {
    [super makeAliasable];
    if (_heap && !_parent) [_buffer makeAliasable];    // which has the place in the heap
}
- (IOSurfaceRef)iosurface { return _source ? _source.iosurface : super.iosurface; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (BOOL)isDrawable { return self.iosurface != nil; }
- (BOOL)isFramebufferOnly { return _shape.usage == MTLTextureUsageRenderTarget; }

- (MTLResourceID)gpuResourceID { return _codes || _copied ? [_device resourceIDOfSpecial:self] : MTLResourceID{shader::textureID(_slot)}; }
- (NSUInteger)gpuHandle { return self.gpuResourceID._impl; }
// MetalSerializer and MetalTools send this without asking; IOGPUMetalTexture and MTLIOAccelTexture return self.
- (uint64_t)uniqueIdentifier { return uintptr_t((__bridge void *)self); }
- (uint32_t)swizzleKey {
    return uint32_t(_shape.swizzle.red) | _shape.swizzle.green << 8 | _shape.swizzle.blue << 16 | uint32_t(_shape.swizzle.alpha) << 24;
}

- (BOOL)isShareable { return self.iosurface != nil; }
- (MTLSharedTextureHandle *)newSharedTextureHandle {
    return self.isShareable ? [[MTLSharedTextureHandle alloc] initWithIOSurface:self.iosurface label:self.label] : nil;
}
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device { return nil; }    // there is no other device
- (id<MTLTexture>)remoteStorageTexture { return nil; }

@end
#endif
