// SPDX-License-Identifier: BSD-2-Clause-Patent
// What a client has bound for one stage, and how it becomes the record the stage's function reads. A set costs a store and a count; a
// draw or dispatch after one writes a new record with exactly what the function uses.
#pragma once
#ifdef TURNIP_METAL_ARGUMENTS_HOST_TEST
#include <bit>
#include <stddef.h>
#include <stdint.h>
#include "Hazards.h"
using NSUInteger = size_t;
#define ARGS_UNRETAINED
#define ARGS_NULLABLE
#define ARGS_NIL nullptr
struct AdrenoMemory;
struct AdrenoBuffer {
    uint64_t _address = 0;
    NSUInteger _length = 0;
    AdrenoMemory *_memory = nullptr;
};
struct AdrenoAccelerationStructure {
    uint64_t _address = 0;
    uint64_t _size = 0;
    AdrenoMemory *_memory = nullptr;
};
struct AdrenoTexture {
    uint32_t _slot = 0;
    void *_codes = nullptr;
};
struct MTLResourceID {
    uint64_t _impl = 0;
};
#else
#import "AccelerationStructure.h"
#import "Buffer.h"
#import "Pipeline.h"
#import "Texture.h"
#import "metal4/TextureViewPool.h"
#define ARGS_UNRETAINED __unsafe_unretained
#define ARGS_NULLABLE _Nullable
#define ARGS_NIL nil

NS_ASSUME_NONNULL_BEGIN
#endif

struct BoundBuffer {
    uint64_t start, length, offset;                    // where it starts, and what of it is bound
    AdrenoMemory *ARGS_UNRETAINED ARGS_NULLABLE memory;                 // null when all that is known is its address
    uint32_t stride;                                   // of its elements, when the pipeline leaves that to the encoder

    uint64_t address() const { return start + offset; }
    uint64_t bytes() const { return offset < length ? length - offset : 0; }
    bool operator==(const BoundBuffer &) const = default;
};

#ifndef TURNIP_METAL_ARGUMENTS_HOST_TEST
// Puts the threadgroup memory that a client gives a function, BYTES of each index, behind the function's OWN. Returns the size of all.
inline uint32_t placeThreadgroupMemory(const shader::Arguments &used, uint32_t own, const uint32_t *bytes, uint32_t *places) {
    uint32_t end = (own + 15) & ~15u;
    forEachBit(used.threadgroupBuffers, [&](unsigned i) {
        places[i] = end;
        end += (bytes[i] + 15) & ~15u;
    });
    return end;
}

inline shader::Region packed(const MTLRegion &region) {
    return {{uint32_t(region.origin.x), uint32_t(region.origin.y), uint32_t(region.origin.z)},
            {uint32_t(region.size.width), uint32_t(region.size.height), uint32_t(region.size.depth)}};
}
#endif

class StageArguments {
public:
    // The callers see to it that the objects live, so the table holds plain pointers.
    void setBuffer(AdrenoBuffer *ARGS_NULLABLE buffer, NSUInteger offset, NSUInteger index, NSUInteger stride = 0) {
        if (index >= 31) return;
        const BoundBuffer wanted = buffer ? BoundBuffer{buffer->_address, buffer->_length, offset, buffer->_memory, uint32_t(stride)} : BoundBuffer{};
        if ((_bufDirty >> index & 1) && _buffers[index] == wanted) return;
        _buffers[index] = wanted;
        _bufVersion[index] = ++_vbVersion;
        _bufDirty |= uint32_t(1) << index;
        _version++;
    }
    void setAddress(uint64_t address, uint64_t bytes, NSUInteger index, NSUInteger stride = 0) {
        if (index >= 31) return;
        const BoundBuffer wanted = {address, bytes, 0, ARGS_NIL, uint32_t(stride)};
        if ((_bufDirty >> index & 1) && _buffers[index] == wanted) return;
        _buffers[index] = wanted;
        _bufVersion[index] = ++_vbVersion;
        _bufDirty |= uint32_t(1) << index;
        _version++;
    }
    void setStructure(AdrenoAccelerationStructure *ARGS_NULLABLE structure, NSUInteger index) {
        if (index >= 31) return;
        const BoundBuffer wanted = structure ? BoundBuffer{structure->_address, structure->_size, 0, structure->_memory, 0} : BoundBuffer{};
        if ((_bufDirty >> index & 1) && _buffers[index] == wanted) return;
        _buffers[index] = wanted;
        _bufVersion[index] = ++_vbVersion;
        _bufDirty |= uint32_t(1) << index;
        _version++;
    }
    void setBufferOffset(NSUInteger offset, NSUInteger index) {
        if (index >= 31) return;
        if ((_bufDirty >> index & 1) && _buffers[index].offset == offset) return;
        _buffers[index].offset = offset;
        _bufVersion[index] = ++_vbVersion;
        _bufDirty |= uint32_t(1) << index;
        _version++;
    }
    void setStride(NSUInteger stride, NSUInteger index) {
        if (index >= 31) return;
        if ((_bufDirty >> index & 1) && _buffers[index].stride == uint32_t(stride)) return;
        _buffers[index].stride = uint32_t(stride);
        _bufVersion[index] = ++_vbVersion;
        _bufDirty |= uint32_t(1) << index;
        _version++;
    }
    void setTexture(AdrenoTexture *ARGS_NULLABLE texture, NSUInteger index) { setTexture(texture ? texture->_slot : 0, texture, index); }
    void setTextureID(MTLResourceID texture, NSUInteger index) {
        if (index >= 128) return;
        setTexture(uint32_t(texture._impl), ARGS_NIL, index, texture._impl >> 32 > 1);
    }
    void setSampler(uint32_t slot, NSUInteger index) {
        if (index >= 16) return;
        if ((_sampDirty >> index & 1) && _samplers[index] == slot) return;
        _samplers[index] = slot;
        _sampDirty |= uint16_t(1) << index;
        _texSampVersion++;
        _version++;
    }
    // Clears only slots written since construction/last reset (avoids zeroing ~3.4 KiB per pass).
    void reset() {
        forEachBit(_bufDirty, [&](unsigned i) {
            _buffers[i] = {};
            _bufVersion[i] = 0;
        });
        _bufDirty = 0;
        for (int half = 0; half < 2; half++) {
            forEachBit(_texDirty[half], [&](unsigned i) { _textures[64 * half + i] = {}; });
            _texDirty[half] = 0;
        }
        forEachBit(_sampDirty, [&](unsigned i) { _samplers[i] = 0; });
        _sampDirty = 0;
        _coded = 0;
        _version = 1;
        _vbVersion = 1;
        _texSampVersion = 1;
    }

    const BoundBuffer &buffer(unsigned index) const {
        static constexpr BoundBuffer empty = {};
        return index < 31 ? _buffers[index] : empty;
    }
    uint32_t textureSlot(unsigned index) const { return index < 128 ? _textures[index].slot : 0; }
    uint32_t sampler(unsigned index) const { return index < 16 ? _samplers[index] : 0; }
    uint32_t bufferDirtyMask() const { return _bufDirty; }
    uint64_t textureDirtyMask(unsigned half) const { return half < 2 ? _texDirty[half] : 0; }
    uint16_t samplerDirtyMask() const { return _sampDirty; }

    uint64_t version() const { return _version; }      // another after every change, and never zero
    uint64_t vbVersion() const { return _vbVersion; }
    uint64_t bufferVersion(unsigned index) const { return index < 31 ? _bufVersion[index] : 0; }
    uint64_t texSampVersion() const { return _texSampVersion; }

#ifndef TURNIP_METAL_ARGUMENTS_HOST_TEST
    // The textures the function uses that hold codes.
    uint64_t coded(const shader::Arguments &arguments) const { return _coded & arguments.textures[0]; }

    // What a record has besides what is bound, for functions that need it.
    struct Rest {
        const shader::Grid *_Nullable grid;
        const uint32_t *_Nullable threadgroup;         // the word of each index
        const void *_Nullable draw;                    // the TessellationFactors or PassArguments
    };
    // Writes a record and returns its address.
    uint64_t write(Upkeep &upkeep, const StageInterface &stage, const Rest &rest) const {
        const shader::Arguments &arguments = stage.arguments;
        const uint32_t bytes = arguments.bytes();
        if (!bytes) return 0;
        const Slice record = upkeep.allocate(bytes);
        auto *address = static_cast<uint64_t *>(record.contents);
        if (!arguments.buffersApart) forEachBit(arguments.buffers, [&](unsigned i) { *address++ = _buffers[i].address(); });
        auto *word = reinterpret_cast<uint32_t *>(address);
        for (int half = 0; half < 2; half++) forEachBit(arguments.textures[half], [&](unsigned i) { *word++ = _textures[64 * half + i].slot; });
        for (int half = 0; half < 2; half++)
            forEachBit(arguments.writtenTextures[half], [&](unsigned i) {
                const BoundTexture &bound = _textures[64 * half + i];
                const AdrenoTexture *texture = bound.texture;
                if (bound.pooled) {
                    const uint32_t slot = slotToWrite(bound.slot);
                    memcpy(static_cast<char *>(record.contents) + arguments.textureOffset(64 * half + i), &slot, sizeof slot);
                }
                if (texture && !texture->_shadersWrite)
                    logRefusal([NSString stringWithFormat:@"a shader's writes to a texture of pixel format %lu, usage %#lx",
                                                          texture->_shape.pixelFormat, texture->_shape.usage]);
            });
        forEachBit(arguments.samplers, [&](unsigned i) { *word++ = i < 16 ? _samplers[i] : stage.constantSamplers[i - 16]; });
        forEachBit(arguments.threadgroupBuffers, [&](unsigned i) { *word++ = rest.threadgroup[i]; });
        if (!arguments.buffersApart) forEachBit(arguments.strides, [&](unsigned i) { *word++ = _buffers[i].stride; });
        forEachBit(arguments.codedTextures, [&](unsigned i) {
            memcpy(word, _textures[i].texture->_codes.get(), sizeof(shader::TextureCodes));
            word += sizeof(shader::TextureCodes) / sizeof *word;
        });
        if (arguments.readsGrid) memcpy(word, rest.grid, sizeof *rest.grid);
        if (arguments.drawBytes()) memcpy(static_cast<char *>(record.contents) + arguments.drawOffset(), rest.draw, arguments.drawBytes());
        return record.address;
    }

    // Writes the table of buffers of a function that has them apart, and returns its address.
    uint64_t writeBuffers(Upkeep &upkeep, const shader::Arguments &arguments) const {
        const uint32_t count = std::bit_width(arguments.buffers);
        if (!count) return 0;
        struct Entry { uint64_t address, stride; };
        static_assert(sizeof(Entry) == shader::bufferTableStride);
        const Slice table = upkeep.allocate(count * sizeof(Entry));
        for (uint32_t i = 0; i < count; i++) static_cast<Entry *>(table.contents)[i] = {_buffers[i].address(), _buffers[i].stride};
        return table.address;
    }

    // Calls VISIT(memory, written) for what the function can reach through its arguments, as far as it is known.
    template <typename Visit> void forEachMemory(const shader::Arguments &arguments, Visit visit) const {
        forEachBit(arguments.buffers, [&](unsigned i) {
            if (_buffers[i].memory) visit(_buffers[i].memory, arguments.writtenBuffers >> i & 1);
        });
        forEachTexture(arguments, [&](AdrenoTexture *__unsafe_unretained texture, bool written) {
            visit(texture->_memory, written);
            if (texture->_second) visit(texture->_second->_memory, false);
        });
    }
    // Calls VISIT(texture, written) for the function's textures that are copies, see AdrenoTexture.
    template <typename Visit> void forEachCopy(const shader::Arguments &arguments, Visit visit) const {
        forEachTexture(arguments, [&](AdrenoTexture *__unsafe_unretained texture, bool written) {
            if (texture->_copied) visit(texture, written);
        });
    }
#endif

private:
    struct BoundTexture {
        uint32_t slot;
        bool pooled;                                   // see AdrenoTextureViewPool
        AdrenoTexture *ARGS_UNRETAINED ARGS_NULLABLE texture;           // null when all that is known is its slot
    };

    void setTexture(uint32_t slot, AdrenoTexture *ARGS_NULLABLE texture, NSUInteger index, bool pooled = false) {
        if (index >= 128) return;
        const uint64_t dirtyBit = uint64_t(1) << (index & 63);
        if ((_texDirty[index >> 6] & dirtyBit) && _textures[index].slot == slot && _textures[index].pooled == pooled &&
            _textures[index].texture == texture)
            return;
        _textures[index] = {slot, pooled, texture};
        _texDirty[index >> 6] |= dirtyBit;
        if (index < 64) {
            const uint64_t bit = uint64_t(1) << index;
            _coded = texture && texture->_codes ? _coded | bit : _coded & ~bit;
        }
        _texSampVersion++;
        _version++;
    }
#ifndef TURNIP_METAL_ARGUMENTS_HOST_TEST
    template <typename Visit> void forEachTexture(const shader::Arguments &arguments, Visit visit) const {
        for (int half = 0; half < 2; half++)
            forEachBit(arguments.textures[half], [&](unsigned i) {
                AdrenoTexture *__unsafe_unretained texture = _textures[64 * half + i].texture;
                if (texture) visit(texture, arguments.writtenTextures[half] >> i & 1);
            });
    }
#endif

    BoundBuffer _buffers[31] = {};
    uint64_t _bufVersion[31] = {};
    BoundTexture _textures[128] = {};
    uint32_t _samplers[16] = {};
    uint32_t _bufDirty = 0;
    uint64_t _texDirty[2] = {};
    uint16_t _sampDirty = 0;
    uint64_t _coded = 0, _version = 1, _vbVersion = 1, _texSampVersion = 1;
};

// The table an encoder takes a stage's arguments from, and whether the last record it wrote still holds what is in it.
class BoundArguments {
public:
    explicit BoundArguments(const StageArguments &table) : _table(&table) {}
    void set(const StageArguments &table) {
        _table = &table;
        _written = 0;
        _vbWritten = 0;
    }
    const StageArguments &operator*() const { return *_table; }
    const StageArguments *operator->() const { return _table; }
    bool changed() const { return _table->version() != _written; }
    void written() { _written = _table->version(); }
    void rewrite() { _written = 0; }
    bool vbChanged(uint32_t usedMask) const {
        if (_vbWritten == 0) return true;
        if (_table->vbVersion() == _vbWritten) return false;
        uint32_t mask = usedMask;
        while (mask) {
            const unsigned i = unsigned(std::countr_zero(mask));
            mask &= mask - 1;
            if (_table->bufferVersion(i) > _vbWritten) return true;
        }
        return false;
    }
    void vbWritten() { _vbWritten = _table->vbVersion(); }
    void rewriteVertexBuffers() { _vbWritten = 0; }

private:
    const StageArguments *_table;
    uint64_t _written = 0;
    uint64_t _vbWritten = 0;
};

#ifndef TURNIP_METAL_ARGUMENTS_HOST_TEST
NS_ASSUME_NONNULL_END
#endif
