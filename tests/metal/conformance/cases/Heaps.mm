// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../Gpu.h"

namespace {

id<MTLHeap> heap(NSUInteger bytes, MTLHeapType type, MTLHazardTrackingMode tracking = MTLHazardTrackingModeDefault,
                 MTLStorageMode storage = MTLStorageModePrivate) {
    MTLHeapDescriptor *descriptor = [MTLHeapDescriptor new];
    descriptor.size = bytes;
    descriptor.type = type;
    descriptor.storageMode = storage;
    descriptor.hazardTrackingMode = tracking;
    id<MTLHeap> made = [device newHeapWithDescriptor:descriptor];
    require(made, @"no heap of %lu bytes", bytes);
    return made;
}

NSUInteger roundedUp(NSUInteger value, NSUInteger alignment) { return (value + alignment - 1) / alignment * alignment; }

}  // namespace

CASE("heap.placement") {
    // Resources at the places the program picks, next to each other, each keeping what is its own.
    std::vector<MTLTextureDescriptor *> descriptors;
    for (NSUInteger i = 0; i < 6; i++) {
        MTLTextureDescriptor *descriptor = textureDescriptor(MTLPixelFormatRGBA8Uint, 40 + i * 30, 33);
        if (i % 2) descriptor.mipmapLevelCount = 3;
        descriptors.push_back(descriptor);
    }
    NSUInteger end = 0;
    std::vector<NSUInteger> places;
    for (MTLTextureDescriptor *descriptor : descriptors) {
        MTLSizeAndAlign need = [device heapTextureSizeAndAlignWithDescriptor:descriptor];
        require(need.size && need.align, @"heapTextureSizeAndAlign answers %lu and %lu", need.size, need.align);
        places.push_back(roundedUp(end, need.align));
        end = places.back() + need.size;
    }
    MTLSizeAndAlign bytes = [device heapBufferSizeAndAlignWithLength:10000 options:MTLResourceStorageModePrivate];
    NSUInteger bufferPlace = roundedUp(end, bytes.align);
    id<MTLHeap> memory = heap(bufferPlace + bytes.size, MTLHeapTypePlacement);
    std::vector<id<MTLTexture>> images;
    for (size_t i = 0; i < descriptors.size(); i++) {
        images.push_back([memory newTextureWithDescriptor:descriptors[i] offset:places[i]]);
        require(images[i], @"no texture %zu", i);
        expect(images[i].heap == memory && images[i].heapOffset == places[i], @"texture %zu is at %lu, not %lu", i, images[i].heapOffset, places[i]);
    }
    id<MTLBuffer> tail = [memory newBufferWithLength:10000 options:MTLResourceStorageModePrivate offset:bufferPlace];
    require(tail, @"no buffer");
    blit(^(id<MTLBlitCommandEncoder> encoder) { [encoder fillBuffer:tail range:NSMakeRange(0, 10000) value:0x5a]; });
    std::vector<uint32_t> texels(200 * 33);
    for (size_t i = 0; i < images.size(); i++)
        for (NSUInteger level = 0; level < images[i].mipmapLevelCount; level++) {
            std::fill(texels.begin(), texels.end(), uint32_t(i * 16 + level + 1) * 0x01010101);
            fill(images[i], texels.data(), 4, level);
        }
    for (size_t i = 0; i < images.size(); i++)
        for (NSUInteger level = 0; level < images[i].mipmapLevelCount; level++)
            for (uint32_t texel : read<uint32_t>(images[i], level)) {
                uint32_t want = uint32_t(i * 16 + level + 1) * 0x01010101;
                require(texel == want, @"texture %zu, level %lu holds %#x, not %#x", i, level, texel, want);
            }
    id<MTLBuffer> out = buffer(10000);
    blit(^(id<MTLBlitCommandEncoder> encoder) { [encoder copyFromBuffer:tail sourceOffset:0 toBuffer:out destinationOffset:0 size:10000]; });
    for (int i = 0; i < 10000; i++) require(contents<uint8_t>(out)[i] == 0x5a, @"byte %d of the buffer is %#x", i, contents<uint8_t>(out)[i]);
}

CASE("heap.aliases-share-memory") {
    // Two buffers at the same place are the same bytes, whichever command wrote them last.
    MTLSizeAndAlign need = [device heapBufferSizeAndAlignWithLength:65536 options:MTLResourceStorageModePrivate];
    id<MTLHeap> memory = heap(need.size, MTLHeapTypePlacement, MTLHazardTrackingModeTracked);
    id<MTLBuffer> one = [memory newBufferWithLength:65536 options:MTLResourceStorageModePrivate offset:0];
    id<MTLBuffer> two = [memory newBufferWithLength:65536 options:MTLResourceStorageModePrivate offset:0];
    require(one && two, @"no second buffer at the same place");
    id<MTLBuffer> out = buffer(65536);
    submit(^(id<MTLCommandBuffer> commands) {
        for (uint8_t value = 1; value <= 9; value++) {
            id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
            [encoder fillBuffer:value % 2 ? one : two range:NSMakeRange(value * 256, 65536 - value * 256) value:value];
            [encoder endEncoding];
        }
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder copyFromBuffer:two sourceOffset:0 toBuffer:out destinationOffset:0 size:65536];
        [encoder endEncoding];
    });
    for (uint32_t i = 256; i < 65536; i += 64) {
        uint32_t want = MIN(i / 256, 9u);
        require(contents<uint8_t>(out)[i] == want, @"byte %u is %u, not %u", i, contents<uint8_t>(out)[i], want);
    }
}

CASE("heap.automatic") {
    id<MTLHeap> memory = heap(4 << 20, MTLHeapTypeAutomatic);
    expect(memory.size >= 4 << 20 && memory.usedSize == 0, @"an empty heap has %lu of %lu bytes used", memory.usedSize, memory.size);
    std::vector<id<MTLBuffer>> held;
    while (id<MTLBuffer> next = [memory newBufferWithLength:300000 options:MTLResourceStorageModePrivate]) {
        held.push_back(next);
        require(held.size() < 100, @"the heap never fills");
        id<MTLBuffer> last = next;
        uint8_t value = uint8_t(held.size());
        blit(^(id<MTLBlitCommandEncoder> encoder) { [encoder fillBuffer:last range:NSMakeRange(0, 300000) value:value]; });
    }
    expect(held.size() >= 12, @"only %zu buffers of 300000 bytes fit in 4 MiB", held.size());
    expect(memory.usedSize >= held.size() * 300000, @"usedSize is %lu", memory.usedSize);
    expect([memory maxAvailableSizeWithAlignment:256] < 300000, @"%lu bytes are said to be free", [memory maxAvailableSizeWithAlignment:256]);
    id<MTLBuffer> out = buffer(300000);
    for (size_t i = 0; i < held.size(); i++) {
        id<MTLBuffer> one = held[i];
        blit(^(id<MTLBlitCommandEncoder> encoder) { [encoder copyFromBuffer:one sourceOffset:0 toBuffer:out destinationOffset:0 size:300000]; });
        const uint8_t *bytes = contents<uint8_t>(out);
        expect(bytes[0] == i + 1 && bytes[299999] == i + 1, @"buffer %zu holds %u and %u", i, bytes[0], bytes[299999]);
    }
    // Memory comes back when a resource goes, or says it may be aliased.
    held.pop_back();
    [held.front() makeAliasable];
    expect(held.front().isAliasable, @"makeAliasable is forgotten");
    for (int i = 0; i < 2; i++) {
        held.push_back([memory newBufferWithLength:300000 options:MTLResourceStorageModePrivate]);
        expect(held.back(), @"freed memory cannot be used again");
    }
}

CASE("heap.of-one-resource") {
    // As large as what goes into it, before anything is rounded up.
    for (NSUInteger bytes : {1, 100, 257, 20000}) {
        id<MTLHeap> memory = heap(bytes, MTLHeapTypeAutomatic);
        expect(memory.size >= bytes, @"a heap of %lu bytes has %lu", bytes, memory.size);
        expect([memory newBufferWithLength:bytes options:MTLResourceStorageModePrivate], @"a buffer of %lu bytes finds no room in its heap", bytes);
        id<MTLHeap> placed = heap(bytes, MTLHeapTypePlacement);
        expect([placed newBufferWithLength:bytes options:MTLResourceStorageModePrivate offset:0], @"a buffer of %lu bytes is not placed in its heap", bytes);
    }
}

CASE("heap.use-and-fences") {
    // Untracked resources reached through addresses: useHeap makes them usable and a fence orders the encoders.
    id<MTLComputePipelineState> state = kernel(@R"metal(
struct Step { device uint *from, *to; };
kernel void run(constant Step &step [[buffer(0)]], uint at [[thread_position_in_grid]]) { step.to[at] = step.from[(at + 1) % 4096] + 1; }
)metal");
    id<MTLHeap> memory = heap(1 << 20, MTLHeapTypeAutomatic, MTLHazardTrackingModeUntracked);
    id<MTLBuffer> a = [memory newBufferWithLength:16384 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> b = [memory newBufferWithLength:16384 options:MTLResourceStorageModePrivate];
    require(a && b, @"no buffers");
    expect(a.hazardTrackingMode == MTLHazardTrackingModeUntracked, @"the buffer's tracking mode is %lu", a.hazardTrackingMode);
    id<MTLBuffer> out = buffer(16384);
    id<MTLFence> fence = [device newFence];
    submit(^(id<MTLCommandBuffer> commands) {
        id<MTLBlitCommandEncoder> clear = [commands blitCommandEncoder];
        [clear fillBuffer:a range:NSMakeRange(0, 16384) value:0];
        [clear updateFence:fence];
        [clear endEncoding];
        for (int i = 0; i < 20; i++) {
            uint64_t step[] = {i % 2 ? b.gpuAddress : a.gpuAddress, i % 2 ? a.gpuAddress : b.gpuAddress};
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder waitForFence:fence];
            [encoder useHeap:memory];
            [encoder setComputePipelineState:state];
            [encoder setBytes:step length:16 atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [encoder updateFence:fence];
            [encoder endEncoding];
        }
        id<MTLBlitCommandEncoder> copy = [commands blitCommandEncoder];
        [copy waitForFence:fence];
        [copy copyFromBuffer:a sourceOffset:0 toBuffer:out destinationOffset:0 size:16384];
        [copy endEncoding];
    });
    for (int i = 0; i < 4096; i++)
        require(contents<uint32_t>(out)[i] == 20, @"word %d is %u after 20 steps", i, contents<uint32_t>(out)[i]);
}

CASE("heap.residency-sets") {
    // Resources named once, for the queue, and used by address without a word to the encoder.
    NSError *error;
    MTLResidencySetDescriptor *descriptor = [MTLResidencySetDescriptor new];
    descriptor.label = @"everything";
    id<MTLResidencySet> set = [device newResidencySetWithDescriptor:descriptor error:&error];
    require(set, @"no residency set: %@", error.localizedDescription);
    id<MTLBuffer> source = buffer(std::vector<uint32_t>(1024, 41)), sink = buffer(4096);
    [set addAllocation:source];
    [set addAllocation:sink];
    [set commit];
    [set requestResidency];
    expect(set.allocationCount == 2 && [set containsAllocation:sink] && set.allAllocations.count == 2, @"the set holds %lu allocations",
           set.allocationCount);
    expect(set.allocatedSize >= 8192, @"the set holds %llu bytes", set.allocatedSize);
    [queue addResidencySet:set];
    id<MTLComputePipelineState> state = kernel(@R"metal(
struct Step { device uint *from, *to; };
kernel void run(constant Step &step [[buffer(0)]], uint at [[thread_position_in_grid]]) { step.to[at] = step.from[at] + 1; }
)metal");
    dispatch(state, MTLSizeMake(1024, 1, 1), ^(id<MTLComputeCommandEncoder> encoder) {
        uint64_t step[] = {source.gpuAddress, sink.gpuAddress};
        [encoder setBytes:step length:16 atIndex:0];
    });
    expect(contents<uint32_t>(sink)[1023] == 42, @"the kernel read %u, not 42", contents<uint32_t>(sink)[1023]);
    [set removeAllocation:source];
    [set commit];
    expect(set.allocationCount == 1 && ![set containsAllocation:source], @"a removed allocation stays");
    [queue removeResidencySet:set];
    [set endResidency];
}
