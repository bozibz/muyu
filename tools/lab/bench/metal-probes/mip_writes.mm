// SPDX-License-Identifier: MIT
// xcrun clang++ -O2 -std=c++17 -fobjc-arc mip_writes.mm -framework Metal -framework Foundation -o mip_writes
// Run ./mip_writes on the target Mac. Four cycles exercise four levels per texture.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstring>

static constexpr unsigned slots[] = {0, 3, 7, 11, 15, 21, 32, 63};

static NSString *source(unsigned count) {
    NSMutableString *s = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\n"];
    for (unsigned f = 0; f < 2; ++f) {
        [s appendFormat:@"kernel void write%u(", f];
        for (unsigned i = 0; i < count; ++i) {
            [s appendFormat:@"texture2d<float, access::write> t%u [[texture(%u)]], ", i, slots[i]];
        }
        [s appendString:@"uint x [[thread_position_in_grid]]) {\n"
                         "uint2 coord = uint2(x % 8, (x / 8) % 8); uint m = (x >> 6) % 4;\n"];
        for (unsigned i = 0; i < count; ++i) {
            const unsigned j = f ? count - i - 1 : i;
            [s appendFormat:@"t%u.write(float4(float(%uu + m) / 255.f, 0.f, 0.f, 1.f), coord, m);\n",
                             j, 32 * (1 + f) + j];
        }
        [s appendString:@"}\n"];
    }
    [s appendString:@"kernel void verify(texture2d<float, access::read> src [[texture(0)]], "
                     "device uint *words [[buffer(0)]], uint x [[thread_position_in_grid]]) {\n"
                     "uint2 coord = uint2(x % 8, (x / 8) % 8); uint m = (x >> 6) % 4;\n"
                     "words[x] = uint(round(src.read(coord, m).x * 255.f)); }\n"];
    return s;
}

static bool check(id<MTLDevice> device, unsigned count) {
    NSError *error = nil;
    auto library = [device newLibraryWithSource:source(count) options:nil error:&error];
    if (!library) {
        std::fprintf(stderr, "Library: %s\n", error.localizedDescription.UTF8String);
        return false;
    }
    id<MTLComputePipelineState> pipelines[3];
    unsigned index = 0;
    for (NSString *name in @[@"write0", @"write1", @"verify"]) {
        auto function = [library newFunctionWithName:name];
        if (!function) return false;
        pipelines[index] = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipelines[index++]) {
            std::fprintf(stderr, "%s: %s\n", name.UTF8String, error.localizedDescription.UTF8String);
            return false;
        }
    }

    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                   width:128 height:128 mipmapped:YES];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    desc.mipmapLevelCount = 4;
    id<MTLTexture> tex[8];
    for (unsigned i = 0; i < count; ++i) {
        tex[i] = [device newTextureWithDescriptor:desc];
        if (!tex[i]) return false;
    }
    auto queue = [device newCommandQueue];
    auto dst = [device newBufferWithLength:count * 1024 options:MTLResourceStorageModeShared];
    if (!queue || !dst) return false;
    const auto groups = MTLSizeMake(4, 1, 1);
    const auto threads = MTLSizeMake(64, 1, 1);
    unsigned total = 0;
    for (unsigned pass = 0; pass < 4; ++pass) @autoreleasepool {
        std::memset(dst.contents, 0xff, dst.length);
        auto cb = [queue commandBuffer];
        auto encoder = [cb computeCommandEncoder];
        if (!encoder) return false;
        for (unsigned j = 0; j < count; ++j) {
            [encoder setTexture:tex[(j + pass) % count] atIndex:slots[j]];
        }
        // On odd passes, change the pipeline and store order without rebinding.
        for (unsigned f = 0; f <= pass % 2; ++f) {
            [encoder setComputePipelineState:pipelines[f]];
            [encoder dispatchThreadgroups:groups threadsPerThreadgroup:threads];
        }
        [encoder endEncoding];

        auto reader = [cb computeCommandEncoder];
        if (!reader) return false;
        [reader setComputePipelineState:pipelines[2]];
        for (unsigned j = 0; j < count; ++j) {
            [reader setTexture:tex[(j + pass) % count] atIndex:0];
            [reader setBuffer:dst offset:j * 1024 atIndex:0];
            [reader dispatchThreadgroups:groups threadsPerThreadgroup:threads];
        }
        [reader endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            std::fprintf(stderr, "Dispatch failed: %s\n", cb.error.localizedDescription.UTF8String);
            return false;
        }
        unsigned wrong = 0;
        const auto *words = static_cast<const uint32_t *>(dst.contents);
        for (unsigned j = 0; j < count; ++j) {
            for (unsigned x = 0; x < 256; ++x) {
                unsigned expected = 32 * (1 + pass % 2) + j + x / 64;
                unsigned got = words[256 * j + x];
                if (got == expected) continue;
                if (wrong++ < 2) {
                    std::printf("texture=%u mip=%u expected=%u got=%u\n", j, x / 64, expected, got);
                }
            }
        }
        std::printf("textures=%u cycle=%u bad=%u/%u\n", count, pass, wrong, count * 256);
        total += wrong;
    }
    return total == 0;
}

int main() {
    @autoreleasepool {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return 2;
        std::printf("device=%s\n", device.name.UTF8String);
        bool ok = true;
        for (unsigned count = 2; count <= 8; count *= 2) {
            if (!check(device, count)) ok = false;
        }
        return ok ? 0 : 1;
    }
}
