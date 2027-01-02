// SPDX-License-Identifier: BSD-2-Clause-Patent
// Builds an explicit same-family VkImageFormatListCreateInfo format list for mutable textures.
// On Adreno 735 (a7xx_gen2, ubwc_unorm_snorm_int_compatible == true, ubwc_all_formats_compatible == false),
// passing VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT with a NULL format list hits Turnip's force_linear_tile = true
// fallback (tu_image.cc), killing both UBWC 4.0 and TILE6_3 tiling.
// Supplying the full compatible family preserves UBWC 4.0 where hardware-compatible (RGBA8, RG8, BGRA8) and
// preserves TILE6_3 while disabling incompatible UBWC on float<->int mutable families (R32, RG16, RGBA16, etc.)
// so WebKit/ANGLE/WebGL2 pixel-format views never corrupt UBWC metadata or fail view creation.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan_core.h>

namespace format {

struct MutableFormatList {
    VkFormat formats[8] = {};
    uint32_t count = 0;
    bool isMutable = false;

    bool contains(VkFormat fmt) const {
        if (!isMutable) return false;
        if (count == 0) return true;
        for (uint32_t i = 0; i < count; i++)
            if (formats[i] == fmt) return true;
        return false;
    }
};

struct CrossSwizzleView {
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool swapRB = false;
};

struct ResolvedViewFormat {
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool swapRB = false;
    bool allowed = false;
};

// Detects BGRA8 <-> RGBA8 cross-swizzle views that can be served safely via the parent's compatible
// Vulkan format plus an R<->B component swizzle (retaining UBWC 4.0 / TILE6_3 on the underlying image).
inline CrossSwizzleView crossSwizzleView(VkFormat parentFormat, VkFormat viewFormat) {
    if ((parentFormat == VK_FORMAT_B8G8R8A8_UNORM || parentFormat == VK_FORMAT_B8G8R8A8_SRGB) &&
        (viewFormat == VK_FORMAT_R8G8B8A8_UNORM || viewFormat == VK_FORMAT_R8G8B8A8_SRGB)) {
        return {viewFormat == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM, true};
    }
    if ((parentFormat == VK_FORMAT_R8G8B8A8_UNORM || parentFormat == VK_FORMAT_R8G8B8A8_SRGB ||
         parentFormat == VK_FORMAT_R8G8B8A8_SNORM || parentFormat == VK_FORMAT_R8G8B8A8_UINT ||
         parentFormat == VK_FORMAT_R8G8B8A8_SINT) &&
        (viewFormat == VK_FORMAT_B8G8R8A8_UNORM || viewFormat == VK_FORMAT_B8G8R8A8_SRGB)) {
        return {viewFormat == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM, true};
    }
    return {VK_FORMAT_UNDEFINED, false};
}

// Resolves a requested VkImageView format against its parent VkImage's base format and MutableFormatList.
// Allows: (1) identical VkFormat, (2) formats explicitly permitted by parentList, and (3) BGRA8 <-> RGBA8
// cross-swizzle views whose swizzled VkFormat matches parentFormat or parentList. Refuses mismatched views
// over immutable UBWC images instead of creating a Vulkan VUID violation / UBWC decompression corruption.
inline ResolvedViewFormat resolveImageViewFormat(VkFormat parentFormat, VkFormat viewFormat,
                                                 const MutableFormatList &parentList) {
    if (viewFormat == parentFormat) return {viewFormat, false, true};
    if (parentList.contains(viewFormat)) return {viewFormat, false, true};
    const CrossSwizzleView cross = crossSwizzleView(parentFormat, viewFormat);
    if (cross.swapRB && (cross.format == parentFormat || parentList.contains(cross.format)))
        return {cross.format, true, true};
    return {VK_FORMAT_UNDEFINED, false, false};
}

// Never override an explicit MTLTextureUsagePixelFormatView request (even for WindowServer), and keep
// non-WindowServer MTLTextureUsageUnknown textures mutable for full Metal pixel-format view conformance.
// Only WindowServer render targets without explicit PixelFormatView opt into non-mutable UBWC 4.0.
inline bool shouldPreferUbwc(bool isWindowServer, bool explicitPixelFormatView, bool isRenderTarget) {
    return isWindowServer && !explicitPixelFormatView && isRenderTarget;
}

// Formats whose multi-format view family shares a single non-UNKNOWN A735 UBWC compat mode
// (a7xx_gen2: ubwc_unorm_snorm_int_compatible == true, ubwc_all_formats_compatible == false):
// BGRA8 {UNORM, SRGB}, RGBA8 {UNORM, SRGB, SNORM, UINT, SINT}, and RG8 {UNORM, SRGB, SNORM, UINT, SINT}.
// Float/16-bit/32-bit/R8/packed families map to FD6_UBWC_UNKNOWN_COMPAT if given a multi-format list.
inline bool isUbwcCompatibleMutableFamily(VkFormat format) {
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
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

// Returns the full A735 same-family format list matching Mesa's fd6_ubwc_compat_mode() + TILE6_3 compatibility.
// When preferUbwc is true (WindowServer render targets without explicit MTLTextureUsagePixelFormatView),
// avoid emitting an incompatible multi-format list on non-UBWC-mutable families
// (RGBA16F, RG16F, R16F, R32*, R8*, RGB10A2, RG11B10F) so Turnip preserves UBWC 4.0 + TILE6_3 on A735.
inline MutableFormatList mutableFormatList(VkFormat base, VkFormat twin, bool pixelFormatView, bool compressed,
                                           bool preferUbwc = false) {
    MutableFormatList out;
    const bool hasTwin = twin != VK_FORMAT_UNDEFINED && twin != base;
    if (!pixelFormatView || compressed) {
        if (hasTwin && !(preferUbwc && (base == VK_FORMAT_R8_UNORM || base == VK_FORMAT_R8_SRGB))) {
            out.formats[0] = base;
            out.formats[1] = twin;
            out.count = 2;
            out.isMutable = true;
        }
        return out;
    }
    if (preferUbwc && !isUbwcCompatibleMutableFamily(base)) {
        // Keep block-compressed sRGB twins (BC/ETC2/ASTC never use UBWC), but keep uncompressed
        // non-UBWC-mutable families (RGBA16F/RG16F/R16F/R32*/R8*/etc.) non-mutable for UBWC 4.0.
        if (hasTwin && base != VK_FORMAT_R8_UNORM && base != VK_FORMAT_R8_SRGB) {
            out.formats[0] = base;
            out.formats[1] = twin;
            out.count = 2;
            out.isMutable = true;
        }
        return out;
    }

    out.isMutable = true;
    switch (base) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        // BGRA8 stays UBWC 4.0 + TILE6_3; BGRA8 -> RGBA8 views are emulated via crossSwizzleView().
        out.formats[0] = VK_FORMAT_B8G8R8A8_UNORM;
        out.formats[1] = VK_FORMAT_B8G8R8A8_SRGB;
        out.count = 2;
        return out;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
        // All 5 map to FD6_UBWC_R8G8B8A8_INT on a7xx_gen2 (ubwc_unorm_snorm_int_compatible == true).
        out.formats[0] = VK_FORMAT_R8G8B8A8_UNORM;
        out.formats[1] = VK_FORMAT_R8G8B8A8_SRGB;
        out.formats[2] = VK_FORMAT_R8G8B8A8_SNORM;
        out.formats[3] = VK_FORMAT_R8G8B8A8_UINT;
        out.formats[4] = VK_FORMAT_R8G8B8A8_SINT;
        out.count = 5;
        return out;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SRGB:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT:
        // All 5 map to FD6_UBWC_R8G8_INT on a7xx_gen2.
        out.formats[0] = VK_FORMAT_R8G8_UNORM;
        out.formats[1] = VK_FORMAT_R8G8_SRGB;
        out.formats[2] = VK_FORMAT_R8G8_SNORM;
        out.formats[3] = VK_FORMAT_R8G8_UINT;
        out.formats[4] = VK_FORMAT_R8G8_SINT;
        out.count = 5;
        return out;
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SRGB:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_SINT:
        out.formats[0] = VK_FORMAT_R8_UNORM;
        out.formats[1] = VK_FORMAT_R8_SRGB;
        out.formats[2] = VK_FORMAT_R8_SNORM;
        out.formats[3] = VK_FORMAT_R8_UINT;
        out.formats[4] = VK_FORMAT_R8_SINT;
        out.count = 5;
        return out;
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16_SFLOAT:
        out.formats[0] = VK_FORMAT_R16_UNORM;
        out.formats[1] = VK_FORMAT_R16_SNORM;
        out.formats[2] = VK_FORMAT_R16_UINT;
        out.formats[3] = VK_FORMAT_R16_SINT;
        out.formats[4] = VK_FORMAT_R16_SFLOAT;
        out.count = 5;
        return out;
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16_SFLOAT:
        out.formats[0] = VK_FORMAT_R16G16_UNORM;
        out.formats[1] = VK_FORMAT_R16G16_SNORM;
        out.formats[2] = VK_FORMAT_R16G16_UINT;
        out.formats[3] = VK_FORMAT_R16G16_SINT;
        out.formats[4] = VK_FORMAT_R16G16_SFLOAT;
        out.count = 5;
        return out;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        out.formats[0] = VK_FORMAT_R16G16B16A16_UNORM;
        out.formats[1] = VK_FORMAT_R16G16B16A16_SNORM;
        out.formats[2] = VK_FORMAT_R16G16B16A16_UINT;
        out.formats[3] = VK_FORMAT_R16G16B16A16_SINT;
        out.formats[4] = VK_FORMAT_R16G16B16A16_SFLOAT;
        out.count = 5;
        return out;
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32_SFLOAT:
        out.formats[0] = VK_FORMAT_R32_UINT;
        out.formats[1] = VK_FORMAT_R32_SINT;
        out.formats[2] = VK_FORMAT_R32_SFLOAT;
        out.count = 3;
        return out;
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT:
        out.formats[0] = VK_FORMAT_R32G32_UINT;
        out.formats[1] = VK_FORMAT_R32G32_SINT;
        out.formats[2] = VK_FORMAT_R32G32_SFLOAT;
        out.count = 3;
        return out;
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        out.formats[0] = VK_FORMAT_R32G32B32A32_UINT;
        out.formats[1] = VK_FORMAT_R32G32B32A32_SINT;
        out.formats[2] = VK_FORMAT_R32G32B32A32_SFLOAT;
        out.count = 3;
        return out;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        out.formats[0] = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        out.formats[1] = VK_FORMAT_A2B10G10R10_UINT_PACK32;
        out.count = 2;
        return out;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
        out.formats[0] = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        out.formats[1] = VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
        out.count = 2;
        return out;
    default:
        out.formats[0] = base;
        out.count = 1;
        if (hasTwin) out.formats[out.count++] = twin;
        return out;
    }
}

}  // namespace format
