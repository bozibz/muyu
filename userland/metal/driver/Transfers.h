// SPDX-License-Identifier: BSD-2-Clause-Patent
// The copies of one encoder: Metal 3's of a blit encoder, Metal 4's of a compute encoder.
#pragma once
#import "Buffer.h"
#import "Texture.h"

#include <span>

NS_ASSUME_NONNULL_BEGIN

@class AdrenoCounterSampleBuffer, AdrenoIndirectCommands;

class Transfers {
public:
    // COPIES are the encoder's, which writes them back when it ends. A serial encoder's commands wait for each other where they have to.
    Transfers(Recording &recording, Copies &copies, bool serial) : _recording(recording), _copies(copies), _serial(serial) {}

    // A place in a texture, and the bytes of a buffer whose rows show a part of it.
    struct Place {
        AdrenoTexture *texture;
        NSUInteger slice, level;
        MTLOrigin origin;
    };
    struct Rows {
        AdrenoBuffer *buffer;
        NSUInteger offset, bytesPerRow, bytesPerImage;
    };

    void copy(AdrenoBuffer *source, NSUInteger sourceOffset, AdrenoBuffer *destination, NSUInteger destinationOffset, NSUInteger bytes);
    void copy(AdrenoBuffer *source, AdrenoBuffer *destination, std::span<const VkBufferCopy> regions);
    void fill(AdrenoBuffer *buffer, NSRange range, uint32_t pattern);
    void generateMipmaps(AdrenoTexture *texture);
    // False for what cannot be copied.
    bool copy(const Rows &source, const Place &destination, MTLSize size, MTLBlitOption options);
    bool copy(const Place &source, const Rows &destination, MTLSize size, MTLBlitOption options);
    bool copy(const Place &source, const Place &destination, MTLSize size);
    bool copy(const Place &source, const Place &destination, NSUInteger slices, NSUInteger levels);
    bool copy(AdrenoTexture *source, AdrenoTexture *destination);           // as many levels as they have in common
    bool reset(AdrenoIndirectCommands *commands, NSRange range);
    bool copy(AdrenoIndirectCommands *source, NSRange range, AdrenoIndirectCommands *destination, NSUInteger index);
    bool resolve(AdrenoCounterSampleBuffer *samples, NSRange range, AdrenoBuffer *destination, NSUInteger offset);

private:
    void refresh(AdrenoResource *_Nullable resource, bool written);
    void order(AdrenoResource *_Nullable source, AdrenoResource *destination);
    void copy(AdrenoTexture *source, AdrenoTexture *destination, const VkImageCopy *regions, uint32_t count);
    void copyRows(const adreno::CopiedRows &rows, uint32_t words, NSUInteger count, AdrenoIndirectCommands *_Nullable source,
                  AdrenoIndirectCommands *destination);

    Recording &_recording;
    Copies &_copies;
    const bool _serial;
};

NS_ASSUME_NONNULL_END
