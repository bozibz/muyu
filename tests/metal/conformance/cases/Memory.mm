// SPDX-License-Identifier: BSD-2-Clause-Patent
// Memory the program owns, memory it lets go, and whether all of it comes back.
#import "../Gpu.h"
#import <IOSurface/IOSurface.h>
#include <mach/mach.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {

const size_t page = size_t(getpagesize());

// Fresh pages at an address, holding one byte, in place of whatever was there.
void mapPages(char *at, size_t pages, uint8_t value) {
    void *mapped = mmap(at, pages * page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
    require(mapped == at, @"mmap: %s", strerror(errno));
    memset(mapped, value, pages * page);
}

char *reserve(size_t pages) {
    void *mapped = mmap(nullptr, pages * page, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    require(mapped != MAP_FAILED, @"mmap: %s", strerror(errno));
    return static_cast<char *>(mapped);
}

id<MTLBuffer> bufferOn(char *pages, size_t count, void (^deallocator)(void *, NSUInteger) = nil) {
    id<MTLBuffer> made = [device newBufferWithBytesNoCopy:pages length:count * page options:MTLResourceStorageModeShared deallocator:deallocator];
    require(made, @"no buffer on %zu pages", count);
    expect(made.contents == pages, @"the buffer's contents are elsewhere");
    return made;
}

// The bytes of a buffer as a shader sees them, read the way a layer is: through a texture of its rows.
std::vector<uint8_t> seenByShader(id<MTLBuffer> source) {
    static id<MTLComputePipelineState> reader = kernel(@R"metal(
kernel void run(texture2d<float> image [[texture(0)]], device uint *out [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {
    out[at.y * image.get_width() + at.x] = pack_float_to_unorm4x8(image.read(at).bgra);
}
)metal");
    const NSUInteger row = 1024;
    MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatBGRA8Unorm, row / 4, source.length / row, MTLTextureUsageShaderRead);
    descriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> image = [source newTextureWithDescriptor:descriptor offset:0 bytesPerRow:row];
    require(image, @"no texture of the buffer");
    id<MTLBuffer> out = buffer(source.length);
    dispatch(reader, MTLSizeMake(image.width, image.height, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        [encoder setTexture:image atIndex:0];
        [encoder setBuffer:out offset:0 atIndex:0];
    });
    return {contents<uint8_t>(out), contents<uint8_t>(out) + out.length};
}

std::vector<uint8_t> copiedByGpu(id<MTLBuffer> source) {
    id<MTLBuffer> out = buffer(source.length);
    blit(^(id<MTLBlitCommandEncoder> encoder) {
        [encoder copyFromBuffer:source sourceOffset:0 toBuffer:out destinationOffset:0 size:source.length];
    });
    return {contents<uint8_t>(out), contents<uint8_t>(out) + source.length};
}

bool allAre(const std::vector<uint8_t> &bytes, uint8_t value) {
    return std::all_of(bytes.begin(), bytes.end(), [=](uint8_t byte) { return byte == value; });
}

uint64_t footprint() {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count);
    return info.phys_footprint;
}

}  // namespace

CASE("memory.new-pages-at-an-old-address") {
    // A buffer without a copy is the pages that are there when it is made. The first one stays in use while other pages take its
    // address, and the second must show those, whatever part of the first it covers.
    struct {
        const char *name;
        size_t firstAt, firstPages, secondAt, secondPages;
    } layouts[] = {{"as long", 0, 8, 0, 8}, {"shorter", 0, 8, 0, 4}, {"shorter, at the end", 0, 8, 5, 3}, {"longer", 0, 4, 0, 8},
                   {"sliding", 0, 8, 3, 8}, {"sliding back", 3, 8, 0, 8}};
    for (auto &layout : layouts)
        for (int round = 0; round < 20; round++) {
            char *base = reserve(12), *firstPlace = base + layout.firstAt * page, *secondPlace = base + layout.secondAt * page;
            uint8_t old = uint8_t(round * 2 + 1), fresh = uint8_t(round * 2 + 2);
            mapPages(firstPlace, layout.firstPages, old);
            id<MTLBuffer> first = bufferOn(firstPlace, layout.firstPages);
            require(allAre(seenByShader(first), old), @"%s: the first buffer is wrong", layout.name);
            mapPages(secondPlace, layout.secondPages, fresh);
            id<MTLBuffer> second = bufferOn(secondPlace, layout.secondPages);
            std::vector<uint8_t> image = seenByShader(second), copy = copiedByGpu(second);
            require(allAre(image, fresh) && allAre(copy, fresh),
                    @"%s, round %d: byte 0 is %u in a texture and %u in a copy, not %u (%u was there before)", layout.name, round, image[0], copy[0],
                    fresh, old);
            require(allAre(copiedByGpu(first), old), @"%s, round %d: the first buffer lost its pages", layout.name, round);
            munmap(base, 12 * page);
        }
}

CASE("memory.anywhere-in-a-page") {
    // The documentation asks for whole pages, but MPSGraph passes its constants wherever they are, some in files it may only read.
    char *base = reserve(3);
    mapPages(base, 3, 0);
    for (size_t i = 0; i < 3 * page; i++) base[i] = char(i * 7 + i / page);
    for (bool writable : {true, false}) {
        if (!writable) mprotect(base, 3 * page, PROT_READ);
        for (NSRange range : {NSMakeRange(8, 16), NSMakeRange(page - 24, 1024), NSMakeRange(page, 40), NSMakeRange(100, 2 * page)}) {
            const size_t first = range.location, length = range.length;
            NSString *where = [NSString stringWithFormat:@"%zu bytes at %zu, %s", length, first, writable ? "writable" : "read only"];
            __block bool right = false;
            char *bytes = base + first;
            @autoreleasepool {
                id<MTLBuffer> made = [device newBufferWithBytesNoCopy:bytes length:length options:0 deallocator:^(void *pointer, NSUInteger given) {
                    right = pointer == bytes && given == length;
                }];
                require(made && made.contents == bytes && made.length == length, @"%@: no such buffer", where);
                std::vector<uint8_t> seen = copiedByGpu(made);
                expect(!memcmp(seen.data(), bytes, length), @"%@: the GPU sees something else", where);
                if (writable) {
                    const char before = bytes[-1], after = bytes[length];
                    blit(^(id<MTLBlitCommandEncoder> encoder) { [encoder fillBuffer:made range:NSMakeRange(0, length) value:0x77]; });
                    expect(bytes[0] == 0x77 && bytes[length - 1] == 0x77 && bytes[-1] == before && bytes[length] == after,
                           @"%@: the GPU writes elsewhere", where);
                }
            }
            submit(^(id<MTLCommandBuffer>) {});
            expect(right, @"%@: the deallocator got something else", where);
        }
    }
    munmap(base, 3 * page);
}

CASE("memory.pages-outlive-their-mapping") {
    char *base = reserve(8);
    mapPages(base, 8, 0x3c);
    id<MTLBuffer> kept = bufferOn(base, 8);
    munmap(base, 8 * page);
    blit(^(id<MTLBlitCommandEncoder> encoder) { [encoder fillBuffer:kept range:NSMakeRange(0, page) value:0x77]; });
    std::vector<uint8_t> bytes = copiedByGpu(kept);
    expect(bytes[0] == 0x77 && bytes[page] == 0x3c && bytes[8 * page - 1] == 0x3c, @"after the pages are unmapped the GPU sees %#x %#x %#x", bytes[0],
           bytes[page], bytes[8 * page - 1]);
}

CASE("memory.deallocator") {
    // Called once, with what was given, when neither the program nor the GPU has a use for the memory.
    char *base = reserve(4);
    mapPages(base, 4, 5);
    __block int calls = 0, callsBeforeTheEnd = -1;
    __block bool right = false;
    dispatch_semaphore_t called = dispatch_semaphore_create(0);
    id<MTLBuffer> out = buffer(4 * page);
    id<MTLSharedEvent> gate = [device newSharedEvent];
    @autoreleasepool {
        id<MTLBuffer> mine = bufferOn(base, 4, ^(void *pointer, NSUInteger length) {
            calls++;
            right = pointer == base && length == 4 * page;
            memset(pointer, 0xff, length);                 // which the GPU must not see
            dispatch_semaphore_signal(called);
        });
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        [commands encodeWaitForEvent:gate value:1];
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder copyFromBuffer:mine sourceOffset:0 toBuffer:out destinationOffset:0 size:4 * page];
        [encoder endEncoding];
        [commands commit];
    }
    usleep(50000);
    callsBeforeTheEnd = calls;
    gate.signaledValue = 1;
    require(!dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), @"the deallocator is never called");
    submit(^(id<MTLCommandBuffer>) {});
    expect(callsBeforeTheEnd == 0, @"it is called while the GPU still has to read the memory");
    expect(calls == 1 && right, @"it is called %d times, with the %s memory", calls, right ? "right" : "wrong");
    expect(contents<uint8_t>(out)[0] == 5 && contents<uint8_t>(out)[4 * page - 1] == 5, @"the GPU read %u", contents<uint8_t>(out)[0]);
}

CASE("memory.cpu-and-gpu-take-turns") {
    // The same memory written by one and read by the other, over and over, for a buffer of Metal's and one of the program's.
    char *base = reserve(4);
    mapPages(base, 4, 0);
    for (id<MTLBuffer> shared in @[buffer(4 * page), bufferOn(base, 4)]) {
        id<MTLComputePipelineState> state = kernel(@R"metal(
kernel void run(device uint *words [[buffer(0)]], uint at [[thread_position_in_grid]]) { words[at] = words[at] * 5 + 1; }
)metal");
        uint32_t count = uint32_t(4 * page / 4);
        for (uint32_t round = 0; round < 300; round++) {
            uint32_t *words = contents<uint32_t>(shared);
            for (uint32_t i = 0; i < count; i++) words[i] = i ^ round * 77;
            dispatch(state, MTLSizeMake(count, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) { [encoder setBuffer:shared offset:0 atIndex:0]; });
            for (uint32_t i = 0; i < count; i++)
                require(words[i] == (i ^ round * 77) * 5 + 1, @"round %u, word %u is %u, not %u", round, i, words[i], (i ^ round * 77) * 5 + 1);
        }
    }
}

CASE("memory.purgeable") {
    // Volatile memory keeps its contents or says it is empty; emptied memory can be used again.
    std::vector<uint32_t> texels(256 * 256, 0x12345678);
    id<MTLTexture> image = target(256, 256, MTLPixelFormatRGBA8Unorm);
    id<MTLBuffer> bytes = buffer(1 << 20);
    for (id<MTLResource> tested in @[image, bytes]) {
        bool isImage = tested == image;
        const char *name = isImage ? "texture" : "buffer";
        auto write = [&] {
            if (isImage) fill(image, texels.data(), 4);
            else blit(^(id<MTLBlitCommandEncoder> encoder) { [encoder fillBuffer:bytes range:NSMakeRange(0, 1 << 20) value:0x78]; });
        };
        auto holds = [&] { return isImage ? read<uint32_t>(image)[65535] == 0x12345678 : copiedByGpu(bytes)[0] == 0x78; };
        write();
        expect([tested setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateNonVolatile, @"a new %s is not nonvolatile", name);
        expect([tested setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile, @"%s: the state before volatile is wrong", name);
        expect([tested setPurgeableState:MTLPurgeableStateKeepCurrent] != MTLPurgeableStateNonVolatile, @"%s: volatile is forgotten", name);
        MTLPurgeableState before = [tested setPurgeableState:MTLPurgeableStateNonVolatile];
        expect(before == MTLPurgeableStateEmpty || (before == MTLPurgeableStateVolatile && holds()),
               @"%s: volatile memory lost its contents and says %lu", name, before);
        [tested setPurgeableState:MTLPurgeableStateEmpty];
        expect([tested setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateEmpty, @"%s: emptied memory does not say so", name);
        write();
        expect(holds(), @"%s: emptied memory does not hold what is written to it later", name);
    }
}

CASE("memory.purging-waits-for-the-gpu") {
    // Memory let go right after the commit is still there for the commands that use it.
    id<MTLBuffer> out = buffer(1 << 20);
    for (int round = 0; round < 50; round++) {
        id<MTLBuffer> scratch = buffer(1 << 20, MTLResourceStorageModePrivate);
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        uint8_t value = uint8_t(round + 1);
        [encoder fillBuffer:scratch range:NSMakeRange(0, 1 << 20) value:value];
        [encoder copyFromBuffer:scratch sourceOffset:0 toBuffer:out destinationOffset:0 size:1 << 20];
        [encoder endEncoding];
        [commands commit];
        [scratch setPurgeableState:MTLPurgeableStateEmpty];
        [commands waitUntilCompleted];
        require(commands.status == MTLCommandBufferStatusCompleted, @"%@", commands.error);
        require(contents<uint8_t>(out)[0] == value && contents<uint8_t>(out)[(1 << 20) - 1] == value, @"round %d: %u, not %u", round,
                contents<uint8_t>(out)[(1 << 20) - 1], value);
    }
}

CASE("memory.everything-comes-back", 120) {
    // Rounds of everything a program makes and drops. After the first few the process and the device must not grow.
    char *base = reserve(64);
    void (^round)(uint32_t) = ^(uint32_t number) {
        @autoreleasepool {
            id<MTLTexture> image = target(512, 512, MTLPixelFormatBGRA8Unorm);
            MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatBGRA8Unorm, 512, 512);
            descriptor.storageMode = MTLStorageModeShared;
            NSDictionary *properties = @{(id)kIOSurfaceWidth: @512, (id)kIOSurfaceHeight: @512, (id)kIOSurfacePixelFormat: @(uint32_t('BGRA')),
                                         (id)kIOSurfaceBytesPerElement: @4};
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
            id<MTLTexture> shared = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
            mapPages(base, 64, uint8_t(number));
            id<MTLBuffer> pages = bufferOn(base, 64), bytes = buffer(1 << 20);
            id<MTLTexture> view = [image newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
            id<MTLSharedEvent> event = [device newSharedEvent];
            submit(^(id<MTLCommandBuffer> commands) {
                [[commands renderCommandEncoderWithDescriptor:passTo(image)] endEncoding];
                [[commands renderCommandEncoderWithDescriptor:passTo(shared)] endEncoding];
                id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
                [encoder copyFromTexture:view toTexture:shared];
                [encoder copyFromBuffer:pages sourceOffset:0 toBuffer:bytes destinationOffset:0 size:64 * page];
                [encoder endEncoding];
                [commands encodeSignalEvent:event value:1];
            });
            CFRelease(surface);
        }
    };
    for (uint32_t i = 0; i < 50; i++) round(i);
    uint64_t before = footprint();
    NSUInteger allocated = device.currentAllocatedSize;
    constexpr uint32_t rounds = 1000;
    for (uint32_t i = 0; i < rounds; i++) round(i);
    int64_t grown = int64_t(footprint() - before), kept = int64_t(device.currentAllocatedSize - allocated);
    // Keeping one image or buffer of each round would be a thousand times a megabyte.
    expect(grown < 16 << 20, @"the process grew by %.1f MiB in %u rounds", double(grown) / (1 << 20), rounds);
    expect(kept < 8 << 20, @"the device says %.1f MiB more are allocated after %u rounds", double(kept) / (1 << 20), rounds);
}

CASE("memory.allocated-size") {
    NSUInteger before = device.currentAllocatedSize;
    @autoreleasepool {
        id<MTLTexture> image = target(2048, 1024, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> bytes = buffer(4 << 20);
        expect(image.allocatedSize >= 8 << 20 && image.allocatedSize < 16 << 20, @"a texture of 8 MiB says %lu bytes", image.allocatedSize);
        expect(bytes.allocatedSize >= 4 << 20 && bytes.allocatedSize < 8 << 20, @"a buffer of 4 MiB says %lu bytes", bytes.allocatedSize);
        NSUInteger with = device.currentAllocatedSize;
        expect(with >= before + (12 << 20), @"the device counts %ld bytes for 12 MiB", long(with - before));
    }
    submit(^(id<MTLCommandBuffer>) {});
    expect(device.currentAllocatedSize < before + (4 << 20), @"%ld bytes are still counted after everything is gone",
           long(device.currentAllocatedSize - before));
}
