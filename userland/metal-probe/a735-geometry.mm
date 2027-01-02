// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone, opt-in Metal probe. Offscreen only. No driver loading, power
// policy changes, file writes or network access. Emit one JSON report on stdout.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
constexpr unsigned width = 1024, height = 640;

struct Vertex { float pos[3], normal[3]; };
static_assert(sizeof(Vertex) == 24);

struct Geometry {
    id<MTLBuffer> vertices, index16, index32;
    unsigned count;
};

Geometry mesh(id<MTLDevice> device, unsigned steps) {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    const float circle = 6.28318530718f;
    for (unsigned ring = 0; ring < steps; ++ring) {
        const float a = circle * ring / steps, ca = cosf(a), sa = sinf(a);
        for (unsigned section = 0; section < steps; ++section) {
            const float b = circle * section / steps, cb = cosf(b), sb = sinf(b);
            const float radius = 0.59f + 0.19f * cb;
            vertices.push_back({{radius*ca, 0.19f*sb, radius*sa}, {ca*cb, sb, sa*cb}});
            const unsigned i = ring * steps + section;
            const unsigned j = ring * steps + (section + 1) % steps;
            const unsigned k = ((ring + 1) % steps) * steps + section;
            const unsigned l = ((ring + 1) % steps) * steps + (section + 1) % steps;
            indices.insert(indices.end(), {i, k, j, j, k, l});
        }
    }
    if (vertices.size() > 65535) return {};
    const std::vector<uint16_t> narrow(indices.begin(), indices.end());
    auto make = [&](const auto &data) {
        return [device newBufferWithBytes:data.data() length:data.size() * sizeof(data[0]) options:MTLResourceStorageModeShared];
    };
    return {make(vertices), make(narrow), make(indices), unsigned(indices.size())};
}

const char *source = R"msl(
#include <metal_stdlib>
using namespace metal;
struct Vertex { float3 pos [[attribute(0)]]; float3 normal [[attribute(1)]]; };
struct Payload { float4 position [[position]]; float3 normal; };
vertex Payload geometryVS(Vertex v [[stage_in]], constant float2 &u [[buffer(1)]]) {
    float a = u.x, b = 0.7f + 0.35f * cos(a + u.y);
    float2x2 spin(float2(cos(a),sin(a)),float2(-sin(a),cos(a)));
    float2x2 tilt(float2(cos(b),sin(b)),float2(-sin(b),cos(b)));
    float3 p = v.pos, n = v.normal;
    p.xy = spin * p.xy;
    n.xy = spin * n.xy;
    p.yz = tilt * p.yz;
    n.yz = tilt * n.yz;
    float z = 2.8f - p.z;
    return {float4((p.x + 0.16f * u.y) * 2.18f, p.y * 3.12f, 0.55f * z - 0.6f, z), normalize(n)};
}
fragment float4 geometryFS(Payload p [[stage_in]]) {
    float d = 0.18f + 0.75f * abs(dot(normalize(p.normal), float3(0.48f,0.64f,0.60f)));
    return float4(float3(0.13f,0.63f,0.87f) * d, 1);
}
)msl";

struct Case {
    const char *name;
    unsigned grid, layers, segments, bits;
    bool depth;
};
constexpr Case cases[] = {
    {"dense32", 160, 3, 1, 32, true},
    {"dense16", 160, 3, 1, 16, true},
    {"split32", 160, 3, 4, 32, true},
    {"single32", 160, 1, 1, 32, true},
    {"no-depth32", 160, 3, 1, 32, false},
    {"small32", 32, 3, 1, 32, true},
};

using Clock = std::chrono::steady_clock;
double us(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::micro>(end-start).count();
}

[[noreturn]] void fail(NSString *message) {
    fprintf(stderr, "geometry: %s\n", message.UTF8String);
    std::exit(1);
}

void complete(id<MTLCommandBuffer> cb) {
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
        fail(cb.error.localizedDescription ?: @"command buffer failed");
}

struct Renderer {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLTexture> image, depth;
    id<MTLRenderPipelineState> pipeline[2];
    id<MTLDepthStencilState> z;
    id<MTLBuffer> pixels;
    Geometry dense, small;
    std::vector<uint8_t> reference[2];

    explicit Renderer(id<MTLDevice> d) : device(d) {
        queue = [device newCommandQueue];
        auto texture = [&](MTLPixelFormat format) {
            auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
            desc.storageMode = MTLStorageModePrivate;
            desc.usage = MTLTextureUsageRenderTarget;
            return [device newTextureWithDescriptor:desc];
        };
        image = texture(MTLPixelFormatRGBA8Unorm);
        depth = texture(MTLPixelFormatDepth16Unorm);
        pixels = [device newBufferWithLength:width*height*4 options:MTLResourceStorageModeShared];
        dense = mesh(device, 160);
        small = mesh(device, 32);
        if (!queue || !image || !depth || !pixels || !dense.index16 || !dense.index32 || !dense.vertices ||
            !small.index32 || !small.vertices) fail(@"buffer, texture or queue allocation failed");
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:source] options:nil error:&error];
        if (!library) fail(error.localizedDescription ?: @"shader compilation failed");
        auto layout = [MTLVertexDescriptor vertexDescriptor];
        for (unsigned i = 0; i < 2; ++i) {
            layout.attributes[i].format = MTLVertexFormatFloat3;
            layout.attributes[i].bufferIndex = 0;
            layout.attributes[i].offset = i * 12;
        }
        layout.layouts[0].stride = sizeof(Vertex);
        for (unsigned i = 0; i < 2; ++i) {
            auto desc = [MTLRenderPipelineDescriptor new];
            desc.vertexFunction = [library newFunctionWithName:@"geometryVS"];
            desc.fragmentFunction = [library newFunctionWithName:@"geometryFS"];
            desc.vertexDescriptor = layout;
            desc.colorAttachments[0].pixelFormat = image.pixelFormat;
            if (i) desc.depthAttachmentPixelFormat = depth.pixelFormat;
            pipeline[i] = [device newRenderPipelineStateWithDescriptor:desc error:&error];
            if (!pipeline[i]) fail(error.localizedDescription ?: @"pipeline compilation failed");
        }
        auto ds = [MTLDepthStencilDescriptor new];
        ds.depthWriteEnabled = YES;
        ds.depthCompareFunction = MTLCompareFunctionLess;
        z = [device newDepthStencilStateWithDescriptor:ds];
        if (!z) fail(@"depth state unavailable");
    }

    void encode(id<MTLCommandBuffer> cb, const Case &test, unsigned frame) const {
        const Geometry &g = test.grid == 160 ? dense : small;
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto c = pass.colorAttachments[0];
        c.texture = image;
        c.loadAction = MTLLoadActionClear;
        c.clearColor = MTLClearColorMake(0.01, 0.025, 0.05, 1.0);
        c.storeAction = MTLStoreActionStore;
        if (test.depth) {
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.depthAttachment.clearDepth = 1.0;
        }
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (!enc) fail(@"render encoder unavailable");
        [enc setRenderPipelineState:pipeline[test.depth]];
        if (test.depth) [enc setDepthStencilState:z];
        [enc setVertexBuffer:g.vertices offset:0 atIndex:0];
        const unsigned part = g.count / test.segments;
        const bool wide = test.bits == 32;
        for (unsigned layer = 0; layer < test.layers; ++layer) {
            const float parameters[] = {0.071f * frame + 0.69f * layer, float(layer) - 1.0f};
            [enc setVertexBytes:parameters length:sizeof(parameters) atIndex:1];
            for (unsigned k = 0; k < test.segments; ++k) {
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                indexCount:part
                                 indexType:wide ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                               indexBuffer:wide ? g.index32 : g.index16
                         indexBufferOffset:k * part * (test.bits / 8u)];
            }
        }
        [enc endEncoding];
    }

    NSString *verify(const Case &test, unsigned frame) {
        auto cb = [queue commandBuffer];
        encode(cb, test, frame);
        auto blit = [cb blitCommandEncoder];
        if (!blit) fail(@"readback encoder unavailable");
        [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                    sourceSize:MTLSizeMake(width,height,1) toBuffer:pixels destinationOffset:0
         destinationBytesPerRow:width*4 destinationBytesPerImage:width*height*4];
        [blit endEncoding];
        [cb commit];
        complete(cb);
        const auto *data = static_cast<const uint8_t *>(pixels.contents);
        if (!data) fail(@"readback unavailable");
        if (test.grid == 160 && test.layers == 3 && test.depth) {
            auto &pixelsAtAngle = reference[frame == 7 ? 0 : 1];
            if (pixelsAtAngle.empty()) pixelsAtAngle.assign(data, data + width*height*4);
            else if (std::memcmp(pixelsAtAngle.data(), data, pixelsAtAngle.size()))
                fail(@"index width or segmentation changed pixels");
        }
        uint64_t checksum = 14695981039346656037ull;
        unsigned changed = 0;
        for (unsigned i = 0; i < width*height; ++i) {
            if (data[4*i+3] != 255) fail(@"bad alpha");
            changed += data[4*i+2] > 24;
            for (unsigned j = 0; j < 4; ++j) checksum = (checksum ^ data[i*4+j]) * 1099511628211ull;
        }
        if (changed < width*height/50 || changed > width*height*9/10) fail(@"empty or corrupt frame");
        return [NSString stringWithFormat:@"%016llx", static_cast<unsigned long long>(checksum)];
    }

    NSDictionary *run(const Case &test, unsigned warmup, unsigned frames) {
        NSMutableArray *timings = [NSMutableArray array];
        NSString *before = verify(test, 7);
        for (unsigned i = 0; i < warmup+frames; ++i) @autoreleasepool {
            const auto begin = Clock::now();
            auto cb = [queue commandBuffer];
            encode(cb, test, i);
            [cb commit];
            const auto queued = Clock::now();
            complete(cb);
            const auto end = Clock::now();
            if (i < warmup) continue;
            double gpu = 0;
            if ([cb respondsToSelector:@selector(GPUStartTime)] && [cb respondsToSelector:@selector(GPUEndTime)] &&
                cb.GPUStartTime > 0 && cb.GPUEndTime > cb.GPUStartTime) gpu = (cb.GPUEndTime - cb.GPUStartTime) * 1e6;
            [timings addObject:@[@(us(begin,queued)), @(us(queued,end)), @(us(begin,end)),
                                 gpu > 0 && std::isfinite(gpu) ? @(gpu) : [NSNull null]]];
        }
        NSString *after = verify(test, 7);
        if (![after isEqualToString:before]) fail(@"frame changed across warm-up");
        NSString *rotated = verify(test, 21);
        if ([after isEqualToString:rotated]) fail(@"no motion");
        return @{@"name":@(test.name), @"bits":@(test.bits), @"grid":@(test.grid),
                 @"triangles":@(test.grid*test.grid*2*test.layers), @"depth":@(test.depth),
                 @"draws":@(test.segments*test.layers), @"checksums":@[after,rotated], @"samples_us":timings};
    }
};
}  // namespace

extern "C" int muyu_geometry_probe(int argc, char **argv) {
    @autoreleasepool {
        const bool smoke = argc == 2 && !strcmp(argv[1], "--smoke");
        if (!smoke && !(argc == 2 && !strcmp(argv[1], "--run"))) {
            fprintf(stderr, "usage: a735-geometry --smoke|--run\n");
            return 2;
        }
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) fail(@"no default Metal device");
        NSBundle *driver = [NSBundle bundleForClass:[device class]];
        id version = [driver objectForInfoDictionaryKey:@"MuyuGeometryPolicy"];
        Renderer render(device);
        const unsigned warm = smoke ? 2 : 24, frames = smoke ? 3 : 96;
        NSMutableArray *results = [NSMutableArray array];
        for (const auto &test : cases) {
            NSDictionary *one = render.run(test, warm, frames);
            [results addObject:one];
        }
        const char *mode = std::getenv("TURNIP_METAL_GEOMETRY");
        NSDictionary *report = @{@"version":@1, @"smoke":@(smoke), @"device":device.name,
            @"driver_class":NSStringFromClass([device class]), @"mode":@(mode ? mode : "auto"),
            @"bundle":driver.bundleIdentifier ?: @"unknown", @"geometry_policy":version ?: @0,
            @"os":[NSProcessInfo processInfo].operatingSystemVersionString,
            @"width":@(width), @"height":@(height), @"warmup":@(warm), @"frames":@(frames),
            @"columns":@[@"encode_commit", @"wait", @"wall", @"gpu"], @"results":results};
        NSData *json = [NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingSortedKeys error:nil];
        if (!json || fwrite(json.bytes, 1, json.length, stdout) != json.length) fail(@"JSON output failed");
        putchar('\n');
    }
    return 0;
}

#ifdef MUYU_GEOMETRY_STANDALONE
int main(int argc, char **argv) { return muyu_geometry_probe(argc, argv); }
#endif
