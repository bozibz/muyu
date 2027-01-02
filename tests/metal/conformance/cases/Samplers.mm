// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"
#include "../expect/OutputMerger.h"
#include "../expect/Sampling.h"

static_assert(MTLSamplerAddressModeClampToBorderColor == unsigned(expect::ClampToBorder));

namespace {

// Looks a texture up at each of the points and returns the colours. The lookup is an MSL expression over image, how and point, and
// written, a sampler of the shader's own with these settings.
std::vector<Color> look(NSString *imageType, NSString *lookup, id<MTLTexture> image, id<MTLSamplerState> how, const std::vector<Color> &points,
                        NSString *settings = @"filter::linear, s_address::mirrored_repeat, t_address::clamp_to_zero") {
    id<MTLComputePipelineState> state = kernel([[[@R"metal(
constexpr sampler written(SETTINGS);
kernel void run(IMAGE image [[texture(0)]], sampler how [[sampler(0)]], constant float4 *points [[buffer(0)]],
                device float4 *out [[buffer(1)]], uint at [[thread_position_in_grid]]) {
    float4 point = points[at];
    out[at] = LOOKUP;
}
)metal" stringByReplacingOccurrencesOfString:@"IMAGE" withString:imageType]
        stringByReplacingOccurrencesOfString:@"LOOKUP" withString:lookup] stringByReplacingOccurrencesOfString:@"SETTINGS" withString:settings]);
    id<MTLBuffer> source = buffer(points), out = buffer(points.size() * 16);
    dispatch(state, MTLSizeMake(points.size(), 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:image atIndex:0];
        [encoder setSamplerState:how atIndex:0];
        [encoder setBuffer:source offset:0 atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:1];
    });
    return {contents<Color>(out), contents<Color>(out) + points.size()};
}

id<MTLSamplerState> sampler(void (^configure)(MTLSamplerDescriptor *)) {
    MTLSamplerDescriptor *descriptor = [MTLSamplerDescriptor new];
    configure(descriptor);
    id<MTLSamplerState> made = [device newSamplerStateWithDescriptor:descriptor];
    require(made, @"no sampler state");
    return made;
}

constexpr int side = 8;
Color texelColor(int x, int y) { return {float(x), float(y), float(x * y), 1}; }

// 8x8, RGBA16Float, which every device filters.
id<MTLTexture> grid() {
    id<MTLTexture> image = target(side, side, MTLPixelFormatRGBA16Float);
    const expect::Format &format = formatOf(MTLPixelFormatRGBA16Float);
    std::vector<uint8_t> bytes(side * side * 8);
    for (int i = 0; i < side * side; i++) {
        Color color = texelColor(i % side, i / side);
        encode(format, {color[0], color[1], color[2], color[3]}, &bytes[size_t(i) * 8]);
    }
    fill(image, bytes.data(), 8);
    return image;
}

void compare(NSString *what, const std::vector<Color> &points, const std::vector<Color> &seen, const std::vector<Color> &wanted,
             float tolerance) {
    for (size_t i = 0; i < points.size(); i++)
        if (!near(seen[i], wanted[i], tolerance))
            return mismatch(@"%@ at %@: %@, not %@", what, text(points[i]), text(seen[i]), text(wanted[i]));
}

// Points over three repeats of the image, a sixteenth of a texel or more from where a filter turns to another texel.
std::vector<Color> spread() {
    std::vector<Color> points;
    for (int i = 0; i < 24 * 8; i++) {
        float u = float(i) / 8 - 8 + 0.1875f, v = float(i * 37 % (24 * 8)) / 8 - 8 + 0.1875f;
        points.push_back({u / side, v / side, 0, 0});
    }
    return points;
}

Color borderOf(unsigned mode, MTLSamplerBorderColor border) {
    if (mode == expect::ClampToZero || border == MTLSamplerBorderColorTransparentBlack) return {0, 0, 0, 0};
    float level = border == MTLSamplerBorderColorOpaqueWhite;
    return {level, level, level, 1};
}

Color fetch(int x, int y, Color border) { return x == expect::outside || y == expect::outside ? border : texelColor(x, y); }

Color filtered(expect::Mix across, expect::Mix down, Color border) {
    Color a = fetch(across.first, down.first, border), b = fetch(across.second, down.first, border);
    Color c = fetch(across.first, down.second, border), d = fetch(across.second, down.second, border), result;
    for (size_t i = 0; i < 4; i++) {
        double top = a[i] + (b[i] - a[i]) * across.weight, bottom = c[i] + (d[i] - c[i]) * across.weight;
        result[i] = float(top + (bottom - top) * down.weight);
    }
    return result;
}

}  // namespace

CASE("sampler.address-modes-and-filters") {
    id<MTLTexture> image = grid();
    std::vector<Color> points = spread();
    for (unsigned mode = 0; mode < expect::AddressModes; mode++)
        for (MTLSamplerBorderColor border : {MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack,
                                             MTLSamplerBorderColorOpaqueWhite}) {
            if (mode != expect::ClampToBorder && border != MTLSamplerBorderColorTransparentBlack) continue;
            unsigned other = mode >= expect::ClampToZero ? mode : (mode + 1) % 4;   // another mode for the other axis
            for (bool linear : {false, true}) {
                id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *descriptor) {
                    descriptor.sAddressMode = MTLSamplerAddressMode(mode);
                    descriptor.tAddressMode = MTLSamplerAddressMode(other);
                    descriptor.borderColor = border;
                    descriptor.minFilter = descriptor.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                });
                Color edge = borderOf(mode, border);
                std::vector<Color> wanted;
                for (Color point : points)
                    wanted.push_back(linear ? filtered(expect::linear(mode, point[0], side), expect::linear(other, point[1], side), edge)
                                            : fetch(expect::nearest(mode, point[0], side), expect::nearest(other, point[1], side), edge));
                // A weight has eight bits, and the values reach 49.
                compare([NSString stringWithFormat:@"modes %u and %u, border %lu, %s", mode, other, border, linear ? "linear" : "nearest"], points,
                        look(@"texture2d<float>", @"image.sample(how, point.xy)", image, how, points), wanted, linear ? 0.3f : 0);
            }
        }
}

CASE("sampler.cubic") {
    // The filter after nearest and linear, which the public header does not name: a Catmull-Rom spline. One texel of ones shows its weights.
    constexpr int column = 4, row = 3;
    id<MTLTexture> image = target(side, side, MTLPixelFormatRGBA16Float);
    std::vector<uint8_t> bytes(side * side * 8);
    for (int i = 0; i < side * side; i++)
        encode(formatOf(MTLPixelFormatRGBA16Float), {double(i % side == column), double(i / side == row), 0, 1}, &bytes[size_t(i) * 8]);
    fill(image, bytes.data(), 8);
    id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *descriptor) {
        descriptor.minFilter = descriptor.magFilter = MTLSamplerMinMagFilter(MTLSamplerMinMagFilterLinear + 1);
    });
    const auto weight = [](float distance) {
        const float d = std::fabs(distance);
        return d < 1 ? 1.5f * d * d * d - 2.5f * d * d + 1 : d < 2 ? -0.5f * d * d * d + 2.5f * d * d - 4 * d + 2 : 0;
    };
    std::vector<Color> points, wanted;
    for (int i = 0; i <= 32; i++) {
        const float u = 2 + float(i) / 8, v = 5 - float(i) / 8;    // from the middle of the first texel
        points.push_back({(u + 0.5f) / side, (v + 0.5f) / side, 0, 0});
        wanted.push_back({weight(u - column), weight(v - row), 0, 1});
    }
    compare(@"a spline", points, look(@"texture2d<float>", @"image.sample(how, point.xy)", image, how, points), wanted, 0.02f);
    compare(@"a constexpr spline", points, look(@"texture2d<float>", @"image.sample(written, point.xy)", image, how, points, @"filter::bicubic"),
            wanted, 0.02f);
}

CASE("sampler.unnormalized") {
    id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *descriptor) {
        descriptor.normalizedCoordinates = NO;
        descriptor.sAddressMode = descriptor.tAddressMode = MTLSamplerAddressModeClampToEdge;
        descriptor.minFilter = descriptor.magFilter = MTLSamplerMinMagFilterLinear;
    });
    std::vector<Color> points, wanted;
    for (float u : {-1.f, 0.f, 0.5f, 3.25f, 7.9f, 12.f}) {
        points.push_back({u, 2.75, 0, 0});
        wanted.push_back(filtered(expect::linear(expect::ClampToEdge, u / side, side), expect::linear(expect::ClampToEdge, 2.75 / side, side), {}));
    }
    compare(@"texel coordinates", points, look(@"texture2d<float>", @"image.sample(how, point.xy)", grid(), how, points), wanted, 0.05f);
}

namespace {

// Level n of a 32x32 image is all n.
id<MTLTexture> levelImage() {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatR16Float, 32, 32);
    descriptor.mipmapLevelCount = 6;
    id<MTLTexture> image = texture(descriptor);
    for (NSUInteger level = 0; level < 6; level++) {
        MTLRenderPassDescriptor *pass = passTo(image, MTLClearColorMake(double(level), 0, 0, 0));
        pass.colorAttachments[0].level = level;
        render(pass, ^(id<MTLRenderCommandEncoder>) {});
    }
    return image;
}

}  // namespace

CASE("sampler.levels") {
    id<MTLTexture> image = levelImage();
    std::vector<Color> points;
    for (int i = -8; i <= 56; i++) points.push_back({0.5, 0.5, float(i) / 8 + 0.0625f, 0});
    for (MTLSamplerMipFilter filter : {MTLSamplerMipFilterNotMipmapped, MTLSamplerMipFilterNearest, MTLSamplerMipFilterLinear})
        for (std::pair<float, float> clamp : {std::pair{0.f, 1000.f}, {1.625f, 3.25f}}) {
            id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *descriptor) {
                descriptor.mipFilter = filter;
                descriptor.lodMinClamp = clamp.first;
                descriptor.lodMaxClamp = clamp.second;
            });
            std::vector<Color> wanted;
            for (Color point : points) {
                float level = std::clamp(std::clamp(point[2], clamp.first, clamp.second), 0.f, 5.f);
                if (filter == MTLSamplerMipFilterNotMipmapped) level = 0;
                if (filter == MTLSamplerMipFilterNearest) level = floorf(level + 0.5f);
                wanted.push_back({level, 0, 0, 1});
            }
            compare([NSString stringWithFormat:@"mip filter %lu, clamp %g to %g", filter, clamp.first, clamp.second], points,
                    look(@"texture2d<float>", @"image.sample(how, point.xy, level(point.z))", image, how, points), wanted, 0.01f);
        }
}

CASE("sampler.gradients-and-implicit-levels") {
    id<MTLTexture> image = levelImage();
    id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *descriptor) { descriptor.mipFilter = MTLSamplerMipFilterLinear; });
    std::vector<Color> points, wanted;
    for (float scale : {0.5f, 1.f, 3.f, 6.f, 11.f}) {
        points.push_back({scale / 32, scale / 64, 0, 0});  // the longer of the two steps counts
        wanted.push_back({float(std::clamp(expect::levelOfDetail(scale, 0, 0, scale / 2), 0., 5.)), 0, 0, 1});
    }
    compare(@"gradient2d", points, look(@"texture2d<float>", @"image.sample(how, float2(0.5), gradient2d(float2(point.x, 0), float2(0, point.y)))", image,
                                        how, points), wanted, 0.05f);

    id<MTLRenderPipelineState> state = pipeline(@R"metal(
vertex float4 v(uint id [[vertex_id]]) { return cover(id); }
fragment float4 f(float4 position [[position]], constant float2 &step [[buffer(0)]], texture2d<float> image [[texture(0)]],
                  sampler how [[sampler(0)]]) {
    float2 at = position.xy * step.x / 32;
    return float4(image.sample(how, at).x, image.sample(how, at, bias(step.y)).x, image.sample(how, at, min_lod_clamp(3.5)).x, 1);
}
)metal");
    for (float scale : {1.f, 2.f, 5.f}) {
        id<MTLTexture> drawn = target(16, 16);
        render(passTo(drawn), ^(id<MTLRenderCommandEncoder> encoder) {
            float step[] = {scale, 1.25f};
            [encoder setRenderPipelineState:state];
            [encoder setFragmentBytes:step length:8 atIndex:0];
            [encoder setFragmentTexture:image atIndex:0];
            [encoder setFragmentSamplerState:how atIndex:0];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        });
        float level = log2f(scale);
        expectPixels(drawn, [NSString stringWithFormat:@"%g texels a pixel: level, bias, clamp", scale], ^Color(int, int) {
            return {level, level + 1.25f, fmaxf(level, 3.5f), 1};
        }, 0.05f);
    }
}

CASE("sampler.compare") {
    // depth2d with each comparison: what one texel gives, and what a linear filter mixes of four results.
    const float stored[] = {0.2f, 0.4f, 0.6f, 0.8f};
    id<MTLTexture> image = target(2, 2, MTLPixelFormatDepth32Float);
    fill(image, stored, 4);
    const float references[] = {0.1f, 0.4f, 0.5f, 0.9f};
    for (unsigned function = 0; function < 8; function++)
        for (bool linear : {false, true}) {
            id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *descriptor) {
                descriptor.compareFunction = MTLCompareFunction(function);
                descriptor.minFilter = descriptor.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
            });
            std::vector<Color> points, wanted;
            for (float reference : references)
                for (int texel = 0; texel < 4; texel++) {
                    float x = float(texel % 2), y = float(texel / 2);
                    if (linear && texel) continue;
                    points.push_back({linear ? 0.5f : (x + 0.5f) / 2, linear ? 0.5f : (y + 0.5f) / 2, reference, 0});
                    float passed = 0;
                    if (linear)
                        for (float depth : stored) passed += expect::passes(function, reference, depth) ? 0.25f : 0;
                    else
                        passed = expect::passes(function, reference, stored[texel]);
                    wanted.push_back({passed, passed, passed, passed});
                }
            compare([NSString stringWithFormat:@"function %u, %s", function, linear ? "linear" : "nearest"], points,
                    look(@"depth2d<float>", @"float4(image.sample_compare(how, point.xy, point.z, level(0)))", image, how, points), wanted,
                    0.005f);
        }
}

CASE("sampler.gather") {
    id<MTLTexture> image = grid();
    id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *descriptor) {
        descriptor.minFilter = descriptor.magFilter = MTLSamplerMinMagFilterLinear;
        descriptor.sAddressMode = descriptor.tAddressMode = MTLSamplerAddressModeRepeat;
    });
    std::vector<Color> points = {{3.7f / side, 4.2f / side, 0, 0}, {0.2f / side, 7.9f / side, 0, 0}};
    struct {
        NSString *lookup;
        int channel, dx, dy;
    } lookups[] = {{@"image.gather(how, point.xy)", 0, 0, 0}, {@"image.gather(how, point.xy, int2(0), component::y)", 1, 0, 0},
                   {@"image.gather(how, point.xy, int2(2, -3), component::z)", 2, 2, -3}};
    for (auto &tested : lookups) {
        std::vector<Color> wanted;
        for (Color point : points) {
            int x = int(floorf(point[0] * side - 0.5f)) + tested.dx, y = int(floorf(point[1] * side - 0.5f)) + tested.dy;
            auto at = [&](int i, int j) { return texelColor(expect::modulo(x + i, side), expect::modulo(y + j, side))[size_t(tested.channel)]; };
            wanted.push_back({at(0, 1), at(1, 1), at(1, 0), at(0, 0)});
        }
        compare(tested.lookup, points, look(@"texture2d<float>", tested.lookup, image, how, points), wanted, 0);
    }
}

CASE("sampler.volume-filtering") {
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatR16Float, 4, 4, MTLTextureUsageShaderRead);
    descriptor.textureType = MTLTextureType3D;
    descriptor.depth = 4;
    id<MTLTexture> image = texture(descriptor);
    std::vector<uint16_t> texels(64);
    for (int i = 0; i < 64; i++) texels[size_t(i)] = uint16_t(expect::bitsFromFloat(i % 4 + 10 * (i / 4 % 4) + 100 * (i / 16), 16));
    fill(image, texels.data(), 2);
    id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *descriptor) {
        descriptor.minFilter = descriptor.magFilter = MTLSamplerMinMagFilterLinear;
    });
    std::vector<Color> points, wanted;
    for (int i = 0; i < 20; i++) {
        float x = float(i * 7 % 13) / 4, y = float(i * 5 % 13) / 4, z = float(i * 3 % 13) / 4;
        points.push_back({(x + 0.5f) / 4, (y + 0.5f) / 4, (z + 0.5f) / 4, 0});
        wanted.push_back({x + 10 * y + 100 * z, 0, 0, 1});
    }
    compare(@"trilinear", points, look(@"texture3d<float>", @"image.sample(how, point.xyz)", image, how, points), wanted, 0.7f);
}

CASE("sampler.cube-directions") {
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float size:4 mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> image = texture(descriptor);
    for (NSUInteger face = 0; face < 6; face++) {
        std::vector<Color> texels(16);
        for (size_t i = 0; i < 16; i++) texels[i] = {float(face), float(i % 4), float(i / 4), 1};
        fill(image, texels.data(), 16, 0, face);
    }
    id<MTLSamplerState> how = sampler(^(MTLSamplerDescriptor *) {});
    std::vector<Color> points, wanted;
    for (int i = 0; i < 96; i++) {                         // the middle of each texel of each face
        float s = (float(i % 4) + 0.5f) / 2 - 1, t = (float(i / 4 % 4) + 0.5f) / 2 - 1, major = i / 16 % 2 ? -1 : 1;
        Color direction = i / 32 == 0 ? Color{major, s, t} : i / 32 == 1 ? Color{s, major, t} : Color{s, t, major};
        for (float &value : direction) value *= 3;         // a direction has no length
        points.push_back(direction);
        expect::FacePoint at = expect::facePoint(direction[0], direction[1], direction[2]);
        wanted.push_back({float(at.face), floorf(float(at.s) * 4), floorf(float(at.t) * 4), 1});
    }
    compare(@"direction", points, look(@"texturecube<float>", @"image.sample(how, point.xyz)", image, how, points), wanted, 0);
}

CASE("sampler.written-in-the-shader") {
    // A constexpr sampler does what a state object with the same settings does.
    id<MTLTexture> image = grid();
    std::vector<Color> points = spread(), wanted;
    for (Color point : points)
        wanted.push_back(filtered(expect::linear(expect::MirrorRepeat, point[0], side), expect::linear(expect::ClampToZero, point[1], side), {}));
    compare(@"constexpr", points,
            look(@"texture2d<float>", @"image.sample(written, point.xy)", image, sampler(^(MTLSamplerDescriptor *) {}), points), wanted, 0.3f);
}
