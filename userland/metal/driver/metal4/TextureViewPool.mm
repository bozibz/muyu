// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "TextureViewPool.h"
#import "../Buffer.h"
#import "../Texture.h"

#include <map>
#include <mutex>

namespace {

struct View {
    uint8_t levels;                                    // that can be written
    uint32_t own;                                      // its slots side by side, once a record wanted them
};

// By the first slot. The lock is for what is in them, too.
std::mutex lock;
std::map<uint32_t, AdrenoTextureViewPool *__unsafe_unretained> pools;

}  // namespace

@implementation AdrenoTextureViewPool {
    AdrenoDevice *_owner;
    uint32_t _first;
    std::vector<View> _views;
}

- (instancetype)initWithDevice:(AdrenoDevice *)device descriptor:(MTLResourceViewPoolDescriptor *)descriptor {
    const NSUInteger count = descriptor.resourceViewCount;
    if (!count || count > adreno::mostPooled || !(self = [super initWithDescriptor:descriptor device:device])) return nil;
    self.label = descriptor.label;
    _owner = device;
    _views.resize(count);
    // An ID counts slots, so two views at least: with a distance of one it would be a texture's.
    if (!(_first = adreno::reservePool(device->_gpu, uint32_t(std::max<NSUInteger>(count, 2))))) return nil;
    std::lock_guard held(lock);
    pools[_first] = self;
    return self;
}

- (void)dealloc {
    if (!_first) return;
    {
        std::lock_guard held(lock);
        pools.erase(_first);
    }
    for (const View &view : _views)
        if (view.own) adreno::releaseSlot(_owner->_gpu, view.own);
    adreno::releaseSlot(_owner->_gpu, _first);
}

- (uint32_t)apart { return uint32_t(std::max<size_t>(_views.size(), 2)); }
- (MTLResourceID)baseResourceID { return {shader::textureID(_first, self.apart)}; }

// Puts a texture's slots at INDEX; what an earlier view could write and this one cannot is empty again.
- (MTLResourceID)place:(adreno::TextureSlots)slots levels:(uint8_t)levels at:(NSUInteger)index __attribute__((objc_direct)) {
    if (index >= _views.size()) {
        logRefusal(@"a view beyond the end of its pool");
        return {};
    }
    std::lock_guard held(lock);
    View &view = _views[index];
    const adreno::TextureSlots mine = {_first + uint32_t(index), self.apart}, own = {view.own, 1};
    for (const adreno::TextureSlots &to : {mine, own}) {
        if (!to.first) continue;
        if (levels < view.levels) adreno::copyTexture(_owner->_gpu, {0, 1}, to, view.levels);
        adreno::copyTexture(_owner->_gpu, slots, to, levels);
    }
    view.levels = levels;
    return {shader::textureID(mine.first, mine.apart)};
}

- (MTLResourceID)place:(nullable AdrenoTexture *)texture at:(NSUInteger)index __attribute__((objc_direct)) {
    if (texture && !texture->_codes && !texture->_copied && texture->_slot)
        return [self place:{texture->_slot, 1} levels:texture->_shadersWrite ? uint8_t(texture->_shape.levels) : 0 at:index];
    if (texture) logRefusal([NSString stringWithFormat:@"a view of pixel format %lu in a pool", texture->_shape.pixelFormat]);
    [self place:{0, 1} levels:0 at:index];
    return {};
}

- (MTLResourceID)setTextureView:(id<MTLTexture>)texture atIndex:(NSUInteger)index { return [self place:(AdrenoTexture *)texture at:index]; }
- (MTLResourceID)setTextureView:(id<MTLTexture>)texture descriptor:(MTLTextureViewDescriptor *)descriptor atIndex:(NSUInteger)index {
    return [self place:(AdrenoTexture *)[texture newTextureViewWithDescriptor:descriptor] at:index];
}
- (MTLResourceID)setTextureViewFromBuffer:(id<MTLBuffer>)buffer
                               descriptor:(MTLTextureDescriptor *)descriptor
                                   offset:(NSUInteger)offset
                              bytesPerRow:(NSUInteger)bytesPerRow
                                  atIndex:(NSUInteger)index {
    return [self place:(AdrenoTexture *)[buffer newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow] at:index];
}

- (MTLResourceID)copyResourceViewsFromPool:(id<MTLResourceViewPool>)sourcePool
                               sourceRange:(NSRange)range
                          destinationIndex:(NSUInteger)index {
    AdrenoTextureViewPool *source = (AdrenoTextureViewPool *)sourcePool;
    const bool backwards = source == self && index > range.location;                      // or it would copy its own copies
    for (NSUInteger i = 0; i < range.length; i++) {
        const NSUInteger at = backwards ? range.length - 1 - i : i, from = range.location + at;
        if (from >= source->_views.size()) {
            logRefusal(@"a view beyond the end of its pool");
            continue;
        }
        [self place:{source->_first + uint32_t(from), source.apart} levels:source->_views[from].levels at:index + at];
    }
    return {shader::textureID(_first + uint32_t(index), self.apart)};
}

- (uint32_t)slotToWriteAt:(size_t)index __attribute__((objc_direct)) {
    View &view = _views[index];
    if (!view.own && (view.own = adreno::reserveTexture(_owner->_gpu, adreno::maxLevels)))
        adreno::copyTexture(_owner->_gpu, {_first + uint32_t(index), self.apart}, {view.own, 1}, adreno::maxLevels);
    return view.own;
}

@end

uint32_t slotToWrite(uint32_t pooled) {
    std::lock_guard held(lock);
    auto next = pools.upper_bound(pooled);
    if (next == pools.begin()) return 0;
    const auto &[first, pool] = *--next;
    return pooled - first < pool.resourceViewCount ? [pool slotToWriteAt:pooled - first] : 0;
}
