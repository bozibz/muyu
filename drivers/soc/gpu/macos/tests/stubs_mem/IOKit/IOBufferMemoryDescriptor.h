// SPDX-License-Identifier: MIT
// Minimal host-test stub for <IOKit/IOBufferMemoryDescriptor.h>.
#pragma once
#include <IOKit/IOTypes.h>
#include <IOKit/IOReturn.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <stddef.h>
#include <stdint.h>
#include <strings.h>

typedef IOOptionBits IODirection;

enum {
    kIODirectionOut = 0x1,
    kIODirectionInOut = 0x3,
    kIOMemoryMapperNone = 0x0,
    kIOMemoryPhysicallyContiguous = 0x10,
    kIOMemoryPageable = 0x20,
    kIOMemoryPersistent = 0x40,
};

class IOMemoryDescriptor {
public:
    virtual ~IOMemoryDescriptor() = default;
    virtual IOReturn prepare() = 0;
    virtual IOReturn complete() = 0;
    virtual void release() = 0;
    virtual size_t getLength() const = 0;
    virtual void *getBytesNoCopy() const { return nullptr; }
    virtual addr64_t getPhysicalSegment(IOByteCount offset, IOByteCount *length, IOOptionBits options = 0) = 0;

    static IOMemoryDescriptor *withAddressRange(uint64_t address, size_t length, IOOptionBits options, task_t task);
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t task, IOOptionBits options, size_t capacity, uint64_t physicalMask);
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t task, IOOptionBits options, size_t capacity, size_t alignment);
};
