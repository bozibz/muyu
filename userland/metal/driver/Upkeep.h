// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import "Memory.h"

#include <span>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

// Memory for what a client passes by value and for the argument records, in blocks that go from one command buffer to the next.
struct ArgumentBlock {
    adreno::Allocation memory;
    bool isOfGpu() const { return memory.memory; }
};

struct Slice {
    void *contents;                                    // written in order; WB-IS coherent when cachedMemory is enabled, else WC
    uint64_t address;
};

// What encoded work needs for as long as the GPU may run it.
class Upkeep {
public:
    Upkeep() : _serial(nextSerial()) {}
    ~Upkeep() { release(); }
    Upkeep(const Upkeep &) = delete;
    void begin(AdrenoDevice *__unsafe_unretained device) { _device = device; }   // before anything else

    void retain(AdrenoResource *__unsafe_unretained _Nullable resource) { if (resource) retain(resource, resource->_retainer); }
    void retain(__unsafe_unretained id object, std::atomic<uint64_t> &retainer) {
        if (!object) return;
        if (retainer.load(std::memory_order_relaxed) == _serial) return;
        retainer.store(_serial, std::memory_order_relaxed);
        _objects.push_back(object);
    }
    void retain(__unsafe_unretained id _Nullable object) { if (object) _objects.push_back(object); }
    void retain(VkCommandBuffer commands) { _commands.push_back(commands); }
    void retain(VkQueryPool queries) { _queries.push_back(queries); }

    // Without GPU memory this is the process's own: a draw has no way to say so, and the command buffer fails when it closes.
    Slice allocate(size_t bytes, size_t alignment = 16);
    Slice copy(const void *bytes, size_t length);
    bool lacksMemory() const;

    void absorb(Upkeep &&other);                       // from another thread, which is done with it
    void release();

private:
    static uint64_t nextSerial();

    AdrenoDevice *__unsafe_unretained _Nullable _device = nil;
    uint64_t _serial;
    std::vector<id> _objects;
    std::vector<ArgumentBlock> _blocks;
    size_t _used = 0;                                  // of the last block
    std::vector<VkCommandBuffer> _commands;
    std::vector<VkQueryPool> _queries;
};

NS_ASSUME_NONNULL_END
