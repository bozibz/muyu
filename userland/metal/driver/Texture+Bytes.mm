// SPDX-License-Identifier: BSD-2-Clause-Patent
// The CPU's access to texels.
#ifdef TURNIP_METAL_TEXTURE_BYTES_HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#import "Buffer.h"
#import "Texture.h"
#include "ZeroInit.h"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <objc/runtime.h>
#include <vector>
#endif

namespace turnip_texture_bytes {

struct HostCopyStrides {
    uint32_t rowTexels;
    uint32_t imageRows;
    bool directSingleCall;
};

// Computes Vulkan memoryRowLength / memoryImageHeight for vkCopyMemoryToImage / vkCopyImageToMemory.
// When bytesPerRow is not block-aligned (multi-row copies) or bytesPerImage is not row-aligned
// (multi-slice 3D copies), directSingleCall is false so the caller issues exact per-row CPU host
// copies without falling back to a blocking GPU submit.
inline HostCopyStrides computeHostCopyStrides(size_t bytesPerRow, size_t bytesPerImage, size_t rowBytes, size_t rows,
                                              size_t depth, uint32_t blockWidth, uint32_t blockHeight,
                                              uint32_t blockBytes) {
    if (rows <= 1 && depth <= 1) return {0, 0, true};
    if (!blockBytes || bytesPerRow < rowBytes || (bytesPerRow % blockBytes) != 0) return {0, 0, false};
    const uint32_t rowTexels = uint32_t((bytesPerRow / blockBytes) * blockWidth);
    if (depth <= 1 || !bytesPerImage) return {rowTexels, 0, true};
    if (bytesPerImage < bytesPerRow * rows || (bytesPerImage % bytesPerRow) != 0) return {0, 0, false};
    const uint32_t imageRows = uint32_t((bytesPerImage / bytesPerRow) * blockHeight);
    return {rowTexels, imageRows, true};
}

}  // namespace turnip_texture_bytes

#ifndef TURNIP_METAL_TEXTURE_BYTES_HOST_TEST

namespace {

constexpr size_t kMaxPooledStagingBuffers = 16;
constexpr size_t kMaxPooledStagingBytes = 64u << 20;
constexpr size_t kMaxInFlightUploads = 16;
constexpr Units kTextureTransferConsumers = bit(UnitFragment) | bit(UnitCompute) | bit(UnitVertex) | bit(UnitTransfer);

bool asyncTexUploadEnabled() {
    static const bool async = [] {
        const char *env = std::getenv("TURNIP_METAL_ASYNC_TEX_UPLOAD");
        return env && env[0] == '1' && env[1] == '\0';
    }();
    return async;
}

static char kStagingRingKey;

struct StagingRing {
    struct InFlight {
        AdrenoBuffer *buffer;
        VkCommandBuffer commands;
        AdrenoMemory *memory;
        uint64_t jobValue;
    };

    std::mutex mutex;
    adreno::Device *gpu = nullptr;
    adreno::Queue *queue = nullptr;
    adreno::Event *event = nullptr;
    uint64_t nextEvent = 0;
    uint64_t lastJob = 0;
    std::deque<InFlight> inFlight;
    std::vector<AdrenoBuffer *> freeBuffers;
    size_t freeBytes = 0;

    explicit StagingRing(adreno::Device *deviceGpu) : gpu(deviceGpu) {
        if (!asyncTexUploadEnabled()) return;
        queue = adreno::makeQueue(gpu);
        if (queue) {
            event = adreno::makeEvent(gpu, 0);
            if (!event) {
                adreno::freeQueue(gpu, queue);
                queue = nullptr;
            } else {
                adreno::setUploadQueue(gpu, queue);
            }
        }
    }

    ~StagingRing() {
        if (!gpu) return;
        std::lock_guard lock(mutex);
        if (queue) adreno::clearPendingUpload(gpu, queue);
        if (queue && lastJob && !adreno::lost(gpu))
            adreno::wait(gpu, queue, lastJob, UINT64_MAX);
        reclaimLocked();
        freeBuffers.clear();
        freeBytes = 0;
        if (event) adreno::freeEvent(gpu, event);
        if (queue) adreno::freeQueue(gpu, queue);
    }

    void reclaimLocked() {
        if (!queue) return;
        const bool lost = adreno::lost(gpu);
        const uint64_t done = lost ? UINT64_MAX : adreno::completed(queue);
        while (!inFlight.empty() && (lost || done >= inFlight.front().jobValue)) {
            InFlight entry = std::move(inFlight.front());
            inFlight.pop_front();
            adreno::recycle(gpu, entry.commands);
            returnBufferLocked(entry.buffer);
        }
    }

    void returnBufferLocked(AdrenoBuffer *buffer) {
        if (!buffer) return;
        const size_t bytes = size_t(buffer->_length);
        if (bytes > kMaxPooledStagingBytes / 2 || freeBuffers.size() >= kMaxPooledStagingBuffers) return;
        while (!freeBuffers.empty() && freeBytes + bytes > kMaxPooledStagingBytes) {
            freeBytes -= size_t(freeBuffers.front()->_length);
            freeBuffers.erase(freeBuffers.begin());
        }
        freeBuffers.push_back(buffer);
        freeBytes += bytes;
    }

    AdrenoBuffer *takeBufferLocked(size_t needed) {
        size_t best = freeBuffers.size();
        for (size_t i = 0; i < freeBuffers.size(); i++) {
            const size_t len = size_t(freeBuffers[i]->_length);
            if (len >= needed && len <= needed * 2 && (best == freeBuffers.size() || len < size_t(freeBuffers[best]->_length)))
                best = i;
        }
        if (best == freeBuffers.size()) return nil;
        AdrenoBuffer *buffer = freeBuffers[best];
        freeBuffers.erase(freeBuffers.begin() + ptrdiff_t(best));
        freeBytes -= size_t(buffer->_length);
        return buffer;
    }
};

}  // namespace

// Owned by AdrenoDevice via associated object so teardown drains and releases queue/event/fence on device dealloc.
@interface AdrenoStagingRingHolder : NSObject {
@public
    std::unique_ptr<StagingRing> _ring;
}
@end

@implementation AdrenoStagingRingHolder
@end

namespace {

StagingRing &stagingRingForDevice(AdrenoDevice *device) {
    static std::mutex assocMutex;
    std::lock_guard lock(assocMutex);
    AdrenoStagingRingHolder *holder = objc_getAssociatedObject(device, &kStagingRingKey);
    if (!holder) {
        holder = [[AdrenoStagingRingHolder alloc] init];
        holder->_ring = std::make_unique<StagingRing>(device->_gpu);
        objc_setAssociatedObject(device, &kStagingRingKey, holder, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return *holder->_ring;
}

}  // namespace

@implementation AdrenoTexture (Bytes)

- (void)copy:(char *)bytes
        bytesPerRow:(NSUInteger)bytesPerRow
      bytesPerImage:(NSUInteger)bytesPerImage
             region:(MTLRegion)region
              level:(NSUInteger)level
              slice:(NSUInteger)slice
          toTexture:(bool)toTexture {
    format::Info info = format::info(_shape.pixelFormat);
    const format::Coded *coded = info.blockBytes ? nullptr : format::coded(_shape.pixelFormat);
    if (coded && coded->second == MTLPixelFormatInvalid) info.blockBytes = coded->texelBytes;
    const NSUInteger rowBytes = (region.size.width + info.blockWidth - 1) / info.blockWidth * info.blockBytes;
    const NSUInteger rows = (region.size.height + info.blockHeight - 1) / info.blockHeight;
    if (!info.blockBytes || (_aspects & (_aspects - 1))) return logRefusal(@"CPU access to a texture without a defined layout");
    if (!bytesPerRow) bytesPerRow = rowBytes;
    if (_rows) {
        for (NSUInteger y = 0; y < rows; y++) {
            char *row = _rows + (region.origin.y / info.blockHeight + y) * _bytesPerRow + region.origin.x / info.blockWidth * info.blockBytes;
            char *line = bytes + y * bytesPerRow;
            memcpy(toTexture ? row : line, toTexture ? line : row, rowBytes);
        }
        return;
    }
    if (!coded) return [self move:bytes as:info bytesPerRow:bytesPerRow bytesPerImage:bytesPerImage region:region level:level slice:slice toTexture:toTexture];

    // The image holds the colours that the codes are for.
    using Color = __fp16[4];
    const NSUInteger colorsPerImage = region.size.width * rows;
    const auto colors = std::make_unique<Color[]>(colorsPerImage * region.size.depth);
    const auto forEach = [&](auto &&convert) {
        for (NSUInteger z = 0; z < region.size.depth; z++)
            for (NSUInteger y = 0; y < rows; y++)
                for (NSUInteger x = 0; x < region.size.width; x++)
                    convert(colors[z * colorsPerImage + y * region.size.width + x], bytes + z * bytesPerImage + y * bytesPerRow + x * info.blockBytes);
    };
    if (toTexture) forEach([&](Color &color, const char *codes) { format::decode(*coded, codes, color); });
    [self move:reinterpret_cast<char *>(colors.get())
                   as:format::info(MTLPixelFormatRGBA16Float)
          bytesPerRow:region.size.width * sizeof(Color)
        bytesPerImage:colorsPerImage * sizeof(Color)
               region:region
                level:level
                slice:slice
            toTexture:toTexture];
    if (!toTexture) forEach([&](const Color &color, char *codes) { format::encode(*coded, color, codes); });
}

// Texels as the image holds them.
- (void)move:(char *)bytes
                 as:(const format::Info &)info
        bytesPerRow:(NSUInteger)bytesPerRow
      bytesPerImage:(NSUInteger)bytesPerImage
             region:(MTLRegion)region
              level:(NSUInteger)level
              slice:(NSUInteger)slice
          toTexture:(bool)toTexture {
    const VkImageSubresourceLayers layers = [self layersOfLevel:level slice:slice count:1];
    const VkOffset3D offset = {int32_t(region.origin.x), int32_t(region.origin.y), int32_t(region.origin.z)};
    const VkExtent3D extent = {uint32_t(region.size.width), uint32_t(region.size.height), uint32_t(region.size.depth)};
    const VkDevice device = _device->_gpu->handle;
    if (_hostTransfer) {
        auto copyHost = [&](char *hostPtr, uint32_t rowTexels, uint32_t imageRows, VkOffset3D partOffset, VkExtent3D partExtent) {
            if (toTexture) {
                const VkMemoryToImageCopy part = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY,
                    .pHostPointer = hostPtr,
                    .memoryRowLength = rowTexels,
                    .memoryImageHeight = imageRows,
                    .imageSubresource = layers,
                    .imageOffset = partOffset,
                    .imageExtent = partExtent,
                };
                const VkCopyMemoryToImageInfo copy = {
                    .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO,
                    .dstImage = _image,
                    .dstImageLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .regionCount = 1,
                    .pRegions = &part,
                };
                vkCopyMemoryToImage(device, &copy);
            } else {
                const VkImageToMemoryCopy part = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY,
                    .pHostPointer = hostPtr,
                    .memoryRowLength = rowTexels,
                    .memoryImageHeight = imageRows,
                    .imageSubresource = layers,
                    .imageOffset = partOffset,
                    .imageExtent = partExtent,
                };
                const VkCopyImageToMemoryInfo copy = {
                    .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO,
                    .srcImage = _image,
                    .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .regionCount = 1,
                    .pRegions = &part,
                };
                vkCopyImageToMemory(device, &copy);
            }
        };
        const NSUInteger rowBytes = (region.size.width + info.blockWidth - 1) / info.blockWidth * info.blockBytes;
        const NSUInteger rows = (region.size.height + info.blockHeight - 1) / info.blockHeight;
        const auto strides = turnip_texture_bytes::computeHostCopyStrides(bytesPerRow, bytesPerImage, rowBytes, rows,
                                                                          region.size.depth, info.blockWidth,
                                                                          info.blockHeight, info.blockBytes);
        if (strides.directSingleCall) {
            copyHost(bytes, strides.rowTexels, strides.imageRows, offset, extent);
        } else {
            for (NSUInteger z = 0; z < region.size.depth; z++) {
                for (NSUInteger y = 0; y < rows; y++) {
                    const uint32_t rowY = uint32_t(region.origin.y + y * info.blockHeight);
                    const uint32_t rowH = uint32_t(std::min<NSUInteger>(info.blockHeight, region.origin.y + region.size.height - rowY));
                    copyHost(bytes + z * bytesPerImage + y * bytesPerRow, 0, 0,
                             {int32_t(region.origin.x), int32_t(rowY), int32_t(region.origin.z + z)},
                             {uint32_t(region.size.width), rowH, 1});
                }
            }
        }
        return;
    }
    // The GPU's own layout: it moves the texels.
    const NSUInteger rowBytes = (region.size.width + info.blockWidth - 1) / info.blockWidth * info.blockBytes;
    const NSUInteger rows = (region.size.height + info.blockHeight - 1) / info.blockHeight, imageBytes = rowBytes * rows;
    const NSUInteger totalBytes = imageBytes * region.size.depth;
    if (!totalBytes) return;
    const VkBufferImageCopy part = {.imageSubresource = layers, .imageOffset = offset, .imageExtent = extent};
    const VkImage image = _image;
    auto forEachRow = [&](AdrenoBuffer *staging, auto &&move) {
        for (NSUInteger z = 0; z < region.size.depth; z++)
            for (NSUInteger y = 0; y < rows; y++)
                move(static_cast<char *>(staging.contents) + z * imageBytes + y * rowBytes, bytes + z * bytesPerImage + y * bytesPerRow);
    };
    auto recordCopy = [&](VkCommandBuffer commands, AdrenoBuffer *staging) {
        if (zeroinit::consumeNeedsZeroInit(_memory->_needsZeroInit)) {
            const uint64_t fillBytes = zeroinit::alignedFillBytes(_memory->_allocation.bytes);
            if (_memory->_allocation.address && fillBytes) {
                adreno::fill(commands, {_memory->_allocation.address, fillBytes}, 0);
                Barrier zeroBarrier;
                zeroBarrier.add(bit(UnitTransfer), bit(UnitTransfer));
                record(commands, zeroBarrier);
            }
        }
        if (toTexture) adreno::copy(commands, staging->_address, image, part);
        else adreno::copy(commands, image, staging->_address, part);
        // Narrow barrier to actual GPU consumers (fragment/compute/vertex/transfer).
        Barrier flush;
        flush.add(bit(UnitTransfer), kTextureTransferConsumers);
        record(commands, flush);
    };

    StagingRing &ring = stagingRingForDevice(_device);
    AdrenoBuffer *staging = nil;
    {
        std::lock_guard lock(ring.mutex);
        ring.reclaimLocked();
        staging = ring.takeBufferLocked(totalBytes);
    }
    if (!staging) {
        staging = [[AdrenoBuffer alloc] initWithDevice:_device length:totalBytes options:MTLResourceStorageModeShared];
        if (!staging) return;
    }
    if (toTexture) forEachRow(staging, [&](char *texel, const char *line) { memcpy(texel, line, rowBytes); });

    // Default path: synchronous GPU copy on the device queue using the pooled staging buffer.
    // Avoids cross-queue pinUnfinished/uploadFence dependency cycles with MTLSharedEvent workloads.
    if (!ring.queue || !ring.event) {
        const bool ok = [_device run:[&](VkCommandBuffer commands) { recordCopy(commands, staging); } on:_memory];
        if (!toTexture && ok) forEachRow(staging, [&](const char *texel, char *line) { memcpy(line, texel, rowBytes); });
        {
            std::lock_guard lock(ring.mutex);
            ring.returnBufferLocked(staging);
        }
        return;
    }

    VkCommandBuffer commands = adreno::begin(_device->_gpu, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nullptr);
    if (!commands) {
        std::lock_guard lock(ring.mutex);
        ring.returnBufferLocked(staging);
        return;
    }
    recordCopy(commands, staging);
    if (vkEndCommandBuffer(commands) != VK_SUCCESS) {
        adreno::recycle(_device->_gpu, commands);
        std::lock_guard lock(ring.mutex);
        ring.returnBufferLocked(staging);
        return;
    }

    const adreno::SurfaceUse surface = {_memory->_allocation.memory, toTexture};
    const std::span<const adreno::SurfaceUse> surfaces(&surface, _memory->_surface ? 1u : 0u);
    if (toTexture) {
        std::lock_guard lock(ring.mutex);
        ring.reclaimLocked();
        while (ring.inFlight.size() >= kMaxInFlightUploads) {
            adreno::wait(_device->_gpu, ring.queue, ring.inFlight.front().jobValue, UINT64_MAX);
            ring.reclaimLocked();
        }
        const uint64_t seq = ring.nextEvent + 1;
        const adreno::EventPoint sig = {ring.event, seq};
        const uint64_t value = adreno::submit(_device->_gpu, ring.queue, {&commands, 1}, surfaces, {}, {&sig, 1});
        if (!value) {
            // Do not immediately recycle staging into freeBuffers in case a partial submit started.
            adreno::recycle(_device->_gpu, commands);
            return;
        }
        ring.nextEvent = seq;
        ring.lastJob = value;
        adreno::setPendingUpload(_device->_gpu, ring.queue, sig);
        ring.inFlight.push_back({staging, commands, _memory, value});
        return;
    }

    // getBytes: (CPU readback) stays synchronous while reusing the staging pool and draining prior async uploads.
    bool ok = false;
    {
        std::lock_guard lock(ring.mutex);
        ring.reclaimLocked();
        if (ring.lastJob && adreno::completed(ring.queue) < ring.lastJob)
            adreno::wait(_device->_gpu, ring.queue, ring.lastJob, UINT64_MAX);
        const uint64_t value = adreno::submit(_device->_gpu, ring.queue, {&commands, 1}, surfaces, {}, {});
        if (value) {
            ring.lastJob = value;
            ok = adreno::wait(_device->_gpu, ring.queue, value, UINT64_MAX) && adreno::newestFault(ring.queue) != value;
        }
        adreno::recycle(_device->_gpu, commands);
        ring.reclaimLocked();
    }
    if (ok) forEachRow(staging, [&](const char *texel, char *line) { memcpy(line, texel, rowBytes); });
    {
        std::lock_guard lock(ring.mutex);
        ring.returnBufferLocked(staging);
    }
}

@end
#endif
