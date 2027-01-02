/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
/* Where a call that never returns is stuck: the free/unmap/release path stores a stage number here, the board page shows it. */
extern "C" {volatile uint32_t native_adreno_trace_stage;}
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
extern "C" boolean_t PE_parse_boot_argn(const char *,void *,int);

static bool outputWidth(unsigned bits)
{return bits==32 || bits==36 || bits==40 || bits==42 || bits==44 || bits==48;}
/* Where the last import stopped (10..19, 19 = done), and for a refused page the physical address and offset: the board log shows them. */
enum : IOReturn {kNativeAdrenoProtectionFailure=2};   /* KERN_PROTECTION_FAILURE, as prepare() reports a range that cannot be wired for writing */
extern "C" {volatile uint32_t native_adreno_import_stage;volatile uint64_t native_adreno_import_fail_pa,native_adreno_import_fail_offset;}
/* BO memory for the board log: [0] user BOs from the system (allocateSystem), [1] their spans, [2] refused, [3] the last refusal's status,
 * [4] MiB of them live, [5] the peak, [6] kernel-mapped BOs (allocate), [7] import spans. */
extern "C" {volatile uint32_t native_adreno_bo_memory[8];}
/* Contiguous BO runs: [0] made, [1] refused by the free memory (those BOs fell back to pageable pages). */
extern "C" {volatile uint32_t native_adreno_bo_contig[2];}
namespace {
uint64_t systemBytes,systemPeak;
bool pressure;
void noteSystem(int64_t bytes)
{
    const uint64_t cur=__atomic_add_fetch(&systemBytes,static_cast<uint64_t>(bytes),__ATOMIC_RELAXED);
    uint64_t peak=__atomic_load_n(&systemPeak,__ATOMIC_RELAXED);
    while(cur>peak && !__atomic_compare_exchange_n(&systemPeak,&peak,cur,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    if(cur>peak)peak=cur;
    __atomic_store_n(&native_adreno_bo_memory[4],(uint32_t)(cur>>20),__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_bo_memory[5],(uint32_t)(peak>>20),__ATOMIC_RELAXED);
}
}
bool NativeAdrenoMemory::memoryPressure() {return __atomic_load_n(&pressure,__ATOMIC_ACQUIRE);}
/* Which DRAM pages this driver's own BOs hold, a bit a page over the kernel's physical range: an import (another task's pages) aliases
 * one of them only where a bit is set, so proving an import exclusive costs its own pages, not the ranges mapped so far (every BO is
 * scattered pages: a pairwise check over them ran out of budget on each import). Made on first use; without it every page counts as
 * owned (the full alias check). */
extern "C" uint64_t gPhysBase,gPhysSize;
extern "C" uint64_t vm_outside_first_phys __attribute__((weak_import));
extern "C" uint64_t vm_outside_last_phys __attribute__((weak_import));
namespace {
uint64_t *ownedBits;
uint64_t *ownedOutsideBits;
uint64_t ownedOutsideBase,ownedOutsideSize;
bool ownedOutsideFailed;
bool ownedOtherSeen;
uint64_t *ownedMap()
{
    static unsigned state;
    if(__atomic_load_n(&state,__ATOMIC_ACQUIRE)==2)return ownedBits;
    unsigned idle=0;
    if(__atomic_compare_exchange_n(&state,&idle,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        if(gPhysSize)ownedBits=static_cast<uint64_t *>(IOMallocZero((size_t)((gPhysSize/4096+63)/64*8)));
        if(&vm_outside_first_phys && &vm_outside_last_phys && vm_outside_last_phys>vm_outside_first_phys) {
            ownedOutsideBase=vm_outside_first_phys;
            ownedOutsideSize=vm_outside_last_phys-vm_outside_first_phys;
            ownedOutsideBits=static_cast<uint64_t *>(IOMallocZero((size_t)((ownedOutsideSize/4096+63)/64*8)));
            if(!ownedOutsideBits)ownedOutsideFailed=true;
        }
        __atomic_store_n(&state,2u,__ATOMIC_RELEASE);
    } else {
        // The initializer allocates memory and can sleep.
        while(__atomic_load_n(&state,__ATOMIC_ACQUIRE)!=2)IOSleep(1); // no-poll-exempt: one-time boot init barrier while ownedMap() allocates
    }
    return ownedBits;
}
void noteOwned(const NativeAdrenoPhysicalSpan *spans,size_t count,bool owned)
{
    uint64_t *bits=ownedMap();
    if(!bits)return;
    /* allocate() and allocateSystem() own complete CPU pages (NativeAdrenoRoundCpuPage(bytes)),
     * so mark/clear the full CPU-page-aligned range even when the GPU-visible span is a 4 KiB multiple. */
    const uint64_t cpu=NativeAdrenoCpuPageBytes();
    const uint64_t mask=(cpu>=4096 && (cpu&(cpu-1))==0)?(cpu-1):4095;
    for(size_t i=0;i<count;++i) {
        const uint64_t spanEnd=spans[i].physical+spans[i].bytes;
        const uint64_t end=spanEnd<=UINT64_MAX-mask?(spanEnd+mask)&~mask:spanEnd;
        for(uint64_t page=spans[i].physical&~mask;page<end;page+=4096) {
            if(page>=gPhysBase && page-gPhysBase<gPhysSize) {
                const uint64_t at=(page-gPhysBase)/4096,bit=UINT64_C(1)<<(at%64);
                if(owned)__atomic_fetch_or(&bits[at/64],bit,__ATOMIC_RELAXED);else __atomic_fetch_and(&bits[at/64],~bit,__ATOMIC_RELAXED);
            } else if(ownedOutsideBits && page>=ownedOutsideBase && page-ownedOutsideBase<ownedOutsideSize) {
                const uint64_t at=(page-ownedOutsideBase)/4096,bit=UINT64_C(1)<<(at%64);
                if(owned)__atomic_fetch_or(&ownedOutsideBits[at/64],bit,__ATOMIC_RELAXED);else __atomic_fetch_and(&ownedOutsideBits[at/64],~bit,__ATOMIC_RELAXED);
            } else if(owned) {
                __atomic_store_n(&ownedOtherSeen,true,__ATOMIC_RELEASE);
            }
        }
    }
}
}
bool NativeAdrenoMemory::ownsAnyPage(const NativeAdrenoPhysicalSpan *spans,size_t count)
{
    const uint64_t *bits=ownedMap();
    if(!bits)return true;
    for(size_t i=0;i<count;++i)for(uint64_t page=spans[i].physical;page<spans[i].physical+spans[i].bytes;page+=4096) {
        if(page>=gPhysBase && page-gPhysBase<gPhysSize) {
            const uint64_t at=(page-gPhysBase)/4096;
            if(__atomic_load_n(&bits[at/64],__ATOMIC_RELAXED)>>(at%64)&1)return true;
        } else if(ownedOutsideBits && page>=ownedOutsideBase && page-ownedOutsideBase<ownedOutsideSize) {
            const uint64_t at=(page-ownedOutsideBase)/4096;
            if(__atomic_load_n(&ownedOutsideBits[at/64],__ATOMIC_RELAXED)>>(at%64)&1)return true;
        } else if((ownedOutsideFailed && page>=ownedOutsideBase && page-ownedOutsideBase<ownedOutsideSize) ||
                  __atomic_load_n(&ownedOtherSeen,__ATOMIC_ACQUIRE)) {
            return true;
        }
    }
    return false;
}
/* The descriptor's pages as spans (neighbours merged), each below `limit` and, for a contiguous allocation, following the first. */
IOReturn NativeAdrenoMemory::takeSegments(IOBufferMemoryDescriptor *descriptor,size_t bytes,uint64_t limit,bool contiguous)
{
    span_capacity_=bytes/4096;
    spans_=IONewData(NativeAdrenoPhysicalSpan,span_capacity_);
    if(!spans_)return kIOReturnNoMemory;
    for(size_t offset=0;offset<bytes;) {
        IOByteCount length=0;
        addr64_t physical=descriptor->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096)return kIOReturnUnsupported;
        size_t step=static_cast<size_t>(length);
        if(step>bytes-offset)step=bytes-offset;
        step&=~size_t(4095);
        if(!step || physical>=limit || step>limit-physical)return kIOReturnUnsupported;
        if(contiguous && offset && physical!=spans_[0].physical+offset)return kIOReturnUnsupported;
        if(span_count_ && physical==spans_[span_count_-1].physical+spans_[span_count_-1].bytes)
            spans_[span_count_-1].bytes+=step;
        else spans_[span_count_++]={offset,physical,step};
        offset+=step;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::allocate(size_t bytes,unsigned bits,bool contiguous,size_t budget)
{
    if(descriptor_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || !budget)
        return kIOReturnBadArgument;
    if(bytes>budget)return kIOReturnNoResources;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    uint64_t limit=UINT64_C(1)<<bits;
    IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    if(contiguous)options|=kIOMemoryPhysicallyContiguous;
    /* Whole kernel pages, aligned to them (the mask's low zero bits are the alignment): makeWriteCombined changes their attribute. */
    const size_t whole=NativeAdrenoRoundCpuPage(bytes);
    descriptor_=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,whole,(limit-1)&~(uint64_t)(NativeAdrenoCpuPageBytes()-1));
    if(!descriptor_)return kIOReturnNoMemory;
    status=descriptor_->prepare();
    if(status!=kIOReturnSuccess) {descriptor_->release();descriptor_=nullptr;return status;}
    prepared_=true;bytes_=bytes;mapping_=descriptor_->getBytesNoCopy();
    status=kIOReturnUnsupported;
    if(!mapping_ || ((uintptr_t)mapping_&4095) || bytes>UINTPTR_MAX-(uintptr_t)mapping_ ||
        descriptor_->getLength()!=whole)goto failed;
    status=takeSegments(descriptor_,bytes,limit,contiguous);
    if(status!=kIOReturnSuccess)goto failed;
    bzero(mapping_,whole);
    status=NativeAdrenoMaintainOwnedPages(mapping_,whole,NativeAdrenoClean);
    if(status!=kIOReturnSuccess)goto failed;
    NativeAdrenoNotePhase(NativeAdrenoPhaseAllocate,bytes);
    noteOwned(spans_,span_count_,true);owned_=true;
    __atomic_add_fetch(&native_adreno_bo_memory[6],1u,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
failed:
    /* release() deliberately retains descriptor/metadata if complete fails.
     * Preserve the allocation's original failure instead of reporting cleanup
     * as success. No object has been exposed to a GPU or userspace yet. */
    (void)release();return status;
}
/* uke: system write-combined BOs whose zero fill was written back and invalidated at allocation: [0] BOs, [1] 4 KiB pages. */
extern "C" {volatile uint32_t native_uke_wc_zero_fill[2];}
/* Failures of NativeAdrenoReassertWriteCombined in allocateSystem: [0] count, [1] last IOReturn status. */
extern "C" {volatile uint32_t native_adreno_wc_reassert_fail[2];}
/* No task: the memory is mapped nowhere until a client view maps it. The cache mode is the memory entry's, so every mapping of it (the
 * client views) and the pages themselves take it. */
static IOBufferMemoryDescriptor *systemDescriptor(size_t bytes,bool write_combined,uint64_t *made=nullptr,uint64_t *wired=nullptr,
    bool *reassert_eligible=nullptr)
{
    if(reassert_eligible)*reassert_eligible=false;
    IOOptionBits options=static_cast<IOOptionBits>(kIODirectionInOut)|static_cast<IOOptionBits>(kIOMemoryMapperNone)|
        static_cast<IOOptionBits>(kIOMemoryPageable);
    if(write_combined)options|=kIOMapWriteCombineCache;
    /* Pageable pages arrive one by one (a BO averaged 69 spans); from `sheng-gpu-bo-contig` KiB up to 128 KiB a BO first asks for one
     * physically contiguous run (one span, one table walk), and a request the free memory cannot serve falls back to pageable pages.
     * A contiguous request the kernel cannot serve scans every free page before it gives up: in ibb10331f24 124 such searches (0.1 to
     * 64 MiB) took 163 ms each at the median and 21.7 s in all, synchronously in the caller (the render server's and the widget
     * renderer's allocations, the stalls at an app launch and on the widget page), while every success was 64 to 128 KiB. So larger
     * BOs never ask, and after a failure no request of that size or larger asks again for 5 s. */
    static uint32_t contigKiB=UINT32_MAX;
    uint32_t ck=__atomic_load_n(&contigKiB,__ATOMIC_RELAXED);
    if(ck==UINT32_MAX) {
        ck=0;PE_parse_boot_argn("sheng-gpu-bo-contig",&ck,sizeof ck);
        __atomic_store_n(&contigKiB,ck,__ATOMIC_RELAXED);
    }
    static const size_t contigMax=size_t(128)*1024;
    static size_t failedBytes=0;
    static uint64_t failedAt=0,backoff=0;
    uint64_t bo=__atomic_load_n(&backoff,__ATOMIC_RELAXED);
    if(!bo) {
        nanoseconds_to_absolutetime(UINT64_C(5000000000),&bo);
        __atomic_store_n(&backoff,bo,__ATOMIC_RELAXED);
    }
    const uint64_t now=mach_absolute_time();
    size_t fb=__atomic_load_n(&failedBytes,__ATOMIC_ACQUIRE);
    const uint64_t fa=__atomic_load_n(&failedAt,__ATOMIC_RELAXED);
    if(fb && now>=fa && now-fa>=bo) {
        __atomic_store_n(&failedBytes,size_t(0),__ATOMIC_RELEASE);
        fb=0;
    }
    if(ck && bytes>=size_t(ck)*1024 && bytes<=contigMax && !(fb && bytes>=fb)) {
        IOBufferMemoryDescriptor *run=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(nullptr,
            (options&~static_cast<IOOptionBits>(kIOMemoryPageable))|static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            NativeAdrenoRoundCpuPage(bytes),UINT64_C(0xfffffffff000)&~(uint64_t)(NativeAdrenoCpuPageBytes()-1));
        if(run && run->prepare()==kIOReturnSuccess) {
            __atomic_fetch_add(&native_adreno_bo_contig[0],1u,__ATOMIC_RELAXED);
            if(reassert_eligible)*reassert_eligible=true;
            return run;
        }
        if(run)run->release();
        __atomic_fetch_add(&native_adreno_bo_contig[1],1u,__ATOMIC_RELAXED);
        __atomic_store_n(&failedAt,now,__ATOMIC_RELAXED);
        size_t cur=__atomic_load_n(&failedBytes,__ATOMIC_RELAXED);
        while((!cur || bytes<cur) && !__atomic_compare_exchange_n(&failedBytes,&cur,bytes,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) {}
    }
    IOBufferMemoryDescriptor *descriptor=IOBufferMemoryDescriptor::inTaskWithOptions(nullptr,options,NativeAdrenoRoundCpuPage(bytes),
        NativeAdrenoCpuPageBytes());
    if(made)*made=mach_absolute_time();
    if(descriptor && descriptor->prepare()!=kIOReturnSuccess) {descriptor->release();descriptor=nullptr;}
    if(wired)*wired=mach_absolute_time();
    return descriptor;
}
static IOReturn cleanDescriptorPages(IOBufferMemoryDescriptor *descriptor,size_t whole,bool write_combined)
{
    const NativeAdrenoCacheOperation op=write_combined?NativeAdrenoCleanInvalidate:NativeAdrenoClean;
    for(size_t offset=0;offset<whole;) {
        IOByteCount length=0;
        const addr64_t physical=descriptor->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096)return kIOReturnUnsupported;
        if(length>whole-offset)length=whole-offset;
        length&=~IOByteCount(4095);
        const IOReturn status=NativeAdrenoMaintainPhysicalPages(physical,length,op);
        if(status!=kIOReturnSuccess)return status;
        offset+=length;
    }
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::prepareSystem(size_t bytes,bool write_combined,NativeAdrenoSystemPages *out)
{
    if(!out || out->descriptor || !bytes || (bytes&4095))return kIOReturnBadArgument;
    const size_t whole=NativeAdrenoRoundCpuPage(bytes);
    if(!whole || whole<bytes)return kIOReturnBadArgument;
    uint64_t made=0,wired=0;
    bool reassert_eligible=false;
    IOBufferMemoryDescriptor *descriptor=systemDescriptor(bytes,write_combined,&made,&wired,&reassert_eligible);
    if(!descriptor)return kIOReturnNoMemory;
    if(!made)made=wired=mach_absolute_time();   /* a contiguous run: made and wired in one step */
    if(descriptor->getLength()!=whole) {descriptor->complete();descriptor->release();return kIOReturnUnsupported;}
    /* Default-attribute pages may still hold the zero fill in a CPU's cache: written back here, by physical runs, as allocateSystem would.
     * uke: write-combined pages too, cleaned and invalidated. On macOS the zero fill of a new pageable write-combined page can stay in a
     * CPU cache as dirty lines; the client then writes its commands straight to DRAM and the late eviction of those zeros lands on top
     * (log M31: the first IB of every process, 0x100034000 in a system write-combined BO, read as zero by the GPU before and after the
     * submission's maintenance; M2y: its first words zero, its end intact). Clean the full rounded CPU backing page so 16 KiB tail
     * subpages do not retain stale zero-fill cache lines. */
    const bool cleaned=cleanDescriptorPages(descriptor,whole,write_combined)==kIOReturnSuccess;
    if(cleaned)NativeAdrenoNotePhase(NativeAdrenoPhaseAllocate,whole);
    out->descriptor=descriptor;out->bytes=bytes;out->write_combined=write_combined;out->cleaned=cleaned;out->made=made;out->wired=wired;
    out->reassert_eligible=write_combined && reassert_eligible;
    return kIOReturnSuccess;
}
void NativeAdrenoMemory::discardSystem(NativeAdrenoSystemPages *pages)
{
    if(!pages || !pages->descriptor)return;
    pages->descriptor->complete();pages->descriptor->release();
    *pages=NativeAdrenoSystemPages{};
}
IOReturn NativeAdrenoMemory::allocateSystem(size_t bytes,unsigned bits,size_t budget,bool write_combined,NativeAdrenoSystemPages *prepared)
{
    if(descriptor_ || spans_ || quarantined_)return kIOReturnBusy;
    if(!bytes || (bytes&4095) || !outputWidth(bits) || !budget)return kIOReturnBadArgument;
    if(bytes>budget)return kIOReturnNoResources;
    NativeAdrenoCpuState cpu{};
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return status;
    /* Pages prepared outside the lock for this very request are taken over; any other request makes its own. */
    bool cleaned=false,reassert_eligible=false;
    if(prepared && prepared->descriptor && prepared->bytes==bytes && prepared->write_combined==write_combined) {
        descriptor_=prepared->descriptor;cleaned=prepared->cleaned;reassert_eligible=prepared->reassert_eligible;
        *prepared=NativeAdrenoSystemPages{};
    } else descriptor_=systemDescriptor(bytes,write_combined,nullptr,nullptr,&reassert_eligible);
    status=descriptor_?kIOReturnSuccess:kIOReturnNoMemory;
    if(status==kIOReturnSuccess) {
        const size_t whole=NativeAdrenoRoundCpuPage(bytes);
        system_=true;reassert_eligible_=write_combined && reassert_eligible;prepared_=true;bytes_=bytes;write_combined_=write_combined;noteSystem((int64_t)bytes);
        status=(whole && whole>=bytes && descriptor_->getLength()==whole)?takeSegments(descriptor_,bytes,UINT64_C(1)<<bits,false):kIOReturnUnsupported;
        /* Default-attribute pages may still hold the zero fill in this CPU's cache: written back before the GPU reads them. uke: also the
         * write-combined ones (see prepareSystem), cleaned and invalidated before any client view exists. Under mixed16k, clean the full
         * rounded CPU backing page so tail subpages [bytes, whole) do not retain stale zero-fill cache lines. */
        if(status==kIOReturnSuccess && !cleaned) {
            if(whole>bytes) {
                status=cleanDescriptorPages(descriptor_,whole,write_combined);
                if(status==kIOReturnSuccess)NativeAdrenoNotePhase(NativeAdrenoPhaseAllocate,whole);
            } else {
                status=maintainImported(0,bytes,write_combined?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
                NativeAdrenoNotePhase(NativeAdrenoPhaseAllocate,bytes);
            }
        }
        if(status==kIOReturnSuccess && write_combined) {
            __atomic_add_fetch(&native_uke_wc_zero_fill[0],1u,__ATOMIC_RELAXED);
            __atomic_add_fetch(&native_uke_wc_zero_fill[1],(uint32_t)(bytes>>12),__ATOMIC_RELAXED);
            if(!NativeAdrenoPagesUncached(spans_,span_count_)) {
                uint32_t reset=0;
                const IOReturn reassertStatus=NativeAdrenoReassertWriteCombined(spans_,span_count_,&reset);
                if(reset)wc_reasserted_=true;
                static unsigned wcFixLogged=0;
                static unsigned wcFailLogged=0;
                if(reassertStatus!=kIOReturnSuccess) {
                    __atomic_add_fetch(&native_adreno_wc_reassert_fail[0],1u,__ATOMIC_RELAXED);
                    __atomic_store_n(&native_adreno_wc_reassert_fail[1],(uint32_t)reassertStatus,__ATOMIC_RELAXED);
                    if(__atomic_fetch_add(&wcFailLogged,1u,__ATOMIC_RELAXED)<8) {
                        IOLog("NativeAdrenoMemory: allocateSystem failed to reassert WC (status=0x%x reset=%u bytes=%zu spans=%zu)\n",
                              (unsigned)reassertStatus,reset,bytes,span_count_);
                    }
                    status=reassertStatus;
                } else if(reset && __atomic_fetch_add(&wcFixLogged,1u,__ATOMIC_RELAXED)<8) {
                    IOLog("NativeAdrenoMemory: allocateSystem reasserted WC on %u pages (bytes=%zu spans=%zu)\n",
                          reset,bytes,span_count_);
                }
            }
        }
        if(status!=kIOReturnSuccess) {write_combined_=false;(void)release();}
    }
    if(status!=kIOReturnSuccess) {
        __atomic_store_n(&pressure,true,__ATOMIC_RELEASE);
        __atomic_add_fetch(&native_adreno_bo_memory[2],1u,__ATOMIC_RELAXED);
        __atomic_store_n(&native_adreno_bo_memory[3],(uint32_t)status,__ATOMIC_RELAXED);
        return status;
    }
    __atomic_store_n(&pressure,false,__ATOMIC_RELEASE);
    noteOwned(spans_,span_count_,true);owned_=true;
    __atomic_add_fetch(&native_adreno_bo_memory[0],1u,__ATOMIC_RELAXED);
    __atomic_add_fetch(&native_adreno_bo_memory[1],(uint32_t)span_count_,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
/* An import holds the pages through a memory entry of its own (kIOMemoryPersistent), which references the VM object: the owner may unmap
 * its range while the GPU still uses it (Core Animation frees an image's Shmem once its no-copy buffer is released, before the runtime frees
 * the import), and the object then lives on until the import completes instead of being torn down under a wired UPL (int-233..235: the render
 * thread stuck in vm_deallocate). A range no memory entry can be made of is imported as before; [0] counts the persistent imports, [1] those. */
extern "C" {volatile uint32_t native_adreno_import_persistent[2];}
/* Imports whose pages were all non-cacheable ([1]: no CPU maintenance for them) or not ([0]). */
extern "C" {volatile uint32_t native_adreno_pool_stats_uncached[2];}
static IOMemoryDescriptor *importRange(uint64_t address,size_t bytes,IODirection direction,void *task)
{
    const IOOptionBits options=static_cast<IOOptionBits>(direction)|static_cast<IOOptionBits>(kIOMemoryMapperNone);
    IOMemoryDescriptor *range=IOMemoryDescriptor::withAddressRange(address,bytes,options|kIOMemoryPersistent,static_cast<task_t>(task));
    if(range) {__atomic_add_fetch(&native_adreno_import_persistent[0],1u,__ATOMIC_RELAXED);return range;}
    range=IOMemoryDescriptor::withAddressRange(address,bytes,options,static_cast<task_t>(task));
    if(range)__atomic_add_fetch(&native_adreno_import_persistent[1],1u,__ATOMIC_RELAXED);
    return range;
}
IOReturn NativeAdrenoMemory::prepareImported(void *task,uint64_t address,size_t bytes,unsigned bits,size_t budget,
    NativeAdrenoImportedPages *out)
{
    native_adreno_import_stage=10;
    if(!out || out->descriptor || out->spans)return kIOReturnBadArgument;
    auto fail=[&](IOReturn s)->IOReturn {
        if(out->descriptor) {(void)out->descriptor->complete();out->descriptor->release();out->descriptor=nullptr;}
        if(out->spans) {IODeleteData(out->spans,NativeAdrenoPhysicalSpan,out->span_capacity);out->spans=nullptr;}
        out->bytes=out->span_count=out->span_capacity=0;out->read_only=out->owner_uncached=false;
        out->status=s;
        return s;
    };
    native_adreno_import_stage=11;
    if(!task || !address || (address&4095) || !bytes || (bytes&4095) || address>UINT64_MAX-bytes || !outputWidth(bits) ||
        !budget)return fail(kIOReturnBadArgument);
    native_adreno_import_stage=12;
    if(bytes>budget)return fail(kIOReturnNoResources);
    NativeAdrenoCpuState cpu{};
    native_adreno_import_stage=13;
    IOReturn status=NativeAdrenoQueryCpu4K(&cpu);if(status!=kIOReturnSuccess)return fail(status);
    const uint64_t limit=UINT64_C(1)<<bits;
    IOMemoryDescriptor *desc=importRange(address,bytes,kIODirectionInOut,task);
    native_adreno_import_stage=14;
    if(!desc)return fail(kIOReturnNoMemory);
    native_adreno_import_stage=15;
    bool readOnly=false;
    status=desc->prepare();
    if(status==kNativeAdrenoProtectionFailure) {
        /* Read-only memory of the owner (a mapped file, constant data): cannot be pinned for writing. Pin it for reading only; the GPU then maps it
         * read-only. Metal's no-copy buffers over such memory are only ever read by shaders. */
        desc->release();desc=nullptr;
        desc=importRange(address,bytes,kIODirectionOut,task);
        if(!desc)return fail(kIOReturnNoMemory);
        status=desc->prepare();
        if(status==kIOReturnSuccess)readOnly=true;
    }
    if(status!=kIOReturnSuccess) {desc->release();desc=nullptr;return fail(status);}
    out->descriptor=desc;out->bytes=bytes;out->read_only=readOnly;
    native_adreno_import_stage=16;
    if(desc->getLength()!=bytes)return fail(kIOReturnUnsupported);
    native_adreno_import_stage=17;
    out->span_capacity=bytes/4096;
    out->spans=IONewData(NativeAdrenoPhysicalSpan,out->span_capacity);
    if(!out->spans)return fail(kIOReturnNoMemory);
    for(size_t offset=0;offset<bytes;) {
        IOByteCount length=0;
        addr64_t physical=desc->getPhysicalSegment(offset,&length,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || length<4096)
            {native_adreno_import_stage=18;native_adreno_import_fail_pa=physical;native_adreno_import_fail_offset=offset;
             return fail(kIOReturnUnsupported);}
        size_t step=static_cast<size_t>(length);
        if(step>bytes-offset)step=bytes-offset;
        step&=~size_t(4095);
        if(!step || physical>=limit || step>limit-physical)
            {native_adreno_import_stage=18;native_adreno_import_fail_pa=physical;native_adreno_import_fail_offset=offset;
             return fail(kIOReturnUnsupported);}
        if(out->span_count && physical==out->spans[out->span_count-1].physical+out->spans[out->span_count-1].bytes)
            out->spans[out->span_count-1].bytes+=step;
        else out->spans[out->span_count++]={offset,physical,step};
        offset+=step;
    }
    native_adreno_import_stage=19;
    out->owner_uncached=NativeAdrenoPagesUncached(out->spans,out->span_count);
    out->status=kIOReturnSuccess;
    return kIOReturnSuccess;
}
void NativeAdrenoMemory::discardImported(NativeAdrenoImportedPages *pages)
{
    if(!pages)return;
    if(pages->descriptor) {
        (void)pages->descriptor->complete();
        pages->descriptor->release();
    }
    if(pages->spans)IODeleteData(pages->spans,NativeAdrenoPhysicalSpan,pages->span_capacity);
    *pages=NativeAdrenoImportedPages{};
}
IOReturn NativeAdrenoMemory::importTask(void *task,uint64_t address,size_t bytes,unsigned bits,size_t budget,
    NativeAdrenoImportedPages *prepared)
{
    native_adreno_import_stage=10;
    if(descriptor_ || imported_ || spans_ || quarantined_)return kIOReturnBusy;
    NativeAdrenoImportedPages local{};
    NativeAdrenoImportedPages *src=prepared;
    if(!src) {
        const IOReturn status=prepareImported(task,address,bytes,bits,budget,&local);
        if(status!=kIOReturnSuccess)return status;
        src=&local;
    } else if(src->status!=kIOReturnSuccess) {
        return src->status;
    } else if(!src->descriptor || !src->spans || src->bytes!=bytes) {
        const IOReturn status=prepareImported(task,address,bytes,bits,budget,&local);
        if(status!=kIOReturnSuccess)return status;
        src=&local;
    }
    if(!budget || bytes>budget)return kIOReturnNoResources;
    imported_=src->descriptor;spans_=src->spans;bytes_=src->bytes;
    span_count_=src->span_count;span_capacity_=src->span_capacity;
    read_only_=src->read_only;owner_uncached_=src->owner_uncached;prepared_=true;
    *src=NativeAdrenoImportedPages{};
    __atomic_add_fetch(&native_adreno_pool_stats_uncached[owner_uncached_],1u,__ATOMIC_RELAXED);
    __atomic_add_fetch(&native_adreno_bo_memory[7],(uint32_t)span_count_,__ATOMIC_RELAXED);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::borrow(void *mapping,uint64_t physical,size_t bytes)
{
    if(descriptor_ || imported_ || spans_ || quarantined_ || borrowed_)return kIOReturnBusy;
    if(!mapping || ((uintptr_t)mapping&4095) || !physical || (physical&4095) || !bytes || (bytes&4095))return kIOReturnBadArgument;
    spans_=IONewData(NativeAdrenoPhysicalSpan,1);
    if(!spans_)return kIOReturnNoMemory;
    span_capacity_=1;span_count_=1;spans_[0]={0,physical,bytes};
    mapping_=mapping;bytes_=bytes;prepared_=true;borrowed_=true;
    bzero(mapping_,bytes);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::makeWriteCombined()
{
    if(!descriptor_ || system_ || imported_ || !prepared_ || quarantined_ || device_references_ || write_combined_ || !mapping_ || !span_count_)
        return kIOReturnNotReady;
    const size_t rounded=NativeAdrenoRoundCpuPage(bytes_);
    const size_t cap=descriptor_->getLength();
    const size_t cleanBytes=(rounded && rounded<=cap)?rounded:bytes_;
    IOReturn status=NativeAdrenoMaintainOwnedPages(mapping_,cleanBytes,NativeAdrenoCleanInvalidate);
    if(status)return status;
    NativeAdrenoNotePhase(NativeAdrenoPhaseAllocate,cleanBytes);
    status=NativeAdrenoSetPagesCacheMode(spans_,span_count_,true);
    if(status)return status;
    write_combined_=true;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::declareSynchronized()
{
    if(!descriptor_ || system_ || imported_ || borrowed_ || !prepared_ || quarantined_ || device_references_ || !mapping_ || !span_count_)
        return kIOReturnNotReady;
    const size_t whole=NativeAdrenoRoundCpuPage(bytes_);
    if(!whole || whole<bytes_)return kIOReturnBadArgument;
    const IOReturn status=NativeAdrenoMaintainOwnedPages(mapping_,whole,NativeAdrenoCleanInvalidate);
    if(status)return status;
    NativeAdrenoNotePhase(NativeAdrenoPhaseAllocate,whole);
    synchronized_=true;return kIOReturnSuccess;
}
/* Frees of an owned BO whose first pages a user task still maps: [0] count, [1] the last mapping's page number. */
extern "C" {volatile uint32_t native_adreno_free_user_mapped[2];}
extern "C" unsigned int native_pmap_user_mappings(ppnum_t,void **,uint64_t *,char *) __attribute__((weak_import));
IOReturn NativeAdrenoMemory::release()
{
    native_adreno_trace_stage=30;
    if(device_references_ || quarantined_)return kIOReturnBusy;
    /* System memory's pages go back to the VM with the default attribute (vm_object_reap), unless we explicitly
     * reasserted VM_WIMG_WCOMB on pages whose VM object did not track set_cache_attr (e.g. non-pageable contiguous runs). */
    if(wc_reasserted_) {
        const IOReturn status=NativeAdrenoRestoreDefaultCacheMode(spans_,span_count_);
        if(status) {quarantined_=true;return status;}
        wc_reasserted_=false;
    }
    if(system_)write_combined_=false;
    if(write_combined_) {
        /* The pages go back to the VM cacheable, as they came. */
        const IOReturn status=NativeAdrenoSetPagesCacheMode(spans_,span_count_,false);
        if(status) {quarantined_=true;return status;}
        write_combined_=false;
    }
    if(imported_) {
        if(prepared_) {
            IOReturn status=imported_->complete();
            if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            prepared_=false;
        }
        imported_->release();imported_=nullptr;
    }
    if(descriptor_ && !system_ && native_pmap_user_mappings && spans_) {
        /* A page a user task still maps (a BO view over physical pages holds no reference to them) is counted before the pages are freed:
         * the first page of up to 64 spans, then which process maps it. XNU frees such a page under the mapping (pmap_assert_free). A view
         * of system memory maps its VM object, which keeps the pages until the view goes. */
        for(size_t i=0;i<span_count_ && i<64;++i) {
            char name[17]={};void *pmap=nullptr;uint64_t va=0;
            if(native_pmap_user_mappings((ppnum_t)(spans_[i].physical/NativeAdrenoCpuPageBytes()),&pmap,&va,name)) {
                native_adreno_free_user_mapped[0]=native_adreno_free_user_mapped[0]+1;
                native_adreno_free_user_mapped[1]=(uint32_t)(va>>12);
                break;
            }
        }
    }
    if(descriptor_) {
        if(prepared_) {
            native_adreno_trace_stage=31;
            IOReturn status=descriptor_->complete();
            native_adreno_trace_stage=32;
            if(status!=kIOReturnSuccess) {quarantined_=true;return status;}
            prepared_=false;
        }
        native_adreno_trace_stage=33;
        descriptor_->release();descriptor_=nullptr;
        native_adreno_trace_stage=34;
    }
    if(owned_) {noteOwned(spans_,span_count_,false);owned_=false;}
    if(system_) {noteSystem(-(int64_t)bytes_);system_=false;}
    reassert_eligible_=false;
    if(borrowed_) {borrowed_=false;prepared_=false;}
    if(spans_)IODeleteData(spans_,NativeAdrenoPhysicalSpan,span_capacity_);
    mapping_=nullptr;spans_=nullptr;bytes_=span_count_=span_capacity_=0;read_only_=false;owner_uncached_=false;
    synchronized_=false;shared_=false;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::releaseSystemInto(NativeAdrenoSystemPages *out)
{
    if(!out || out->descriptor || !system_ || !descriptor_ || !prepared_ || imported_ || device_references_ || quarantined_)return release();
    bool out_wc=write_combined_;
    if(wc_reasserted_) {
        const IOReturn status=NativeAdrenoRestoreDefaultCacheMode(spans_,span_count_);
        if(status) {quarantined_=true;return status;}
        wc_reasserted_=false;
        out_wc=false;
    }
    /* The GPU no longer maps the pages (the free unmapped them first) and every client view holds the descriptor itself. */
    out->descriptor=descriptor_;out->bytes=bytes_;out->write_combined=out_wc;out->cleaned=false;
    out->reassert_eligible=out_wc && reassert_eligible_;
    descriptor_=nullptr;prepared_=false;
    return release();
}
IOReturn NativeAdrenoMemory::releaseImportedInto(NativeAdrenoImportedPages *out)
{
    if(!out || out->descriptor || out->spans || !imported_ || !prepared_ || descriptor_ || device_references_ || quarantined_ || wc_reasserted_ || write_combined_)
        return release();
    out->descriptor=imported_;out->spans=spans_;out->bytes=bytes_;
    out->span_count=span_count_;out->span_capacity=span_capacity_;
    out->read_only=read_only_;out->owner_uncached=owner_uncached_;
    out->status=kIOReturnSuccess;
    imported_=nullptr;spans_=nullptr;bytes_=span_count_=span_capacity_=0;
    prepared_=false;read_only_=false;owner_uncached_=false;mapping_=nullptr;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::holdForDevice()
{
    if(!backed() || !prepared_ || !span_count_ || quarantined_)return kIOReturnNotReady;
    if(device_references_==UINT32_MAX)return kIOReturnNoResources;
    ++device_references_;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::retireAfterQuiescence()
{
    if(!device_references_)return kIOReturnBadArgument;
    if(quarantined_)return kIOReturnNotReady;
    --device_references_;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::publishForDevice(size_t offset,size_t bytes,bool writes,bool include_write_combined,unsigned phase)
{
    if(!backed() || !prepared_ || quarantined_)return kIOReturnNotReady;
    if(!bytes || ((offset|bytes)&4095) || offset>bytes_ || bytes>bytes_-offset)return kIOReturnBadArgument;
    /* Pages every CPU mapping holds non-cacheable carry no line to clean. */
    if(imported_ && owner_uncached_)return kIOReturnSuccess;
    if(imported_) {NativeAdrenoNotePhase(phase,bytes);return maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);}
    if(write_combined_) {  /* no CPU mapping should cache these pages; if one does, reach its lines through the physical pages */
        if(!include_write_combined)return kIOReturnSuccess;
        NativeAdrenoNotePhase(phase,bytes);
        return maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
    }
    NativeAdrenoNotePhase(phase,bytes);
    if(!mapping_)return maintainImported(offset,bytes,writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);   /* system memory */
    return NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(mapping_)+offset,bytes,
        writes?NativeAdrenoCleanInvalidate:NativeAdrenoClean);
}
IOReturn NativeAdrenoMemory::acquireDeviceWrites(size_t offset,size_t bytes,unsigned phase)
{
    if(!backed() || !prepared_ || quarantined_)return kIOReturnNotReady;
    if(!bytes || ((offset|bytes)&4095) || offset>bytes_ || bytes>bytes_-offset)return kIOReturnBadArgument;
    if(imported_ && owner_uncached_)return kIOReturnSuccess;
    /* Imported pages may hold the owner's unrelated dirty lines next to the GPU's writes: clean as well as invalidate. */
    if(imported_) {NativeAdrenoNotePhase(phase,bytes);return maintainImported(offset,bytes,NativeAdrenoCleanInvalidate);}
    if(write_combined_)return kIOReturnSuccess;
    NativeAdrenoNotePhase(phase,bytes);
    if(!mapping_)return maintainImported(offset,bytes,NativeAdrenoInvalidate);   /* system memory */
    return NativeAdrenoMaintainOwnedPages(static_cast<unsigned char *>(mapping_)+offset,bytes,NativeAdrenoInvalidate);
}
/* Imported pages have no kernel mapping here (and write-combined ones only a non-cacheable one); maintain each span's part of
 * [offset, offset+bytes) by physical address. */
IOReturn NativeAdrenoMemory::maintainImported(size_t offset,size_t bytes,NativeAdrenoCacheOperation op)
{
    return NativeAdrenoMaintainPhysicalSpans(spans_,span_count_,offset,bytes,op);
}
