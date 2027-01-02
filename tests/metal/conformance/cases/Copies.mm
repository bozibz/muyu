// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"

namespace {

std::vector<uint8_t> noise(size_t bytes, unsigned seed = 1) {
    std::mt19937 random(seed);
    std::vector<uint8_t> values(bytes);
    for (uint8_t &value : values) value = uint8_t(random());
    return values;
}

bool holds(id<MTLBuffer> buffer, const std::vector<uint8_t> &wanted) { return !memcmp(buffer.contents, wanted.data(), wanted.size()); }

}  // namespace

CASE("copy.buffers") {
    // Ranges of all sizes, some across pages, chained so that the last copy needs the ones before it.
    constexpr size_t size = 5 << 20;
    std::vector<uint8_t> source = noise(size), wanted(size);
    id<MTLBuffer> from = buffer(source), hidden = buffer(size, MTLResourceStorageModePrivate), to = buffer(size);
    struct {
        NSUInteger from, to, bytes;
    } ranges[] = {{0, 0, 4}, {4096, 8192, 65536}, {12, 100000, 40}, {1 << 20, 2 << 20, 3 << 20}, {5242876, 65532 + 8192, 4}, {300, 200000, 16388}};
    auto *all = ranges;
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder fillBuffer:hidden range:NSMakeRange(0, size) value:0];
        for (int i = 0; i < 6; i++)
            [encoder copyFromBuffer:from sourceOffset:all[i].from toBuffer:hidden destinationOffset:all[i].to size:all[i].bytes];
        [encoder copyFromBuffer:hidden sourceOffset:0 toBuffer:to destinationOffset:0 size:size];
        [encoder endEncoding];
    });
    for (auto &range : ranges) std::copy_n(&source[range.from], range.bytes, &wanted[range.to]);
    for (size_t i = 0; i < size; i++)
        require(contents<uint8_t>(to)[i] == wanted[i], @"byte %zu is %#x, not %#x", i, contents<uint8_t>(to)[i], wanted[i]);
}

CASE("copy.fills") {
    id<MTLBuffer> filled = buffer(300000);
    std::vector<uint8_t> wanted(300000);
    struct {
        NSUInteger at, bytes;
        uint8_t value;
    } fills[] = {{0, 4, 1}, {4, 4096, 0xab}, {50000, 200000, 0x7f}, {60000, 12, 0}, {299996, 4, 0xff}};
    auto *all = fills;
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        for (int i = 0; i < 5; i++) [encoder fillBuffer:filled range:NSMakeRange(all[i].at, all[i].bytes) value:all[i].value];
    });
    for (auto &one : fills) std::fill_n(&wanted[one.at], one.bytes, one.value);
    expect(holds(filled, wanted), @"the buffer is filled wrongly");
}

CASE("copy.buffer-and-texture") {
    // Regions in and out of images of every size of texel, with rows and offsets the program chooses.
    for (MTLPixelFormat pixels : {MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Uint,
                                  MTLPixelFormatRGBA32Uint}) {
        const expect::Format &format = formatOf(pixels);
        NSUInteger texel = format.bytes, row = 256 * texel, width = 61, height = 23, plane = row * (height + 2);
        for (bool volume : {false, true}) {
            MTLTextureDescriptor *descriptor = textureDescriptor(pixels, 200, 100);
            descriptor.textureType = volume ? MTLTextureType3D : MTLTextureType2DArray;
            descriptor.mipmapLevelCount = 2;
            if (volume) descriptor.depth = 6;
            else descriptor.arrayLength = 3;
            id<MTLTexture> image = texture(descriptor);
            NSUInteger depth = volume ? 2 : 1, slice = volume ? 0 : 1, offset = 16 * 5;
            std::vector<uint8_t> source = noise(offset + plane * depth, unsigned(texel));
            id<MTLBuffer> from = buffer(source), to = buffer(source.size());
            MTLOrigin origin = {17, 9, volume ? 1u : 0};
            MTLSize size = {width, height, depth};
            blit(^(id<MTLBlitCommandEncoder> encoder) {
                [encoder copyFromBuffer:from sourceOffset:offset sourceBytesPerRow:row sourceBytesPerImage:plane sourceSize:size toTexture:image
                       destinationSlice:slice destinationLevel:1 destinationOrigin:origin];
                [encoder copyFromTexture:image sourceSlice:slice sourceLevel:1 sourceOrigin:origin sourceSize:size toBuffer:to
                       destinationOffset:offset destinationBytesPerRow:row destinationBytesPerImage:plane];
            });
            int wrong = 0;
            for (size_t i = 0; i < source.size(); i++) {
                size_t inPlane = i >= offset ? (i - offset) % plane : plane - 1;
                bool copied = inPlane % row < width * texel && inPlane / row < height;
                wrong += contents<uint8_t>(to)[i] != (copied ? source[i] : 0);
            }
            expect(!wrong, @"%s, %s: %d bytes are wrong", format.name, volume ? "3D" : "2D array", wrong);
        }
    }
}

CASE("copy.between-textures") {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA8Uint, 64, 64);
    descriptor.textureType = MTLTextureType2DArray;
    descriptor.arrayLength = 4;
    descriptor.mipmapLevelCount = 3;
    id<MTLTexture> from = texture(descriptor), to = texture(descriptor), whole = texture(descriptor);
    std::vector<uint32_t> texels(64 * 64);
    for (NSUInteger slice = 0; slice < 4; slice++)
        for (NSUInteger level = 0; level < 3; level++) {
            for (size_t i = 0; i < texels.size(); i++) texels[i] = uint32_t(slice << 28 | level << 24 | i);
            fill(from, texels.data(), 4, level, slice);
            std::fill(texels.begin(), texels.end(), ~0u);
            fill(to, texels.data(), 4, level, slice);
        }
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        [encoder copyFromTexture:from sourceSlice:1 sourceLevel:1 sourceOrigin:MTLOriginMake(3, 5, 0) sourceSize:MTLSizeMake(20, 11, 1)
                       toTexture:to destinationSlice:3 destinationLevel:0 destinationOrigin:MTLOriginMake(40, 50, 0)];
        [encoder copyFromTexture:from sourceSlice:2 sourceLevel:1 toTexture:to destinationSlice:0 destinationLevel:1 sliceCount:2 levelCount:2];
        [encoder copyFromTexture:from toTexture:whole];
    });
    std::vector<uint32_t> part = read<uint32_t>(to, 0, 3);
    for (uint32_t i = 0; i < part.size(); i++) {
        uint32_t x = i % 64 - 40, y = i / 64 - 50, want = x < 20 && y < 11 ? 0x11000000 | ((y + 5) * 32 + x + 3) : ~0u;
        require(part[i] == want, @"region: (%u, %u) is %#x, not %#x", i % 64, i / 64, part[i], want);
    }
    for (NSUInteger slice = 0; slice < 4; slice++)
        for (NSUInteger level = 0; level < 3; level++) {
            std::vector<uint32_t> all = read<uint32_t>(whole, level, slice), some = read<uint32_t>(to, level, slice);
            bool copied = slice < 2 && level;
            for (uint32_t i = 0; i < all.size(); i++) {
                uint32_t want = uint32_t(slice << 28 | level << 24 | i);
                require(all[i] == want, @"whole: slice %lu, level %lu, texel %u is %#x, not %#x", slice, level, i, all[i], want);
                if (!level && slice == 3) continue;        // the region above
                uint32_t moved = copied ? uint32_t((slice + 2) << 28 | level << 24 | i) : ~0u;
                require(some[i] == moved, @"slices and levels: slice %lu, level %lu, texel %u is %#x, not %#x", slice, level, i, some[i], moved);
            }
        }
}

CASE("copy.mipmaps") {
    // Each texel of a level is the mean of the four above it; for sRGB the mean of the light, not of the numbers.
    for (bool srgb : {false, true}) {
        MTLPixelFormat pixels = srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA16Float;
        const expect::Format &format = formatOf(pixels);
        MTLTextureDescriptor *descriptor = textureDescriptor(pixels, 32, 16);
        descriptor.textureType = MTLTextureType2DArray;
        descriptor.arrayLength = 2;
        descriptor.mipmapLevelCount = 6;
        id<MTLTexture> image = texture(descriptor);
        for (NSUInteger slice = 0; slice < 2; slice++) {
            std::vector<uint8_t> bytes(32 * 16 * format.bytes);
            for (size_t i = 0; i < 32 * 16; i++) {
                double value = double((i * 37 + slice * 11) % 64) / 64;
                encode(format, {value, 1 - value, double(slice), 1}, &bytes[i * format.bytes]);
            }
            fill(image, bytes.data(), format.bytes, 0, slice);
        }
        blit(^(id<MTLBlitCommandEncoder> encoder) { [encoder generateMipmapsForTexture:image]; });
        for (NSUInteger slice = 0; slice < 2; slice++)
            for (NSUInteger level = 1; level < 6; level++) {
                std::vector<Color> above = colors(image, level - 1, slice), here = colors(image, level, slice);
                int width = int(MAX(32u >> level, 1)), aboveWidth = int(MAX(32u >> (level - 1), 1)), aboveHeight = int(MAX(16u >> (level - 1), 1));
                const std::vector<Color> *source = &above;
                expectPixels(here, width, [NSString stringWithFormat:@"%s, slice %lu, level %lu", format.name, slice, level], ^Color(int x, int y) {
                    Color mean{};
                    for (int i = 0; i < 4; i++) {
                        int sx = MIN(x * 2 + i % 2, aboveWidth - 1), sy = MIN(y * 2 + i / 2, aboveHeight - 1);
                        for (size_t c = 0; c < 4; c++) mean[c] += (*source)[size_t(sy * aboveWidth + sx)][c] / 4;
                    }
                    return mean;
                }, srgb ? 0.009f : 0.001f);
            }
    }
}

CASE("copy.optimize-and-synchronize") {
    // Hints that move memory about without changing what it holds.
    std::vector<uint32_t> texels(64 * 64);
    for (size_t i = 0; i < texels.size(); i++) texels[i] = uint32_t(i * 2654435761u);
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA8Unorm, 64, 64);
    descriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> image = texture(descriptor);
    fill(image, texels.data(), 4);
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        [encoder optimizeContentsForGPUAccess:image];
        [encoder optimizeContentsForCPUAccess:image slice:0 level:0];
    });
    std::vector<uint32_t> out(64 * 64);
    [image getBytes:out.data() bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
    expect(out == texels, @"optimizing changed the image");

    id<MTLBuffer> managed = [device newBufferWithLength:4096 options:MTLResourceStorageModeManaged];
    require(managed, @"no managed buffer");
    memset(managed.contents, 0x11, 4096);
    [managed didModifyRange:NSMakeRange(0, 4096)];
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        [encoder fillBuffer:managed range:NSMakeRange(1024, 1024) value:0x22];
        [encoder synchronizeResource:managed];
    });
    const uint8_t *bytes = contents<uint8_t>(managed);
    expect(bytes[1023] == 0x11 && bytes[1024] == 0x22 && bytes[2047] == 0x22 && bytes[2048] == 0x11, @"a managed buffer lost a write: %x %x %x %x",
           bytes[1023], bytes[1024], bytes[2047], bytes[2048]);
}
