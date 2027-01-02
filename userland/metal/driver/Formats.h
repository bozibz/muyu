// SPDX-License-Identifier: BSD-2-Clause-Patent
// Metal's pixel and vertex formats as this GPU holds them.
#pragma once
#import "MetalSPI.h"
#include "../shader_abi.h"

namespace format {

// The formats Metal's public header does not name.
constexpr MTLPixelFormat YCBCR8_420_2P = MTLPixelFormat(500), YCBCR8_422_2P = MTLPixelFormat(502), YCBCR8_444_2P = MTLPixelFormat(503),
                         YCBCR10_420_2P = MTLPixelFormat(505), YCBCR10_422_2P = MTLPixelFormat(506), YCBCR10_444_2P = MTLPixelFormat(507),
                         RGB8_420_2P = MTLPixelFormat(540), RGB8_422_2P = MTLPixelFormat(541), RGB8_444_2P = MTLPixelFormat(542),
                         RGB10_420_2P = MTLPixelFormat(543), RGB10_422_2P = MTLPixelFormat(544), RGB10_444_2P = MTLPixelFormat(545),
                         YCBCR8_420_2P_sRGB = MTLPixelFormat(520), YCBCR8_422_2P_sRGB = MTLPixelFormat(522),
                         YCBCR8_444_2P_sRGB = MTLPixelFormat(523),
                         RGB10A8_2P_XR10 = MTLPixelFormat(550), RGB10A8_2P_XR10_sRGB = MTLPixelFormat(551);

enum class Values : uint8_t { Float, Unsigned, Signed };

struct Info {
    VkFormat format;                                   // VK_FORMAT_UNDEFINED: this GPU has no form of it
    uint8_t blockBytes, blockWidth, blockHeight;
    Values values;
    VkImageAspectFlags aspects;
};
const Info &info(MTLPixelFormat);
// Eight samples of an attachment at most have 512 bits, as tu_formats.cc says.
inline bool takesSamples(const Info &format, NSUInteger samples) { return samples < 8 || format.blockBytes <= 8; }
MTLPixelFormat twin(MTLPixelFormat);                   // the same texels with the other transfer function, linear or sRGB; or itself

// How a surface holds a format whose texels are codes, see shader::TextureCodes, or none for one that holds colours.
enum class Codes : uint8_t { YCbCr, Components, Extended, ExtendedWords };
struct Coded {
    VkFormat format;                                   // of the first plane
    uint8_t texelBytes;
    MTLPixelFormat second;                             // of the second plane, invalid when there is none
    uint8_t secondX, secondY;                          // texels of the first plane per texel of the second
    Codes codes;
    uint8_t bits;
    bool srgb;                                         // the codes are of colours encoded with sRGB's curve
};
const Coded *coded(MTLPixelFormat);

enum class YCbCrMatrix : uint8_t { BT601, BT709, BT2020, Codes };
shader::TextureCodes decoding(const Coded &, YCbCrMatrix, bool fullRange);     // the last two are for video
// A texel of an extended range in one plane, and the colour that an image holds for it.
void decode(const Coded &, const char *codes, __fp16 (&color)[4]);
void encode(const Coded &, const __fp16 (&color)[4], char *codes);

VkFormatFeatureFlags2 features(VkPhysicalDevice, VkFormat);

VkFormat vertex(MTLVertexFormat, bool toFloat);        // VK_FORMAT_UNDEFINED: this GPU cannot fetch it for such an attribute

}  // namespace format
