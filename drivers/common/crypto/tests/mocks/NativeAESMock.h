// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

using UInt32 = uint32_t;
using UInt64 = uint64_t;
using IOByteCount = size_t;
using IOReturn = int32_t;
using mach_vm_address_t = uintptr_t;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bd);
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kIOReturnIOError = static_cast<IOReturn>(0xe00002ca);
constexpr UInt32 kIODirectionOut = 1;
constexpr UInt32 kIODirectionIn = 2;
constexpr UInt32 kIODirectionInOut = 3;

struct HostTask {};
using task_t = HostTask *;
inline HostTask gKernelTask;
inline task_t kernel_task = &gKernelTask;

inline uint64_t mach_absolute_time() {
  static uint64_t t = 100;
  return ++t;
}

inline void *IOMalloc(size_t n) { return new unsigned char[n ? n : 1]; }
inline void IOFree(void *p, size_t) { delete[] static_cast<unsigned char *>(p); }

class OSObject {
public:
  int refs = 1;
  virtual ~OSObject() = default;
  void retain() { ++refs; }
  void release() { if (--refs == 0) delete this; }
};

#define OSSafeReleaseNULL(ptr) do { if (ptr) { (ptr)->release(); (ptr) = nullptr; } } while (0)
#define OSDynamicCast(type, obj) dynamic_cast<type *>(obj)
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)

class OSData final : public OSObject {
public:
  std::vector<unsigned char> data;
  bool forceNullBytes = false;
  static OSData *withBytes(const void *p, size_t n) {
    auto *d = new OSData();
    if (p && n) d->data.assign(static_cast<const unsigned char *>(p), static_cast<const unsigned char *>(p) + n);
    return d;
  }
  size_t getLength() const { return data.size(); }
  const void *getBytesNoCopy() const { return (forceNullBytes || data.empty()) ? nullptr : data.data(); }
};

struct IORegistryPlane {};
inline const IORegistryPlane gDTPlane{};
inline const IORegistryPlane *gIODTPlane = &gDTPlane;

inline OSData *gNextChipIdProp = nullptr;
inline bool gChosenExists = true;
inline int gChosenCopyCalls = 0;

class IORegistryEntry : public OSObject {
public:
  static IORegistryEntry *fromPath(const char *path, const IORegistryPlane *) {
    if (!gChosenExists || std::strcmp(path, "/chosen") != 0) return nullptr;
    return new IORegistryEntry();
  }
  OSObject *copyProperty(const char *key) const {
    ++gChosenCopyCalls;
    if (std::strcmp(key, "unique-chip-id") != 0 || !gNextChipIdProp) return nullptr;
    gNextChipIdProp->retain();
    return gNextChipIdProp;
  }
  OSObject *getProperty(const char *) const { return nullptr; }
};

class OSSymbol;
class IOWorkLoop;

class IOService : public OSObject {
  [[maybe_unused]] unsigned char pad_[0x88 - sizeof(OSObject)]{};
public:
  bool started = false;
  bool registered = false;
  virtual bool start(IOService *) { started = true; return true; }
  virtual IOWorkLoop *getWorkLoop() const { return nullptr; }
  virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) {
    return kIOReturnUnsupported;
  }
  void setProperty(const char *, bool) {}
  void registerService() { registered = true; }
};

class IOMemoryDescriptor : public OSObject {
public:
  unsigned char *ptr = nullptr;
  size_t len = 0;
  bool owns = false;
  int prepares = 0;
  int completes = 0;

  ~IOMemoryDescriptor() override { if (owns) delete[] ptr; }

  static IOMemoryDescriptor *withAddressRange(mach_vm_address_t addr, size_t n, UInt32, task_t) {
    auto *d = new IOMemoryDescriptor();
    d->ptr = reinterpret_cast<unsigned char *>(addr);
    d->len = n;
    d->owns = false;
    return d;
  }

  size_t getLength() const { return len; }
  IOReturn prepare() { ++prepares; return kIOReturnSuccess; }
  IOReturn complete() { ++completes; return kIOReturnSuccess; }
  IOByteCount readBytes(size_t offset, void *dst, size_t n) const {
    if (offset > len || n > len - offset) return 0;
    std::memcpy(dst, ptr + offset, n);
    return n;
  }
  IOByteCount writeBytes(size_t offset, const void *src, size_t n) {
    if (offset > len || n > len - offset) return 0;
    std::memcpy(ptr + offset, src, n);
    return n;
  }
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
  static IOBufferMemoryDescriptor *withCapacity(size_t n, UInt32) {
    auto *d = new IOBufferMemoryDescriptor();
    d->ptr = new unsigned char[n ? n : 1]();
    d->len = n;
    d->owns = true;
    return d;
  }
};
