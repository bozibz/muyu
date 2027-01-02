// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"

using expect::Kind;
using expect::Texel;

// Metal's own in macOS 27, which the public headers of 26 do not have yet.
@interface MTLTextureViewDescriptor (MinLOD)
@property (nonatomic) float minLOD;
@end
@protocol MinLOD
@property (readonly) float minLOD;
@end

namespace {

NSString *shaderType(Kind kind) { return kind == Kind::Uint ? @"uint" : kind == Kind::Sint ? @"int" : @"float"; }

// Random texels, of numbers only.
std::vector<uint8_t> randomTexels(const expect::Format &format, size_t count) {
    std::mt19937 random(5);
    std::vector<uint8_t> bytes(count * format.bytes);
    for (size_t i = 0; i < count; i++) {
        uint8_t *texel = &bytes[i * format.bytes];
        if (format.kind == Kind::Float) {
            Texel value;
            for (double &channel : value) channel = std::ldexp(1 + (random() % 32) / 32., int(random() % 24) - 12);
            encode(format, value, texel);
        } else {
            for (int b = 0; b < format.bytes; b++) texel[b] = uint8_t(random());
        }
    }
    return bytes;
}

// Four 32-bit words as the shader type of the format.
Texel fromWords(Kind kind, const uint32_t *words) {
    Texel value;
    for (size_t i = 0; i < 4; i++) {
        float single;
        memcpy(&single, &words[i], 4);
        value[i] = kind == Kind::Uint ? double(words[i]) : kind == Kind::Sint ? double(int32_t(words[i])) : double(single);
    }
    return value;
}

struct Shape {
    MTLTextureType type;
    const char *name;
    NSString *texture, *coordinates;                       // its MSL type with T for the texel, and where thread `at` reads
    NSUInteger width, height, depth, layers, faces;
};
const Shape shapes[] = {
    {MTLTextureType1D, "1D", @"texture1d<T, A>", @"at.x", 37, 1, 1, 1, 1},
    {MTLTextureType1DArray, "1D array", @"texture1d_array<T, A>", @"at.x, layer", 37, 1, 1, 4, 1},
    {MTLTextureType2D, "2D", @"texture2d<T, A>", @"at.xy", 37, 21, 1, 1, 1},
    {MTLTextureType2DArray, "2D array", @"texture2d_array<T, A>", @"at.xy, layer", 37, 21, 1, 3, 1},
    {MTLTextureType3D, "3D", @"texture3d<T, A>", @"at", 19, 11, 5, 1, 1},
    {MTLTextureTypeCube, "cube", @"texturecube<T, A>", @"at.xy, layer % 6", 16, 16, 1, 1, 6},
    {MTLTextureTypeCubeArray, "cube array", @"texturecube_array<T, A>", @"at.xy, layer % 6, layer / 6", 16, 16, 1, 2, 6},
};

NSString *forShape(NSString *source, const Shape &shape, NSString *access, NSString *extra) {
    NSString *type = [[shape.texture stringByReplacingOccurrencesOfString:@"<T" withString:@"<uint"]
        stringByReplacingOccurrencesOfString:@"A>" withString:[access stringByAppendingString:@">"]];
    return [[[source stringByReplacingOccurrencesOfString:@"IMAGE" withString:type]
        stringByReplacingOccurrencesOfString:@"COORDINATES" withString:shape.coordinates]
        stringByReplacingOccurrencesOfString:@"LEVEL" withString:extra];
}

id<MTLTexture> shaped(const Shape &shape, NSUInteger levels, MTLStorageMode storage) {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatR32Uint, shape.width, shape.height, anyUse & ~MTLTextureUsageRenderTarget);
    descriptor.textureType = shape.type;
    descriptor.depth = shape.depth;
    descriptor.arrayLength = shape.layers;
    descriptor.mipmapLevelCount = levels;
    descriptor.storageMode = storage;
    return texture(descriptor);
}

uint32_t tag(NSUInteger layer, NSUInteger level, size_t index) { return uint32_t(layer << 24 | level << 16 | (index + 1)); }

MTLSize sizeAt(const Shape &shape, NSUInteger level) {
    return MTLSizeMake(MAX(shape.width >> level, 1), MAX(shape.height >> level, 1), MAX(shape.depth >> level, 1));
}

void forEachImage(const Shape &shape, NSUInteger levels, void (^body)(NSUInteger layer, NSUInteger level, MTLSize size)) {
    for (NSUInteger layer = 0; layer < shape.layers * shape.faces; layer++)
        for (NSUInteger level = 0; level < levels; level++) body(layer, level, sizeAt(shape, level));
}

NSUInteger levelsOf(const Shape &shape) { return shape.height == 1 ? 1 : 3; }     // a 1D texture has no smaller levels

}  // namespace

CASE("texture.dimensions-read") {
    // Every texel of every level and layer, put in by the CPU and read by a shader.
    for (const Shape &shape : shapes) {
        NSUInteger levels = levelsOf(shape);
        id<MTLTexture> image = shaped(shape, levels, MTLStorageModeShared);
        forEachImage(shape, levels, ^(NSUInteger layer, NSUInteger level, MTLSize size) {
            std::vector<uint32_t> texels(size.width * size.height * size.depth);
            for (size_t i = 0; i < texels.size(); i++) texels[i] = tag(layer, level, i);
            [image replaceRegion:MTLRegionMake3D(0, 0, 0, size.width, size.height, size.depth) mipmapLevel:level slice:layer
                       withBytes:texels.data() bytesPerRow:size.width * 4
                   bytesPerImage:shape.depth > 1 ? size.width * size.height * 4 : 0];
        });
        id<MTLComputePipelineState> reader = kernel(forShape(@R"metal(
kernel void run(IMAGE image [[texture(0)]], constant uint2 &which [[buffer(0)]], device uint *out [[buffer(1)]],
                uint3 at [[thread_position_in_grid]], uint3 size [[threads_per_grid]]) {
    uint layer = which.x, level = which.y;
    out[(at.z * size.y + at.y) * size.x + at.x] = image.read(COORDINATESLEVEL).x;
}
)metal", shape, @"access::read", levels > 1 ? @", level" : @""));
        forEachImage(shape, levels, ^(NSUInteger layer, NSUInteger level, MTLSize size) {
            size_t count = size.width * size.height * size.depth;
            id<MTLBuffer> out = buffer(count * 4);
            dispatch(reader, size, ^(id<MTLComputeCommandEncoder> encoder) {
                uint32_t which[] = {uint32_t(layer), uint32_t(level)};
                [encoder setTexture:image atIndex:0];
                [encoder setBytes:which length:8 atIndex:0];
                [encoder setBuffer:out offset:0 atIndex:1];
            });
            for (size_t i = 0; i < count; i++)
                if (contents<uint32_t>(out)[i] != tag(layer, level, i))
                    return mismatch(@"%s, layer %lu, level %lu: texel %zu is %#x, not %#x", shape.name, layer, level, i,
                                    contents<uint32_t>(out)[i], tag(layer, level, i));
        });
    }
}

CASE("texture.dimensions-write") {
    // Every texel of every level and layer, written by a shader and copied out.
    for (const Shape &shape : shapes) {
        NSUInteger levels = levelsOf(shape);
        id<MTLTexture> image = shaped(shape, levels, MTLStorageModePrivate);
        id<MTLComputePipelineState> writer = kernel(forShape(@R"metal(
kernel void run(IMAGE image [[texture(0)]], constant uint2 &which [[buffer(0)]], uint3 at [[thread_position_in_grid]],
                uint3 size [[threads_per_grid]]) {
    uint layer = which.x, level = which.y;
    uint value = layer << 24 | level << 16 | (((at.z * size.y + at.y) * size.x + at.x) + 1);
    image.write(uint4(value), COORDINATESLEVEL);
}
)metal", shape, @"access::write", levels > 1 ? @", level" : @""));
        forEachImage(shape, levels, ^(NSUInteger layer, NSUInteger level, MTLSize size) {
            dispatch(writer, size, ^(id<MTLComputeCommandEncoder> encoder) {
                uint32_t which[] = {uint32_t(layer), uint32_t(level)};
                [encoder setTexture:image atIndex:0];
                [encoder setBytes:which length:8 atIndex:0];
            });
        });
        forEachImage(shape, levels, ^(NSUInteger layer, NSUInteger level, MTLSize) {
            std::vector<uint32_t> texels = read<uint32_t>(image, level, layer);
            for (size_t i = 0; i < texels.size(); i++)
                if (texels[i] != tag(layer, level, i))
                    return mismatch(@"%s, layer %lu, level %lu: texel %zu is %#x, not %#x", shape.name, layer, level, i, texels[i],
                                    tag(layer, level, i));
        });
    }
}

namespace {

// What a function read of a texel. An sRGB texel may be off by half a step of its eight bits, and two bits of alpha come at half precision.
bool isTexel(const expect::Format &format, const Texel &got, const Texel &want) {
    bool same = true;
    for (size_t c = 0; c < 4; c++) {
        if (format.kind == Kind::Srgb && c < 3) same &= fabs(expect::srgbFromLinear(got[c]) - expect::srgbFromLinear(want[c])) <= 0.5 / 255;
        else same &= fabs(got[c] - want[c]) <= (format.channel[c].bits == 2 ? 1. / 2048 : 2e-6) * fmax(1, fabs(want[c]));
    }
    return same;
}

}  // namespace

CASE("texture.formats-read", 60) {
    constexpr NSUInteger side = 16;
    NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *readers = [NSMutableDictionary dictionary];
    for (const PixelFormat &tested : pixelFormats()) {
        const expect::Format &format = tested.format;
        NSString *type = shaderType(format.kind);
        if (!readers[type])
            readers[type] = kernel([@R"metal(
kernel void run(texture2d<TYPE> image [[texture(0)]], device TYPE4 *out [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    out[at.y * 16 + at.x] = image.read(at);
}
)metal" stringByReplacingOccurrencesOfString:@"TYPE" withString:type]);
        std::vector<uint8_t> bytes = randomTexels(format, side * side);
        id<MTLTexture> image = texture(textureDescriptor(tested.metal, side, side, MTLTextureUsageShaderRead));
        fill(image, bytes.data(), format.bytes);
        id<MTLBuffer> out = buffer(side * side * 16);
        dispatch(readers[type], MTLSizeMake(side, side, 1), ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setTexture:image atIndex:0];
            [encoder setBuffer:out offset:0 atIndex:0];
        });
        for (size_t i = 0; i < side * side; i++) {
            Texel want = decode(format, &bytes[i * format.bytes]), got = fromWords(format.kind, contents<uint32_t>(out) + i * 4);
            if (isTexel(format, got, want)) continue;
            mismatch(@"%s: (%g, %g, %g, %g), not (%g, %g, %g, %g)", format.name, got[0], got[1], got[2], got[3], want[0], want[1], want[2],
                     want[3]);
            break;
        }
    }
}

namespace {

// Values a shader gives and the format holds exactly.
std::vector<Color> representable(const expect::Format &format, size_t count) {
    std::vector<uint8_t> bytes = randomTexels(format, count);
    std::vector<Color> values(count);
    for (size_t i = 0; i < count; i++) {
        Texel texel = decode(format, &bytes[i * format.bytes]);
        for (size_t c = 0; c < 4; c++)                     // 24 bits is what a float carries of an integer
            values[i][c] = format.kind == Kind::Uint || format.kind == Kind::Sint ? float(std::fmod(texel[c], 1 << 24)) : float(texel[c]);
    }
    return values;
}

// Compares the bits left in an image with the format's own encoding of the values; a step off is allowed to sRGB, whose curve no
// device computes exactly.
void expectEncoded(id<MTLTexture> image, const expect::Format &format, const std::vector<Color> &values, const char *how) {
    NSData *left = bytesOf(image, format.bytes);
    for (size_t i = 0; i < values.size(); i++) {
        std::array<uint8_t, 16> want{};
        const uint8_t *got = static_cast<const uint8_t *>(left.bytes) + i * format.bytes;
        encode(format, {values[i][0], values[i][1], values[i][2], values[i][3]}, want.data());
        bool same = true;
        for (int c = 0; c < 4; c++) {
            expect::Channel channel = format.channel[c];
            if (!channel.bits) continue;
            int64_t difference = int64_t(bitsAt(got, channel)) - int64_t(bitsAt(want.data(), channel));
            same &= std::llabs(difference) <= (format.kind == Kind::Srgb && c < 3);
        }
        if (same) continue;
        Texel read = decode(format, got);
        return mismatch(@"%s %s: %@ became (%g, %g, %g, %g)", how, format.name, text(values[i]), read[0], read[1], read[2], read[3]);
    }
}

}  // namespace

CASE("texture.formats-render", 60) {
    constexpr NSUInteger side = 16;
    NSMutableDictionary<NSString *, id<MTLLibrary>> *libraries = [NSMutableDictionary dictionary];
    for (const PixelFormat &tested : pixelFormats()) {
        if (!tested.has('R')) continue;
        NSString *type = shaderType(tested.format.kind);
        if (!libraries[type])
            libraries[type] = library([@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment TYPE4 f(float4 position [[position]], constant float4 *values [[buffer(0)]]) {
    return TYPE4(values[uint(position.y) * 16 + uint(position.x)]);
}
)metal" stringByReplacingOccurrencesOfString:@"TYPE" withString:type]);
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(libraries[type]);
        descriptor.colorAttachments[0].pixelFormat = tested.metal;
        id<MTLRenderPipelineState> state = pipeline(descriptor);
        std::vector<Color> values = representable(tested.format, side * side);
        id<MTLBuffer> source = buffer(values);
        id<MTLTexture> image = target(side, side, tested.metal);
        render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setFragmentBuffer:source offset:0 atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        expectEncoded(image, tested.format, values, "rendered");
    }
}

CASE("texture.formats-write", 60) {
    constexpr NSUInteger side = 16;
    NSMutableDictionary<NSString *, id<MTLComputePipelineState>> *writers = [NSMutableDictionary dictionary];
    for (const PixelFormat &tested : pixelFormats()) {
        if (!tested.has('W')) continue;
        NSString *type = shaderType(tested.format.kind);
        if (!writers[type])
            writers[type] = kernel([@R"metal(
kernel void run(texture2d<TYPE, access::write> image [[texture(0)]], constant float4 *values [[buffer(0)]],
                uint2 at [[thread_position_in_grid]]) {
    image.write(TYPE4(values[at.y * 16 + at.x]), at);
}
)metal" stringByReplacingOccurrencesOfString:@"TYPE" withString:type]);
        std::vector<Color> values = representable(tested.format, side * side);
        id<MTLBuffer> source = buffer(values);
        id<MTLTexture> image = texture(textureDescriptor(tested.metal, side, side, MTLTextureUsageShaderWrite));
        dispatch(writers[type], MTLSizeMake(side, side, 1), ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setTexture:image atIndex:0];
            [encoder setBuffer:source offset:0 atIndex:0];
        });
        expectEncoded(image, tested.format, values, "written");
    }
}

namespace {

// Functions of a pass read what an image held before it, into a buffer, and leave other values.
void expectExchange(const PixelFormat &tested, void (^run)(id<MTLRenderCommandEncoder>, id<MTLBuffer> values, id<MTLBuffer> held)) {
    constexpr NSUInteger side = 16;
    const expect::Format &format = tested.format;
    std::vector<Color> before = representable(format, side * side), values(before.rbegin(), before.rend());
    std::vector<uint8_t> bytes(side * side * format.bytes);
    for (size_t i = 0; i < before.size(); i++) encode(format, {before[i][0], before[i][1], before[i][2], before[i][3]}, &bytes[i * format.bytes]);
    id<MTLTexture> image = target(side, side, tested.metal);
    fill(image, bytes.data(), format.bytes);
    id<MTLBuffer> source = buffer(values), held = buffer(sizeof(Color) * side * side);
    MTLRenderPassDescriptor *pass = passTo(image);
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    render(pass, ^(id<MTLRenderCommandEncoder> encoder) { run(encoder, source, held); });
    for (size_t i = 0; i < before.size(); i++) {
        Color got = contents<Color>(held)[i];
        for (int c = 0; c < 4; c++) got[c] = format.channel[c].bits ? got[c] : before[i][c];
        if (isTexel(format, {got[0], got[1], got[2], got[3]}, {before[i][0], before[i][1], before[i][2], before[i][3]})) continue;
        mismatch(@"%s: %@ is read as %@", format.name, text(before[i]), text(got));
        break;
    }
    expectEncoded(image, format, values, "left in");
}

}  // namespace

CASE("texture.formats-attachment", 60) {
    // A fragment function that takes [[color(0)]].
    NSMutableDictionary<NSString *, id<MTLLibrary>> *libraries = [NSMutableDictionary dictionary];
    for (const PixelFormat &tested : pixelFormats()) {
        if (!tested.has('R')) continue;
        NSString *type = shaderType(tested.format.kind);
        if (!libraries[type])
            libraries[type] = library([@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment TYPE4 f(TYPE4 old [[color(0)]], float4 position [[position]], constant float4 *values [[buffer(0)]], device float4 *held [[buffer(1)]]) {
    const uint place = uint(position.y) * 16 + uint(position.x);
    held[place] = float4(old);
    return TYPE4(values[place]);
}
)metal" stringByReplacingOccurrencesOfString:@"TYPE" withString:type]);
        MTLRenderPipelineDescriptor *descriptor = renderDescriptor(libraries[type]);
        descriptor.colorAttachments[0].pixelFormat = tested.metal;
        id<MTLRenderPipelineState> state = pipeline(descriptor);
        expectExchange(tested, ^(id<MTLRenderCommandEncoder> encoder, id<MTLBuffer> values, id<MTLBuffer> held) {
            [encoder setRenderPipelineState:state];
            [encoder setFragmentBuffer:values offset:0 atIndex:0];
            [encoder setFragmentBuffer:held offset:0 atIndex:1];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
    }
}

CASE("texture.formats-tile-function", 60) {
    // A format no shader writes may be refused.
    NSMutableDictionary<NSString *, id<MTLLibrary>> *libraries = [NSMutableDictionary dictionary];
    for (const PixelFormat &tested : pixelFormats()) {
        if (!tested.has('R')) continue;
        NSString *type = shaderType(tested.format.kind);
        if (!libraries[type])
            libraries[type] = library([@R"metal(
struct Pixel { TYPE4 color [[color(0)]]; };
kernel void run(imageblock<Pixel, imageblock_layout_implicit> block, constant float4 *values [[buffer(0)]], device float4 *held [[buffer(1)]],
                uint2 place [[thread_position_in_grid]], ushort2 at [[thread_position_in_threadgroup]]) {
    if (any(place > 15)) return;
    held[place.y * 16 + place.x] = float4(block.read(at).color);
    Pixel made = {TYPE4(values[place.y * 16 + place.x])};
    block.write(made, at);
}
)metal" stringByReplacingOccurrencesOfString:@"TYPE" withString:type]);
        MTLTileRenderPipelineDescriptor *descriptor = [MTLTileRenderPipelineDescriptor new];
        descriptor.tileFunction = function(libraries[type], @"run");
        descriptor.colorAttachments[0].pixelFormat = tested.metal;
        descriptor.threadgroupSizeMatchesTileSize = YES;
        NSError *error;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithTileDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil
                                                                                      error:&error];
        if (!state && !tested.has('W') && error.localizedDescription.length) continue;
        if (!state && ![device supportsFamily:MTLGPUFamilyApple4]) refused(@"%@", error.localizedDescription);
        require(state, @"no tile pipeline for %s: %@", tested.format.name, error.localizedDescription);
        expectExchange(tested, ^(id<MTLRenderCommandEncoder> encoder, id<MTLBuffer> values, id<MTLBuffer> held) {
            [encoder setRenderPipelineState:state];
            [encoder setTileBuffer:values offset:0 atIndex:0];
            [encoder setTileBuffer:held offset:0 atIndex:1];
            [encoder dispatchThreadsPerTile:MTLSizeMake(encoder.tileWidth, encoder.tileHeight, 1)];
        });
    }
}

CASE("texture.srgb-all-values") {
    std::vector<std::array<uint8_t, 4>> texels(256);
    for (size_t i = 0; i < 256; i++) texels[i] = {uint8_t(i), uint8_t(i), uint8_t(255 - i), uint8_t(i)};
    id<MTLTexture> image = target(256, 1, MTLPixelFormatRGBA8Unorm_sRGB), copy = target(256, 1, MTLPixelFormatRGBA8Unorm_sRGB);
    fill(image, texels.data(), 4);
    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], texture2d<float> image [[texture(0)]]) { return image.read(uint2(position.xy)); }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) { descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB; });
    render(passTo(copy), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        [encoder setFragmentTexture:image atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    });
    std::vector<std::array<uint8_t, 4>> left = read<std::array<uint8_t, 4>>(copy);
    for (size_t i = 0; i < 256; i++) expect(left[i] == texels[i], @"%zu came back as %u", i, left[i][0]);
}

CASE("texture.cpu-regions") {
    // Parts of levels and slices in and out through the CPU, with rows longer than the region.
    for (bool volume : {false, true}) {
        MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRG16Uint, 48, 40);
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.mipmapLevelCount = 2;
        descriptor.textureType = volume ? MTLTextureType3D : MTLTextureType2DArray;
        if (volume) descriptor.depth = 8;
        else descriptor.arrayLength = 3;
        id<MTLTexture> image = texture(descriptor);
        NSUInteger slice = volume ? 0 : 2, depth = volume ? 2 : 1;
        constexpr NSUInteger width = 13, height = 7, row = 80, plane = row * 9;
        std::vector<uint8_t> in(plane * depth), out(plane * depth, 0xee);
        for (size_t i = 0; i < in.size(); i++) in[i] = uint8_t(i * 7);
        MTLRegion region = MTLRegionMake3D(5, 3, volume ? 1 : 0, width, height, depth);
        [image replaceRegion:region mipmapLevel:1 slice:slice withBytes:in.data() bytesPerRow:row bytesPerImage:volume ? plane : 0];
        [image getBytes:out.data() bytesPerRow:row bytesPerImage:volume ? plane : 0 fromRegion:region mipmapLevel:1 slice:slice];
        int wrong = 0;
        for (size_t i = 0; i < out.size(); i++) {
            size_t x = i % plane % row, y = i % plane / row;
            bool covered = x < width * 4 && y < height;
            wrong += out[i] != (covered ? in[i] : 0xee);
        }
        expect(!wrong, @"%s: %d bytes are wrong", volume ? "3D" : "2D array", wrong);
        std::vector<uint32_t> texels = read<uint32_t>(image, 1, slice);
        uint32_t want;
        memcpy(&want, &in[row + 4], 4);                    // the region's second row, second texel
        uint32_t got = texels[(volume ? 24 * 20 : 0) + 4 * 24 + 6];
        expect(got == want, @"%s: the GPU sees %#x, not %#x", volume ? "3D" : "2D array", got, want);
    }
}

CASE("texture.cpu-extended-range") {
    // Codes go in and come out as they were, and shaders see the colours they are for: 510 codes from black, 384, to white.
    struct Kind {
        MTLPixelFormat format;
        bool words, srgb;
    };
    static id<MTLComputePipelineState> see = kernel(@R"metal(
kernel void run(texture2d<float> image [[texture(0)]], device float4 *seen [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    seen[at.y * 32 + at.x] = image.read(at);
}
)metal");
    for (const Kind kind : {Kind{MTLPixelFormatBGR10_XR, false, false}, Kind{MTLPixelFormatBGR10_XR_sRGB, false, true},
                            Kind{MTLPixelFormatBGRA10_XR, true, false}, Kind{MTLPixelFormatBGRA10_XR_sRGB, true, true}}) {
        // Every code in each channel, the others somewhere else.
        const auto codeAt = [](int x, int y, int channel) { return uint32_t(((y * 32 + x) * (channel == 1 ? 7 : 1) + channel * 300) & 1023); };
        const size_t texel = kind.words ? 8 : 4, row = 32 * texel + 64;
        std::vector<uint8_t> in(row * 32), out(row * 32);
        for (int y = 0; y < 32; y++)
            for (int x = 0; x < 32; x++) {
                const uint32_t red = codeAt(x, y, 0), green = codeAt(x, y, 1), blue = codeAt(x, y, 2), alpha = codeAt(x, y, 3);
                const uint16_t words[] = {uint16_t(blue << 6), uint16_t(green << 6), uint16_t(red << 6), uint16_t(alpha << 6)};
                const uint32_t packed = blue | green << 10 | red << 20 | 3u << 30;
                memcpy(&in[size_t(y) * row + size_t(x) * texel], kind.words ? static_cast<const void *>(words) : &packed, texel);
            }
        MTLTextureDescriptor *descriptor = textureDescriptor(kind.format, 32, 32, MTLTextureUsageShaderRead);
        descriptor.storageMode = MTLStorageModeShared;
        id<MTLTexture> image = texture(descriptor);
        [image replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:in.data() bytesPerRow:row];
        [image getBytes:out.data() bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
        expect(in == out, @"format %lu gives back other codes", kind.format);
        id<MTLBuffer> seen = buffer(32 * 32 * 16);
        dispatch(see, MTLSizeMake(32, 32, 1), ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setTexture:image atIndex:0];
            [encoder setBuffer:seen offset:0 atIndex:0];
        });
        const Color *got = contents<Color>(seen);
        expectPixels(std::vector<Color>(got, got + 32 * 32), 32, [NSString stringWithFormat:@"format %lu", kind.format], ^Color(int x, int y) {
            Color want = {0, 0, 0, 1};
            for (int channel = 0; channel < (kind.words ? 4 : 3); channel++) {
                float value = (float(codeAt(x, y, channel)) - 384) / 510;
                if (kind.srgb && channel < 3) value = copysignf(fabsf(value) <= 0.04045f ? fabsf(value) / 12.92f : powf((fabsf(value) + 0.055f) / 1.055f, 2.4f), value);
                want[size_t(channel)] = value;
            }
            return want;
        }, 0.001f);
    }
}

CASE("texture.views") {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA8Unorm, 16, 16);
    descriptor.textureType = MTLTextureType2DArray;
    descriptor.arrayLength = 14;
    descriptor.mipmapLevelCount = 3;
    descriptor.usage |= MTLTextureUsagePixelFormatView;
    id<MTLTexture> image = texture(descriptor);
    std::vector<uint32_t> texels(256);
    for (NSUInteger layer = 0; layer < 14; layer++)
        for (NSUInteger level = 0; level < 3; level++) {
            std::fill(texels.begin(), texels.end(), 0xff000000 | uint32_t(layer) << 8 | uint32_t(level) << 16 | 0x80);
            fill(image, texels.data(), 4, level, layer);
        }
    id<MTLLibrary> readers = library(@R"metal(
constexpr sampler closest(filter::nearest, mip_filter::nearest);
kernel void flat(texture2d<uint> image [[texture(0)]], device uint4 *out [[buffer(0)]]) { *out = image.read(uint2(1, 1), 1); }
kernel void normal(texture2d<float> image [[texture(0)]], device float4 *out [[buffer(0)]]) { *out = image.read(uint2(1, 1)); }
kernel void cube(texturecube<float> image [[texture(0)]], device float4 *out [[buffer(0)]]) {
    *out = image.sample(closest, float3(0, -1, 0), level(0));
}
kernel void cubes(texturecube_array<float> image [[texture(0)]], device float4 *out [[buffer(0)]]) {
    *out = image.sample(closest, float3(0, 0, 1), 1, level(1));
}
)metal");
    auto see = [&](NSString *name, id<MTLTexture> view) {
        require(view, @"no view for %@", name);
        id<MTLBuffer> out = buffer(16);
        dispatch(kernel(readers, name), MTLSizeMake(1, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setTexture:view atIndex:0];
            [encoder setBuffer:out offset:0 atIndex:0];
        });
        return out;
    };
    id<MTLTexture> slice = [image newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint textureType:MTLTextureType2D
                                                         levels:NSMakeRange(1, 2) slices:NSMakeRange(3, 1)];
    const uint32_t *integers = contents<uint32_t>(see(@"flat", slice));
    expect(integers[0] == 0x80 && integers[1] == 3 && integers[2] == 2 && integers[3] == 255,
           @"slice 3 from level 1 as integers, level 1 of it: (%u, %u, %u, %u)", integers[0], integers[1], integers[2], integers[3]);
    expect(slice.width == 8 && slice.mipmapLevelCount == 2 && slice.parentTexture == image && slice.parentRelativeLevel == 1 &&
               slice.parentRelativeSlice == 3, @"the view describes itself wrongly");
    Color swapped = *contents<Color>(see(@"normal", [image newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm textureType:MTLTextureType2D
                                                                                 levels:NSMakeRange(2, 1) slices:NSMakeRange(5, 1)]));
    expect(near(swapped, {2 / 255.f, 5 / 255.f, 128 / 255.f, 1}, 1e-6f), @"as BGRA: %@", text(swapped));
    Color linear = *contents<Color>(see(@"normal", [image newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB
                                                                            textureType:MTLTextureType2D levels:NSMakeRange(0, 1)
                                                                                 slices:NSMakeRange(0, 1)]));
    expect(fabsf(linear[0] - 0.2158605f) < 0.002f, @"as sRGB 0x80 is %g", linear[0]);
    Color down = *contents<Color>(see(@"cube", [image newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureTypeCube
                                                                             levels:NSMakeRange(0, 3) slices:NSMakeRange(1, 6)]));
    expect(near(down, {128 / 255.f, 4 / 255.f, 0, 1}, 1e-6f), @"face -y of slices 1 to 6: %@", text(down));
    Color second = *contents<Color>(see(@"cubes", [image newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                           textureType:MTLTextureTypeCubeArray levels:NSMakeRange(0, 3)
                                                                                slices:NSMakeRange(2, 12)]));
    expect(near(second, {128 / 255.f, 12 / 255.f, 1 / 255.f, 1}, 1e-6f), @"face +z of the second cube: %@", text(second));
}

CASE("texture.view-min-lod") {
    // Every level says its number, and samples take those between two. The least level of detail counts in levels of the viewed texture.
    if (![MTLTextureViewDescriptor instancesRespondToSelector:@selector(setMinLOD:)]) refused(@"this Metal has no minLOD");
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA16Float, 32, 32);
    descriptor.mipmapLevelCount = 6;
    id<MTLTexture> image = texture(descriptor);
    for (NSUInteger level = 0; level < 6; level++) {
        const __fp16 number = __fp16(level);
        std::vector<std::array<__fp16, 4>> texels((32 >> level) * (32 >> level), {number, number, number, number});
        fill(image, texels.data(), 8, level);
    }
    id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(texture2d<float> image [[texture(0)]], device float *out [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    constexpr sampler smooth(filter::linear, mip_filter::linear);
    out[at] = image.sample(smooth, float2(0.5), level(at * 0.5)).x;
}
)metal");
    struct { NSUInteger first, count; float least; } const views[] = {{0, 6, 0}, {0, 6, 2.5f}, {0, 6, 5}, {1, 4, 0.5f}, {1, 4, 1.25f}, {1, 4, 3}, {3, 1, 2}};
    for (const auto &one : views) {
        MTLTextureViewDescriptor *asked = [MTLTextureViewDescriptor new];
        asked.pixelFormat = MTLPixelFormatRGBA16Float;
        asked.textureType = MTLTextureType2D;
        asked.levelRange = NSMakeRange(one.first, one.count);
        asked.sliceRange = NSMakeRange(0, 1);
        asked.minLOD = one.least;
        id<MTLTexture> view = [image newTextureViewWithDescriptor:asked];
        require(view && ((id<MinLOD>)view).minLOD == one.least, @"levels %lu to %lu: no view with a least level of %g", one.first, one.first + one.count - 1, one.least);
        id<MTLBuffer> out = buffer(12 * 4);
        dispatch(state, MTLSizeMake(12, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setTexture:view atIndex:0];
            [encoder setBuffer:out offset:0 atIndex:0];
        });
        for (int i = 0; i < 12; i++) {
            const float want = MIN(MAX(one.first + i * 0.5f, one.least), one.first + one.count - 1), got = contents<float>(out)[i];
            expect(fabsf(got - want) < 1 / 128.f, @"levels %lu to %lu, least %g: level %g of the view shows %g, not %g", one.first,
                   one.first + one.count - 1, one.least, i * 0.5, got, want);
        }
    }
}

CASE("texture.read-without-the-usage") {
    // A usage is advice, not a permission: Vulkan drivers over Metal sample what they made as a render target only.
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatBGRA8Unorm, 16, 16);
    descriptor.usage = MTLTextureUsageRenderTarget;
    descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> image = texture(descriptor);
    render(passTo(image, MTLClearColorMake(0.2, 0.4, 0.6, 1)), ^(id<MTLRenderCommandEncoder>) {});
    id<MTLTexture> view = [image newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm textureType:MTLTextureType2DArray
                                                        levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
    expect(image.gpuResourceID._impl && view.gpuResourceID._impl && image.gpuResourceID._impl != view.gpuResourceID._impl,
           @"handles %llx and, of its view, %llx", image.gpuResourceID._impl, view.gpuResourceID._impl);
    id<MTLLibrary> readers = library(@R"metal(
kernel void f(texture2d<float> image [[texture(0)]], texture2d_array<float> view [[texture(1)]], device float4 *out [[buffer(0)]]) {
    constexpr sampler closest(filter::nearest);
    out[0] = image.sample(closest, float2(0.5));
    out[1] = view.sample(closest, float2(0.5), 0);
}
)metal");
    id<MTLBuffer> out = buffer(32);
    dispatch(kernel(readers, @"f"), MTLSizeMake(1, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:image atIndex:0];
        [encoder setTexture:view atIndex:1];
        [encoder setBuffer:out offset:0 atIndex:0];
    });
    const Color *read = contents<Color>(out);
    for (int i = 0; i < 2; i++) expect(near(read[i], {0.2f, 0.4f, 0.6f, 1}, 0.003f), @"%s: %@", i ? "its view" : "itself", text(read[i]));
}

CASE("texture.usage-left-open") {
    // It is everything, and the texture says so: Core Image draws into nothing that does not say that shaders write it.
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatBGRA8Unorm, 16, 16);
    descriptor.usage = MTLTextureUsageUnknown;
    descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> image = texture(descriptor);
    const MTLTextureUsage read = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    expect(image.usage == (read | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget), @"the usage is %#lx", image.usage);
    render(passTo(image, MTLClearColorMake(0.2, 0.4, 0.6, 1)), ^(id<MTLRenderCommandEncoder>) {});
    id<MTLBuffer> out = buffer(32);
    dispatch(kernel(@R"metal(
kernel void run(texture2d<float, access::read_write> image [[texture(0)]], texture2d<uint> words [[texture(1)]], device uint4 *out [[buffer(0)]]) {
    out[0] = words.read(uint2(3));
    image.write(float4(1, 0, 0, 1), uint2(3));
    image.fence();
    out[1] = uint4(image.read(uint2(3)) * 255);
}
)metal"), MTLSizeMake(1, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:image atIndex:0];
        [encoder setTexture:[image newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint] atIndex:1];
        [encoder setBuffer:out offset:0 atIndex:0];
    });
    const uint32_t *got = contents<uint32_t>(out), want[] = {153, 102, 51, 255, 255, 0, 0, 255};
    for (int i = 0; i < 8; i++) expect(got[i] == want[i], @"%s, channel %d: %u, not %u", i < 4 ? "cleared" : "written", i % 4, got[i], want[i]);

    descriptor.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
    expect(texture(descriptor).usage == read, @"the usage of a swizzled one is %#lx", texture(descriptor).usage);
}

// Metal 4.1's reads take a sampler, for clamp_to_edge, and an offset. The edge is that of the level.
CASE("texture.read-to-the-edge") {
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion(4 << 16 | 1);
    NSError *error;
    id<MTLLibrary> made = [device newLibraryWithSource:@R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void run(texture2d<float> flat [[texture(0)]], texture3d<float> deep [[texture(1)]], texturecube<float> cube [[texture(2)]], device float *all [[buffer(0)]],
                uint index [[thread_position_in_grid]]) {
    constexpr sampler edge(address::clamp_to_edge), zero(address::clamp_to_zero);
    int2 at = int2(index % 20, index / 20) - 8;
    device float *mine = all + index * 6;
    mine[0] = flat.read(edge, at).x;
    mine[1] = flat.read(edge, at, int2(-3, 5)).x;
    mine[2] = flat.read(edge, at, int2(0), 1).x;
    mine[3] = flat.read(zero, at).x;
    mine[4] = deep.read(edge, int3(at, at.x)).x;
    mine[5] = cube.read(edge, at, 4u).x;
}
)metal" options:options error:&error];
    if (!made) refused(@"no Metal 4.1: %@", error.localizedDescription);
    auto filled = [](MTLTextureType type, int width, int height, int depth, int levels, float first) {
        MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatR32Float, width, height);
        descriptor.textureType = type;
        descriptor.depth = depth;
        descriptor.mipmapLevelCount = levels;
        descriptor.storageMode = MTLStorageModeShared;
        id<MTLTexture> image = texture(descriptor);
        for (int level = 0; level < levels; level++) {
            const int w = width >> level, h = height >> level;
            std::vector<float> texels(w * h * depth);
            for (size_t n = 0; n < texels.size(); n++) texels[n] = first + 1000 * level + n;
            for (int slice = 0; slice < (type == MTLTextureTypeCube ? 6 : 1); slice++) {
                if (type == MTLTextureTypeCube) for (size_t n = 0; n < texels.size(); n++) texels[n] = first + 100 * slice + n;
                [image replaceRegion:MTLRegionMake3D(0, 0, 0, w, h, depth) mipmapLevel:level slice:slice withBytes:texels.data() bytesPerRow:w * 4 bytesPerImage:w * h * 4];
            }
        }
        return image;
    };
    id<MTLTexture> flat = filled(MTLTextureType2D, 6, 4, 1, 2, 1), deep = filled(MTLTextureType3D, 3, 4, 5, 1, 5000), cube = filled(MTLTextureTypeCube, 4, 4, 1, 1, 7000);
    id<MTLBuffer> out = buffer(400 * 6 * 4);
    dispatch(kernel(made), MTLSizeMake(400, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:flat atIndex:0];
        [encoder setTexture:deep atIndex:1];
        [encoder setTexture:cube atIndex:2];
        [encoder setBuffer:out offset:0 atIndex:0];
    });
    auto edge = [](int at, int size) { return std::min(std::max(at, 0), size - 1); };
    int wrong[6] = {};
    NSString *first[6];
    for (int index = 0; index < 400; index++) {
        const int x = index % 20 - 8, y = index / 20 - 8;
        const bool inside = x >= 0 && x < 6 && y >= 0 && y < 4;
        const float want[] = {1.f + edge(y, 4) * 6 + edge(x, 6), 1.f + edge(y + 5, 4) * 6 + edge(x - 3, 6), 1001.f + edge(y, 2) * 3 + edge(x, 3),
                              inside ? 1.f + y * 6 + x : 0, 5000.f + (edge(x, 5) * 4 + edge(y, 4)) * 3 + edge(x, 3), 7400.f + edge(y, 4) * 4 + edge(x, 4)};
        const float *got = contents<float>(out) + index * 6;
        for (int k = 0; k < 6; k++)
            if (got[k] != want[k] && !wrong[k]++) first[k] = [NSString stringWithFormat:@"at %d, %d it is %g, not %g", x, y, got[k], want[k]];
    }
    static const char *const names[] = {"2D", "2D with an offset", "level 1", "2D, clamp_to_zero", "3D", "a cube's face"};
    for (int k = 0; k < 6; k++) expect(!wrong[k], @"%s: %d of 400 are wrong, %@", names[k], wrong[k], first[k]);
}

CASE("texture.swizzles") {
    id<MTLTexture> image = texture(textureDescriptor(MTLPixelFormatRGBA32Float, 4, 4, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView));
    Color value = {0.1f, 0.2f, 0.3f, 0.4f};
    std::vector<Color> texels(16, value);
    fill(image, texels.data(), 16);
    id<MTLComputePipelineState> reader = kernel(@R"metal(
kernel void run(texture2d<float> image [[texture(0)]], device float4 *out [[buffer(0)]]) { *out = image.read(uint2(2, 3)); }
)metal");
    auto channel = [&](MTLTextureSwizzle swizzle) {
        return swizzle == MTLTextureSwizzleZero ? 0.f : swizzle == MTLTextureSwizzleOne ? 1.f : value[size_t(swizzle - MTLTextureSwizzleRed)];
    };
    auto expectSwizzle = [&](MTLTextureSwizzleChannels swizzle, NSString *what, id<MTLTexture> view) {
        id<MTLBuffer> out = buffer(16);
        dispatch(reader, MTLSizeMake(1, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setTexture:view atIndex:0];
            [encoder setBuffer:out offset:0 atIndex:0];
        });
        Color want = {channel(swizzle.red), channel(swizzle.green), channel(swizzle.blue), channel(swizzle.alpha)};
        expect(*contents<Color>(out) == want, @"%@ (%u, %u, %u, %u): %@, not %@", what, swizzle.red, swizzle.green, swizzle.blue,
               swizzle.alpha, text(*contents<Color>(out)), text(want));
    };
    MTLTextureSwizzleChannels swizzles[] = {
        MTLTextureSwizzleChannelsMake(MTLTextureSwizzleAlpha, MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed),
        MTLTextureSwizzleChannelsMake(MTLTextureSwizzleOne, MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleRed),
        MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleGreen, MTLTextureSwizzleAlpha, MTLTextureSwizzleOne),
    };
    for (MTLTextureSwizzleChannels swizzle : swizzles)
        expectSwizzle(swizzle, @"view", [image newTextureViewWithPixelFormat:MTLPixelFormatRGBA32Float textureType:MTLTextureType2D
                                                                      levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:swizzle]);
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA32Float, 4, 4, MTLTextureUsageShaderRead);
    descriptor.swizzle = swizzles[0];
    id<MTLTexture> own = texture(descriptor);
    fill(own, texels.data(), 16);
    expectSwizzle(swizzles[0], @"descriptor", own);
}

CASE("texture.read-write-access") {
    // Textures a kernel reads and writes, with a fence between its own accesses.
    if (device.readWriteTextureSupport == MTLReadWriteTextureTierNone) refused(@"readWriteTextureSupport is none");
    std::vector<MTLPixelFormat> formats = {MTLPixelFormatR32Uint, MTLPixelFormatR32Float};
    if (device.readWriteTextureSupport == MTLReadWriteTextureTier2)
        formats.insert(formats.end(), {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA32Uint});
    for (MTLPixelFormat pixels : formats) {
        const expect::Format &format = formatOf(pixels);
        id<MTLComputePipelineState> state = kernel([@R"metal(
kernel void run(texture2d<TYPE, access::read_write> image [[texture(0)]], device uint &wrong [[buffer(0)]],
                uint2 at [[thread_position_in_grid]]) {
    TYPE4 old = image.read(at);
    image.write(old + 1, at);
    image.fence();
    TYPE4 seen = image.read(at);
    image.write(TYPE4(seen.x / 2), at);
    if (seen.x != old.x + 1) wrong = 1;
}
)metal" stringByReplacingOccurrencesOfString:@"TYPE" withString:shaderType(format.kind)]);
        id<MTLTexture> image = texture(textureDescriptor(pixels, 32, 32, anyUse));
        render(passTo(image, MTLClearColorMake(0, 0, 0, 0)), ^(id<MTLRenderCommandEncoder>) {});
        id<MTLBuffer> wrong = buffer(4);
        dispatch(state, MTLSizeMake(32, 32, 1), ^(id<MTLComputeCommandEncoder> encoder) {
            [encoder setTexture:image atIndex:0];
            [encoder setBuffer:wrong offset:0 atIndex:0];
        });
        expect(!contents<uint32_t>(wrong)[0], @"%s: a thread does not see its own write after a fence", format.name);
        float want = format.kind == Kind::Uint ? 0 : 0.5f;
        for (Color color : colors(image))
            if (fabsf(color[0] - want) > 0.003f) {
                mismatch(@"%s: %g is left, not %g", format.name, color[0], want);
                break;
            }
    }
}

CASE("texture.compare-and-exchange") {
    constexpr uint32_t threads = 4096, width = 7;
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatR32Uint, width, 1, MTLTextureUsageShaderRead | MTLTextureUsageShaderAtomic);
    id<MTLTexture> sums = texture(descriptor);
    std::vector<uint32_t> wanted(width, 1000);
    fill(sums, wanted.data(), 4);
    id<MTLBuffer> gaveUp = buffer(4);
    dispatch(kernel(@R"metal(
kernel void run(texture2d<uint, access::read_write> sums [[texture(0)]], device atomic_uint &gaveUp [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    uint2 place = uint2(at % 7, 0);
    uint4 old = 0;
    uint tries = 0;
    while (!sums.atomic_compare_exchange_weak(place, &old, uint4(old.x + at, 0, 0, 0)) && ++tries < 100000) {}
    if (tries == 100000) atomic_fetch_add_explicit(&gaveUp, 1, memory_order_relaxed);
}
)metal"), MTLSizeMake(threads, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:sums atIndex:0];
        [encoder setBuffer:gaveUp offset:0 atIndex:0];
    });
    expect(!*contents<uint32_t>(gaveUp), @"%u threads never exchanged", *contents<uint32_t>(gaveUp));
    for (uint32_t at = 0; at < threads; at++) wanted[at % width] += at;
    const std::vector<uint32_t> got = read<uint32_t>(sums);
    for (uint32_t i = 0; i < width; i++) expect(got[i] == wanted[i], @"sum %u is %u, not %u", i, got[i], wanted[i]);
}

// The texels are those of RG32Uint, which this GPU compresses for everybody else.
CASE("texture.atomics-of-64-bits") {
    constexpr uint32_t width = 200, height = 90, texels = width * height, threads = 4 * texels;
    const auto valueOf = [](uint32_t at) { return uint64_t(at * 2654435761u >> 30) << 32 | at * 2654435761u * 40503u; };
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRG32Uint, width, height, MTLTextureUsageShaderRead | MTLTextureUsageShaderAtomic);
    id<MTLTexture> most = texture(descriptor);
    descriptor.textureType = MTLTextureType2DArray;
    descriptor.arrayLength = 2;
    id<MTLTexture> least = texture(descriptor);
    std::vector<uint64_t> wanted[3];
    for (uint32_t i = 0; i < texels; i++) {
        wanted[0].push_back(valueOf(i + threads));
        for (int layer = 0; layer < 2; layer++) wanted[1 + layer].push_back(i % 3 ? ~0ull : valueOf(i + 2 * threads));
    }
    fill(most, wanted[0].data(), 8);
    for (int layer = 0; layer < 2; layer++) fill(least, wanted[1 + layer].data(), 8, 0, layer);
    id<MTLBuffer> read = buffer(texels * 8);
    id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(texture2d<ulong, access::read_write> most [[texture(0)]], texture2d_array<ulong, access::read_write> least [[texture(1)]],
                uint at [[thread_position_in_grid]]) {
    uint mixed = at * 2654435761u, texel = at * 7 % 18000;
    ulong value = ulong(mixed >> 30) << 32 | mixed * 40503u;
    most.atomic_max(uint2(texel % 200, texel / 200), value);
    least.atomic_min(uint2(texel % 200, texel / 200), at >> 5 & 1, value);
}
)metal"), look = kernel(@R"metal(
kernel void run(texture2d<ulong> most [[texture(0)]], device ulong *out [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    out[at] = most.read(uint2(at % 200, at / 200)).x;
}
)metal");
    compute(^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:most atIndex:0];
        [encoder setTexture:least atIndex:1];
        [encoder setBuffer:read offset:0 atIndex:0];
        [encoder setComputePipelineState:state];
        [encoder dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encoder setComputePipelineState:look];
        [encoder dispatchThreads:MTLSizeMake(texels, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    });
    for (uint32_t at = 0; at < threads; at++) {
        const uint32_t texel = at * 7 % texels;
        uint64_t &least = wanted[1 + (at >> 5 & 1)][texel];
        wanted[0][texel] = std::max(wanted[0][texel], valueOf(at));
        least = std::min(least, valueOf(at));
    }
    auto check = [](NSString *what, const uint64_t *got, const std::vector<uint64_t> &wanted) {
        for (uint32_t i = 0; i < texels; i++)
            if (got[i] != wanted[i]) return mismatch(@"%@: at %u, %u is %#llx, not %#llx", what, i % width, i / width, got[i], wanted[i]);
    };
    check(@"max, read by a shader", contents<uint64_t>(read), wanted[0]);
    check(@"max", ::read<uint64_t>(most).data(), wanted[0]);
    for (int layer = 0; layer < 2; layer++)
        check([NSString stringWithFormat:@"min in layer %d", layer], ::read<uint64_t>(least, 0, layer).data(), wanted[1 + layer]);
}

CASE("texture.of-a-buffer") {
    // A linear texture and a texture buffer show the buffer's own bytes.
    NSUInteger alignment = [device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Uint];
    NSUInteger row = (33 * 4 + alignment - 1) / alignment * alignment, offset = alignment * 3;
    id<MTLBuffer> storage = buffer(offset + row * 9);
    for (NSUInteger i = 0; i < storage.length; i++) contents<uint8_t>(storage)[i] = uint8_t(i * 13 + i / 256);
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA8Uint, 33, 9, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    descriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> linear = [storage newTextureWithDescriptor:descriptor offset:offset bytesPerRow:row];
    require(linear, @"no linear texture");
    expect(linear.buffer == storage && linear.bufferOffset == offset && linear.bufferBytesPerRow == row, @"the texture forgot its buffer");
    std::vector<uint32_t> seen = read<uint32_t>(linear);
    for (size_t i = 0; i < seen.size(); i++) {
        uint32_t want;
        memcpy(&want, contents<char>(storage) + offset + i / 33 * row + i % 33 * 4, 4);
        require(seen[i] == want, @"texel (%zu, %zu) is %#x, not %#x", i % 33, i / 33, seen[i], want);
    }

    NSUInteger texels = 5120;
    id<MTLBuffer> words = buffer(texels * 4 + 256);
    for (uint32_t i = 0; i < words.length / 4; i++) contents<uint32_t>(words)[i] = i;
    MTLTextureDescriptor *list = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:texels
        resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite];
    id<MTLTexture> view = [words newTextureWithDescriptor:list offset:256 bytesPerRow:texels * 4];
    require(view, @"no texture buffer");
    id<MTLComputePipelineState> doubling = kernel(@R"metal(
kernel void run(texture_buffer<uint, access::read_write> words [[texture(0)]], uint at [[thread_position_in_grid]]) {
    words.write(uint4(words.read(at).x * 2 + words.get_width()), at);
}
)metal");
    dispatch(doubling, MTLSizeMake(texels, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) { [encoder setTexture:view atIndex:0]; });
    for (uint32_t i = 0; i < words.length / 4; i++) {
        uint32_t want = i < 64 ? i : i * 2 + 5120;
        require(contents<uint32_t>(words)[i] == want, @"word %u is %u, not %u", i, contents<uint32_t>(words)[i], want);
    }

    // And the same bytes as texels of another format.
    id<MTLTexture> halves = [view newTextureViewWithPixelFormat:MTLPixelFormatRG16Uint];
    id<MTLTexture> floats = [view newTextureViewWithPixelFormat:MTLPixelFormatR32Float textureType:MTLTextureTypeTextureBuffer
                                                         levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
    require(halves && floats, @"no view of a texture buffer");
    expect(halves.parentTexture == view && halves.width == texels && halves.pixelFormat == MTLPixelFormatRG16Uint, @"the view is not what was asked for");
    for (uint32_t i = 0; i < texels; i++) contents<uint32_t>(words)[64 + i] = 0x3f800000 + i * 0x10003;
    id<MTLBuffer> loaded = buffer(texels * 4);
    dispatch(kernel(@R"metal(
kernel void run(texture_buffer<float> floats [[texture(0)]], device float *loaded [[buffer(0)]], uint at [[thread_position_in_grid]]) {
    loaded[at] = floats.read(at).x;
}
)metal"), MTLSizeMake(texels, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:floats atIndex:0];
        [encoder setBuffer:loaded offset:0 atIndex:0];
    });
    dispatch(kernel(@R"metal(
kernel void run(texture_buffer<uint, access::read_write> halves [[texture(0)]], uint at [[thread_position_in_grid]]) {
    halves.write(halves.read(at).yxxx, at);
}
)metal"), MTLSizeMake(texels, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) { [encoder setTexture:halves atIndex:0]; });
    for (uint32_t i = 0; i < texels; i++) {
        const uint32_t word = 0x3f800000 + i * 0x10003, swapped = word << 16 | word >> 16;
        require(contents<uint32_t>(loaded)[i] == word, @"texel %u is read as %#x, not %#x", i, contents<uint32_t>(loaded)[i], word);
        require(contents<uint32_t>(words)[64 + i] == swapped, @"texel %u is %#x, not %#x", i, contents<uint32_t>(words)[64 + i], swapped);
    }
}
