/* SPDX-License-Identifier: MIT */
#ifndef GPU_MEMORY_H
#define GPU_MEMORY_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
class IOBufferMemoryDescriptor;
class IOMemoryDescriptor;

enum : size_t {GpuPageSize=4096};                      /* the SMMU's 4 KiB granule */
/* The most one object holds: a page below the 4 GiB line no object crosses (GpuSpace::reserve). */
enum : uint64_t {GpuMemoryMaxBytes=0xFFFFF000};

struct GpuSpan {uint64_t offset,physical,bytes;};      /* a physically contiguous run of an object */

enum GpuCacheOperation {GpuCacheClean,GpuCacheCleanInvalidate,GpuCacheInvalidate};
/* The host kernel's CPU page size (4096 on 4K XNU, 16384 on 16K XNU). */
size_t GpuCpuPageBytes();
inline size_t GpuRoundCpuPage(size_t bytes)
{
    const size_t page=GpuCpuPageBytes();
    return (bytes+page-1)&~(page-1);
}
/* Whole 4 KiB-aligned pages of a kernel mapping, to the point of coherency. */
IOReturn GpuCacheMaintain(void *mapping,size_t bytes,GpuCacheOperation);
/* Whole 4 KiB-aligned physical spans through the kernel physical aperture. */
IOReturn GpuCacheMaintainPhysical(const GpuSpan *,size_t count,GpuCacheOperation);
/* Every CPU mapping of the spans' host pages becomes write-combined, or cacheable again. */
IOReturn GpuCacheSetWriteCombined(const GpuSpan *,size_t count,bool write_combined,bool spans_unique_cpu_pages=false);
/* Reasserts VM_WIMG_WCOMB on any host page in spans whose pmap attribute drifted back to default,
 * clean-invalidating only those drifted pages to flush stale cacheable lines. */
IOReturn GpuCacheReassertWriteCombined(const GpuSpan *,size_t count,uint32_t *reset,bool spans_unique_cpu_pages=false);
/* Restores VM_WIMG_USE_DEFAULT on any host page in spans not already at VM_WIMG_DEFAULT. */
IOReturn GpuCacheRestoreDefault(const GpuSpan *,size_t count,bool spans_unique_cpu_pages=false);
/* True when every managed page in spans carries a non-cacheable pmap attribute (WC/NC/device). */
bool GpuPagesUncached(const GpuSpan *,size_t count);
/* The kernel runs on a supported ARM64 page granule (4 KiB or 16 KiB). */
bool GpuCpuPagesFit();

enum class GpuPurge {Keep,Volatile,Empty};

/* Optional timing breakdown populated by GpuMemory::wire() when non-null (zero overhead when omitted). */
struct GpuWireTiming {
    uint64_t (*now)(void)=nullptr;
    uint64_t prepare_abs=0;
    uint64_t segments_abs=0;
};

/* Global admission & residency counters for 2 MiB huge-block user BOs (muyu-gpu-pt-2m). */
struct GpuHuge2mStats {
    bool enabled=false;
    uint64_t live_bytes=0;
    uint64_t budget_bytes=0;
    uint64_t tries=0;
    uint64_t ok=0;
    uint64_t fallbacks=0;
    uint64_t skip_wc=0;
    uint64_t skip_size=0;
    uint64_t skip_unbacked=0;
    uint64_t skip_backoff=0;
    uint64_t skip_budget=0;
};

/* Pages the GPU reaches: the driver's own (kernel mapped), a client's (a named entry, pageable while the GPU does not need it), or
 * somebody else's (a task's range, an IOSurface's memory). The physical runs exist while the pages are wired. */
class GpuMemory final {
    IOBufferMemoryDescriptor *buffer_=nullptr;         /* the driver's own */
    IOMemoryDescriptor *shared_=nullptr;               /* a client's or somebody else's (or CPU view of huge2m) */
    IOBufferMemoryDescriptor **huge2m_parts_=nullptr;  /* 2 MiB contiguous chunks (+ optional tail) when huge2m */
    void *mapping_=nullptr;
    GpuSpan *spans_=nullptr;
    size_t bytes_=0,alloc_bytes_=0,first_=0,span_count_=0,span_capacity_=0;
    size_t huge2m_bytes_=0;
    uint32_t huge2m_part_count_=0,huge2m_full_chunks_=0;
    unsigned bits_=0;
    GpuPurge huge2m_purge_=GpuPurge::Keep;
    bool huge2m_needs_zero_=false;
    bool wired_=false,read_only_=false,write_combined_=false;
    bool pageable_wc_=false,wc_reasserted_=false,wc_cleaned_=false,spans_unique_cpu_pages_=false;
    IOReturn lookUp(IOMemoryDescriptor *,bool contiguous);
    IOReturn lookUpHuge2m();
    IOReturn allocateHuge2m(size_t bytes,unsigned bits);
    void forgetSpans();
public:
    static constexpr size_t kHuge2mBytes=size_t(2)<<20;          /* 2 MiB SMMU L2 block */
    static constexpr size_t kHuge2mMaxBoBytes=size_t(64)<<20;    /* 64 MiB max single huge2m BO */
    static constexpr size_t kHuge2mMaxChunks=kHuge2mMaxBoBytes/kHuge2mBytes;
    static constexpr uint64_t kHuge2mStallThresholdUs=2000ull;   /* 2 ms allocation stall -> backoff */
    static constexpr uint64_t kHuge2mBackoffUs=2000000ull;       /* 2 s backoff after stall or OOM */

    static void configureHuge2m(bool enabled,uint64_t budget_bytes,uint64_t (*now_us)(void)=nullptr);
    static bool huge2mEnabled();
    static GpuHuge2mStats huge2mStats();
    static void resetHuge2mStatsForTest();

    GpuMemory()=default;
    GpuMemory(const GpuMemory &)=delete;
    GpuMemory &operator=(const GpuMemory &)=delete;
    /* Zeroed pages below 2^bits with a kernel mapping, cleaned to the point of coherency. */
    IOReturn allocate(size_t bytes,unsigned bits,bool contiguous);
    IOReturn makeWriteCombined();
    /* A client's memory, not wired yet (unless backed by huge2m 2 MiB chunks when cached && allow_huge2m). */
    IOReturn create(size_t bytes,unsigned bits,bool cached,bool allow_huge2m=true);
    /* The very pages a task has at an address now. */
    IOReturn importTask(void *task,uint64_t address,size_t bytes,unsigned bits);
    /* Pages [offset, offset + bytes) of a descriptor; takes a reference. */
    IOReturn import(IOMemoryDescriptor *,size_t offset,size_t bytes,unsigned bits);
    IOReturn wire(GpuWireTiming *timing=nullptr);
    void unwire();
    /* The state the pages were in. Volatile and Empty need them unwired. */
    GpuPurge purge(GpuPurge);
    /* Once unwired: pages the owner emptied while they were wired were kept until now. */
    void settlePurge();
    void release();
    bool wired() const {return wired_;}
    bool isHuge2m() const {return huge2m_parts_!=nullptr;}
    bool readOnly() const {return read_only_;}         /* the owner's pages could only be wired for reading */
    size_t bytes() const {return bytes_;}
    size_t spanCount() const {return span_count_;}
    const GpuSpan *spans() const {return spans_;}
    void *mapping() const {return mapping_;}
    IOMemoryDescriptor *descriptor() const {return shared_;}
};
#endif
