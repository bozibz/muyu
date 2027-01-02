// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by the two roles. Each kext has private state in its anonymous namespace.
uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// The survey decides which addresses it loads (UsbHostSurvey.h, host-tested); a page is mapped the first time one of its words is
// loaded (PianoAudio's scheme).
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 128;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads, gStores;

// Sleepable mappings only. Interrupt handlers use pre-mapped windows.
IOLock *gPageLock;
struct PageGuard {
  bool held = true;
  PageGuard() { IOLockLock(gPageLock); }
  ~PageGuard() { if (held) IOLockUnlock(gPageLock); }
  void release() { if (held) { IOLockUnlock(gPageLock); held = false; } }
};

uintptr_t pageVaLocked(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) {
    static bool fullLogged = false;
    if (!fullLogged) {
      fullLogged = true;
      note("mmio: page table full (%u pages) at %#llx", kMaxPages, (unsigned long long)base);
    }
    return 0;
  }
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  const uintptr_t va = gPages[gPageCount].va;
  __atomic_add_fetch(&gPageCount, 1u, __ATOMIC_RELEASE);
  return va;
}

// Cached reads, including halt/restart actions, must never sleep. Entries
// are immutable until the host retires the entire list and drains readers.
unsigned gPageReaders;
struct PageAccess {
  uintptr_t va = 0;
  explicit PageAccess(uint64_t pa) {
    __atomic_add_fetch(&gPageReaders, 1u, __ATOMIC_SEQ_CST);
    const unsigned count = __atomic_load_n(&gPageCount, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < count; ++i)
      if (gPages[i].pa == (pa & ~0xfffull)) { va = gPages[i].va; return; }
    __atomic_sub_fetch(&gPageReaders, 1u, __ATOMIC_SEQ_CST);
    PageGuard guard;
    va = pageVaLocked(pa);
    __atomic_add_fetch(&gPageReaders, 1u, __ATOMIC_SEQ_CST);
    guard.release();
  }
  ~PageAccess() { __atomic_sub_fetch(&gPageReaders, 1u, __ATOMIC_SEQ_CST); }
};

uint32_t load(uint64_t pa)
{
  PageAccess page(pa);
  const uintptr_t va = page.va;
  if (!va) {
    __atomic_add_fetch(&gMapFailures, 1u, __ATOMIC_RELAXED);
    return 0xffffffffu;
  }
  __atomic_add_fetch(&gLoads, 1ull, __ATOMIC_RELAXED);
  return rd32(va + uintptr_t(pa & 0xfff));
}
// Levels 5 and 6 only (XhciHost.h decides what and when), each store followed by a dsb.
void store(uint64_t pa, uint32_t v)
{
  PageAccess page(pa);
  const uintptr_t va = page.va;
  if (!va) {
    __atomic_add_fetch(&gMapFailures, 1u, __ATOMIC_RELAXED);
    return;
  }
  __atomic_add_fetch(&gStores, 1ull, __ATOMIC_RELAXED);
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
