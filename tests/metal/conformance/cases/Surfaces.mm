// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOSurfaces as textures: what the GPU, the CPU and other processes see of each other's work.
#import "../Gpu.h"
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#include <time.h>
#include <unistd.h>

namespace {

IOSurfaceRef surface(NSUInteger width, NSUInteger height, uint32_t format, NSUInteger bytesPerTexel) {
    NSDictionary *properties = @{
        (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height), (id)kIOSurfacePixelFormat: @(format),
        (id)kIOSurfaceBytesPerElement: @(bytesPerTexel),
    };
    IOSurfaceRef made = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(made, @"no surface");
    return made;
}

IOSurfaceRef wordSurface(NSUInteger width, NSUInteger height) { return surface(width, height, 'BGRA', 4); }

IOSurfaceRef twoPlanes(NSUInteger width, NSUInteger height, uint32_t format, NSUInteger firstBytes, NSUInteger secondBytes) {
    const NSUInteger firstRow = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, width * firstBytes);
    const NSUInteger secondRow = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, width * secondBytes);
    const NSUInteger secondAt = IOSurfaceAlignProperty(kIOSurfacePlaneOffset, firstRow * height);
    IOSurfaceRef made = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height), (id)kIOSurfacePixelFormat: @(format),
        (id)kIOSurfaceAllocSize: @(secondAt + secondRow * height),
        (id)kIOSurfacePlaneInfo: @[
            @{(id)kIOSurfacePlaneWidth: @(width), (id)kIOSurfacePlaneHeight: @(height), (id)kIOSurfacePlaneBytesPerElement: @(firstBytes),
              (id)kIOSurfacePlaneBytesPerRow: @(firstRow), (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(firstRow * height)},
            @{(id)kIOSurfacePlaneWidth: @(width), (id)kIOSurfacePlaneHeight: @(height), (id)kIOSurfacePlaneBytesPerElement: @(secondBytes),
              (id)kIOSurfacePlaneBytesPerRow: @(secondRow), (id)kIOSurfacePlaneOffset: @(secondAt), (id)kIOSurfacePlaneSize: @(secondRow * height)},
        ],
    });
    require(made, @"no surface of two planes");
    return made;
}
// Ten bits of red, green and blue, and alpha in a plane of its own.
IOSurfaceRef extendedSurface(NSUInteger width, NSUInteger height) { return twoPlanes(width, height, 'b3a8', 4, 1); }
constexpr NSUInteger RGB10A8_2P_XR10 = 550;                // which Metal's public header does not name

id<MTLTexture> textureOf(IOSurfaceRef surface, MTLPixelFormat format, NSUInteger plane = 0) {
    MTLTextureDescriptor *descriptor = textureDescriptor(format, IOSurfaceGetWidthOfPlane(surface, plane), IOSurfaceGetHeightOfPlane(surface, plane),
                                                         anyUse);
    descriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> made = [device newTextureWithDescriptor:descriptor iosurface:surface plane:plane];
    require(made, @"no texture of the surface: %zux%zu, format %lu, %zu bytes per row", IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
            format, IOSurfaceGetBytesPerRowOfPlane(surface, plane));
    expect(made.iosurface == surface && made.iosurfacePlane == plane, @"the texture forgot its surface");
    return made;
}

struct Locked {
    IOSurfaceRef surface;
    IOSurfaceLockOptions options;
    explicit Locked(IOSurfaceRef surface, bool writes = false) : surface(surface), options(writes ? 0 : kIOSurfaceLockReadOnly) {
        IOReturn result = IOSurfaceLock(surface, options, nullptr);
        require(!result, @"the surface cannot be locked: %#x", result);
    }
    ~Locked() { IOSurfaceUnlock(surface, options, nullptr); }
    template <class T> T &at(size_t x, size_t y, size_t plane = 0) const {
        char *base = static_cast<char *>(IOSurfaceGetBaseAddressOfPlane(surface, plane));
        return reinterpret_cast<T *>(base + y * IOSurfaceGetBytesPerRowOfPlane(surface, plane))[x];
    }
};

// Fills an image with one number, after so many rounds of arithmetic for each pixel.
void paint(id<MTLCommandBuffer> commands, id<MTLTexture> image, uint32_t number, uint32_t rounds = 0) {
    static id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(constant uint *given [[buffer(0)]], float4 position [[position]]) {
    float spun = position.x;
    for (uint i = 0; i < given[1]; i++) spun = fract(spun * 1.37 + 0.1);
    return unpack_unorm4x8_to_float(given[0]).bgra + spun * given[2];
}
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm; });
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:passTo(image)];
    uint32_t given[] = {number, rounds, 0};                // a zero the compiler does not know of, so it cannot drop the rounds
    [encoder setRenderPipelineState:state];
    [encoder setFragmentBytes:given length:sizeof given atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
}

// Copies one texel out by the GPU.
void take(id<MTLCommandBuffer> commands, id<MTLTexture> image, NSUInteger x, NSUInteger y, id<MTLBuffer> out, NSUInteger offset = 0) {
    id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
    [encoder copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(x, y, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:out
           destinationOffset:offset destinationBytesPerRow:256 destinationBytesPerImage:256];
    [encoder endEncoding];
}

uint32_t numbered(uint32_t i) { return 0xff000000 | (i * 2654435761u >> 8); }

// The rounds that keep the GPU painting an image for a millisecond, in which whoever does not wait for it sees the number before.
uint32_t slowFor(id<MTLTexture> image) {
    for (uint32_t rounds = 64;; rounds *= 2) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        paint(commands, image, 0, rounds);
        finish(commands);
        if (commands.GPUEndTime - commands.GPUStartTime > 0.001) return rounds;
        require(rounds < 1u << 24, @"the GPU takes no time for %u rounds a pixel", rounds);
    }
}

// Counts the rounds in which someone looked at an image that the GPU was still painting: only those show whether the look waits.
struct Races {
    int all = 0, close = 0;
    void add(id<MTLCommandBuffer> painting, uint64_t looked) {
        [painting waitUntilCompleted];
        all++;
        close += painting.GPUEndTime * 1e9 > double(looked);
    }
    void expectMany() const { expect(close > all / 10, @"in only %d of %d rounds was the GPU still painting, too few to show anything", close, all); }
};
uint64_t uptime() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }   // the clock of GPUEndTime

}  // namespace

CASE("surface.formats") {
    struct {
        MTLPixelFormat pixels;
        uint32_t code;
    } formats[] = {{MTLPixelFormatBGRA8Unorm, 'BGRA'}, {MTLPixelFormatRGBA16Float, 'RGhA'}, {MTLPixelFormatBGR10A2Unorm, 'l10r'},
                   {MTLPixelFormatR8Unorm, 'L008'}};
    for (auto &tested : formats) {
        const expect::Format &format = formatOf(tested.pixels);
        for (NSUInteger width : {1, 33, 500}) {
            IOSurfaceRef made = surface(width, 19, tested.code, format.bytes);
            id<MTLTexture> image = textureOf(made, tested.pixels);
            expect(image.bufferBytesPerRow == 0 || image.bufferBytesPerRow == IOSurfaceGetBytesPerRow(made), @"the texture has another row length");
            render(passTo(image, MTLClearColorMake(0.25, 0.5, 0.75, 1)), ^(id<MTLRenderCommandEncoder>) {});
            std::array<uint8_t, 16> want{};
            encode(format, {0.25, 0.5, 0.75, 1}, want.data());
            {
                Locked bytes(made, true);
                for (size_t y = 0; y < 19; y++)
                    for (size_t x = 0; x < width; x++) {
                        expect::Texel got = decode(format, &bytes.at<uint8_t>(x * format.bytes, y)), wanted = decode(format, want.data());
                        bool same = true;
                        for (size_t c = 0; c < 4; c++) same &= fabs(got[c] - wanted[c]) < 0.005;
                        require(same, @"%s, %lu wide: the CPU sees (%g, %g, %g, %g) at (%zu, %zu)", format.name, width, got[0], got[1], got[2],
                                got[3], x, y);
                    }
                memset(&bytes.at<uint8_t>(0, 18), 0, width * format.bytes);
            }
            std::vector<Color> seen = colors(image);
            expect(seen[17 * width][0] > 0.2f && seen[18 * width + width - 1][0] == 0, @"%s, %lu wide: the GPU does not see what the CPU wrote",
                   format.name, width);
            CFRelease(made);
        }
    }
}

CASE("surface.video-planes") {
    // Luma and chroma of one surface, each drawn as a texture of its own and read by the CPU; then sampled together.
    constexpr NSUInteger width = 66, height = 34;
    NSUInteger lumaRow = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, width), chromaRow = lumaRow;
    NSUInteger chromaAt = IOSurfaceAlignProperty(kIOSurfacePlaneOffset, lumaRow * height);
    NSDictionary *properties = @{
        (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height), (id)kIOSurfacePixelFormat: @(uint32_t('420v')),
        (id)kIOSurfaceAllocSize: @(chromaAt + chromaRow * height / 2),
        (id)kIOSurfacePlaneInfo: @[
            @{(id)kIOSurfacePlaneWidth: @(width), (id)kIOSurfacePlaneHeight: @(height), (id)kIOSurfacePlaneBytesPerElement: @1,
              (id)kIOSurfacePlaneBytesPerRow: @(lumaRow), (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(lumaRow * height)},
            @{(id)kIOSurfacePlaneWidth: @(width / 2), (id)kIOSurfacePlaneHeight: @(height / 2), (id)kIOSurfacePlaneBytesPerElement: @2,
              (id)kIOSurfacePlaneBytesPerRow: @(chromaRow), (id)kIOSurfacePlaneOffset: @(chromaAt),
              (id)kIOSurfacePlaneSize: @(chromaRow * height / 2)},
        ],
    };
    IOSurfaceRef video = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(video, @"no surface of two planes");
    id<MTLTexture> luma = textureOf(video, MTLPixelFormatR8Unorm, 0), chroma = textureOf(video, MTLPixelFormatRG8Unorm, 1);
    submit(^(id<MTLCommandBuffer> commands) {
        [[commands renderCommandEncoderWithDescriptor:passTo(luma, MTLClearColorMake(64 / 255., 0, 0, 1))] endEncoding];
        [[commands renderCommandEncoderWithDescriptor:passTo(chroma, MTLClearColorMake(100 / 255., 200 / 255., 0, 1))] endEncoding];
    });
    {
        Locked bytes(video);
        expect(bytes.at<uint8_t>(0, 0) == 64 && bytes.at<uint8_t>(width - 1, height - 1) == 64, @"luma is %u and %u, not 64",
               bytes.at<uint8_t>(0, 0), bytes.at<uint8_t>(width - 1, height - 1));
        uint16_t last = bytes.at<uint16_t>(width / 2 - 1, height / 2 - 1, 1);
        expect(last == (100 | 200 << 8), @"chroma is %u and %u, not 100 and 200", last & 255, last >> 8);
    }
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], texture2d<float> luma [[texture(0)]], texture2d<float> chroma [[texture(1)]]) {
    constexpr sampler smooth(filter::linear);
    float2 at = position.xy / float2(luma.get_width(), luma.get_height());
    return float4(luma.sample(smooth, at).x, chroma.sample(smooth, at).xy, 1);
}
)metal");
    id<MTLTexture> image = target(width, height);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setFragmentTexture:luma atIndex:0];
        [encoder setFragmentTexture:chroma atIndex:1];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    expectPixels(image, @"both planes", ^Color(int, int) { return {64 / 255.f, 100 / 255.f, 200 / 255.f, 1}; }, 0.002f);
    CFRelease(video);
}

CASE("surface.rows-of-16-bytes") {
    // Rows closer than most GPUs can reach them: drawn to, written by a kernel, copied to and read, with the space between rows left alone.
    constexpr NSUInteger width = 33, height = 7, row = 144;
    IOSurfaceRef close = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height), (id)kIOSurfacePixelFormat: @(uint32_t('BGRA')),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(row),
    });
    require(close && IOSurfaceGetBytesPerRow(close) == row, @"no surface with rows of %lu bytes", row);
    {
        Locked bytes(close, true);
        for (size_t y = 0; y < height; y++)
            for (size_t x = 0; x < row / 4; x++) bytes.at<uint32_t>(x, y) = 0x5a5a5a5a;
    }
    id<MTLTexture> image = textureOf(close, MTLPixelFormatBGRA8Unorm);
    id<MTLComputePipelineState> dot = kernel(@R"metal(
kernel void run(texture2d<float, access::write> image [[texture(0)]]) { image.write(float4(0, 0, 1, 1), uint2(32, 6)); }
)metal");
    id<MTLBuffer> green = buffer(256);
    contents<uint32_t>(green)[0] = 0xff00ff00;
    submit(^(id<MTLCommandBuffer> commands) {
        [[commands renderCommandEncoderWithDescriptor:passTo(image, MTLClearColorMake(1, 0, 0, 1))] endEncoding];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:dot];
        [encoder setTexture:image atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
        [copy copyFromBuffer:green sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:256 sourceSize:MTLSizeMake(1, 1, 1) toTexture:image
              destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(5, 4, 0)];
        [copy endEncoding];
    });
    Locked bytes(close);
    for (size_t y = 0; y < height; y++)
        for (size_t x = 0; x < row / 4; x++) {
            uint32_t want = x >= width ? 0x5a5a5a5a : x == 32 && y == 6 ? 0xff0000ff : x == 5 && y == 4 ? 0xff00ff00 : 0xffff0000;
            require(bytes.at<uint32_t>(x, y) == want, @"the word at (%zu, %zu) is %#x, not %#x", x, y, bytes.at<uint32_t>(x, y), want);
        }
}

CASE("surface.pictures-to-sample") {
    // A picture of any width, as Core Image wraps those of Core Graphics: rows the GPU cannot reach where they are, in a texture only to be read.
    constexpr NSUInteger height = 440;
    for (NSUInteger width : {33, 600, 757, 760, 768}) {
        IOSurfaceRef made = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height), (id)kIOSurfacePixelFormat: @(uint32_t('BGRA')),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @((width * 4 + 15) / 16 * 16),
        });
        require(made, @"no surface %lu wide", width);
        {
            Locked bytes(made, true);
            for (size_t y = 0; y < height; y++)
                for (size_t x = 0; x < width; x++) bytes.at<uint32_t>(x, y) = 0xff000000 | uint32_t(x % 251) << 16 | uint32_t(y % 241) << 8 | uint32_t((x + y) % 239);
        }
        MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatBGRA8Unorm, width, height, MTLTextureUsageShaderRead);
        descriptor.storageMode = MTLStorageModeShared;
        id<MTLTexture> image = [device newTextureWithDescriptor:descriptor iosurface:made plane:0], seen = target(width, height);
        require(image, @"no texture of a surface %lu wide with %zu bytes per row", width, IOSurfaceGetBytesPerRow(made));
        id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], texture2d<float> image [[texture(0)]]) { return image.read(uint2(position.xy)); }
)metal");
        render(passTo(seen), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setFragmentTexture:image atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        expectPixels(seen, [NSString stringWithFormat:@"%lu wide", width], ^Color(int x, int y) {
            return {float(x % 251) / 255, float(y % 241) / 255, float((x + y) % 239) / 255, 1};
        }, 0.002f);
        CFRelease(made);
    }
}

CASE("surface.compressed") {
    // Laid out as the GPU likes, so only textures show what is in it: one draws, others over the same surface see the same colours.
    constexpr int width = 330, height = 201;
    // As Core Animation describes WindowServer's frames where the machine reports no universal compression (create_agx_plane_dict).
    constexpr int row = 1536, tiles = row * 256, headers = 32 * 16 * 2, room = tiles + headers + 4096;
    NSDictionary *plane = @{
        @"IOSurfacePlaneWidth": @(width), @"IOSurfacePlaneHeight": @(height), @"IOSurfacePlaneOffset": @0, @"IOSurfacePlaneBytesPerRow": @(row),
        @"IOSurfacePlaneSize": @(room), @"IOSurfacePlaneBytesPerElement": @4, @"IOSurfacePlaneCompressedTileDataRegionOffset": @0,
        @"IOSurfacePlaneCompressedTileHeaderRegionOffset": @(tiles), @"IOSurfaceAddressFormat": @3, @"IOSurfacePlaneCompressionType": @2,
        @"IOSurfacePlaneCompressedTileWidth": @16, @"IOSurfacePlaneCompressedTileHeight": @16,
        @"IOSurfacePlaneWidthInCompressedTiles": @((width + 15) / 16), @"IOSurfacePlaneHeightInCompressedTiles": @((height + 15) / 16),
        @"IOSurfacePlaneBytesPerCompressedTileHeader": @2};
    IOSurfaceRef compressed = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height), (id)kIOSurfacePixelFormat: @(kCVPixelFormatType_Lossless_32BGRA),
        (id)kIOSurfaceAllocSize: @(room), (id)kIOSurfacePlaneInfo: @[plane]});
    require(compressed, @"no compressed surface");
    id<MTLTexture> image = textureOf(compressed, MTLPixelFormatBGRA8Unorm);
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]]) { return float4(float2(uint2(position.xy) % 251), 51, 255) / 255; }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm; });
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    const Expected want = ^Color(int x, int y) { return {float(x % 251) / 255, float(y % 251) / 255, 0.2f, 1}; };
    expectPixels(image, @"the texture that drew", want, 0.001f);
    expectPixels(textureOf(compressed, MTLPixelFormatBGRA8Unorm), @"another texture of the surface", want, 0.001f);
    std::vector<uint32_t> bytes(width * height);
    [image getBytes:bytes.data() bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
    for (int y = 0; y < height; y++)
        for (int x = 0; x < width; x++) {
            const uint32_t got = bytes[size_t(y * width + x)], word = 0xff000033 | uint32_t(x % 251) << 16 | uint32_t(y % 251) << 8;
            require(got == word, @"the word at (%d, %d) is %#x, not %#x", x, y, got, word);
        }
    CFRelease(compressed);
}

CASE("surface.extended-range") {
    // Codes from 384, black, to 894, white, and beyond both: as words of blue, green, red and alpha, and packed with alpha in a plane of its own.
    constexpr NSUInteger width = 37, height = 3;
    const auto code = [](size_t x, int channel) { return uint32_t(x * 27 + size_t(channel) * 5); };
    const auto value = [](uint32_t code) { return (float(code) - 384) / 510; };
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], texture2d<float> image [[texture(0)]]) { return image.read(uint2(position.xy)); }
)metal");
    const auto show = [&](IOSurfaceRef surface, NSUInteger format, NSString *what, Color (^want)(int x)) {
        MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormat(format), width, height, MTLTextureUsageShaderRead);
        descriptor.storageMode = MTLStorageModeShared;
        id<MTLTexture> image = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0], seen = target(width, height);
        require(image, @"%@: no texture of the surface", what);
        render(passTo(seen), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setFragmentTexture:image atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        expectPixels(seen, what, ^Color(int x, int) { return want(x); }, 0.002f);
        CFRelease(surface);
    };

    IOSurfaceRef words = surface(width, height, 'w40a', 8);
    {
        Locked bytes(words, true);
        for (size_t y = 0; y < height; y++)
            for (size_t x = 0; x < width; x++)
                for (int channel = 0; channel < 4; channel++) bytes.at<uint16_t>(x * 4 + size_t(channel), y) = uint16_t(code(x, channel) << 6);
    }
    show(words, MTLPixelFormatBGRA10_XR, @"w40a", ^Color(int x) {
        return {value(code(x, 2)), value(code(x, 1)), value(code(x, 0)), value(code(x, 3))};
    });

    IOSurfaceRef planes = extendedSurface(width, height);
    {
        Locked bytes(planes, true);
        for (size_t y = 0; y < height; y++)
            for (size_t x = 0; x < width; x++) {
                bytes.at<uint32_t>(x, y) = 3u << 30 | code(x, 2) << 20 | code(x, 1) << 10 | code(x, 0);
                bytes.at<uint8_t>(x, y, 1) = uint8_t(x * 6);
            }
    }
    show(planes, RGB10A8_2P_XR10, @"b3a8", ^Color(int x) {
        return {value(code(x, 2)), value(code(x, 1)), value(code(x, 0)), float(x * 6) / 255};
    });
}

CASE("surface.drawing-an-extended-range") {
    // Translucent colours below black and above white, blended over others in a pass and again in the next: what the surface then holds, and
    // what a kernel sees in the texture that was drawn to.
    constexpr NSUInteger width = 37, height = 5;
    const Color under = {1.1f, -0.25f, 0.5f, 0.8f}, over = {0.3f, -0.15f, 0.05f, 0.25f};      // with alpha multiplied in
    const Expected want = ^Color(int x, int) {
        Color color = under;
        for (int pass = 0; pass < 2; pass++)
            for (size_t c = 0; c < 4; c++) color[c] = over[c] + (c == 2 ? float(x) * 0.005f : 0) + (1 - over[3]) * color[c];
        return color;
    };
    id<MTLRenderPipelineState> show = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], texture2d<float> image [[texture(0)]]) { return image.read(uint2(position.xy)); }
)metal");
    id<MTLComputePipelineState> read = kernel(@R"metal(
kernel void run(texture2d<float> image [[texture(0)]], texture2d<float, access::write> seen [[texture(1)]], uint2 at [[thread_position_in_grid]]) {
    seen.write(image.read(at), at);
}
)metal");
    const struct {
        NSUInteger pixels;
        uint32_t code;                                     // of a surface with one plane, or zero
        NSUInteger bytes;
        bool alpha;
    } formats[] = {{RGB10A8_2P_XR10, 0, 0, true}, {RGB10A8_2P_XR10 + 1, 0, 0, true},
                   {MTLPixelFormatBGRA10_XR, 'w40a', 8, true}, {MTLPixelFormatBGRA10_XR_sRGB, 'w40a', 8, true},
                   {MTLPixelFormatBGR10_XR, 'w30r', 4, false}, {MTLPixelFormatBGR10_XR_sRGB, 'w30r', 4, false}};
    for (const auto &tested : formats) {
        const MTLPixelFormat format = MTLPixelFormat(tested.pixels);
        IOSurfaceRef made = tested.code ? surface(width, height, tested.code, tested.bytes) : extendedSurface(width, height);
        id<MTLTexture> image = textureOf(made, format);
        id<MTLRenderPipelineState> blend = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], constant float4 &color [[buffer(0)]]) {
    return color + float4(0, 0, floor(position.x) * 0.005, 0);
}
)metal", ^(MTLRenderPipelineDescriptor *descriptor) {
            MTLRenderPipelineColorAttachmentDescriptor *attachment = descriptor.colorAttachments[0];
            attachment.pixelFormat = format;
            attachment.blendingEnabled = YES;
            attachment.destinationRGBBlendFactor = attachment.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        });
        for (int pass = 0; pass < 2; pass++) {
            MTLRenderPassDescriptor *onto = passTo(image, MTLClearColorMake(under[0], under[1], under[2], under[3]));
            if (pass) onto.colorAttachments[0].loadAction = MTLLoadActionLoad;
            render(onto, ^(id<MTLRenderCommandEncoder> encoder) {
                [encoder setRenderPipelineState:blend];
                [encoder setFragmentBytes:&over length:sizeof over atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            });
        }
        const Expected stored = ^Color(int x, int y) {
            Color color = want(x, y);
            if (!tested.alpha) color[3] = 1;
            return color;
        };
        MTLTextureDescriptor *descriptor = textureDescriptor(format, width, height, MTLTextureUsageShaderRead);
        descriptor.storageMode = MTLStorageModeShared;
        id<MTLTexture> other = [device newTextureWithDescriptor:descriptor iosurface:made plane:0], seen = target(width, height);
        require(other, @"no texture to read format %lu with", tested.pixels);
        render(passTo(seen), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:show];
            [encoder setFragmentTexture:other atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        expectPixels(seen, [NSString stringWithFormat:@"format %lu in the surface", tested.pixels], stored, 0.006f);

        id<MTLTexture> copied = texture(textureDescriptor(MTLPixelFormatRGBA32Float, width, height, anyUse));
        submit(^(id<MTLCommandBuffer> commands) {
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:read];
            [encoder setTexture:image atIndex:0];
            [encoder setTexture:copied atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(width, height, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
            [encoder endEncoding];
        });
        expectPixels(copied, [NSString stringWithFormat:@"format %lu in a kernel", tested.pixels], stored, 0.006f);
        CFRelease(made);
    }
}

CASE("surface.drawing-components-in-planes") {
    // The surface of an opaque RenderBox layer: green in one plane, blue and red in the other. The second format blends linear colours.
    constexpr NSUInteger width = 37, height = 6, components = 542, curved = 523;     // which Metal's public header does not name
    const Color under = {0.25f, 0.5f, 0.75f, 1}, over = {0.1f, 0.05f, 0.2f, 0.4f};   // with alpha multiplied in
    const auto encoded = [](float value) { return value <= 0.0031308f ? value * 12.92f : 1.055f * powf(value, 1 / 2.4f) - 0.055f; };
    for (NSUInteger tested : {components, curved}) {
        const MTLPixelFormat format = MTLPixelFormat(tested);
        IOSurfaceRef made = twoPlanes(width, height, '_RB4', 1, 2);
        id<MTLTexture> image = textureOf(made, format);
        id<MTLRenderPipelineState> blend = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], constant float4 &color [[buffer(0)]]) {
    return color + float4(0, 0, floor(position.x) * 0.002, 0);
}
)metal", ^(MTLRenderPipelineDescriptor *descriptor) {
            MTLRenderPipelineColorAttachmentDescriptor *attachment = descriptor.colorAttachments[0];
            attachment.pixelFormat = format;
            attachment.blendingEnabled = YES;
            attachment.destinationRGBBlendFactor = attachment.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        });
        for (int pass = 0; pass < 2; pass++) {
            MTLRenderPassDescriptor *onto = passTo(image, MTLClearColorMake(under[0], under[1], under[2], under[3]));
            if (pass) onto.colorAttachments[0].loadAction = MTLLoadActionLoad;
            render(onto, ^(id<MTLRenderCommandEncoder> encoder) {
                [encoder setRenderPipelineState:blend];
                [encoder setFragmentBytes:&over length:sizeof over atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            });
        }
        {
            Locked bytes(made);
            for (size_t y = 0; y < height; y++)
                for (size_t x = 0; x < width; x++) {
                    int wanted[3];
                    for (size_t c = 0; c < 3; c++) {
                        float color = under[c];
                        for (int pass = 0; pass < 2; pass++) color = over[c] + (c == 2 ? float(x) * 0.002f : 0) + (1 - over[3]) * color;
                        wanted[c] = int(lrintf((tested == curved ? encoded(color) : color) * 255));
                    }
                    const int seen[3] = {bytes.at<uint8_t>(x * 2 + 1, y, 1), bytes.at<uint8_t>(x, y), bytes.at<uint8_t>(x * 2, y, 1)};
                    for (int c = 0; c < 3; c++)
                        expect(abs(seen[c] - wanted[c]) <= 2, @"format %lu at %zu, %zu: channel %d is %d, not %d", tested, x, y, c, seen[c], wanted[c]);
                }
        }
        CFRelease(made);
    }
}

CASE("surface.drawing-over-what-is-there") {
    // A pass that keeps the picture and draws over most of it many times over, which is worth a trip through the tile memory: what
    // it does not touch comes back as it was. A height that is no multiple of 4 is loaded by a draw of its own. The shape leaves the
    // right side out, not a scissor, which would leave it out of the pass.
    id<MTLRenderPipelineState> blended = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return float4(id & 1 ? 0.8 : -1, id & 2 ? -1 : 1, 0, 1); }
fragment float4 f() { return float4(0.02); }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) {
        MTLRenderPipelineColorAttachmentDescriptor *color = descriptor.colorAttachments[0];
        color.pixelFormat = MTLPixelFormatBGRA8Unorm;
        color.blendingEnabled = YES;
        color.sourceRGBBlendFactor = MTLBlendFactorOne;
        color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    });
    for (NSUInteger height : {510, 512}) {
        IOSurfaceRef made = wordSurface(510, height);
        id<MTLTexture> image = textureOf(made, MTLPixelFormatBGRA8Unorm);
        for (uint32_t i = 0; i < 12; i++) {
            submit(^(id<MTLCommandBuffer> commands) { paint(commands, image, numbered(i)); });
            MTLRenderPassDescriptor *onto = passTo(image);
            onto.colorAttachments[0].loadAction = MTLLoadActionLoad;
            render(onto, ^(id<MTLRenderCommandEncoder> encoder) {
                [encoder setRenderPipelineState:blended];
                for (int draw = 0; draw < 16; draw++) [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            });
            Locked bytes(made);
            for (size_t y : {size_t(0), size_t(height - 1)}) {
                uint32_t got = bytes.at<uint32_t>(500, y);
                require(got == numbered(i), @"height %lu, round %u, row %zu: %#x, not %#x", height, i, y, got, numbered(i));
            }
        }
        CFRelease(made);
    }
}

CASE("surface.two-textures-one-surface") {
    // Hazards are tracked by the surface: what one texture drew, another one of the same surface sees, in the next pass and buffer.
    IOSurfaceRef shared = wordSurface(256, 256);
    id<MTLTexture> drawn = textureOf(shared, MTLPixelFormatBGRA8Unorm), seen = textureOf(shared, MTLPixelFormatBGRA8Unorm);
    id<MTLBuffer> out = buffer(256 * 200);
    const uint32_t slow = slowFor(drawn);
    id<MTLCommandBuffer> last;
    for (uint32_t i = 0; i < 100; i++) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        paint(commands, drawn, numbered(i), slow);
        take(commands, seen, 255, 255, out, i * 512);
        [commands commit];
        last = [queue commandBuffer];
        take(last, seen, 0, 0, out, i * 512 + 256);
        [last commit];
    }
    [last waitUntilCompleted];
    for (uint32_t i = 0; i < 200; i++) {
        uint32_t got = contents<uint32_t>(out)[i * 64];
        require(got == numbered(i / 2), @"round %u, %s: %#x, not %#x", i / 2, i % 2 ? "the next buffer" : "the same buffer", got, numbered(i / 2));
    }
    CFRelease(shared);
}

CASE("surface.locking-waits-for-the-gpu", 60) {
    // A CPU lock right after the commit shows the finished drawing.
    IOSurfaceRef shared = wordSurface(512, 512);
    id<MTLTexture> image = textureOf(shared, MTLPixelFormatBGRA8Unorm);
    const uint32_t slow = slowFor(image);
    int old = 0;
    Races races;
    for (uint32_t i = 0; i < 1000; i++) {
        @autoreleasepool {
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            paint(commands, image, numbered(i), slow);
            [commands commit];
            [commands waitUntilScheduled];
            uint64_t looked = uptime();
            {
                Locked bytes(shared);
                old += bytes.at<uint32_t>(0, 0) != numbered(i) || bytes.at<uint32_t>(511, 511) != numbered(i);
            }
            races.add(commands, looked);
        }
    }
    expect(!old, @"%d of %d locks saw old pixels", old, races.all);
    races.expectMany();
    CFRelease(shared);
}

CASE("surface.in-use-while-the-gpu-works") {
    // From the commit to the end of the work, and not for as long as a texture of the surface exists: a video pool reuses by this.
    IOSurfaceRef shared = wordSurface(64, 64);
    id<MTLTexture> image = textureOf(shared, MTLPixelFormatBGRA8Unorm);
    id<MTLSharedEvent> gate = [device newSharedEvent];
    expect(!IOSurfaceIsInUse(shared), @"a texture alone keeps the surface in use");
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    [commands encodeWaitForEvent:gate value:1];
    paint(commands, image, numbered(1));
    [commands commit];
    usleep(20000);
    expect(IOSurfaceIsInUse(shared), @"the surface is free while the GPU has yet to draw it");
    gate.signaledValue = 1;
    [commands waitUntilCompleted];
    expect(!IOSurfaceIsInUse(shared), @"the surface stays in use after the work, with %d uses", IOSurfaceGetUseCount(shared));
    CFRelease(shared);
}

CASE("surface.emptied-after-the-gpu-wrote") {
    // As a pool does with surfaces it does not need for a while.
    IOSurfaceRef shared = wordSurface(640, 360);
    id<MTLTexture> image = textureOf(shared, MTLPixelFormatBGRA8Unorm);
    for (uint32_t i = 0; i < 20; i += 2) {
        submit(^(id<MTLCommandBuffer> commands) { paint(commands, image, numbered(i)); });
        uint32_t before = 0;
        IOReturn result = IOSurfaceSetPurgeable(shared, kIOSurfacePurgeableEmpty, &before);
        require(!result && before == kIOSurfacePurgeableNonVolatile, @"round %u: emptying gives %#x, and it was in state %u", i, result, before);
        result = IOSurfaceSetPurgeable(shared, kIOSurfacePurgeableNonVolatile, &before);
        require(!result && before == kIOSurfacePurgeableEmpty, @"round %u: asking again gives %#x, and it was in state %u", i, result, before);
        submit(^(id<MTLCommandBuffer> commands) { paint(commands, image, numbered(i + 1)); });
        uint32_t got = Locked(shared).at<uint32_t>(600, 300);
        require(got == numbered(i + 1), @"round %u: the CPU read %#x, not %#x", i, got, numbered(i + 1));
    }
    CFRelease(shared);
}

CASE("surface.cpu-writes-then-gpu-reads") {
    IOSurfaceRef shared = wordSurface(64, 64);
    id<MTLTexture> image = textureOf(shared, MTLPixelFormatBGRA8Unorm);
    id<MTLBuffer> out = buffer(256);
    for (uint32_t i = 0; i < 1000; i++) {
        @autoreleasepool {
            {
                Locked bytes(shared, true);
                bytes.at<uint32_t>(i % 64, i / 64 % 64) = numbered(i);
            }
            submit(^(id<MTLCommandBuffer> commands) { take(commands, image, i % 64, i / 64 % 64, out); });
            uint32_t got = *contents<uint32_t>(out);
            require(got == numbered(i), @"round %u: the GPU read %#x, not %#x", i, got, numbered(i));
        }
    }
    CFRelease(shared);
}

PARTNER(surfacePartner) {
    // Reads the surface on its own queue as soon as it hears the drawing is scheduled, and answers with the time it committed that.
    IOSurfaceRef shared = IOSurfaceLookupFromMachPort(ports[0]);
    require(shared, @"the other process cannot open the surface");
    id<MTLTexture> image = textureOf(shared, MTLPixelFormatBGRA8Unorm);
    id<MTLBuffer> out = buffer(512);
    channel.send(1);
    int old = 0, rounds = int(channel.receive());
    for (int i = 0; i < rounds; i++) {
        @autoreleasepool {
            uint32_t want = uint32_t(channel.receive());
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            take(commands, image, 0, 0, out);
            take(commands, image, 255, 255, out, 256);
            uint64_t looked = uptime();
            finish(commands);
            old += contents<uint32_t>(out)[0] != want || contents<uint32_t>(out)[64] != want;
            channel.send(looked);
        }
    }
    expect(!old, @"%d of %d reads in the other process saw old pixels", old, rounds);
}

CASE("surface.between-processes", 180) {
    IOSurfaceRef shared = wordSurface(256, 256);
    id<MTLTexture> image = textureOf(shared, MTLPixelFormatBGRA8Unorm);
    Partner partner("surfacePartner", {IOSurfaceCreateMachPort(shared)});
    partner.channel.receive();
    constexpr uint32_t rounds = 10000;
    const uint32_t slow = slowFor(image);
    Races races;
    partner.channel.send(rounds);
    for (uint32_t i = 0; i < rounds; i++) {
        @autoreleasepool {
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            paint(commands, image, numbered(i), slow);
            [commands commit];
            [commands waitUntilScheduled];
            partner.channel.send(numbered(i));
            races.add(commands, partner.channel.receive());
        }
    }
    partner.finish();
    races.expectMany();
}

CASE("surface.shared-texture") {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatBGRA8Unorm, 64, 64, anyUse);
    descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> image = [device newSharedTextureWithDescriptor:descriptor];
    require(image, @"no shared texture");
    expect(image.isShareable, @"the shared texture is not shareable");
    MTLSharedTextureHandle *handle = [image newSharedTextureHandle];
    require(handle, @"no handle for the shared texture");
    id<MTLTexture> reopened = [device newSharedTextureWithHandle:handle];
    require(reopened, @"the shared texture handle did not reopen");
    expect(reopened.isShareable, @"the reopened texture is not shareable");
    id<MTLBuffer> out = buffer(256);
    const uint32_t color = numbered(42);
    submit(^(id<MTLCommandBuffer> commands) {
        paint(commands, image, color);
        take(commands, reopened, 17, 23, out);
    });
    expect(*contents<uint32_t>(out) == color, @"reopened shared texture read %#x, not %#x", *contents<uint32_t>(out), color);
}
