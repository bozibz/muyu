// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"

using expect::Format;
using expect::Kind;
using expect::Texel;

namespace {

struct VertexFormat {
    MTLVertexFormat metal;
    Format format;
};
const VertexFormat vertexFormats[] = {
#define VERTEX_FORMAT(name, bytes, kind, ...) {MTLVertexFormat##name, {#name, bytes, Kind::kind, {__VA_ARGS__}}},
#include "../expect/VertexFormats.def"
};

constexpr NSUInteger vertexCount = 32, stride = 24, attributeOffset = 4;

struct Fetch {
    NSString *type;
    MTLPixelFormat output;
};
Fetch fetchFor(Kind kind) {
    if (kind == Kind::Uint) return {@"uint4", MTLPixelFormatRGBA32Uint};
    if (kind == Kind::Sint) return {@"int4", MTLPixelFormatRGBA32Sint};
    return {@"float4", MTLPixelFormatRGBA32Float};
}

// Random bits, or, where those might be no number, values of all sizes.
void randomAttribute(const Format &format, std::mt19937 &random, uint8_t *bytes) {
    if (format.kind != Kind::Float) {
        for (int i = 0; i < format.bytes; i++) bytes[i] = uint8_t(random());
        return;
    }
    Texel value;
    for (double &channel : value) channel = std::ldexp(1 + (random() % 32) / 32., int(random() % 24) - 12);
    if (format.channel[0].bits > 11) value[0] = -value[0];
    encode(format, value, bytes);
}

id<MTLLibrary> fetching(NSString *type) {
    return library([@R"metal(
struct In { TYPE value [[attribute(5)]]; };
struct Out {
    float4 position [[position]];
    float size [[point_size]];
    TYPE value [[flat]];
};
vertex Out v(In in [[stage_in]], uint id [[vertex_id]]) { return {place(float2(id, 0) + 0.5, float2(32, 1)), 1, in.value}; }
fragment TYPE f(Out in [[stage_in]]) { return in.value; }
)metal" stringByReplacingOccurrencesOfString:@"TYPE" withString:type]);
}

MTLRenderPipelineDescriptor *fetchDescriptor(id<MTLLibrary> functions, MTLVertexFormat format, MTLPixelFormat output) {
    MTLRenderPipelineDescriptor *descriptor = renderDescriptor(functions);
    descriptor.colorAttachments[0].pixelFormat = output;
    MTLVertexDescriptor *input = [MTLVertexDescriptor vertexDescriptor];
    input.attributes[5].format = format;
    input.attributes[5].offset = attributeOffset;
    input.attributes[5].bufferIndex = 2;
    input.layouts[2].stride = stride;
    descriptor.vertexDescriptor = input;
    return descriptor;
}

void fetchAll(bool (^chosen)(const Format &format), Fetch (^fetchOf)(Kind kind)) {
    std::mt19937 random(11);
    NSMutableDictionary<NSString *, id<MTLLibrary>> *libraries = [NSMutableDictionary dictionary];
    for (const VertexFormat &tested : vertexFormats) {
        if (!chosen(tested.format)) continue;
        Fetch fetch = fetchOf(tested.format.kind);
        if (!libraries[fetch.type]) libraries[fetch.type] = fetching(fetch.type);
        std::vector<uint8_t> bytes(vertexCount * stride);
        for (NSUInteger i = 0; i < vertexCount; i++) randomAttribute(tested.format, random, &bytes[i * stride + attributeOffset]);
        id<MTLRenderPipelineState> state = pipeline(fetchDescriptor(libraries[fetch.type], tested.metal, fetch.output));
        id<MTLBuffer> vertices = buffer(bytes);
        id<MTLTexture> image = target(vertexCount, 1, fetch.output);
        render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            [encoder setVertexBuffer:vertices offset:0 atIndex:2];
            [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:vertexCount];
        });
        NSData *drawn = bytesOf(image, 16);
        for (NSUInteger i = 0; i < vertexCount; i++) {
            Texel want = decode(tested.format, &bytes[i * stride + attributeOffset]);
            Texel got = decode(formatOf(fetch.output), static_cast<const uint8_t *>(drawn.bytes) + i * 16);
            bool same = true;
            for (size_t c = 0; c < 4; c++) same &= std::fabs(got[c] - want[c]) <= std::fabs(want[c]) * 1e-6;
            if (same) continue;
            mismatch(@"%s: (%g, %g, %g, %g), not (%g, %g, %g, %g)", tested.format.name, got[0], got[1], got[2], got[3], want[0], want[1],
                     want[2], want[3]);
            break;
        }
    }
}

}  // namespace

CASE("vertex.formats", 60) {
    fetchAll(^bool(const Format &format) { return format.kind != Kind::SharedExponent; }, ^Fetch(Kind kind) { return fetchFor(kind); });
}

CASE("vertex.shared-exponent") {
    const Fetch fetch = fetchFor(Kind::SharedExponent);
    NSError *error;
    MTLRenderPipelineDescriptor *descriptor = fetchDescriptor(fetching(fetch.type), MTLVertexFormatFloatRGB9E5, fetch.output);
    if (![device newRenderPipelineStateWithDescriptor:descriptor error:&error]) {
        require(error.localizedDescription.length, @"no pipeline, and no reason");
        refused(@"%@", error.localizedDescription);
    }
    fetchAll(^bool(const Format &format) { return format.kind == Kind::SharedExponent; }, ^Fetch(Kind kind) { return fetchFor(kind); });
}

CASE("vertex.integers-as-floats", 60) {
    // An attribute of floating point gets the number: 200, not 200 / 255 and not the bits of it.
    fetchAll(^bool(const Format &format) {
        return (format.kind == Kind::Uint || format.kind == Kind::Sint) && format.channel[0].bits < 32;
    }, ^Fetch(Kind) { return {@"float4", MTLPixelFormatRGBA32Float}; });
}

namespace {

id<MTLRenderPipelineState> stepping(NSUInteger instanceStride) {
    return pipeline(@R"metal(
struct In {
    float vertexValue [[attribute(0)]];
    float everyInstance [[attribute(1)]];
    float everyThird [[attribute(2)]];
    float always [[attribute(3)]];
};
struct Out {
    float4 position [[position]];
    float size [[point_size]];
    float4 values [[flat]];
};
vertex Out v(In in [[stage_in]], uint vertexID [[vertex_id]], uint instance [[instance_id]], uint baseInstance [[base_instance]]) {
    return {place(float2(vertexID, instance - baseInstance) + 0.5, 16), 1,
            float4(in.vertexValue, in.everyInstance, in.everyThird, in.always)};
}
fragment float4 f(Out in [[stage_in]]) { return in.values; }
)metal", ^(MTLRenderPipelineDescriptor *descriptor) {
        MTLVertexDescriptor *input = [MTLVertexDescriptor vertexDescriptor];
        for (NSUInteger i = 0; i < 4; i++) {
            input.attributes[i].format = MTLVertexFormatFloat;
            input.attributes[i].bufferIndex = 10 + i;
            input.layouts[10 + i].stride = 4;
        }
        input.layouts[11].stepFunction = input.layouts[12].stepFunction = MTLVertexStepFunctionPerInstance;
        input.layouts[11].stride = instanceStride;
        input.layouts[12].stepRate = 3;
        input.layouts[13].stepFunction = MTLVertexStepFunctionConstant;
        input.layouts[13].stepRate = 0;
        descriptor.vertexDescriptor = input;
    });
}

std::vector<float> counting(float from, size_t count) {
    std::vector<float> values(count);
    for (size_t i = 0; i < count; i++) values[i] = from + float(i);
    return values;
}

}  // namespace

CASE("vertex.steps") {
    id<MTLRenderPipelineState> state = stepping(4);
    NSArray<id<MTLBuffer>> *values = @[buffer(counting(100, 64)), buffer(counting(200, 64)), buffer(counting(300, 64)), buffer(counting(400, 64))];
    for (uint32_t baseInstance : {0u, 5u}) {
        id<MTLTexture> image = target(16, 16);
        render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
            [encoder setRenderPipelineState:state];
            for (NSUInteger i = 0; i < 4; i++) [encoder setVertexBuffer:values[i] offset:8 atIndex:10 + i];
            [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16 instanceCount:16 baseInstance:baseInstance];
        });
        expectPixels(image, [NSString stringWithFormat:@"base instance %u", baseInstance], ^Color(int x, int y) {
            return {102.f + float(x), 202.f + float(baseInstance) + float(y), 302.f + float(baseInstance) + float(y / 3), 402};
        });
    }
}

CASE("vertex.stride-given-with-the-buffer") {
    id<MTLRenderPipelineState> state = stepping(MTLBufferLayoutStrideDynamic);
    id<MTLBuffer> values = buffer(counting(0, 256));
    id<MTLTexture> image = target(16, 16);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        for (NSUInteger i : {10, 12, 13}) [encoder setVertexBuffer:values offset:0 atIndex:i];
        [encoder setVertexBuffer:values offset:0 attributeStride:12 atIndex:11];
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8 instanceCount:16];
        [encoder setVertexBufferOffset:4 attributeStride:8 atIndex:11];
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:8 vertexCount:8 instanceCount:16];
    });
    expectPixels(image, @"stride 12 on the left, 8 on the right", ^Color(int x, int y) {
        return {float(x), float(x < 8 ? y * 3 : y * 2 + 1), float(y / 3), 0};
    });
}

CASE("vertex.many-attributes") {
    // 31 attributes from as many buffers as there are, each attribute with a value of its own.
    NSMutableString *source = [NSMutableString stringWithString:@"struct In {\n"];
    for (int i = 0; i < 31; i++) [source appendFormat:@"float a%d [[attribute(%d)]];\n", i, i];
    [source appendString:@"};\nstruct Out { float4 position [[position]]; float size [[point_size]]; float sum [[flat]]; };\n"
                         @"vertex Out v(In in [[stage_in]], uint id [[vertex_id]]) {\nfloat sum = 0;\n"];
    for (int i = 0; i < 31; i++) [source appendFormat:@"sum += in.a%d * %d;\n", i, i + 1];
    [source appendString:@"return {place(float2(id, 0) + 0.5, float2(8, 1)), 1, sum}; }\n"
                         @"fragment float4 f(Out in [[stage_in]]) { return in.sum; }\n"];
    id<MTLRenderPipelineState> state = pipeline(source, ^(MTLRenderPipelineDescriptor *descriptor) {
        MTLVertexDescriptor *input = [MTLVertexDescriptor vertexDescriptor];
        for (NSUInteger i = 0; i < 31; i++) {
            input.attributes[i].format = MTLVertexFormatFloat;
            input.attributes[i].bufferIndex = i;
            input.layouts[i].stride = 4;
        }
        descriptor.vertexDescriptor = input;
    });
    id<MTLBuffer> values = buffer(counting(0, 64));
    id<MTLTexture> image = target(8, 1);
    render(passTo(image), ^(id<MTLRenderCommandEncoder> encoder) {
        [encoder setRenderPipelineState:state];
        for (NSUInteger i = 0; i < 31; i++) [encoder setVertexBuffer:values offset:4 * i atIndex:i];
        [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:8];
    });
    expectPixels(image, @"31 attributes", ^Color(int x, int) {
        float sum = 0;
        for (int i = 0; i < 31; i++) sum += float((x + i) * (i + 1));
        return {sum, sum, sum, sum};
    });
}
