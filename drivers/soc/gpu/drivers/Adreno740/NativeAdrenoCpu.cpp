/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
#include <kern/cpu_data.h>
#include <vm/vm_map.h>
#include <mach/vm_param.h>
#include <kern/clock.h>
#include <vm/memory_types.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
extern "C" int get_preemption_level(void);
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" boolean_t pmap_valid_address(uint64_t physical);
extern "C" void pmap_set_cache_attributes(ppnum_t pn,unsigned int cacheattr);
extern "C" unsigned int pmap_cache_attributes(ppnum_t pn);
struct NativeAdrenoUplPageInfo {
    ppnum_t phys_addr;
    uint32_t flags;
};
struct NativeAdrenoUnifiedPageList {
    struct {
        NativeAdrenoUplPageInfo *upl_info;
        unsigned int upl_size;
    } upl;
    unsigned int type;
};
/* Verified against xnu-12377.121.6 (osfmk/vm/pmap.h:476, osfmk/arm/pmap/pmap.c:10703,
 * osfmk/arm64/sptm/pmap/pmap.c:11135) and live k27-16k kernel.macho (_pmap_batch_set_cache_attributes
 * at 0xfffffff00bc5e7c8: reads x0=page_list, x1=cacheattr only; loads upl_info@[x0], upl_size@[x0+8],
 * type@[x0+16]). Public ABI takes 2 args; only the internal SPTM helper takes update_attr_table. */
static_assert(sizeof(NativeAdrenoUplPageInfo)==8,"upl_page_info size mismatch");
static_assert(offsetof(NativeAdrenoUnifiedPageList,upl)==0,"unified_page_list_t.upl offset mismatch");
static_assert(offsetof(NativeAdrenoUnifiedPageList,type)==16,"unified_page_list_t.type offset mismatch");
extern "C" void pmap_batch_set_cache_attributes(const NativeAdrenoUnifiedPageList *,unsigned int) __attribute__((weak));
/* Time and bytes of every CPU cache maintenance pass (the board page shows them per submission), and the pages user BOs made
 * write-combined: [0] ticks, [1] bytes, [2] longest pass in ticks, [3] passes, [4] write-combined pages now. */
extern "C" {volatile uint64_t native_adreno_cache_stats[5];}
/* Time spent checking and re-asserting write-combined page attributes (NativeAdrenoReassertWriteCombined), for the board page. */
extern "C" {volatile uint64_t native_adreno_reassert_ticks;}
extern "C" {volatile uint64_t native_adreno_maint_phase[8][2];}
void NativeAdrenoNotePhase(unsigned phase,size_t bytes)
{
    __atomic_fetch_add(&native_adreno_maint_phase[phase&7][0],1,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_maint_phase[phase&7][1],(bytes+1023)>>10,__ATOMIC_RELAXED);
}
size_t NativeAdrenoCpuPageBytes() {return page_size;}
/* The pmap's page number of a physical address: units of the kernel page (pa >> PAGE_SHIFT, 14 on macOS), not of 4 KiB. */
static inline ppnum_t cpuPage(uint64_t physical) {return (ppnum_t)(physical/page_size);}
bool NativeAdrenoQueryPageCacheAttr(uint64_t physical,unsigned int *attr_out)
{
    if(!attr_out || !pmap_valid_address(physical))return false;
    *attr_out=pmap_cache_attributes(cpuPage(physical));
    return true;
}
bool NativeAdrenoPagesUncached(const NativeAdrenoPhysicalSpan *spans,size_t count)
{
    if(!spans || !count)return false;
    for(size_t i=0;i<count;++i)
        for(uint64_t offset=0;offset<spans[i].bytes;offset+=4096) {
            const uint64_t page=spans[i].physical+offset;
            /* Unmanaged pages (device memory such as the firmware framebuffer) are never cached; adopted low DRAM IS managed by pmap. */
            if(!pmap_valid_address(page))continue;
            /* Write-combined, device, posted and real-time attributes all carry VM_MEM_NOT_CACHEABLE; write-through does not. */
            if(!(pmap_cache_attributes(cpuPage(page))&VM_MEM_NOT_CACHEABLE))return false;
        }
    return true;
}
static void noteMaintenance(uint64_t began,size_t bytes)
{
    const uint64_t ticks=mach_absolute_time()-began;
    __atomic_fetch_add(&native_adreno_cache_stats[0],ticks,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_cache_stats[1],bytes,__ATOMIC_RELAXED);
    __atomic_fetch_add(&native_adreno_cache_stats[3],1,__ATOMIC_RELAXED);
    uint64_t longest=__atomic_load_n(&native_adreno_cache_stats[2],__ATOMIC_RELAXED);
    while(ticks>longest && !__atomic_compare_exchange_n(&native_adreno_cache_stats[2],&longest,ticks,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
}

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{
    if(!out)return kIOReturnBadArgument;
    *out={};
    disable_preemption();
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(out->tcr));
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(out->ttbr0));
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(out->ttbr1));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(out->sctlr));
    out->kernel_page_bytes=page_size;
    out->kernel_map_page_bytes=vm_map_page_size(kernel_map);
    enable_preemption();
    /* The kernel's granule: 4 KiB (TG0 0, TG1 2) on iPadOS, 16 KiB (TG0 2, TG1 1) on macOS. The driver's own memory is 4 KiB-addressed
     * for the GPU either way; what depends on the CPU page goes through NativeAdrenoCpuPageBytes. */
    const unsigned tg0=(unsigned)((out->tcr>>14)&3),tg1=(unsigned)((out->tcr>>30)&3);
    const bool granule=out->kernel_page_bytes==4096?(tg0==0 && tg1==2):out->kernel_page_bytes==16384?(tg0==2 && tg1==1):false;
    bool native=out->kernel_page_bytes==page_size && out->kernel_map_page_bytes==page_size && granule &&
        (out->sctlr&1) && (out->ttbr1&UINT64_C(0x0000fffffffff000));
    return native?kIOReturnSuccess:kIOReturnUnsupported;
}
static IOReturn maintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    /* Whole owned pages avoid IVAC corruption of a neighbour's dirty line.
     * No Apple coherent-I/O shortcut is used for these noncoherent DMA paths.
     * Pin this CPU while reading its CTR and issuing a run of cache operations: runs of up to 64 pages, each closed by a DSB on the
     * core that issued it, so preemption stays off for a bounded time (xnu-12377 panics past 6.25 ms; the 1.5 GiB pool took 41 ms). */
    if(!mapping || !bytes || (((uintptr_t)mapping|bytes)&4095) ||
        bytes>UINTPTR_MAX-(uintptr_t)mapping || op>NativeAdrenoInvalidate || op<NativeAdrenoClean)
        return kIOReturnBadArgument;
    uintptr_t address=(uintptr_t)mapping;
    const uintptr_t end=address+bytes;
    while(address<end) {
        disable_preemption();
        uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
        size_t line=(size_t)4<<((ctr>>16)&15);
        if(line>4096) {enable_preemption();return kIOReturnUnsupported;}
        const uintptr_t stop=end-address>64*4096?address+64*4096:end;
        __asm__ volatile("dsb sy":::"memory");
        for(;address<stop;address+=line) {
            if(op==NativeAdrenoClean)__asm__ volatile("dc cvac, %0"::"r"(address):"memory");
            else if(op==NativeAdrenoCleanInvalidate)__asm__ volatile("dc civac, %0"::"r"(address):"memory");
            else __asm__ volatile("dc ivac, %0"::"r"(address):"memory");
        }
        __asm__ volatile("dsb sy":::"memory");
        enable_preemption();
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    const uint64_t began=mach_absolute_time();
    const IOReturn status=maintainOwnedPages(mapping,bytes,op);
    if(!status)noteMaintenance(began,bytes);
    return status;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || physical>UINT64_MAX-bytes || op>NativeAdrenoInvalidate || op<NativeAdrenoClean)
        return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    /* One barrier pair per run of up to 64 pages instead of per page (an imported 3048x2032 surface is 5952 pages): preemption stays off
     * for a bounded run, and the closing DSB on the issuing core completes every operation of that run. */
    for(size_t offset=0;offset<bytes;) {
        disable_preemption();
        uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
        const size_t line=(size_t)4<<((ctr>>16)&15);
        if(line>4096) {enable_preemption();return kIOReturnUnsupported;}
        __asm__ volatile("dsb sy":::"memory");
        for(unsigned run=0;run<64 && offset<bytes;++run,offset+=4096) {
            /* XNU tracks every managed page, including adopted low DRAM outside [gPhysBase, gPhysBase+gPhysSize), via pmap_valid_address
             * and maps it in the physical aperture (phystokv). Unmanaged pages (firmware framebuffer, MMIO, excluded holes) have no
             * aperture alias and are uncached. */
            const uint64_t page=physical+offset;
            if(!pmap_valid_address(page))continue;
            const vm_offset_t alias=phystokv(page);
            if(!alias) {__asm__ volatile("dsb sy":::"memory");enable_preemption();return kIOReturnUnsupported;}
            for(uintptr_t address=alias,end=alias+4096;address<end;address+=line) {
                if(op==NativeAdrenoClean)__asm__ volatile("dc cvac, %0"::"r"(address):"memory");
                else if(op==NativeAdrenoCleanInvalidate)__asm__ volatile("dc civac, %0"::"r"(address):"memory");
                else __asm__ volatile("dc ivac, %0"::"r"(address):"memory");
            }
        }
        __asm__ volatile("dsb sy":::"memory");
        enable_preemption();
    }
    noteMaintenance(began,bytes);
    return kIOReturnSuccess;
}
namespace {
struct NativeAdrenoCacheRange {
    uintptr_t address;
    size_t bytes;
};
template<NativeAdrenoCacheOperation Op>
void maintainRangeLines(const NativeAdrenoCacheRange *ranges,unsigned count,size_t line)
{
    for(unsigned i=0;i<count;++i) {
        const uintptr_t end=ranges[i].address+ranges[i].bytes;
        for(uintptr_t address=ranges[i].address;address<end;address+=line) {
            if constexpr(Op==NativeAdrenoClean)__asm__ volatile("dc cvac, %0"::"r"(address):"memory");
            else if constexpr(Op==NativeAdrenoCleanInvalidate)__asm__ volatile("dc civac, %0"::"r"(address):"memory");
            else __asm__ volatile("dc ivac, %0"::"r"(address):"memory");
        }
    }
}
IOReturn maintainPhysicalBatch(const NativeAdrenoCacheRange *ranges,unsigned count,NativeAdrenoCacheOperation op)
{
    if(!count)return kIOReturnSuccess;
    disable_preemption();
    uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
    const size_t line=(size_t)4<<((ctr>>16)&15);
    if(line>4096) {enable_preemption();return kIOReturnUnsupported;}
    __asm__ volatile("dsb sy":::"memory");
    if(op==NativeAdrenoClean)maintainRangeLines<NativeAdrenoClean>(ranges,count,line);
    else if(op==NativeAdrenoCleanInvalidate)maintainRangeLines<NativeAdrenoCleanInvalidate>(ranges,count,line);
    else maintainRangeLines<NativeAdrenoInvalidate>(ranges,count,line);
    __asm__ volatile("dsb sy":::"memory");
    enable_preemption();
    return kIOReturnSuccess;
}
IOReturn walkPhysicalSpans(const NativeAdrenoPhysicalSpan *spans,size_t count,size_t offset,size_t bytes,NativeAdrenoCacheOperation op)
{
    const size_t end=offset+bytes;
    NativeAdrenoCacheRange ranges[64];
    unsigned used=0;
    size_t batch_bytes=0;
    bool did_batch=false;
    constexpr size_t kMaxBatchBytes=64u*4096u;
    for(size_t i=0;i<count && offset<end;++i) {
        const NativeAdrenoPhysicalSpan &span=spans[i];
        if(!span.physical || !span.bytes || ((span.offset|span.physical|span.bytes)&4095) ||
            span.physical>UINT64_MAX-span.bytes || span.offset>offset)return kIOReturnBadArgument;
        uint64_t within=offset-span.offset;
        if(within>=span.bytes)continue;
        while(within<span.bytes && offset<end) {
            const uint64_t page=span.physical+within;
            if(pmap_valid_address(page)) {
                const uintptr_t alias=phystokv(page);
                if(!alias || alias>UINTPTR_MAX-4096u)return kIOReturnUnsupported;
                if(used>0 && ranges[used-1].address+ranges[used-1].bytes==alias) {
                    ranges[used-1].bytes+=4096u;
                } else {
                    ranges[used++]={alias,4096u};
                }
                batch_bytes+=4096u;
                if(used==64u || batch_bytes>=kMaxBatchBytes) {
                    const IOReturn status=maintainPhysicalBatch(ranges,used,op);
                    if(status)return status;
                    did_batch=true;
                    used=0;batch_bytes=0;
                }
            }
            within+=4096u;
            offset+=4096u;
        }
    }
    if(offset!=end)return kIOReturnBadArgument;
    if(used)return maintainPhysicalBatch(ranges,used,op);
    if(!did_batch)__asm__ volatile("dsb sy":::"memory");
    return kIOReturnSuccess;
}
struct ReadCleanJob {
    const NativeAdrenoPhysicalSpan *spans;
    size_t count,offset,bytes;
    IOReturn status;
};
thread_call_t gReadCleanWorker=nullptr;
bool gReadCleanWorkerBusy=false;
void runReadCleanTail(thread_call_param_t,thread_call_param_t context)
{
    auto &job=*static_cast<ReadCleanJob *>(context);
    job.status=walkPhysicalSpans(job.spans,job.count,job.offset,job.bytes,NativeAdrenoClean);
}
thread_call_t ensureReadCleanWorker()
{
    thread_call_t worker=__atomic_load_n(&gReadCleanWorker,__ATOMIC_ACQUIRE);
    if(worker)return worker;
    worker=thread_call_allocate_with_priority(runReadCleanTail,nullptr,THREAD_CALL_PRIORITY_USER);
    if(!worker)return nullptr;
    thread_call_t empty=nullptr;
    if(!__atomic_compare_exchange_n(&gReadCleanWorker,&empty,worker,false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE)) {
        thread_call_free(worker);
        return empty;
    }
    return worker;
}
}
IOReturn NativeAdrenoMaintainPhysicalSpans(const NativeAdrenoPhysicalSpan *spans,size_t count,size_t offset,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!spans || !count || !bytes || ((offset|bytes)&4095) || offset>SIZE_MAX-bytes || op>NativeAdrenoInvalidate || op<NativeAdrenoClean)
        return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    IOReturn status=kIOReturnSuccess;
    bool idle=false;
    if(op==NativeAdrenoClean && bytes>=2u*1024u*1024u && ml_get_interrupts_enabled() &&
        !ml_at_interrupt_context() && !get_preemption_level() &&
        __atomic_compare_exchange_n(&gReadCleanWorkerBusy,&idle,true,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
        thread_call_t worker=ensureReadCleanWorker();
        if(worker) {
            const size_t head=(bytes/2u)&~size_t(4095u);
            ReadCleanJob tail{spans,count,offset+head,bytes-head,kIOReturnNotReady};
            __asm__ volatile("dsb sy":::"memory");
            thread_call_enter1(worker,&tail);
            status=walkPhysicalSpans(spans,count,offset,head,op);
            if(thread_call_cancel_wait(worker)) {if(!status)runReadCleanTail(nullptr,&tail); else tail.status=status;}
            __atomic_store_n(&gReadCleanWorkerBusy,false,__ATOMIC_RELEASE);
            if(!status)status=tail.status;
        } else {
            __atomic_store_n(&gReadCleanWorkerBusy,false,__ATOMIC_RELEASE);
            status=walkPhysicalSpans(spans,count,offset,bytes,op);
        }
    } else {
        status=walkPhysicalSpans(spans,count,offset,bytes,op);
    }
    if(!status)noteMaintenance(began,bytes);
    return status;
}
/* A user BO's pages become Normal non-cacheable (write-combined) for every CPU mapping the pmap tracks: the kernel's own mapping and each
 * client view. The views did not get the cache mode their mapping asked for (int-070: Turnip's write-combine view left IB words in a CPU
 * cache line), but they do take the page's own attribute. That is the Linux msm model for its WC BOs: CPU writes reach DRAM, the GPU's
 * non-cacheable reads see them and CPU reads see GPU writes without per-submission maintenance. The physical aperture keeps its cacheable
 * block mapping on this kernel (no __ARM_PTE_PHYSMAP__); nothing writes through it, and the caller cleans and invalidates the pages first.
 * Before the pages go back to the VM they get the default attribute again. */
/* Check every 4 KiB page of every span before changing any cache attribute: accepts both the main DRAM window and adopted
 * outside low-RAM pages while rejecting reserved/excluded holes and unmanaged device memory. */
static bool managedCacheSpans(const NativeAdrenoPhysicalSpan *spans,size_t count,uint64_t *pages_out)
{
    if(!spans || !count)return false;
    uint64_t pages=0;
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoPhysicalSpan &span=spans[i];
        if(!span.bytes || ((span.physical|span.bytes)&4095) || span.physical>UINT64_MAX-span.bytes)return false;
        for(uint64_t offset=0;offset<span.bytes;offset+=4096)
            if(!pmap_valid_address(span.physical+offset))return false;
        pages+=span.bytes/4096;
    }
    if(pages_out)*pages_out=pages;
    return true;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool write_combined)
{
    uint64_t pages=0;
    if(!managedCacheSpans(spans,count,&pages))return kIOReturnBadArgument;
    if(page_size!=4096 && page_size!=16384)return kIOReturnUnsupported;
    const unsigned int attr=write_combined?VM_WIMG_WCOMB:VM_WIMG_USE_DEFAULT;
    /* Every kernel page the spans touch, once: on a 16 KiB kernel four 4 KiB pieces of a span share one attribute. The caller owns the whole
     * page (NativeAdrenoMemory allocates whole kernel pages). Batch deduplicated CPU page numbers through pmap_batch_set_cache_attributes
     * when available (bounded stack chunk of 256 pages, zero heap allocation). */
    const uint64_t mask=uint64_t(page_size-1);
    auto pageSeenBefore=[&](size_t spanIdx,ppnum_t pn)->bool {
        const uint64_t pa=uint64_t(pn)*page_size;
        for(size_t j=0;j<spanIdx;++j) {
            const uint64_t sStart=spans[j].physical&~mask;
            const uint64_t sEnd=spans[j].physical+spans[j].bytes;
            if(pa>=sStart && pa<sEnd)return true;
        }
        return false;
    };
    ppnum_t last=0;
    bool any=false,seenOutOfOrder=false;
    auto forEachUniqueCpuPage=[&](auto &&emit) {
        for(size_t i=0;i<count;++i) {
            const uint64_t end=spans[i].physical+spans[i].bytes;
            for(uint64_t page=spans[i].physical&~mask;;page+=page_size) {
                const ppnum_t pn=cpuPage(page);
                if(any) {
                    if(pn==last) {
                        if(end-page<=page_size)break;
                        continue;
                    }
                    if(pn<last)seenOutOfOrder=true;
                    if(seenOutOfOrder && pageSeenBefore(i,pn)) {
                        if(end-page<=page_size)break;
                        continue;
                    }
                }
                any=true;last=pn;
                emit(pn);
                if(end-page<=page_size)break;
            }
        }
    };
    if(pmap_batch_set_cache_attributes) {
        constexpr unsigned int kBatchChunk=64u;
        NativeAdrenoUplPageInfo chunk[kBatchChunk];
        unsigned int n=0;
        auto flushBatch=[&]() {
            if(!n)return;
            if(n==1u) {
                pmap_set_cache_attributes(chunk[0].phys_addr,attr);
            } else {
                NativeAdrenoUnifiedPageList batch{};
                batch.upl.upl_info=chunk;
                batch.upl.upl_size=n;
                batch.type=0u;
                pmap_batch_set_cache_attributes(&batch,attr);
            }
            n=0;
        };
        forEachUniqueCpuPage([&](ppnum_t pn) {
            chunk[n++]={pn,0u};
            if(n==kBatchChunk)flushBatch();
        });
        flushBatch();
    } else {
        forEachUniqueCpuPage([&](ppnum_t pn) {
            pmap_set_cache_attributes(pn,attr);
        });
    }
    if(write_combined)__atomic_fetch_add(&native_adreno_cache_stats[4],pages,__ATOMIC_RELAXED);
    else __atomic_fetch_sub(&native_adreno_cache_stats[4],pages,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{
    if(!reset || !managedCacheSpans(spans,count,nullptr))return kIOReturnBadArgument;
    const uint64_t began=mach_absolute_time();
    ppnum_t last=0;
    bool any=false;
    for(size_t i=0;i<count;++i) {
        const NativeAdrenoPhysicalSpan &span=spans[i];
        for(uint64_t page=span.physical&~(uint64_t)(page_size-1);page<span.physical+span.bytes;page+=page_size) {
            const ppnum_t pn=cpuPage(page);
            if(any && pn==last)continue;
            any=true;last=pn;
            /* From the default attribute the pmap also cleans and invalidates the page (pmap_sync_wimg), so lines a cacheable view
             * dirtied reach DRAM before the GPU reads it. */
            if((pmap_cache_attributes(pn)&VM_WIMG_MASK)!=VM_WIMG_WCOMB) {pmap_set_cache_attributes(pn,VM_WIMG_WCOMB);++*reset;}
        }
    }
    __atomic_fetch_add(&native_adreno_reassert_ticks,mach_absolute_time()-began,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoRestoreDefaultCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count)
{
    if(!managedCacheSpans(spans,count,nullptr))return kIOReturnBadArgument;
    ppnum_t last=0;
    bool any=false;
    for(size_t i=0;i<count;++i)
        for(uint64_t page=spans[i].physical&~(uint64_t)(page_size-1);page<spans[i].physical+spans[i].bytes;page+=page_size) {
            const ppnum_t pn=cpuPage(page);
            if(any && pn==last)continue;
            any=true;last=pn;
            /* pmap_cache_attributes returns VM_WIMG_DEFAULT (0x2), never the VM_WIMG_USE_DEFAULT (0x80) setter flag. */
            if((pmap_cache_attributes(pn)&VM_WIMG_MASK)!=VM_WIMG_DEFAULT)
                pmap_set_cache_attributes(pn,VM_WIMG_USE_DEFAULT);
        }
    return kIOReturnSuccess;
}
