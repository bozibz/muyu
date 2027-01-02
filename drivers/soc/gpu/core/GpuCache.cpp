/* SPDX-License-Identifier: MIT */
#include "GpuMemory.h"
#include <kern/cpu_data.h>
#include <mach/vm_param.h>
#include <stddef.h>
#include <vm/memory_types.h>
#include <vm/vm_map.h>
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
extern "C" int get_preemption_level(void);
#endif
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" boolean_t pmap_valid_address(uint64_t physical);
extern "C" void pmap_set_cache_attributes(ppnum_t pn,unsigned int cacheattr);
extern "C" unsigned int pmap_cache_attributes(ppnum_t pn);

/* Matches xnu-12377.121.6 unified_page_list_t / upl_page_info_t ABI verified in NativeAdrenoCpu.cpp
 * against live k27-16k kernel.macho (_pmap_batch_set_cache_attributes: x0=page_list, x1=cacheattr). */
struct GpuCacheUplPageInfo {
    ppnum_t phys_addr;
    uint32_t flags;
};
struct GpuCacheUnifiedPageList {
    struct {
        GpuCacheUplPageInfo *upl_info;
        unsigned int upl_size;
    } upl;
    unsigned int type;
};
static_assert(sizeof(GpuCacheUplPageInfo)==8,"upl_page_info size mismatch");
static_assert(offsetof(GpuCacheUnifiedPageList,upl)==0,"unified_page_list_t.upl offset mismatch");
static_assert(offsetof(GpuCacheUnifiedPageList,type)==16,"unified_page_list_t.type offset mismatch");

#if defined(ADRENO830_HOST_TEST) || defined(MUYU_GPU_CORE_HOST_TEST)
extern "C" void gpuHostCacheLineOp(uintptr_t va,size_t bytes,GpuCacheOperation op);
extern "C" {
using GpuCacheBatchPmapFn=void (*)(const GpuCacheUnifiedPageList *,unsigned int);
using GpuCacheParallelRunFn=void (*)(void (*worker)(void *),void **contexts,unsigned count);
/* Optional host-test hooks; nullptr exercises safe single-page / single-thread fallback paths. */
GpuCacheBatchPmapFn gpuHostBatchPmapFn=nullptr;
GpuCacheParallelRunFn gpuHostParallelDcFn=nullptr;
}
static inline bool gpuCacheHasBatchPmap() {return gpuHostBatchPmapFn!=nullptr;}
static inline void gpuCacheInvokeBatchPmap(const GpuCacheUnifiedPageList *list,unsigned int attr)
{
    gpuHostBatchPmapFn(list,attr);
}
#else
extern "C" void pmap_batch_set_cache_attributes(const GpuCacheUnifiedPageList *,unsigned int) __attribute__((weak));
static inline bool gpuCacheHasBatchPmap() {return pmap_batch_set_cache_attributes!=nullptr;}
static inline void gpuCacheInvokeBatchPmap(const GpuCacheUnifiedPageList *list,unsigned int attr)
{
    pmap_batch_set_cache_attributes(list,attr);
}
#endif

namespace {
constexpr size_t kParallelDc1WorkerBytes=512u*1024u;
constexpr size_t kParallelDc3WorkerBytes=2u*1024u*1024u;
constexpr unsigned kParallelDcMaxWorkers=3u;

struct GpuPmapBatch {
    static constexpr unsigned int kChunk=64u; /* 64 * 8 B = 512 B stack budget */
    GpuCacheUplPageInfo chunk[kChunk];
    unsigned int count=0u;
    unsigned int attr=0u;

    void flush()
    {
        if(!count)return;
        if(count==1u || !gpuCacheHasBatchPmap()) {
            for(unsigned int i=0;i<count;++i)
                pmap_set_cache_attributes(chunk[i].phys_addr,attr);
        } else {
            GpuCacheUnifiedPageList list{};
            list.upl.upl_info=chunk;
            list.upl.upl_size=count;
            list.type=0u;
            gpuCacheInvokeBatchPmap(&list,attr);
        }
        count=0u;
    }

    void push(ppnum_t pn)
    {
        if(!gpuCacheHasBatchPmap()) {
            pmap_set_cache_attributes(pn,attr);
            return;
        }
        chunk[count++]={pn,0u};
        if(count==kChunk)flush();
    }
};

struct GpuDcTask {
    void (*fn)(void *);
    void *ctx;
};

bool gParallelDcBusy=false;

#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
thread_call_t gParallelDcWorkers[kParallelDcMaxWorkers]={nullptr,nullptr,nullptr};

void runParallelDcWorker(thread_call_param_t,thread_call_param_t context)
{
    auto *task=static_cast<GpuDcTask *>(context);
    task->fn(task->ctx);
}

thread_call_t ensureParallelDcWorker(unsigned idx)
{
    if(idx>=kParallelDcMaxWorkers)return nullptr;
    thread_call_t worker=__atomic_load_n(&gParallelDcWorkers[idx],__ATOMIC_ACQUIRE);
    if(worker)return worker;
    worker=thread_call_allocate_with_priority(runParallelDcWorker,nullptr,THREAD_CALL_PRIORITY_HIGH);
    if(!worker)return nullptr;
    thread_call_t empty=nullptr;
    if(!__atomic_compare_exchange_n(&gParallelDcWorkers[idx],&empty,worker,false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE)) {
        thread_call_free(worker);
        return empty;
    }
    return worker;
}
#endif

static inline unsigned parallelDcDesiredWorkers(uint64_t total_bytes)
{
    if(total_bytes>=kParallelDc3WorkerBytes)return kParallelDcMaxWorkers;
    if(total_bytes>=kParallelDc1WorkerBytes)return 1u;
    return 0u;
}
} // namespace

size_t GpuCpuPageBytes() {return size_t(page_size);}

static inline ppnum_t gpuCpuPageNumber(uint64_t physical)
{
    return ppnum_t(physical/size_t(page_size));
}

bool GpuCpuPagesFit()
{
    const size_t cpu_page=GpuCpuPageBytes();
#if defined(ADRENO830_HOST_TEST) || defined(MUYU_GPU_CORE_HOST_TEST)
    return (cpu_page==4096u || cpu_page==16384u) && size_t(vm_map_page_size(kernel_map))==cpu_page;
#else
    uint64_t tcr=0;
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    const unsigned tg0=unsigned((tcr>>14)&3u),tg1=unsigned((tcr>>30)&3u);
    const bool granule=cpu_page==4096u?(tg0==0u && tg1==2u):cpu_page==16384u?(tg0==2u && tg1==1u):false;
    return granule && vm_map_page_size(kernel_map)==int(cpu_page);
#endif
}

static inline void gpuCacheMaintainSpanRange(uintptr_t start,size_t bytes,GpuCacheOperation op)
{
#if defined(ADRENO830_HOST_TEST) || defined(MUYU_GPU_CORE_HOST_TEST)
    gpuHostCacheLineOp(start,bytes,op);
#else
    uint64_t ctr=0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line=size_t(4)<<((ctr>>16)&15);
    const uintptr_t stop=start+bytes;
    __asm__ volatile("dsb sy" ::: "memory");
    for(uintptr_t at=start;at<stop;at+=line) {
        if(op==GpuCacheClean)__asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
        else if(op==GpuCacheCleanInvalidate)__asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

static void gpuCacheMaintainVirtualSlice(uintptr_t start,size_t bytes,GpuCacheOperation op)
{
    const uintptr_t end=start+bytes;
    /* 64 x 4 KiB pages at a time with the CPU pinned: the closing barrier completes the operations of the core that issued them,
     * and preemption stays off for a bounded time. */
    for(uintptr_t at=start;at<end;) {
        disable_preemption();
        const uintptr_t stop=end-at>64*GpuPageSize?at+64*GpuPageSize:end;
        gpuCacheMaintainSpanRange(at,size_t(stop-at),op);
        at=stop;
        enable_preemption();
    }
}

namespace {
struct VirtualDcJob {
    uintptr_t start;
    size_t bytes;
    GpuCacheOperation op;
};
void runVirtualDcJob(void *ctx)
{
    auto *j=static_cast<VirtualDcJob *>(ctx);
    gpuCacheMaintainVirtualSlice(j->start,j->bytes,j->op);
}

IOReturn gpuCacheMaintainPhysicalSlice(const GpuSpan *spans,size_t count,uint64_t slice_offset,uint64_t slice_bytes,GpuCacheOperation op)
{
    const size_t cpu_page=GpuCpuPageBytes();
    const bool cpu_multi=(cpu_page==16384u);
    const uint64_t cpu_mask=uint64_t(cpu_page-1);
    const uint64_t slice_end=slice_offset+slice_bytes;
    uint64_t span_pos=0;
    for(size_t i=0;i<count && span_pos<slice_end;++i) {
        const GpuSpan &s=spans[i];
        const uint64_t span_end=span_pos+s.bytes;
        if(span_end<=slice_offset) {
            span_pos=span_end;
            continue;
        }
        uint64_t at=(slice_offset>span_pos)?(slice_offset-span_pos):0ull;
        const uint64_t stop_in=(slice_end<span_end)?(slice_end-span_pos):s.bytes;
        while(at<stop_in) {
            disable_preemption();
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
            uint64_t ctr=0;
            __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
            const size_t line=size_t(4)<<((ctr>>16)&15);
            __asm__ volatile("dsb sy" ::: "memory");
#endif
            const uint64_t batch_limit=stop_in-at>64u*GpuPageSize?at+64u*GpuPageSize:stop_in;
            while(at<batch_limit) {
                const uint64_t page=s.physical+at;
                const size_t step=(cpu_multi && (page&cpu_mask)==0 && batch_limit-at>=cpu_page)?cpu_page:GpuPageSize;
                at+=step;
                if(!pmap_valid_address(page))continue;
                const vm_offset_t alias=phystokv(page);
                if(!alias) {
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
                    __asm__ volatile("dsb sy" ::: "memory");
#endif
                    enable_preemption();
                    return kIOReturnUnsupported;
                }
#if defined(ADRENO830_HOST_TEST) || defined(MUYU_GPU_CORE_HOST_TEST)
                gpuHostCacheLineOp(uintptr_t(alias),step,op);
#else
                for(uintptr_t va=alias,stop=alias+step;va<stop;va+=line) {
                    if(op==GpuCacheClean)__asm__ volatile("dc cvac, %0" :: "r"(va) : "memory");
                    else if(op==GpuCacheCleanInvalidate)__asm__ volatile("dc civac, %0" :: "r"(va) : "memory");
                    else __asm__ volatile("dc ivac, %0" :: "r"(va) : "memory");
                }
#endif
            }
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
            __asm__ volatile("dsb sy" ::: "memory");
#endif
            enable_preemption();
        }
        span_pos=span_end;
    }
    return kIOReturnSuccess;
}

struct PhysicalDcJob {
    const GpuSpan *spans;
    size_t count;
    uint64_t offset;
    uint64_t bytes;
    GpuCacheOperation op;
    IOReturn status;
};
void runPhysicalDcJob(void *ctx)
{
    auto *j=static_cast<PhysicalDcJob *>(ctx);
    j->status=gpuCacheMaintainPhysicalSlice(j->spans,j->count,j->offset,j->bytes,j->op);
}

/* Dispatches up to kParallelDcMaxWorkers tail jobs in parallel while caller executes headFn().
 * Falls back cleanly to single-threaded execution on contention, interrupt context, or preemption disabled. */
template<class HeadFn>
static void dispatchParallelDc(unsigned want_workers,void (*worker_fn)(void *),void **tail_ctxs,HeadFn &&head_fn)
{
    if(!want_workers) {
        head_fn();
        return;
    }
#if defined(ADRENO830_HOST_TEST) || defined(MUYU_GPU_CORE_HOST_TEST)
    bool idle=false;
    if(gpuHostParallelDcFn &&
       __atomic_compare_exchange_n(&gParallelDcBusy,&idle,true,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        /* Host test runner receives all tail contexts while caller runs head_fn in parallel or sequentially. */
        void *all_ctxs[kParallelDcMaxWorkers];
        for(unsigned w=0;w<want_workers;++w)all_ctxs[w]=tail_ctxs[w];
        head_fn();
        gpuHostParallelDcFn(worker_fn,all_ctxs,want_workers);
        __atomic_store_n(&gParallelDcBusy,false,__ATOMIC_RELEASE);
        return;
    }
    head_fn();
    for(unsigned w=0;w<want_workers;++w)worker_fn(tail_ctxs[w]);
#else
    bool idle=false;
    if(ml_get_interrupts_enabled() && !ml_at_interrupt_context() && !get_preemption_level() &&
       __atomic_compare_exchange_n(&gParallelDcBusy,&idle,true,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
        thread_call_t workers[kParallelDcMaxWorkers]={nullptr,nullptr,nullptr};
        unsigned n_workers=0;
        for(unsigned w=0;w<want_workers;++w) {
            thread_call_t tc=ensureParallelDcWorker(w);
            if(!tc)break;
            workers[n_workers++]=tc;
        }
        if(n_workers) {
            GpuDcTask tasks[kParallelDcMaxWorkers];
            for(unsigned w=0;w<n_workers;++w)tasks[w]={worker_fn,tail_ctxs[w]};
            __asm__ volatile("dsb sy" ::: "memory");
            for(unsigned w=0;w<n_workers;++w)thread_call_enter1(workers[w],&tasks[w]);
            head_fn();
            for(unsigned w=n_workers;w<want_workers;++w)worker_fn(tail_ctxs[w]);
            for(unsigned w=0;w<n_workers;++w) {
                if(thread_call_cancel_wait(workers[w]))worker_fn(tail_ctxs[w]);
            }
            __atomic_store_n(&gParallelDcBusy,false,__ATOMIC_RELEASE);
            return;
        }
        __atomic_store_n(&gParallelDcBusy,false,__ATOMIC_RELEASE);
    }
    head_fn();
    for(unsigned w=0;w<want_workers;++w)worker_fn(tail_ctxs[w]);
#endif
}
} // namespace

IOReturn GpuCacheMaintain(void *mapping,size_t bytes,GpuCacheOperation op)
{
    if(!mapping || !bytes || (uintptr_t(mapping)|bytes)%GpuPageSize || bytes>UINTPTR_MAX-uintptr_t(mapping))
        return kIOReturnBadArgument;
    const unsigned want_workers=parallelDcDesiredWorkers(bytes);
    if(!want_workers) {
        gpuCacheMaintainVirtualSlice(uintptr_t(mapping),bytes,op);
        return kIOReturnSuccess;
    }
    const size_t cpu_page=GpuCpuPageBytes();
    const size_t align=(cpu_page==4096u || cpu_page==16384u)?cpu_page:GpuPageSize;
    const unsigned parts=want_workers+1u;
    const size_t chunk=(bytes/parts)&~(align-1u);
    VirtualDcJob jobs[kParallelDcMaxWorkers];
    void *ctxs[kParallelDcMaxWorkers];
    size_t cur=chunk;
    for(unsigned w=0;w<want_workers;++w) {
        const size_t len=(w+1u==want_workers)?(bytes-cur):chunk;
        jobs[w]={uintptr_t(mapping)+cur,len,op};
        ctxs[w]=&jobs[w];
        cur+=len;
    }
    dispatchParallelDc(want_workers,runVirtualDcJob,ctxs,[&]() {
        gpuCacheMaintainVirtualSlice(uintptr_t(mapping),chunk,op);
    });
    return kIOReturnSuccess;
}

IOReturn GpuCacheMaintainPhysical(const GpuSpan *spans,size_t count,GpuCacheOperation op)
{
    if(!spans || !count)return kIOReturnBadArgument;
    uint64_t total_bytes=0;
    for(size_t i=0;i<count;++i) {
        const GpuSpan &s=spans[i];
        if(!s.physical || !s.bytes || ((s.physical|s.bytes)%GpuPageSize) ||
           s.physical>UINT64_MAX-s.bytes || s.bytes>UINT64_MAX-total_bytes)
            return kIOReturnBadArgument;
        total_bytes+=s.bytes;
    }
    const unsigned want_workers=parallelDcDesiredWorkers(total_bytes);
    if(!want_workers)
        return gpuCacheMaintainPhysicalSlice(spans,count,0ull,total_bytes,op);
    const size_t cpu_page=GpuCpuPageBytes();
    const size_t align=(cpu_page==4096u || cpu_page==16384u)?cpu_page:GpuPageSize;
    const unsigned parts=want_workers+1u;
    const uint64_t chunk=(total_bytes/parts)&~uint64_t(align-1u);
    PhysicalDcJob jobs[kParallelDcMaxWorkers];
    void *ctxs[kParallelDcMaxWorkers];
    uint64_t cur=chunk;
    for(unsigned w=0;w<want_workers;++w) {
        const uint64_t len=(w+1u==want_workers)?(total_bytes-cur):chunk;
        jobs[w]={spans,count,cur,len,op,kIOReturnNotReady};
        ctxs[w]=&jobs[w];
        cur+=len;
    }
    IOReturn status=kIOReturnSuccess;
    dispatchParallelDc(want_workers,runPhysicalDcJob,ctxs,[&]() {
        status=gpuCacheMaintainPhysicalSlice(spans,count,0ull,chunk,op);
    });
    for(unsigned w=0;w<want_workers;++w)
        if(!status && jobs[w].status)status=jobs[w].status;
    return status;
}

static bool gpuSpansValidManaged(const GpuSpan *spans,size_t count)
{
    if(!spans || !count)return false;
    const size_t cpu_page=GpuCpuPageBytes();
    const size_t step=(cpu_page==4096u || cpu_page==16384u)?cpu_page:GpuPageSize;
    const uint64_t mask=uint64_t(step-1);
    for(size_t i=0;i<count;++i) {
        const uint64_t start=spans[i].physical,bytes=spans[i].bytes;
        if(!bytes || ((start|bytes)%GpuPageSize) || start>UINT64_MAX-bytes)
            return false;
        const uint64_t end=start+bytes;
        for(uint64_t page=start&~mask;;page+=step) {
            const uint64_t check_pa=page<start?start:page;
            if(!pmap_valid_address(check_pa))return false;
            if(end-page<=step)break;
        }
    }
    return true;
}

template<class Fn>
static void forEachUniqueCpuPage(const GpuSpan *spans,size_t count,bool spans_unique_cpu_pages,Fn &&fn)
{
    const size_t cpu_page=GpuCpuPageBytes();
    const uint64_t mask=uint64_t(cpu_page-1);
    if(spans_unique_cpu_pages) {
        /* Fast O(N) path for GpuBoNew / kernel descriptors that own whole non-overlapping CPU pages. */
        ppnum_t last=0;
        bool any=false;
        for(size_t i=0;i<count;++i) {
            const uint64_t end=spans[i].physical+spans[i].bytes;
            for(uint64_t page=spans[i].physical&~mask;;page+=cpu_page) {
                const ppnum_t pn=gpuCpuPageNumber(page);
                if(!any || pn!=last) {
                    any=true;last=pn;
                    fn(pn);
                }
                if(end-page<=cpu_page)break;
            }
        }
        return;
    }
    auto seenBefore=[&](size_t span_idx,ppnum_t pn)->bool {
        const uint64_t pa=uint64_t(pn)*cpu_page;
        for(size_t j=0;j<span_idx;++j) {
            const uint64_t s_start=spans[j].physical&~mask;
            const uint64_t s_end=spans[j].physical+spans[j].bytes;
            if(pa>=s_start && pa<s_end)return true;
        }
        return false;
    };
    ppnum_t last=0;
    bool any=false,out_of_order=false;
    for(size_t i=0;i<count;++i) {
        const uint64_t end=spans[i].physical+spans[i].bytes;
        for(uint64_t page=spans[i].physical&~mask;;page+=cpu_page) {
            const ppnum_t pn=gpuCpuPageNumber(page);
            if(any) {
                if(pn==last) {if(end-page<=cpu_page)break;continue;}
                if(pn<last)out_of_order=true;
                if(out_of_order && seenBefore(i,pn)) {if(end-page<=cpu_page)break;continue;}
            }
            any=true;last=pn;
            fn(pn);
            if(end-page<=cpu_page)break;
        }
    }
}

IOReturn GpuCacheSetWriteCombined(const GpuSpan *spans,size_t count,bool write_combined,bool spans_unique_cpu_pages)
{
    const size_t cpu_page=GpuCpuPageBytes();
    if(cpu_page!=4096u && cpu_page!=16384u)return kIOReturnUnsupported;
    if(!gpuSpansValidManaged(spans,count))return kIOReturnBadArgument;
    GpuPmapBatch batch{};
    batch.attr=write_combined?VM_WIMG_WCOMB:VM_WIMG_USE_DEFAULT;
    forEachUniqueCpuPage(spans,count,spans_unique_cpu_pages,[&](ppnum_t pn) {batch.push(pn);});
    batch.flush();
    return kIOReturnSuccess;
}

IOReturn GpuCacheReassertWriteCombined(const GpuSpan *spans,size_t count,uint32_t *reset,bool spans_unique_cpu_pages)
{
    if(!reset)return kIOReturnBadArgument;
    const size_t cpu_page=GpuCpuPageBytes();
    if(cpu_page!=4096u && cpu_page!=16384u)return kIOReturnUnsupported;
    if(!gpuSpansValidManaged(spans,count))return kIOReturnBadArgument;
    /* Batch drifted WC pmap attribute updates (pmap_batch_set_cache_attributes) and
     * clean-invalidates in 64-page chunks with a single disable_preemption() + dsb sy per chunk. */
    constexpr size_t kBatchPages=64u;
    GpuPmapBatch pmap_batch{};
    pmap_batch.attr=VM_WIMG_WCOMB;
    uintptr_t batch[kBatchPages];
    size_t batch_n=0u;
    auto flushBatch=[&]() {
        pmap_batch.flush();
        if(!batch_n)return;
        disable_preemption();
#if defined(ADRENO830_HOST_TEST) || defined(MUYU_GPU_CORE_HOST_TEST)
        for(size_t k=0;k<batch_n;++k)gpuHostCacheLineOp(batch[k],cpu_page,GpuCacheCleanInvalidate);
#else
        uint64_t ctr=0;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        const size_t line=size_t(4)<<((ctr>>16)&15);
        __asm__ volatile("dsb sy" ::: "memory");
        for(size_t k=0;k<batch_n;++k) {
            const uintptr_t stop=batch[k]+cpu_page;
            for(uintptr_t va=batch[k];va<stop;va+=line)
                __asm__ volatile("dc civac, %0" :: "r"(va) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
#endif
        enable_preemption();
        batch_n=0u;
    };
    forEachUniqueCpuPage(spans,count,spans_unique_cpu_pages,[&](ppnum_t pn) {
        if((pmap_cache_attributes(pn)&VM_WIMG_MASK)!=VM_WIMG_WCOMB) {
            pmap_batch.push(pn);
            const uint64_t pa=uint64_t(pn)*uint64_t(cpu_page);
            if(pmap_valid_address(pa)) {
                const vm_offset_t alias=phystokv(pa);
                if(alias) {
                    batch[batch_n++]=uintptr_t(alias);
                    if(batch_n==kBatchPages)flushBatch();
                }
            }
            ++*reset;
        }
    });
    flushBatch();
    return kIOReturnSuccess;
}

IOReturn GpuCacheRestoreDefault(const GpuSpan *spans,size_t count,bool spans_unique_cpu_pages)
{
    const size_t cpu_page=GpuCpuPageBytes();
    if(cpu_page!=4096u && cpu_page!=16384u)return kIOReturnUnsupported;
    if(!gpuSpansValidManaged(spans,count))return kIOReturnBadArgument;
    GpuPmapBatch batch{};
    batch.attr=VM_WIMG_USE_DEFAULT;
    forEachUniqueCpuPage(spans,count,spans_unique_cpu_pages,[&](ppnum_t pn) {
        if((pmap_cache_attributes(pn)&VM_WIMG_MASK)!=VM_WIMG_DEFAULT)
            batch.push(pn);
    });
    batch.flush();
    return kIOReturnSuccess;
}

bool GpuPagesUncached(const GpuSpan *spans,size_t count)
{
    if(!spans || !count)return false;
    const size_t cpu_page=GpuCpuPageBytes();
    const size_t step=(cpu_page==4096u || cpu_page==16384u)?cpu_page:GpuPageSize;
    const uint64_t mask=uint64_t(step-1);
    ppnum_t last=0;
    bool any=false;
    for(size_t i=0;i<count;++i) {
        const uint64_t start=spans[i].physical,bytes=spans[i].bytes;
        if(!bytes || ((start|bytes)%GpuPageSize) || start>UINT64_MAX-bytes)return false;
        const uint64_t end=start+bytes;
        for(uint64_t page=start&~mask;;page+=step) {
            const ppnum_t pn=gpuCpuPageNumber(page);
            if(!any || pn!=last) {
                any=true;last=pn;
                const uint64_t check_pa=page<start?start:page;
                if(pmap_valid_address(check_pa) && !(pmap_cache_attributes(pn)&VM_MEM_NOT_CACHEABLE))return false;
            }
            if(end-page<=step)break;
        }
    }
    return true;
}
