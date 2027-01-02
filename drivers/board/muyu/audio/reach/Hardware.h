// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>

namespace muyupcm {
struct Mmio {
    IOMemoryMap *map;
    uintptr_t base;
    bool open(uint64_t physical, unsigned size) {
        IODeviceMemory *memory = IODeviceMemory::withRange(physical, size);
        map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (memory) memory->release();
        base = map ? map->getVirtualAddress() : 0;
        return base != 0;
    }
    void close() { if (map) map->release(); map = nullptr; base = 0; }
    uint32_t read(unsigned offset) const {
        uint32_t value;
        asm volatile("ldr %w0, [%1]" : "=r"(value) : "r"(base + offset) : "memory");
        return value;
    }
    void write(unsigned offset, uint32_t value) const {
        asm volatile("str %w0, [%1]\n dsb sy" :: "r"(value), "r"(base + offset) : "memory");
    }
};
inline uint64_t nowNs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
inline uint64_t nowMs() {
    return nowNs() / 1000000;
}
constexpr unsigned pcmBytes = 64 * 1024, pcmIova = 0x10000000;
constexpr unsigned pcmDirectionBytes = pcmBytes / 2;
// Both halves share one device-lifetime physical allocation and SMMU domain.
bool preparePcmWindow();
void *pcmAt(unsigned offset);
void dmaClean(void *, unsigned);
void dmaInvalidate(void *, unsigned);
}
