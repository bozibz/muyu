// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Upkeep.h"

#include <algorithm>
#include <os/lock.h>

namespace {

constexpr size_t blockBytes = 65536;                   // an argument record is under 1 KiB and setBytes: takes at most 4 KiB
constexpr size_t blocksKept = 64;

os_unfair_lock poolLock = OS_UNFAIR_LOCK_INIT;
std::vector<ArgumentBlock> &pool() {
    static auto *blocks = new std::vector<ArgumentBlock>;
    return *blocks;
}

ArgumentBlock makeBlock(adreno::Device *gpu, size_t bytes) {
    ArgumentBlock block = {};
    // All Upkeep::allocate callers overwrite their slices (and pool() already reuses unzeroed blocks).
    const adreno::Storage storage =
        adreno::coherentInternalEnabled(gpu->limits.cachedMemory) ? adreno::Storage::Cached : adreno::Storage::Shared;
    if (!adreno::allocate(gpu, bytes, 4096, storage, &block.memory, false))
        block.memory = {.bytes = bytes, .contents = operator new(bytes)};
    return block;
}

void freeBlock(adreno::Device *gpu, const ArgumentBlock &block) {
    if (block.isOfGpu()) adreno::free(gpu, block.memory);
    else operator delete(block.memory.contents);
}

}  // namespace

uint64_t Upkeep::nextSerial() {
    static std::atomic<uint64_t> serial;
    return ++serial;
}

Slice Upkeep::allocate(size_t bytes, size_t alignment) {
    size_t at = (_used + alignment - 1) & ~(alignment - 1);
    if (_blocks.empty() || at + bytes > _blocks.back().memory.bytes) {
        ArgumentBlock block = {};
        os_unfair_lock_lock(&poolLock);
        const bool pooled = bytes <= blockBytes && !pool().empty();
        if (pooled) {
            block = pool().back();
            pool().pop_back();
        }
        os_unfair_lock_unlock(&poolLock);
        _blocks.push_back(pooled ? block : makeBlock(_device->_gpu, std::max(bytes, blockBytes)));
        at = 0;
    }
    _used = at + bytes;
    const ArgumentBlock &block = _blocks.back();
    return {static_cast<char *>(block.memory.contents) + at, block.memory.address + at};
}

Slice Upkeep::copy(const void *bytes, size_t length) {
    Slice slice = allocate(length);
    memcpy(slice.contents, bytes, length);
    return slice;
}

bool Upkeep::lacksMemory() const { return !std::ranges::all_of(_blocks, &ArgumentBlock::isOfGpu); }

void Upkeep::absorb(Upkeep &&other) {
    std::ranges::move(other._objects, std::back_inserter(_objects));
    // The last block stays the one in use.
    _blocks.insert(_blocks.begin(), other._blocks.begin(), other._blocks.end());
    if (_blocks.size() == other._blocks.size()) _used = other._used;
    std::ranges::copy(other._commands, std::back_inserter(_commands));
    std::ranges::copy(other._queries, std::back_inserter(_queries));
    other._objects.clear();
    other._blocks.clear();
    other._commands.clear();
    other._queries.clear();
}

void Upkeep::release() {
    if (!_device) return;
    adreno::Device *gpu = _device->_gpu;
    for (VkCommandBuffer commands : _commands) adreno::recycle(gpu, commands);
    for (VkQueryPool queries : _queries) vkDestroyQueryPool(gpu->handle, queries, nullptr);
    os_unfair_lock_lock(&poolLock);
    std::erase_if(_blocks, [](const ArgumentBlock &block) {
        const bool keep = block.isOfGpu() && block.memory.bytes <= blockBytes && pool().size() < blocksKept;
        if (keep) pool().push_back(block);
        return keep;
    });
    os_unfair_lock_unlock(&poolLock);
    for (const ArgumentBlock &block : _blocks) freeBlock(gpu, block);
    _objects.clear();
    _blocks.clear();
    _commands.clear();
    _queries.clear();
    _used = 0;
}
