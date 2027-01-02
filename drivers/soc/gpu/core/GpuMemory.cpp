/* SPDX-License-Identifier: MIT */
#include "GpuMemory.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
#include <IOKit/IOMultiMemoryDescriptor.h>
#endif
#include <string.h>

/* Global huge2m (muyu-gpu-pt-2m) policy, budget, stall backoff, and telemetry counters.
 * Configured at boot by MuyuGpuTurnipBridge (default enabled=1, 512 MiB <=8G / 1024 MiB 12G+). */
namespace {
volatile uint32_t gHuge2mEnabled=0u;
volatile uint64_t gHuge2mBudgetBytes=UINT64_C(512)<<20;
volatile uint64_t gHuge2mLiveBytes=0ull;
volatile uint64_t gHuge2mBackoffUntilUs=0ull;
uint64_t (*volatile gHuge2mNowUs)(void)=nullptr;
volatile uint64_t gHuge2mTries=0ull;
volatile uint64_t gHuge2mOk=0ull;
volatile uint64_t gHuge2mFallbacks=0ull;
volatile uint64_t gHuge2mSkipWc=0ull;
volatile uint64_t gHuge2mSkipSize=0ull;
volatile uint64_t gHuge2mSkipUnbacked=0ull;
volatile uint64_t gHuge2mSkipBackoff=0ull;
volatile uint64_t gHuge2mSkipBudget=0ull;

inline uint64_t huge2mNowUs()
{
    uint64_t (*fn)(void)=__atomic_load_n(&gHuge2mNowUs,__ATOMIC_ACQUIRE);
    return fn?fn():0ull;
}
}

void GpuMemory::configureHuge2m(bool enabled,uint64_t budget_bytes,uint64_t (*now_us)(void))
{
    __atomic_store_n(&gHuge2mBudgetBytes,budget_bytes,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mNowUs,now_us,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mBackoffUntilUs,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mEnabled,enabled?1u:0u,__ATOMIC_RELEASE);
}

bool GpuMemory::huge2mEnabled()
{
    return __atomic_load_n(&gHuge2mEnabled,__ATOMIC_ACQUIRE)!=0u;
}

GpuHuge2mStats GpuMemory::huge2mStats()
{
    GpuHuge2mStats s{};
    s.enabled=huge2mEnabled();
    s.live_bytes=__atomic_load_n(&gHuge2mLiveBytes,__ATOMIC_ACQUIRE);
    s.budget_bytes=__atomic_load_n(&gHuge2mBudgetBytes,__ATOMIC_ACQUIRE);
    s.tries=__atomic_load_n(&gHuge2mTries,__ATOMIC_RELAXED);
    s.ok=__atomic_load_n(&gHuge2mOk,__ATOMIC_RELAXED);
    s.fallbacks=__atomic_load_n(&gHuge2mFallbacks,__ATOMIC_RELAXED);
    s.skip_wc=__atomic_load_n(&gHuge2mSkipWc,__ATOMIC_RELAXED);
    s.skip_size=__atomic_load_n(&gHuge2mSkipSize,__ATOMIC_RELAXED);
    s.skip_unbacked=__atomic_load_n(&gHuge2mSkipUnbacked,__ATOMIC_RELAXED);
    s.skip_backoff=__atomic_load_n(&gHuge2mSkipBackoff,__ATOMIC_RELAXED);
    s.skip_budget=__atomic_load_n(&gHuge2mSkipBudget,__ATOMIC_RELAXED);
    return s;
}

void GpuMemory::resetHuge2mStatsForTest()
{
    __atomic_store_n(&gHuge2mBackoffUntilUs,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mTries,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mOk,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mFallbacks,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mSkipWc,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mSkipSize,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mSkipUnbacked,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mSkipBackoff,0ull,__ATOMIC_RELEASE);
    __atomic_store_n(&gHuge2mSkipBudget,0ull,__ATOMIC_RELEASE);
}

/* The span lists come from the shared data range, where the buffers themselves are: the private one also holds RAM disk chunks and
 * can run out. */
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
#define NEW_SPANS(count) IONewDataShareable(GpuSpan,count)
#define DELETE_SPANS(spans,count) IODeleteDataShareable(spans,GpuSpan,count)
#else
#define NEW_SPANS(count) IONewData(GpuSpan,count)
#define DELETE_SPANS(spans,count) IODeleteData(spans,GpuSpan,count)
#endif

static bool sizeFits(size_t bytes,unsigned bits)
{
    return bytes && !(bytes%GpuPageSize) && bytes<=GpuMemoryMaxBytes && bits>=32 && bits<=48;
}

void GpuMemory::forgetSpans()
{
    if(spans_)DELETE_SPANS(spans_,span_capacity_);
    spans_=nullptr;span_count_=span_capacity_=0;
}

IOReturn GpuMemory::lookUp(IOMemoryDescriptor *descriptor,bool contiguous)
{
    const uint64_t limit=UINT64_C(1)<<bits_;
    const size_t max_spans=bytes_/GpuPageSize;
    const size_t cpu_page=GpuCpuPageBytes();
    size_t cap=max_spans;
    if(contiguous) {
        cap=1;
    } else if(cpu_page>GpuPageSize && !(cpu_page%GpuPageSize)) {
        /* On 16 KiB XNU, each host page is a physically contiguous 16 KiB span, so worst-case
         * span count is ceil(bytes_ / cpu_page) + 2 (head/tail sub-page offset), cutting kalloc
         * churn 4x per surface pin while still growing on demand if a sub-4K mock splits pages. */
        const size_t est=(bytes_+cpu_page-1)/cpu_page+2;
        if(est<cap)cap=est;
    }
    span_capacity_=cap;
    spans_=NEW_SPANS(span_capacity_);
    if(!spans_) {span_capacity_=0;return kIOReturnNoMemory;}
    for(size_t offset=0,bytes;offset<bytes_;offset+=bytes) {
        IOByteCount run=0;
        const uint64_t physical=descriptor->getPhysicalSegment(first_+offset,&run,kIOMemoryMapperNone);
        bytes=size_t(run<bytes_-offset?run:bytes_-offset)&~size_t(GpuPageSize-1);
        if(!physical || physical%GpuPageSize || !bytes || physical>limit-bytes) {forgetSpans();return kIOReturnUnsupported;}
        GpuSpan *last=span_count_?&spans_[span_count_-1]:nullptr;
        if(last && physical==last->physical+last->bytes)last->bytes+=bytes;
        else if(last && contiguous) {forgetSpans();return kIOReturnUnsupported;}
        else {
            if(span_count_==span_capacity_) {
                const size_t next_cap=span_capacity_*2<max_spans?span_capacity_*2:max_spans;
                GpuSpan *wider=NEW_SPANS(next_cap);
                if(!wider) {forgetSpans();return kIOReturnNoMemory;}
                memcpy(wider,spans_,span_count_*sizeof *spans_);
                DELETE_SPANS(spans_,span_capacity_);
                spans_=wider;span_capacity_=next_cap;
            }
            spans_[span_count_++]={offset,physical,bytes};
        }
    }
    return kIOReturnSuccess;
}

IOReturn GpuMemory::allocate(size_t bytes,unsigned bits,bool contiguous)
{
    if(bytes_)return kIOReturnBusy;
    if(!sizeFits(bytes,bits) || !GpuCpuPagesFit())return kIOReturnBadArgument;
    /* Allocate whole host CPU pages (16 KiB on TGran16=1 XNU) so makeWriteCombined() never
     * mutates the pmap cache attribute of an unrelated neighbor sharing the same host page. */
    const size_t cpu_page=GpuCpuPageBytes();
    const size_t whole=GpuRoundCpuPage(bytes);
    if(!whole || whole>GpuMemoryMaxBytes)return kIOReturnBadArgument;
    IOOptionBits options=IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryMapperNone);
    if(contiguous)options|=kIOMemoryPhysicallyContiguous;
    const uint64_t base_mask=(UINT64_C(1)<<bits)-1;
    if(!contiguous) {
        /* Non-contiguous kernel buffers (e.g. SMMU page-table chunks) use ordinary kmem_alloc
         * pages via inTaskWithOptions() so fragmented XNU never stalls in kmem_alloc_contig /
         * vm_page_find_contiguous. lookUp() strictly enforces every span PA < 2^bits. */
        IOBufferMemoryDescriptor *fast=IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,options,whole,cpu_page);
        if(fast) {
            buffer_=fast;bytes_=bytes;alloc_bytes_=whole;bits_=bits;spans_unique_cpu_pages_=true;
            IOReturn status=buffer_->prepare();
            if(!status) {
                wired_=true;
                mapping_=buffer_->getBytesNoCopy();
                if(mapping_ && !(uintptr_t(mapping_)%cpu_page)) {
                    status=lookUp(buffer_,false);
                    if(!status) {
                        memset(mapping_,0,alloc_bytes_);
                        status=GpuCacheMaintain(mapping_,alloc_bytes_,GpuCacheClean);
                        if(!status)return kIOReturnSuccess;
                        release();
                        return status;
                    }
                }
            }
            release();
        }
    }
    if(contiguous && whole>=size_t(0x200000)) {
        buffer_=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,whole,
            base_mask&~uint64_t(0x1fffff));
    }
    if(!buffer_) {
        buffer_=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,whole,
            base_mask&~uint64_t(cpu_page-1));
    }
    if(!buffer_)return kIOReturnNoMemory;
    bytes_=bytes;alloc_bytes_=whole;bits_=bits;spans_unique_cpu_pages_=true;
    IOReturn status=buffer_->prepare();
    if(status) {release();return status;}
    wired_=true;
    mapping_=buffer_->getBytesNoCopy();
    if(!mapping_ || uintptr_t(mapping_)%cpu_page) {release();return kIOReturnUnsupported;}
    status=lookUp(buffer_,contiguous);
    if(!status) {
        memset(mapping_,0,alloc_bytes_);
        status=GpuCacheMaintain(mapping_,alloc_bytes_,GpuCacheClean);
    }
    if(status)release();
    return status;
}

IOReturn GpuMemory::makeWriteCombined()
{
    if(!buffer_ || !wired_ || write_combined_)return kIOReturnNotReady;
    IOReturn status=GpuCacheMaintain(mapping_,alloc_bytes_?alloc_bytes_:bytes_,GpuCacheCleanInvalidate);
    if(!status)status=GpuCacheSetWriteCombined(spans_,span_count_,true,spans_unique_cpu_pages_);
    if(!status)write_combined_=true;
    return status;
}

IOReturn GpuMemory::lookUpHuge2m()
{
    if(!huge2m_parts_ || !huge2m_part_count_)return kIOReturnNotReady;
    const uint64_t limit=UINT64_C(1)<<bits_;
    const size_t max_spans=bytes_/GpuPageSize;
    const size_t cpu_page=GpuCpuPageBytes();
    const size_t tail_bytes=bytes_&(kHuge2mBytes-1u);
    size_t cap=size_t(huge2m_full_chunks_)+(tail_bytes?((tail_bytes+cpu_page-1u)/cpu_page+2u):0u);
    if(!cap)cap=1;
    if(cap>max_spans)cap=max_spans;
    span_capacity_=cap;
    spans_=NEW_SPANS(span_capacity_);
    if(!spans_) {span_capacity_=0;return kIOReturnNoMemory;}

    size_t base=0;
    for(uint32_t i=0;i<huge2m_part_count_;++i) {
        IOBufferMemoryDescriptor *const part=huge2m_parts_[i];
        if(!part) {forgetSpans();return kIOReturnUnsupported;}
        const bool is_huge=(i<huge2m_full_chunks_);
        const size_t chunk_bytes=part->getLength();
        uint64_t chunk_base_pa=0;
        for(size_t offset=0,step;offset<chunk_bytes;offset+=step) {
            IOByteCount run=0;
            const uint64_t physical=part->getPhysicalSegment(offset,&run,kIOMemoryMapperNone);
            step=size_t(run<chunk_bytes-offset?run:chunk_bytes-offset)&~size_t(GpuPageSize-1u);
            if(!physical || (physical%GpuPageSize) || !step || physical>limit-step) {
                forgetSpans();
                return kIOReturnUnsupported;
            }
            if(is_huge) {
                if(offset==0) {
                    if((physical&(kHuge2mBytes-1u))!=0u) {forgetSpans();return kIOReturnUnsupported;}
                    chunk_base_pa=physical;
                } else if(physical!=chunk_base_pa+offset) {
                    forgetSpans();
                    return kIOReturnUnsupported;
                }
            }
            GpuSpan *last=span_count_?&spans_[span_count_-1]:nullptr;
            if(last && physical==last->physical+last->bytes) {
                last->bytes+=step;
            } else {
                if(span_count_==span_capacity_) {
                    const size_t next_cap=span_capacity_*2<max_spans?span_capacity_*2:max_spans;
                    GpuSpan *wider=NEW_SPANS(next_cap);
                    if(!wider) {forgetSpans();return kIOReturnNoMemory;}
                    memcpy(wider,spans_,span_count_*sizeof *spans_);
                    DELETE_SPANS(spans_,span_capacity_);
                    spans_=wider;span_capacity_=next_cap;
                }
                spans_[span_count_++]={base+offset,physical,step};
            }
        }
        base+=chunk_bytes;
    }
    if(base!=bytes_) {forgetSpans();return kIOReturnUnsupported;}
    return kIOReturnSuccess;
}

/* Port of s8e NativeAdrenoMemory::allocateHuge2m(): back >= 2 MiB cacheable user BOs (up to 64 MiB,
 * bounded by global RAM-scaled huge2m budget) with 2 MiB physically-contiguous 2 MiB-aligned chunks
 * (+ optional tail) so ArmSmmu4KPagedMap emits ARMv8 L2 2 MiB block PTEs (512x fewer PTEs/TLB misses).
 * Any refusal, stall, alignment mismatch, or budget hit cleans up completely and returns non-zero so
 * GpuMemory::create() falls back transparently to the pageable path. */
IOReturn GpuMemory::allocateHuge2m(size_t bytes,unsigned bits)
{
    const uint64_t now_us=huge2mNowUs();
    const uint64_t until_us=__atomic_load_n(&gHuge2mBackoffUntilUs,__ATOMIC_RELAXED);
    if(now_us && until_us && now_us<until_us) {
        __atomic_fetch_add(&gHuge2mSkipBackoff,1ull,__ATOMIC_RELAXED);
        return kIOReturnNoResources;
    }
    const size_t full_chunks=bytes>>21;
    const size_t tail_bytes=bytes&(kHuge2mBytes-1u);
    const size_t total_chunks=full_chunks+(tail_bytes?1u:0u);
    if(!full_chunks || total_chunks>kHuge2mMaxChunks+1u)return kIOReturnNoResources;

    const uint64_t budget=__atomic_load_n(&gHuge2mBudgetBytes,__ATOMIC_ACQUIRE);
    uint64_t cur=__atomic_load_n(&gHuge2mLiveBytes,__ATOMIC_RELAXED);
    for(;;) {
        if(cur>budget || bytes>budget-cur) {
            __atomic_fetch_add(&gHuge2mSkipBudget,1ull,__ATOMIC_RELAXED);
            return kIOReturnNoResources;
        }
        if(__atomic_compare_exchange_n(&gHuge2mLiveBytes,&cur,cur+bytes,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
            break;
    }

    IOBufferMemoryDescriptor **parts=IONew(IOBufferMemoryDescriptor *,total_chunks);
    if(!parts) {
        __atomic_fetch_sub(&gHuge2mLiveBytes,bytes,__ATOMIC_RELAXED);
        return kIOReturnNoMemory;
    }
    for(size_t i=0;i<total_chunks;++i)parts[i]=nullptr;

    const uint64_t base_mask=(UINT64_C(1)<<bits)-1u;
    const size_t cpu_page=GpuCpuPageBytes();
    size_t prepared=0;
    IOReturn status=kIOReturnSuccess;
    for(size_t i=0;i<total_chunks;++i) {
        const bool is_huge=(i<full_chunks);
        const size_t chunk_bytes=is_huge?kHuge2mBytes:tail_bytes;
        IOOptionBits opts=IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryMapperNone);
        if(is_huge) {
            opts|=kIOMemoryPhysicallyContiguous;
            const uint64_t mask=base_mask&~uint64_t(kHuge2mBytes-1u);
            parts[i]=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,opts,chunk_bytes,mask);
        } else {
            /* Non-huge tail (< 2 MiB) needs no physical contiguity; avoid kmem_alloc_contig
             * compaction pressure. lookUpHuge2m() enforces every tail span PA < 2^bits. */
            parts[i]=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,opts,chunk_bytes,cpu_page);
        }
        if(!parts[i]) {status=kIOReturnNoMemory;break;}
        status=parts[i]->prepare();
        if(status!=kIOReturnSuccess)break;
        ++prepared;
        void *va=parts[i]->getBytesNoCopy();
        if(!va || (uintptr_t(va)%cpu_page) || parts[i]->getLength()!=chunk_bytes) {
            status=kIOReturnUnsupported;
            break;
        }
    }
    const uint64_t finish_us=huge2mNowUs();
    if(finish_us && now_us &&
       (status==kIOReturnNoMemory || (finish_us>now_us && (finish_us-now_us)>kHuge2mStallThresholdUs))) {
        __atomic_store_n(&gHuge2mBackoffUntilUs,finish_us+kHuge2mBackoffUs,__ATOMIC_RELAXED);
    }
    if(status!=kIOReturnSuccess) {
        for(size_t i=0;i<prepared;++i)parts[i]->complete(kIODirectionNone);
        for(size_t i=0;i<total_chunks;++i)if(parts[i])parts[i]->release();
        IODelete(parts,IOBufferMemoryDescriptor *,total_chunks);
        __atomic_fetch_sub(&gHuge2mLiveBytes,bytes,__ATOMIC_RELAXED);
        return status;
    }

    huge2m_parts_=parts;
    huge2m_part_count_=uint32_t(total_chunks);
    huge2m_full_chunks_=uint32_t(full_chunks);
    huge2m_bytes_=bytes;
    huge2m_purge_=GpuPurge::Keep;
    huge2m_needs_zero_=false;
    bytes_=bytes;
    alloc_bytes_=bytes;
    bits_=bits;
    wired_=true;
    spans_unique_cpu_pages_=true;

    status=lookUpHuge2m();
    if(status!=kIOReturnSuccess) {release();return status;}

    for(size_t i=0;i<total_chunks;++i) {
        void *va=huge2m_parts_[i]->getBytesNoCopy();
        const size_t chunk_bytes=huge2m_parts_[i]->getLength();
        memset(va,0,chunk_bytes);
        status=GpuCacheMaintain(va,chunk_bytes,GpuCacheClean);
        if(status!=kIOReturnSuccess) {release();return status;}
    }

    if(total_chunks==1u) {
        huge2m_parts_[0]->retain();
        shared_=huge2m_parts_[0];
    } else {
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
        IOMemoryDescriptor *list[kHuge2mMaxChunks+1u];
        for(size_t i=0;i<total_chunks;++i)list[i]=huge2m_parts_[i];
        shared_=IOMultiMemoryDescriptor::withDescriptors(list,UInt32(total_chunks),kIODirectionInOut,false);
        if(!shared_) {release();return kIOReturnNoMemory;}
#else
        huge2m_parts_[0]->retain();
        shared_=huge2m_parts_[0];
#endif
    }
    return kIOReturnSuccess;
}

IOReturn GpuMemory::create(size_t bytes,unsigned bits,bool cached,bool allow_huge2m)
{
    if(bytes_)return kIOReturnBusy;
    if(!sizeFits(bytes,bits) || !GpuCpuPagesFit())return kIOReturnBadArgument;
    const size_t cpu_page=GpuCpuPageBytes();
    if(bytes%cpu_page)return kIOReturnBadArgument;
    if(huge2mEnabled()) {
        if(!cached) {
            if(bytes>=kHuge2mBytes)__atomic_fetch_add(&gHuge2mSkipWc,1ull,__ATOMIC_RELAXED);
        } else if(!allow_huge2m) {
            if(bytes>=kHuge2mBytes)__atomic_fetch_add(&gHuge2mSkipUnbacked,1ull,__ATOMIC_RELAXED);
        } else if(bytes<kHuge2mBytes || bytes>kHuge2mMaxBoBytes) {
            __atomic_fetch_add(&gHuge2mSkipSize,1ull,__ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&gHuge2mTries,1ull,__ATOMIC_RELAXED);
            const IOReturn hst=allocateHuge2m(bytes,bits);
            if(hst==kIOReturnSuccess) {
                __atomic_fetch_add(&gHuge2mOk,1ull,__ATOMIC_RELAXED);
                return kIOReturnSuccess;
            }
            __atomic_fetch_add(&gHuge2mFallbacks,1ull,__ATOMIC_RELAXED);
        }
    }
    const IOOptionBits options=IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryMapperNone)|kIOMemoryPageable|kIOMemoryPurgeable|
        (cached?0:kIOMapWriteCombineCache);
    shared_=IOBufferMemoryDescriptor::inTaskWithOptions(nullptr,options,bytes,cpu_page);
    if(!shared_)return kIOReturnNoMemory;
    bytes_=bytes;alloc_bytes_=bytes;bits_=bits;pageable_wc_=!cached;spans_unique_cpu_pages_=true;
    return kIOReturnSuccess;
}

IOReturn GpuMemory::importTask(void *task,uint64_t address,size_t bytes,unsigned bits)
{
    if(bytes_)return kIOReturnBusy;
    if(!task || !address || address%GpuPageSize || !sizeFits(bytes,bits) || address>UINT64_MAX-bytes)return kIOReturnBadArgument;
    /* Memory the owner may only read (a mapped file, constant data) cannot be wired for writing. */
    static constexpr IODirection directions[]={kIODirectionInOut,kIODirectionOut};
    IOReturn status=kIOReturnNoMemory;
    for(const IODirection direction:directions) {
        /* Persistent: the descriptor holds the memory object itself, so the owner may unmap or replace the range. */
        IOMemoryDescriptor *pages=IOMemoryDescriptor::withAddressRange(address,bytes,
            IOOptionBits(direction)|IOOptionBits(kIOMemoryMapperNone)|kIOMemoryPersistent,static_cast<task_t>(task));
        if(!pages)continue;
        status=import(pages,0,bytes,bits);
        pages->release();
        if(!status)status=wire();
        if(!status) {read_only_=read_only_ || direction==kIODirectionOut;return kIOReturnSuccess;}
        release();
    }
    return status;
}

IOReturn GpuMemory::import(IOMemoryDescriptor *descriptor,size_t offset,size_t bytes,unsigned bits)
{
    if(bytes_)return kIOReturnBusy;
    if(!descriptor || offset%GpuPageSize || !sizeFits(bytes,bits) || offset>descriptor->getLength() ||
        bytes>descriptor->getLength()-offset)return kIOReturnBadArgument;
    descriptor->retain();
    shared_=descriptor;first_=offset;bytes_=bytes;alloc_bytes_=bytes;bits_=bits;
    return kIOReturnSuccess;
}

IOReturn GpuMemory::wire(GpuWireTiming *timing)
{
    if(wired_)return kIOReturnNotReady;
    const auto now=(timing && timing->now)?timing->now:nullptr;
    if(huge2m_parts_) {
        const uint64_t t0=now?now():0ull;
        uint32_t prepared=0;
        IOReturn status=kIOReturnSuccess;
        for(;prepared<huge2m_part_count_;++prepared) {
            status=huge2m_parts_[prepared]->prepare(kIODirectionNone);
            if(status)break;
        }
        const uint64_t t1=now?now():0ull;
        if(timing)timing->prepare_abs=t1-t0;
        if(status) {
            for(uint32_t i=0;i<prepared;++i)huge2m_parts_[i]->complete(kIODirectionNone);
            return status;
        }
        status=lookUpHuge2m();
        const uint64_t t2=now?now():0ull;
        if(timing)timing->segments_abs=t2-t1;
        if(status) {
            for(uint32_t i=0;i<huge2m_part_count_;++i)huge2m_parts_[i]->complete(kIODirectionNone);
            return status;
        }
        if(huge2m_needs_zero_) {
            for(uint32_t i=0;i<huge2m_part_count_;++i) {
                void *va=huge2m_parts_[i]->getBytesNoCopy();
                const size_t chunk_bytes=huge2m_parts_[i]->getLength();
                memset(va,0,chunk_bytes);
                status=GpuCacheMaintain(va,chunk_bytes,GpuCacheClean);
                if(status) {
                    forgetSpans();
                    for(uint32_t j=0;j<huge2m_part_count_;++j)huge2m_parts_[j]->complete(kIODirectionNone);
                    return status;
                }
            }
            huge2m_needs_zero_=false;
        }
        wired_=true;
        return kIOReturnSuccess;
    }
    if(!shared_)return kIOReturnNotReady;
    const uint64_t t0=now?now():0ull;
    /* Direction None is the descriptor's own. Memory another holder prepared for reading only refuses a prepare that may write. */
    IOReturn status=read_only_?kIOReturnNotWritable:shared_->prepare(kIODirectionNone);
    if(status && shared_->prepare(kIODirectionOut)==kIOReturnSuccess) {read_only_=true;status=kIOReturnSuccess;}
    const uint64_t t1=now?now():0ull;
    if(timing)timing->prepare_abs=t1-t0;
    if(status)return status;
    status=lookUp(shared_,false);
    const uint64_t t2=now?now():0ull;
    if(timing)timing->segments_abs=t2-t1;
    if(status) {shared_->complete(kIODirectionNone);return status;}
    if(pageable_wc_) {
        /* Guard against XNU leaving stale zero-fill cache lines or default pmap attributes
         * on newly wired write-combined pageable BOs (16 KiB host pages). GpuCacheReassertWriteCombined
         * runs O(N) for whole-CPU-page GpuBoNew allocations and clean-invalidates ONLY pages whose
         * pmap attribute was not already VM_WIMG_WCOMB, avoiding redundant full-buffer DC CIVAC sweeps. */
        uint32_t reset=0;
        (void)GpuCacheReassertWriteCombined(spans_,span_count_,&reset,spans_unique_cpu_pages_);
        if(reset) {
            wc_reasserted_=true;
            wc_cleaned_=true;
        }
    }
    wired_=true;
    return kIOReturnSuccess;
}

void GpuMemory::unwire()
{
    if(!wired_)return;
    wired_=false;
    if(wc_reasserted_ && spans_ && span_count_) {
        (void)GpuCacheRestoreDefault(spans_,span_count_,spans_unique_cpu_pages_);
        wc_reasserted_=false;
    }
    forgetSpans();
    if(huge2m_parts_) {
        for(uint32_t i=0;i<huge2m_part_count_;++i)
            if(huge2m_parts_[i])huge2m_parts_[i]->complete(kIODirectionNone);
    } else if(shared_) {
        shared_->complete(kIODirectionNone);
    } else if(buffer_) {
        buffer_->complete(kIODirectionNone);
    }
}

GpuPurge GpuMemory::purge(GpuPurge state)
{
    if(huge2m_parts_) {
        const GpuPurge before=huge2m_purge_;
        huge2m_purge_=state;
        if(state==GpuPurge::Empty)huge2m_needs_zero_=true;
        return before;
    }
    IOOptionBits before=kIOMemoryPurgeableNonVolatile;
    shared_->setPurgeable(state==GpuPurge::Keep?kIOMemoryPurgeableNonVolatile:state==GpuPurge::Volatile?kIOMemoryPurgeableVolatile:
        kIOMemoryPurgeableEmpty,&before);
    return before==kIOMemoryPurgeableEmpty?GpuPurge::Empty:before==kIOMemoryPurgeableVolatile?GpuPurge::Volatile:GpuPurge::Keep;
}

void GpuMemory::settlePurge()
{
    if(huge2m_parts_)return;
    IOOptionBits state=0;
    if(shared_->setPurgeable(kIOMemoryPurgeableKeepCurrent,&state)==kIOReturnSuccess && state==kIOMemoryPurgeableEmpty)
        shared_->setPurgeable(kIOMemoryPurgeableEmpty,&state);
}

void GpuMemory::release()
{
    if(write_combined_ && spans_ && span_count_)GpuCacheSetWriteCombined(spans_,span_count_,false,spans_unique_cpu_pages_);
    unwire();
    if(buffer_)buffer_->release();
    if(shared_)shared_->release();
    if(huge2m_parts_) {
        for(uint32_t i=0;i<huge2m_part_count_;++i)
            if(huge2m_parts_[i])huge2m_parts_[i]->release();
        IODelete(huge2m_parts_,IOBufferMemoryDescriptor *,huge2m_part_count_);
        huge2m_parts_=nullptr;
        huge2m_part_count_=0;
        huge2m_full_chunks_=0;
    }
    if(huge2m_bytes_) {
        __atomic_fetch_sub(&gHuge2mLiveBytes,huge2m_bytes_,__ATOMIC_RELAXED);
        huge2m_bytes_=0;
    }
    buffer_=nullptr;shared_=nullptr;mapping_=nullptr;
    bytes_=alloc_bytes_=first_=0;bits_=0;
    huge2m_purge_=GpuPurge::Keep;
    huge2m_needs_zero_=false;
    read_only_=write_combined_=pageable_wc_=wc_reasserted_=wc_cleaned_=spans_unique_cpu_pages_=false;
}
