// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <initializer_list>

#include "../driver/TextureFormats.h"

int main() {
    // Non-mutable, no twin -> no format list, not mutable.
    {
        auto l = format::mutableFormatList(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, false, false);
        assert(!l.isMutable && l.count == 0);
        assert(!l.contains(VK_FORMAT_R8G8B8A8_UNORM));
    }
    // Non-mutable with sRGB twin -> 2-element twin list.
    {
        auto l = format::mutableFormatList(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, false, false);
        assert(l.isMutable && l.count == 2);
        assert(l.contains(VK_FORMAT_B8G8R8A8_UNORM) && l.contains(VK_FORMAT_B8G8R8A8_SRGB));
        assert(!l.contains(VK_FORMAT_R8G8B8A8_UNORM));
    }
    // PixelFormatView on BGRA8Unorm / BGRA8Unorm_sRGB -> {BGRA8_UNORM, BGRA8_SRGB} (preserves UBWC + TILE6_3).
    {
        for (VkFormat base : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB}) {
            auto l = format::mutableFormatList(base, base == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM, true, false);
            assert(l.isMutable && l.count == 2);
            assert(l.contains(VK_FORMAT_B8G8R8A8_UNORM) && l.contains(VK_FORMAT_B8G8R8A8_SRGB));
        }
    }
    // PixelFormatView on RGBA8 family -> all 5 A735 UBWC-compatible formats.
    {
        for (VkFormat base : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_SNORM,
                              VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT}) {
            auto l = format::mutableFormatList(base, base, true, false);
            assert(l.isMutable && l.count == 5);
            assert(l.contains(VK_FORMAT_R8G8B8A8_UNORM));
            assert(l.contains(VK_FORMAT_R8G8B8A8_SRGB));
            assert(l.contains(VK_FORMAT_R8G8B8A8_SNORM));
            assert(l.contains(VK_FORMAT_R8G8B8A8_UINT));
            assert(l.contains(VK_FORMAT_R8G8B8A8_SINT));
        }
    }
    // PixelFormatView on RG8 and R8 families -> all 5 formats.
    {
        auto rg8 = format::mutableFormatList(VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SRGB, true, false);
        assert(rg8.isMutable && rg8.count == 5);
        assert(rg8.contains(VK_FORMAT_R8G8_SNORM) && rg8.contains(VK_FORMAT_R8G8_UINT) && rg8.contains(VK_FORMAT_R8G8_SINT));

        auto r8 = format::mutableFormatList(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UNORM, true, false);
        assert(r8.isMutable && r8.count == 5);
        assert(r8.contains(VK_FORMAT_R8_SRGB) && r8.contains(VK_FORMAT_R8_SNORM) &&
               r8.contains(VK_FORMAT_R8_UINT) && r8.contains(VK_FORMAT_R8_SINT));

        // Non-PixelFormatView R8Unorm (with no implicit sRGB twin) stays single-format to keep A735 8bpp UBWC.
        auto r8Single = format::mutableFormatList(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UNORM, false, false);
        assert(!r8Single.isMutable && r8Single.count == 0);
    }
    // PixelFormatView on R32 / RG32 / RGBA32 families -> UINT + SINT + SFLOAT (fixes WebGL2 R32Float <-> R32Uint!).
    {
        for (VkFormat base : {VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, VK_FORMAT_R32_SFLOAT}) {
            auto l = format::mutableFormatList(base, base, true, false);
            assert(l.isMutable && l.count == 3);
            assert(l.contains(VK_FORMAT_R32_UINT) && l.contains(VK_FORMAT_R32_SINT) && l.contains(VK_FORMAT_R32_SFLOAT));
        }
        auto rg32 = format::mutableFormatList(VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, true, false);
        assert(rg32.isMutable && rg32.count == 3);
        assert(rg32.contains(VK_FORMAT_R32G32_UINT) && rg32.contains(VK_FORMAT_R32G32_SINT) && rg32.contains(VK_FORMAT_R32G32_SFLOAT));

        auto rgba32 = format::mutableFormatList(VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT, true, false);
        assert(rgba32.isMutable && rgba32.count == 3);
        assert(rgba32.contains(VK_FORMAT_R32G32B32A32_UINT) && rgba32.contains(VK_FORMAT_R32G32B32A32_SINT) &&
               rgba32.contains(VK_FORMAT_R32G32B32A32_SFLOAT));
    }
    // PixelFormatView on R16 / RG16 / RGBA16 families -> UNORM + SNORM + UINT + SINT + SFLOAT.
    {
        auto r16 = format::mutableFormatList(VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_SFLOAT, true, false);
        assert(r16.isMutable && r16.count == 5);
        assert(r16.contains(VK_FORMAT_R16_UNORM) && r16.contains(VK_FORMAT_R16_SNORM) && r16.contains(VK_FORMAT_R16_UINT) &&
               r16.contains(VK_FORMAT_R16_SINT) && r16.contains(VK_FORMAT_R16_SFLOAT));

        auto rg16 = format::mutableFormatList(VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, true, false);
        assert(rg16.isMutable && rg16.count == 5);
        assert(rg16.contains(VK_FORMAT_R16G16_UINT) && rg16.contains(VK_FORMAT_R16G16_SINT) && rg16.contains(VK_FORMAT_R16G16_SFLOAT));

        auto rgba16 = format::mutableFormatList(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, true, false);
        assert(rgba16.isMutable && rgba16.count == 5);
        assert(rgba16.contains(VK_FORMAT_R16G16B16A16_UNORM) && rgba16.contains(VK_FORMAT_R16G16B16A16_UINT) &&
               rgba16.contains(VK_FORMAT_R16G16B16A16_SINT) && rgba16.contains(VK_FORMAT_R16G16B16A16_SFLOAT));
    }
    // Packed 32-bit families.
    {
        auto rgb10 = format::mutableFormatList(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UNORM_PACK32, true, false);
        assert(rgb10.isMutable && rgb10.count == 2);
        assert(rgb10.contains(VK_FORMAT_A2B10G10R10_UNORM_PACK32) && rgb10.contains(VK_FORMAT_A2B10G10R10_UINT_PACK32));

        auto f11 = format::mutableFormatList(VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_B10G11R11_UFLOAT_PACK32, true, false);
        assert(f11.isMutable && f11.count == 2);
        assert(f11.contains(VK_FORMAT_B10G11R11_UFLOAT_PACK32) && f11.contains(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32));
    }
    // Cross-swizzle BGRA8 <-> RGBA8 emulation helper.
    {
        auto c1 = format::crossSwizzleView(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM);
        assert(c1.swapRB && c1.format == VK_FORMAT_B8G8R8A8_UNORM);
        auto c2 = format::crossSwizzleView(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB);
        assert(c2.swapRB && c2.format == VK_FORMAT_B8G8R8A8_SRGB);
        auto c3 = format::crossSwizzleView(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM);
        assert(c3.swapRB && c3.format == VK_FORMAT_R8G8B8A8_UNORM);
        auto c4 = format::crossSwizzleView(VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_B8G8R8A8_SRGB);
        assert(c4.swapRB && c4.format == VK_FORMAT_R8G8B8A8_SRGB);
        auto c5 = format::crossSwizzleView(VK_FORMAT_R32_UINT, VK_FORMAT_R32_SFLOAT);
        assert(!c5.swapRB && c5.format == VK_FORMAT_UNDEFINED);
    }
    // Compressed IOSurface with pixelFormatView stays non-mutable unless twin exists.
    {
        auto l = format::mutableFormatList(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, true, true);
        assert(l.isMutable && l.count == 2);
        auto l2 = format::mutableFormatList(VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32, true, true);
        assert(!l2.isMutable && l2.count == 0);
    }
    // shouldPreferUbwc & resolveImageViewFormat guard against Vulkan VUID / UBWC corruption on immutable images.
    {
        assert(format::shouldPreferUbwc(true, false, true));
        assert(!format::shouldPreferUbwc(true, true, true));
        assert(!format::shouldPreferUbwc(false, false, true));

        auto immR8 = format::mutableFormatList(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB, true, false, true);
        assert(!immR8.isMutable && immR8.count == 0);
        assert(format::resolveImageViewFormat(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UNORM, immR8).allowed);
        assert(!format::resolveImageViewFormat(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB, immR8).allowed);

        auto immR32 = format::mutableFormatList(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SFLOAT, true, false, true);
        assert(!immR32.isMutable);
        assert(!format::resolveImageViewFormat(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, immR32).allowed);

        auto bgraTwin = format::mutableFormatList(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, true, true);
        auto crossSrgb = format::resolveImageViewFormat(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, bgraTwin);
        assert(crossSrgb.allowed && crossSrgb.swapRB && crossSrgb.format == VK_FORMAT_B8G8R8A8_SRGB);
        auto badOnBgra = format::resolveImageViewFormat(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R32_UINT, bgraTwin);
        assert(!badOnBgra.allowed);
    }

    std::printf("PASS: test_texture_formats\n");
    return 0;
}
