// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Recording.h"

#include <memory>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoBuffer;
class SparseTiles;

// What a client asked for, or what a view shows.
struct TextureShape {
    MTLTextureType type;
    MTLPixelFormat pixelFormat;
    NSUInteger width, height, depth, levels, samples, layers;
    NSUInteger tileBytes;                              // of a sparse texture, or zero
    MTLTextureUsage usage;
    bool explicitPixelFormatView;                      // descriptor.usage explicitly included MTLTextureUsagePixelFormatView
    MTLTextureSwizzleChannels swizzle;
    BOOL optimizedContents;
    float minLOD;                                      // of a view, in levels of its texture

    bool isCube() const { return type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray; }
    NSUInteger faces() const { return isCube() ? 6 : 1; }
    NSUInteger slices() const { return layers * faces(); }
    MTLSize sizeOfLevel(NSUInteger level) const;
};
TextureShape shapeOf(MTLTextureDescriptor *);
NSUInteger textureBufferBytes(MTLTextureDescriptor *);  // of the buffer that a texture buffer made without one shows

@interface AdrenoTexture : AdrenoResource <MTLTextureSPI> {
@public
    VkImage _image;                                    // null for a texture buffer
    uint32_t _slot;                                    // in the heap, zero for a texture no shader may use
    std::unique_ptr<shader::TextureCodes> _codes;      // null for a texture that holds colours
    TextureShape _shape;
    VkFormat _format;
    VkFormatFeatureFlags2 _features;
    VkImageAspectFlags _aspects;
    NSUInteger _firstLevel, _firstSlice;               // in the image
    char *_Nullable _rows;                             // the texels, where the CPU has them in rows of _bytesPerRow
    NSUInteger _bytesPerRow;
    bool _hostTransfer;                                // the CPU can reach the texels of _image
    bool _shadersWrite;                                // through slots of their own; else such writes are lost
    bool _copied;                                      // it or its second plane is a copy, see refreshIn: and writeBackIn:
    AdrenoTexture *_Nullable _second;                  // the second plane, of a video frame or of alpha
    std::shared_ptr<SparseTiles> _sparse;              // of _image, null for one with memory of its own
}
- (nullable instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLTextureDescriptor *)descriptor;
- (nullable instancetype)initWithBuffer:(AdrenoBuffer *)buffer
                             descriptor:(MTLTextureDescriptor *)descriptor
                                 offset:(NSUInteger)offset
                            bytesPerRow:(NSUInteger)bytesPerRow;
- (nullable instancetype)initWithSurface:(AdrenoMemory *)surface plane:(NSUInteger)plane descriptor:(MTLTextureDescriptor *)descriptor;

// A texture that gets its place in a heap from bindAtOffset:.
- (nullable instancetype)initInHeapOf:(AdrenoDevice *)device memory:(nullable AdrenoMemory *)memory descriptor:(MTLTextureDescriptor *)descriptor;
- (bool)bindAtOffset:(NSUInteger)offset;
@property (nonatomic, readonly) MTLSizeAndAlign imageSize;
+ (MTLSizeAndAlign)imageSizeOf:(MTLTextureDescriptor *)descriptor device:(AdrenoDevice *)device;

- (std::vector<adreno::Tile>)tilesOf:(const MTLRegion &)region level:(NSUInteger)level slice:(NSUInteger)slice;    // see SparseTiles::within
// Before a pass uses the texture: false when there is no memory for it.
- (bool)findMemory;
- (bool)isMemoryless;                                  // with memory that goes to the next such texture, see takeMemoryless:
- (VkImageView)attachmentViewOfLevel:(NSUInteger)level slice:(NSUInteger)slice layers:(NSUInteger)layers;
- (VkImageSubresourceLayers)layersOfLevel:(NSUInteger)level slice:(NSUInteger)slice count:(NSUInteger)count;
- (AdrenoTexture *)rootTexture __attribute__((objc_direct));

// A texture over rows that the GPU cannot reach where they are is a copy, and so is one to draw an extended range to, see
// adreno::CodedRows. Each encoder that uses it brings it up to date first, and one that writes it writes it back afterwards, in scopes of
// their own.
- (void)refreshIn:(Recording &)recording;
- (void)writeBackIn:(Recording &)recording;
@end

// The copies that an encoder uses, and whether it writes them.
class Copies {
public:
    // Whether TEXTURE is new here. A view has its texture's copy.
    bool add(AdrenoTexture *texture, bool written) {
        for (Use &one : _uses) {
            if (one.texture->_image != texture->_image) continue;
            one.written |= written;
            return false;
        }
        _uses.push_back({texture, written});
        return true;
    }
    void refresh(Recording &recording) const {
        for (const Use &one : _uses) [one.texture refreshIn:recording];
    }
    void writeBack(Recording &recording) const {
        for (const Use &one : _uses)
            if (one.written) [one.texture writeBackIn:recording];
    }
    bool empty() const { return _uses.empty(); }
    void clear() { _uses.clear(); }

private:
    struct Use {
        AdrenoTexture *texture;
        bool written;
    };
    std::vector<Use> _uses;
};

@interface AdrenoTexture (Bytes)
// Moves REGION between the texture and CPU memory with rows of BYTESPERROW.
- (void)copy:(char *)bytes
        bytesPerRow:(NSUInteger)bytesPerRow
      bytesPerImage:(NSUInteger)bytesPerImage
             region:(MTLRegion)region
              level:(NSUInteger)level
              slice:(NSUInteger)slice
          toTexture:(bool)toTexture;
@end

NS_ASSUME_NONNULL_END
