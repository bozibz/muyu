// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Formats.h"

#include <algorithm>
#include <array>

namespace format {
namespace {

constexpr VkImageAspectFlags Color = VK_IMAGE_ASPECT_COLOR_BIT, Depth = VK_IMAGE_ASPECT_DEPTH_BIT, Stencil = VK_IMAGE_ASPECT_STENCIL_BIT;

struct Entry {
    MTLPixelFormat metal;
    Info info;
};

constexpr Entry texel(MTLPixelFormat metal, VkFormat format, uint8_t bytes, Values values = Values::Float) {
    return {metal, {format, bytes, 1, 1, values, Color}};
}
constexpr Entry block(MTLPixelFormat metal, VkFormat format, uint8_t bytes, uint8_t width = 4, uint8_t height = 4) {
    return {metal, {format, bytes, width, height, Values::Float, Color}};
}

constexpr Entry entries[] = {
    texel(MTLPixelFormatA8Unorm, VK_FORMAT_A8_UNORM, 1),
    texel(MTLPixelFormatR8Unorm, VK_FORMAT_R8_UNORM, 1),
    texel(MTLPixelFormatR8Unorm_sRGB, VK_FORMAT_R8_SRGB, 1),
    texel(MTLPixelFormatR8Snorm, VK_FORMAT_R8_SNORM, 1),
    texel(MTLPixelFormatR8Uint, VK_FORMAT_R8_UINT, 1, Values::Unsigned),
    texel(MTLPixelFormatR8Sint, VK_FORMAT_R8_SINT, 1, Values::Signed),
    texel(MTLPixelFormatR16Unorm, VK_FORMAT_R16_UNORM, 2),
    texel(MTLPixelFormatR16Snorm, VK_FORMAT_R16_SNORM, 2),
    texel(MTLPixelFormatR16Uint, VK_FORMAT_R16_UINT, 2, Values::Unsigned),
    texel(MTLPixelFormatR16Sint, VK_FORMAT_R16_SINT, 2, Values::Signed),
    texel(MTLPixelFormatR16Float, VK_FORMAT_R16_SFLOAT, 2),
    texel(MTLPixelFormatRG8Unorm, VK_FORMAT_R8G8_UNORM, 2),
    texel(MTLPixelFormatRG8Unorm_sRGB, VK_FORMAT_R8G8_SRGB, 2),
    texel(MTLPixelFormatRG8Snorm, VK_FORMAT_R8G8_SNORM, 2),
    texel(MTLPixelFormatRG8Uint, VK_FORMAT_R8G8_UINT, 2, Values::Unsigned),
    texel(MTLPixelFormatRG8Sint, VK_FORMAT_R8G8_SINT, 2, Values::Signed),
    texel(MTLPixelFormatB5G6R5Unorm, VK_FORMAT_R5G6B5_UNORM_PACK16, 2),
    texel(MTLPixelFormatA1BGR5Unorm, VK_FORMAT_R5G5B5A1_UNORM_PACK16, 2),
    texel(MTLPixelFormatABGR4Unorm, VK_FORMAT_R4G4B4A4_UNORM_PACK16, 2),
    texel(MTLPixelFormatBGR5A1Unorm, VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2),
    texel(MTLPixelFormatR32Uint, VK_FORMAT_R32_UINT, 4, Values::Unsigned),
    texel(MTLPixelFormatR32Sint, VK_FORMAT_R32_SINT, 4, Values::Signed),
    texel(MTLPixelFormatR32Float, VK_FORMAT_R32_SFLOAT, 4),
    texel(MTLPixelFormatRG16Unorm, VK_FORMAT_R16G16_UNORM, 4),
    texel(MTLPixelFormatRG16Snorm, VK_FORMAT_R16G16_SNORM, 4),
    texel(MTLPixelFormatRG16Uint, VK_FORMAT_R16G16_UINT, 4, Values::Unsigned),
    texel(MTLPixelFormatRG16Sint, VK_FORMAT_R16G16_SINT, 4, Values::Signed),
    texel(MTLPixelFormatRG16Float, VK_FORMAT_R16G16_SFLOAT, 4),
    texel(MTLPixelFormatRGBA8Unorm, VK_FORMAT_R8G8B8A8_UNORM, 4),
    texel(MTLPixelFormatRGBA8Unorm_sRGB, VK_FORMAT_R8G8B8A8_SRGB, 4),
    texel(MTLPixelFormatRGBA8Snorm, VK_FORMAT_R8G8B8A8_SNORM, 4),
    texel(MTLPixelFormatRGBA8Uint, VK_FORMAT_R8G8B8A8_UINT, 4, Values::Unsigned),
    texel(MTLPixelFormatRGBA8Sint, VK_FORMAT_R8G8B8A8_SINT, 4, Values::Signed),
    texel(MTLPixelFormatBGRA8Unorm, VK_FORMAT_B8G8R8A8_UNORM, 4),
    texel(MTLPixelFormatBGRA8Unorm_sRGB, VK_FORMAT_B8G8R8A8_SRGB, 4),
    texel(MTLPixelFormatRGB10A2Unorm, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4),
    texel(MTLPixelFormatRGB10A2Uint, VK_FORMAT_A2B10G10R10_UINT_PACK32, 4, Values::Unsigned),
    texel(MTLPixelFormatRG11B10Float, VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4),
    texel(MTLPixelFormatRGB9E5Float, VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, 4),
    texel(MTLPixelFormatBGR10A2Unorm, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4),
    // Held as its codes, which TextureCodes and ColorCode translate. The other extended range formats are held as the colours themselves,
    // but for a surface's that is only read, see codedEntries.
    texel(MTLPixelFormatBGR10_XR, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4),
    texel(MTLPixelFormatBGR10_XR_sRGB, VK_FORMAT_R16G16B16A16_SFLOAT, 0),
    texel(MTLPixelFormatBGRA10_XR, VK_FORMAT_R16G16B16A16_SFLOAT, 0),
    texel(MTLPixelFormatBGRA10_XR_sRGB, VK_FORMAT_R16G16B16A16_SFLOAT, 0),
    texel(RGB10A8_2P_XR10, VK_FORMAT_R16G16B16A16_SFLOAT, 0),
    texel(RGB10A8_2P_XR10_sRGB, VK_FORMAT_R16G16B16A16_SFLOAT, 0),
    // RenderBox draws to these for an opaque layer. The second has the curve that the first lacks: QuartzCore reads both as the first.
    texel(RGB8_444_2P, VK_FORMAT_R8G8B8A8_UNORM, 0),
    texel(YCBCR8_444_2P_sRGB, VK_FORMAT_R16G16B16A16_SFLOAT, 0),
    texel(MTLPixelFormatRG32Uint, VK_FORMAT_R32G32_UINT, 8, Values::Unsigned),
    texel(MTLPixelFormatRG32Sint, VK_FORMAT_R32G32_SINT, 8, Values::Signed),
    texel(MTLPixelFormatRG32Float, VK_FORMAT_R32G32_SFLOAT, 8),
    texel(MTLPixelFormatRGBA16Unorm, VK_FORMAT_R16G16B16A16_UNORM, 8),
    texel(MTLPixelFormatRGBA16Snorm, VK_FORMAT_R16G16B16A16_SNORM, 8),
    texel(MTLPixelFormatRGBA16Uint, VK_FORMAT_R16G16B16A16_UINT, 8, Values::Unsigned),
    texel(MTLPixelFormatRGBA16Sint, VK_FORMAT_R16G16B16A16_SINT, 8, Values::Signed),
    texel(MTLPixelFormatRGBA16Float, VK_FORMAT_R16G16B16A16_SFLOAT, 8),
    texel(MTLPixelFormatRGBA32Uint, VK_FORMAT_R32G32B32A32_UINT, 16, Values::Unsigned),
    texel(MTLPixelFormatRGBA32Sint, VK_FORMAT_R32G32B32A32_SINT, 16, Values::Signed),
    texel(MTLPixelFormatRGBA32Float, VK_FORMAT_R32G32B32A32_SFLOAT, 16),
    {MTLPixelFormatGBGR422, {VK_FORMAT_G8B8G8R8_422_UNORM, 4, 2, 1, Values::Float, Color}},
    {MTLPixelFormatBGRG422, {VK_FORMAT_B8G8R8G8_422_UNORM, 4, 2, 1, Values::Float, Color}},

    block(MTLPixelFormatBC1_RGBA, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8),
    block(MTLPixelFormatBC1_RGBA_sRGB, VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8),
    block(MTLPixelFormatBC2_RGBA, VK_FORMAT_BC2_UNORM_BLOCK, 16),
    block(MTLPixelFormatBC2_RGBA_sRGB, VK_FORMAT_BC2_SRGB_BLOCK, 16),
    block(MTLPixelFormatBC3_RGBA, VK_FORMAT_BC3_UNORM_BLOCK, 16),
    block(MTLPixelFormatBC3_RGBA_sRGB, VK_FORMAT_BC3_SRGB_BLOCK, 16),
    block(MTLPixelFormatBC4_RUnorm, VK_FORMAT_BC4_UNORM_BLOCK, 8),
    block(MTLPixelFormatBC4_RSnorm, VK_FORMAT_BC4_SNORM_BLOCK, 8),
    block(MTLPixelFormatBC5_RGUnorm, VK_FORMAT_BC5_UNORM_BLOCK, 16),
    block(MTLPixelFormatBC5_RGSnorm, VK_FORMAT_BC5_SNORM_BLOCK, 16),
    block(MTLPixelFormatBC6H_RGBFloat, VK_FORMAT_BC6H_SFLOAT_BLOCK, 16),
    block(MTLPixelFormatBC6H_RGBUfloat, VK_FORMAT_BC6H_UFLOAT_BLOCK, 16),
    block(MTLPixelFormatBC7_RGBAUnorm, VK_FORMAT_BC7_UNORM_BLOCK, 16),
    block(MTLPixelFormatBC7_RGBAUnorm_sRGB, VK_FORMAT_BC7_SRGB_BLOCK, 16),
    block(MTLPixelFormatEAC_R11Unorm, VK_FORMAT_EAC_R11_UNORM_BLOCK, 8),
    block(MTLPixelFormatEAC_R11Snorm, VK_FORMAT_EAC_R11_SNORM_BLOCK, 8),
    block(MTLPixelFormatEAC_RG11Unorm, VK_FORMAT_EAC_R11G11_UNORM_BLOCK, 16),
    block(MTLPixelFormatEAC_RG11Snorm, VK_FORMAT_EAC_R11G11_SNORM_BLOCK, 16),
    block(MTLPixelFormatEAC_RGBA8, VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, 16),
    block(MTLPixelFormatEAC_RGBA8_sRGB, VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, 16),
    block(MTLPixelFormatETC2_RGB8, VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, 8),
    block(MTLPixelFormatETC2_RGB8_sRGB, VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK, 8),
    block(MTLPixelFormatETC2_RGB8A1, VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK, 8),
    block(MTLPixelFormatETC2_RGB8A1_sRGB, VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK, 8),
#define ASTC(W, H) \
    block(MTLPixelFormatASTC_##W##x##H##_sRGB, VK_FORMAT_ASTC_##W##x##H##_SRGB_BLOCK, 16, W, H), \
    block(MTLPixelFormatASTC_##W##x##H##_LDR, VK_FORMAT_ASTC_##W##x##H##_UNORM_BLOCK, 16, W, H), \
    block(MTLPixelFormatASTC_##W##x##H##_HDR, VK_FORMAT_ASTC_##W##x##H##_SFLOAT_BLOCK, 16, W, H)
    ASTC(4, 4), ASTC(5, 4), ASTC(5, 5), ASTC(6, 5), ASTC(6, 6), ASTC(8, 5), ASTC(8, 6), ASTC(8, 8),
    ASTC(10, 5), ASTC(10, 6), ASTC(10, 8), ASTC(10, 10), ASTC(12, 10), ASTC(12, 12),
#undef ASTC

    {MTLPixelFormatDepth16Unorm, {VK_FORMAT_D16_UNORM, 2, 1, 1, Values::Float, Depth}},
    {MTLPixelFormatDepth32Float, {VK_FORMAT_D32_SFLOAT, 4, 1, 1, Values::Float, Depth}},
    {MTLPixelFormatStencil8, {VK_FORMAT_S8_UINT, 1, 1, 1, Values::Unsigned, Stencil}},
    {MTLPixelFormatDepth32Float_Stencil8, {VK_FORMAT_D32_SFLOAT_S8_UINT, 5, 1, 1, Values::Float, Depth | Stencil}},
    {MTLPixelFormatX32_Stencil8, {VK_FORMAT_D32_SFLOAT_S8_UINT, 1, 1, 1, Values::Unsigned, Stencil}},
};

struct CodedEntry {
    MTLPixelFormat metal;
    Coded coded;
};
constexpr Coded video(uint8_t bits, uint8_t secondX, uint8_t secondY, Codes codes, bool srgb = false) {
    if (bits == 8) return {VK_FORMAT_R8_UNORM, 1, MTLPixelFormatRG8Unorm, secondX, secondY, codes, 8, srgb};
    return {VK_FORMAT_R16_UNORM, 2, MTLPixelFormatRG16Unorm, secondX, secondY, codes, bits, srgb};
}
constexpr Coded extended(VkFormat format, uint8_t bytes, Codes codes, bool srgb, MTLPixelFormat second = MTLPixelFormatInvalid) {
    return {format, bytes, second, 1, 1, codes, 10, srgb};
}
constexpr CodedEntry codedEntries[] = {
    {YCBCR8_420_2P, video(8, 2, 2, Codes::YCbCr)},
    {YCBCR8_422_2P, video(8, 2, 1, Codes::YCbCr)},
    {YCBCR8_444_2P, video(8, 1, 1, Codes::YCbCr)},
    {YCBCR10_420_2P, video(10, 2, 2, Codes::YCbCr)},
    {YCBCR10_422_2P, video(10, 2, 1, Codes::YCbCr)},
    {YCBCR10_444_2P, video(10, 1, 1, Codes::YCbCr)},
    {YCBCR8_420_2P_sRGB, video(8, 2, 2, Codes::YCbCr, true)},
    {YCBCR8_422_2P_sRGB, video(8, 2, 1, Codes::YCbCr, true)},
    {YCBCR8_444_2P_sRGB, video(8, 1, 1, Codes::YCbCr, true)},
    {RGB8_420_2P, video(8, 2, 2, Codes::Components)},
    {RGB8_422_2P, video(8, 2, 1, Codes::Components)},
    {RGB8_444_2P, video(8, 1, 1, Codes::Components)},
    {RGB10_420_2P, video(10, 2, 2, Codes::Components)},
    {RGB10_422_2P, video(10, 2, 1, Codes::Components)},
    {RGB10_444_2P, video(10, 1, 1, Codes::Components)},
    {RGB10A8_2P_XR10, extended(VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4, Codes::Extended, false, MTLPixelFormatR8Unorm)},
    {RGB10A8_2P_XR10_sRGB, extended(VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4, Codes::Extended, true, MTLPixelFormatR8Unorm)},
    {MTLPixelFormatBGRA10_XR, extended(VK_FORMAT_R16G16B16A16_UNORM, 8, Codes::ExtendedWords, false)},
    {MTLPixelFormatBGRA10_XR_sRGB, extended(VK_FORMAT_R16G16B16A16_UNORM, 8, Codes::ExtendedWords, true)},
    {MTLPixelFormatBGR10_XR, extended(VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4, Codes::Extended, false)},
    {MTLPixelFormatBGR10_XR_sRGB, extended(VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4, Codes::Extended, true)},
};

constexpr size_t lastFormat = 640;
constexpr auto table = [] {
    std::array<Info, lastFormat> all = {};
    for (const Entry &entry : entries) all[entry.metal] = entry.info;
    return all;
}();

}  // namespace

const Info &info(MTLPixelFormat metal) {
    static constexpr Info none = {};
    return metal < lastFormat ? table[metal] : none;
}

MTLPixelFormat twin(MTLPixelFormat metal) {
    switch (metal) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatRG8Unorm: case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBC1_RGBA: case MTLPixelFormatBC2_RGBA: case MTLPixelFormatBC3_RGBA: case MTLPixelFormatBC7_RGBAUnorm:
    case MTLPixelFormatEAC_RGBA8: case MTLPixelFormatETC2_RGB8: case MTLPixelFormatETC2_RGB8A1:
        return MTLPixelFormat(metal + 1);
    case MTLPixelFormatR8Unorm_sRGB: case MTLPixelFormatRG8Unorm_sRGB: case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatBC1_RGBA_sRGB: case MTLPixelFormatBC2_RGBA_sRGB:
    case MTLPixelFormatBC3_RGBA_sRGB: case MTLPixelFormatBC7_RGBAUnorm_sRGB: case MTLPixelFormatEAC_RGBA8_sRGB:
    case MTLPixelFormatETC2_RGB8_sRGB: case MTLPixelFormatETC2_RGB8A1_sRGB:
        return MTLPixelFormat(metal - 1);
    default: break;
    }
    constexpr NSUInteger apart = MTLPixelFormatASTC_4x4_LDR - MTLPixelFormatASTC_4x4_sRGB;
    if (metal >= MTLPixelFormatASTC_4x4_sRGB && metal <= MTLPixelFormatASTC_12x12_sRGB) return MTLPixelFormat(metal + apart);
    if (metal >= MTLPixelFormatASTC_4x4_LDR && metal <= MTLPixelFormatASTC_12x12_LDR) return MTLPixelFormat(metal - apart);
    return metal;
}

const Coded *coded(MTLPixelFormat metal) {
    auto entry = std::ranges::find(codedEntries, metal, &CodedEntry::metal);
    return entry == std::end(codedEntries) ? nullptr : &entry->coded;
}

namespace {

// Codes are Y, Cb, Cr; a component format shows them as red Cr, green Y and blue Cb.
void decodeComponents(const Coded &coded, bool converted, float (&matrix)[3][4]) {
    const float top = (1 << coded.bits) - 1, code = coded.bits == 8 ? 255 : 65535.0f / 64;
    constexpr int source[2][3] = {{2, 0, 1}, {0, 1, 2}};
    for (int channel = 0; channel < 3; channel++) matrix[channel][source[converted][channel]] = code / top;
}

void decodeVideo(const Coded &coded, YCbCrMatrix from, bool fullRange, float (&matrix)[3][4]) {
    // A 10-bit code is the high bits of a 16-bit word, which the texture reads as word / 65535.
    const float top = (1 << coded.bits) - 1, code = coded.bits == 8 ? 255 : 65535.0f / 64;
    static constexpr float weights[][2] = {{0.299f, 0.114f}, {0.2126f, 0.0722f}, {0.2627f, 0.0593f}};
    const auto [red, blue] = weights[int(from)];
    const float green = 1 - red - blue, unit = 1 << (coded.bits - 8);
    const float lumaScale = code / (fullRange ? top : 219 * unit), lumaOffset = fullRange ? 0 : -16.0f / 219;
    const float chromaScale = code / (fullRange ? top : 224 * unit), chromaOffset = -128 * unit / (fullRange ? top : 224 * unit);
    const float fromCb[3] = {0, -2 * blue * (1 - blue) / green, 2 * (1 - blue)};
    const float fromCr[3] = {2 * (1 - red), -2 * red * (1 - red) / green, 0};
    for (int channel = 0; channel < 3; channel++) {
        matrix[channel][0] = lumaScale;
        matrix[channel][1] = fromCb[channel] * chromaScale;
        matrix[channel][2] = fromCr[channel] * chromaScale;
        matrix[channel][3] = lumaOffset + (fromCb[channel] + fromCr[channel]) * chromaOffset;
    }
}

}  // namespace

shader::TextureCodes decoding(const Coded &coded, YCbCrMatrix matrix, bool fullRange) {
    shader::TextureCodes codes = {.alpha = {0, 1}, .srgb = coded.srgb};
    // An extended range has 510 codes from black, 384, to white.
    constexpr float black = -384.0f / 510, word = 65535.0f / 64 / 510;
    switch (coded.codes) {
    case Codes::YCbCr:
        // Without a known matrix they are taken for red, green and blue.
        if (matrix == YCbCrMatrix::Codes) decodeComponents(coded, true, codes.matrix);
        else decodeVideo(coded, matrix, fullRange, codes.matrix);
        break;
    case Codes::Components: decodeComponents(coded, false, codes.matrix); break;
    case Codes::Extended:
        for (int channel = 0; channel < 3; channel++) {
            codes.matrix[channel][channel] = 1023.0f / 510;
            codes.matrix[channel][3] = black;
        }
        break;
    case Codes::ExtendedWords:                         // blue, green, red and alpha, in the high bits of a word each
        for (int channel = 0; channel < 3; channel++) {
            codes.matrix[channel][2 - channel] = word;
            codes.matrix[channel][3] = black;
        }
        codes.alpha[0] = word;
        codes.alpha[1] = black;
        break;
    }
    if (coded.second == MTLPixelFormatR8Unorm) {
        codes.planeIsAlpha = 1;
        codes.alpha[0] = 1;
        codes.alpha[1] = 0;
    }
    return codes;
}

namespace {

// sRGB's curve, which goes on below black as its mirror image.
float toLinear(float value) {
    const float size = fabsf(value);
    return copysignf(size <= 0.04045f ? size / 12.92f : powf((size + 0.055f) / 1.055f, 2.4f), value);
}
float fromLinear(float value) {
    const float size = fabsf(value);
    return copysignf(size <= 0.0031308f ? size * 12.92f : 1.055f * powf(size, 1 / 2.4f) - 0.055f, value);
}

}  // namespace

void decode(const Coded &coded, const char *codes, __fp16 (&color)[4]) {
    uint32_t channels[4] = {0, 0, 0, 894};
    if (coded.codes == Codes::ExtendedWords) {
        uint16_t words[4];
        memcpy(words, codes, sizeof words);
        for (int channel = 0; channel < 4; channel++) channels[channel] = words[channel < 3 ? 2 - channel : 3] >> 6;
    } else {
        uint32_t packed;
        memcpy(&packed, codes, sizeof packed);
        for (int channel = 0; channel < 3; channel++) channels[channel] = packed >> 10 * (2 - channel) & 1023;
    }
    for (int channel = 0; channel < 4; channel++) {
        const float value = (float(channels[channel]) - 384) / 510;
        color[channel] = coded.srgb && channel < 3 ? toLinear(value) : value;
    }
}

void encode(const Coded &coded, const __fp16 (&color)[4], char *codes) {
    uint32_t channels[4];
    for (int channel = 0; channel < 4; channel++) {
        const float value = coded.srgb && channel < 3 ? fromLinear(color[channel]) : color[channel];
        channels[channel] = uint32_t(lrintf(std::clamp(value * 510 + 384, 0.0f, 1023.0f)));
    }
    if (coded.codes == Codes::ExtendedWords) {
        uint16_t words[4];
        for (int channel = 0; channel < 4; channel++) words[channel < 3 ? 2 - channel : 3] = uint16_t(channels[channel] << 6);
        memcpy(codes, words, sizeof words);
    } else {
        const uint32_t packed = channels[2] | channels[1] << 10 | channels[0] << 20 | 3u << 30;
        memcpy(codes, &packed, sizeof packed);
    }
}

VkFormatFeatureFlags2 features(VkPhysicalDevice physical, VkFormat format) {
    VkFormatProperties3 all = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
    VkFormatProperties2 properties = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &all};
    vkGetPhysicalDeviceFormatProperties2(physical, format, &properties);
    return all.optimalTilingFeatures;
}

VkFormat vertex(MTLVertexFormat metal, bool toFloat) {
    switch (metal) {
#define CASE(NAME, FORMAT) case MTLVertexFormat##NAME: return VK_FORMAT_##FORMAT
// Integers, which the GPU converts for an attribute of floating point.
#define INTEGERS(NAME, FORMAT)                                                                                                        \
    case MTLVertexFormatU##NAME: return toFloat ? VK_FORMAT_##FORMAT##_USCALED : VK_FORMAT_##FORMAT##_UINT;                           \
    case MTLVertexFormat##NAME: return toFloat ? VK_FORMAT_##FORMAT##_SSCALED : VK_FORMAT_##FORMAT##_SINT
#define NORMALIZED(NAME, FORMAT) CASE(U##NAME##Normalized, FORMAT##_UNORM); CASE(NAME##Normalized, FORMAT##_SNORM)
#define WORDS(NAME, FORMAT)                                                                                                           \
    case MTLVertexFormatUInt##NAME: return toFloat ? VK_FORMAT_UNDEFINED : VK_FORMAT_##FORMAT##_UINT;                                 \
    case MTLVertexFormatInt##NAME: return toFloat ? VK_FORMAT_UNDEFINED : VK_FORMAT_##FORMAT##_SINT;                                  \
    CASE(Float##NAME, FORMAT##_SFLOAT)
    INTEGERS(Char, R8); INTEGERS(Char2, R8G8); INTEGERS(Char3, R8G8B8); INTEGERS(Char4, R8G8B8A8);
    INTEGERS(Short, R16); INTEGERS(Short2, R16G16); INTEGERS(Short3, R16G16B16); INTEGERS(Short4, R16G16B16A16);
    NORMALIZED(Char, R8); NORMALIZED(Char2, R8G8); NORMALIZED(Char3, R8G8B8); NORMALIZED(Char4, R8G8B8A8);
    NORMALIZED(Short, R16); NORMALIZED(Short2, R16G16); NORMALIZED(Short3, R16G16B16); NORMALIZED(Short4, R16G16B16A16);
    WORDS(, R32); WORDS(2, R32G32); WORDS(3, R32G32B32); WORDS(4, R32G32B32A32);
    CASE(Half, R16_SFLOAT); CASE(Half2, R16G16_SFLOAT); CASE(Half3, R16G16B16_SFLOAT); CASE(Half4, R16G16B16A16_SFLOAT);
    CASE(Int1010102Normalized, A2B10G10R10_SNORM_PACK32); CASE(UInt1010102Normalized, A2B10G10R10_UNORM_PACK32);
    CASE(UChar4Normalized_BGRA, B8G8R8A8_UNORM);
    CASE(FloatRG11B10, B10G11R11_UFLOAT_PACK32);
#undef WORDS
#undef NORMALIZED
#undef INTEGERS
#undef CASE
    default: return VK_FORMAT_UNDEFINED;
    }
}

}  // namespace format
