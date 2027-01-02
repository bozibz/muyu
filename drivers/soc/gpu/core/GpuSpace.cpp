/* SPDX-License-Identifier: MIT */
#include "GpuSpace.h"
#include <IOKit/IOLib.h>
#include <string.h>

namespace {
enum : uint64_t {PoolAlign=0x10000,BlockAlign=ARM_SMMU_4K_BLOCK_SIZE,Line=UINT64_C(1)<<32};
enum : unsigned {SyncBudget=262144};                   /* TLBSTATUS reads before the SMMU is given up */
constexpr uint64_t alignUp(uint64_t v,uint64_t a) {return (v+a-1)&~(a-1);}

struct RunCursor {const GpuSpan *span;};
int nextRun(void *cookie,uint64_t offset,uint64_t *physical,uint64_t *bytes)
{
    auto *c=static_cast<RunCursor *>(cookie);
    while(c->span->offset+c->span->bytes<=offset)++c->span;
    const uint64_t into=offset-c->span->offset;
    *physical=c->span->physical+into;*bytes=c->span->bytes-into;
    return 0;
}
int samePage(void *physical,uint64_t,uint64_t *run,uint64_t *bytes) {*run=*static_cast<uint64_t *>(physical);*bytes=GpuPageSize;return 0;}
}

/* ---- table pages */

#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
static_assert(__is_trivially_destructible(GpuSpace),"GpuSpace must stay trivially destructible under -mkernel");
#endif

void GpuSpace::release()
{
    if(table_spans_)IODelete(table_spans_,TableSpan,table_span_count_);
    table_spans_=nullptr;table_span_count_=0;
    if(chunks_) {
        for(size_t i=0;i<chunk_count_;++i)chunks_[i].memory.release();
        delete[] chunks_;
    }
    chunks_=nullptr;chunk_count_=0;free_pages_=0;free_head_=0;
    trim_count_=0;trim_cursor_=0;trim_sweep_=false;
    if(ranges_)IODelete(ranges_,GpuRange *,capacity_);
    ranges_=nullptr;count_=0;capacity_=0;taken_=0;
}

volatile uint64_t *GpuSpace::tableCpu(void *cookie,uint64_t physical)
{
    const auto *s=static_cast<const GpuSpace *>(cookie);
    if(physical%GpuPageSize)return nullptr;
    size_t low=0,high=s->table_span_count_;
    while(low<high) {
        const size_t mid=low+(high-low)/2;
        const TableSpan &sp=s->table_spans_[mid];
        if(physical<sp.physical)high=mid;
        else if(physical-sp.physical>=sp.bytes)low=mid+1;
        else return reinterpret_cast<volatile uint64_t *>(sp.cpu+(physical-sp.physical));
    }
    return nullptr;
}
int GpuSpace::tableAllocate(void *cookie,uint64_t *physical,volatile uint64_t **cpu)
{
    auto *s=static_cast<GpuSpace *>(cookie);
    if(!s->free_pages_)return 1;
    *physical=s->free_head_;*cpu=tableCpu(cookie,s->free_head_);
    s->free_head_=(*cpu)[0];
    __atomic_store_n(&s->free_pages_,s->free_pages_-1,__ATOMIC_RELAXED);
    return 0;
}
void GpuSpace::tableRelease(void *cookie,uint64_t physical,volatile uint64_t *cpu)
{
    auto *s=static_cast<GpuSpace *>(cookie);
    if(!cpu)cpu=tableCpu(cookie,physical);
    cpu[0]=s->free_head_;
    s->free_head_=physical;
    __atomic_store_n(&s->free_pages_,s->free_pages_+1,__ATOMIC_RELAXED);
}
/* Once SMMU walk coherence is proven (walkProbe() passed), ordering via dsb ishst suffices;
 * otherwise clean the modified 4 KiB table page to PoC via GpuCacheMaintain. */
int GpuSpace::tablePublish(void *cookie,volatile uint64_t *cpu,size_t bytes)
{
    const auto *s=static_cast<const GpuSpace *>(cookie);
    if(s && __atomic_load_n(&s->walk_coherent_,__ATOMIC_ACQUIRE)) {
#ifdef __aarch64__
        __asm__ volatile("dsb ishst" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
        return 0;
    }
    return GpuCacheMaintain(const_cast<uint64_t *>(cpu),bytes,GpuCacheClean)==kIOReturnSuccess?0:1;
}
/* ARMv8 Break-Before-Make walk-cache sync invoked by ArmSmmu4KPagedMap (L3->L2 promotion) and
 * ArmSmmu4KPagedUnmap (L2->L3 split) while holding lock_. Lock order is strictly lock_ -> tlbi_lock_.
 * Never pretends TLBI succeeded when power_.begin() reports SMMU unavailable (e.g. hang recovery
 * before GBIF halt): returns ArmSmmu4KBbmSyncUnavailable so L3->L2 promotion skips cleanly without
 * releasing old_l3_pa or poisoning the space. */
int GpuSpace::tableBbmSync(void *cookie,uint64_t)
{
    auto *s=static_cast<GpuSpace *>(cookie);
    if(!s || s->dead() || !s->attached_)return ArmSmmu4KBbmSyncError;
    if(s->power_.begin && !s->power_.begin(s->power_.context))
        return ArmSmmu4KBbmSyncUnavailable;
    ArmSmmu4KProgramResult res{};
    ArmSmmu4KStatus status;
    {
        GpuHeld tlbi(s->tlbi_lock_);
        if(s->dead())status=ArmSmmu4KIoError;
        else status=ArmSmmu4KSyncContextTlb(s->ops_.io,s->context_offset_,s->asid_,0,SyncBudget,&res);
    }
    if(s->power_.end)s->power_.end(s->power_.context);
    if(status) {s->fail();return ArmSmmu4KBbmSyncError;}
    return ArmSmmu4KBbmSyncOk;
}
IOReturn GpuSpace::addChunk(size_t bytes)
{
    if(chunk_count_==MaxChunks)return kIOReturnNoResources;
    Chunk &c=chunks_[chunk_count_];                    /* only growers get here, under grow_ */
    /* SMMU page tables are independent 4 KiB pages and never require multi-page physical contiguity:
     * allocating non-contiguously avoids synchronous XNU kmem_alloc_contig / compaction stalls (285 ms). */
    const IOReturn status=c.memory.allocate(bytes,config_.output_bits,false);
    if(status)return status;
    const GpuSpan *src=c.memory.spans();
    const size_t add_count=c.memory.spanCount();
    auto *base_cpu=static_cast<unsigned char *>(c.memory.mapping());
    if(!src || !add_count || !base_cpu) {
        c.memory.release();
        return kIOReturnIOError;
    }
    TableSpan *added=IONew(TableSpan,add_count);
    const size_t old_count=table_span_count_;
    const size_t new_count=old_count+add_count;
    TableSpan *merged=added?IONew(TableSpan,new_count):nullptr;
    if(!added || !merged) {
        if(added)IODelete(added,TableSpan,add_count);
        if(merged)IODelete(merged,TableSpan,new_count);
        c.memory.release();
        return kIOReturnNoMemory;
    }
    for(size_t i=0;i<add_count;++i)
        added[i]={src[i].physical,base_cpu+src[i].offset,src[i].bytes};
    /* Iterative heapsort of added[0..add_count) by physical address (zero recursion, O(M log M)). */
    auto siftDown=[&](size_t root,size_t end) {
        while(root*2+1<end) {
            size_t child=root*2+1;
            if(child+1<end && added[child].physical<added[child+1].physical)++child;
            if(added[root].physical>=added[child].physical)break;
            const TableSpan tmp=added[root];added[root]=added[child];added[child]=tmp;
            root=child;
        }
    };
    for(size_t i=add_count/2;i>0;--i)siftDown(i-1,add_count);
    for(size_t end=add_count;end>1;--end) {
        const TableSpan tmp=added[0];added[0]=added[end-1];added[end-1]=tmp;
        siftDown(0,end-1);
    }
    /* Merge existing sorted table_spans_ (sole writer under grow_) with added[] and verify disjointness. */
    size_t i=0,j=0,out=0;
    bool overlap=false;
    while(i<old_count || j<add_count) {
        const TableSpan next=(j==add_count || (i<old_count && table_spans_[i].physical<=added[j].physical))
            ?table_spans_[i++]:added[j++];
        if(out && next.physical<merged[out-1].physical+merged[out-1].bytes) {overlap=true;break;}
        merged[out++]=next;
    }
    IODelete(added,TableSpan,add_count);
    if(overlap) {
        IODelete(merged,TableSpan,new_count);
        c.memory.release();
        return kIOReturnIOError;
    }
    TableSpan *old_spans=nullptr;
    {
        GpuHeld held(lock_);
        old_spans=table_spans_;
        table_spans_=merged;
        table_span_count_=new_count;
        ++chunk_count_;
        for(size_t k=0;k<add_count;++k) {
            unsigned char *span_cpu=base_cpu+src[k].offset;
            for(size_t at=src[k].bytes;at;at-=GpuPageSize)
                tableRelease(this,src[k].physical+at-GpuPageSize,
                    reinterpret_cast<volatile uint64_t *>(span_cpu+at-GpuPageSize));
        }
    }
    if(old_spans)IODelete(old_spans,TableSpan,old_count);
    return kIOReturnSuccess;
}
/* Outside lock_, which every submission takes: allocates non-contiguous host pages in bounded chunks. */
IOReturn GpuSpace::grow(size_t pages)
{
    GpuHeld held(grow_);
    while(__atomic_load_n(&free_pages_,__ATOMIC_RELAXED)<pages) {
        IOReturn status=kIOReturnNoMemory;
        for(size_t bytes=chunk_count_?size_t(1)<<20:size_t(128)<<10;status && bytes>=size_t(16)<<10;bytes/=4)
            status=addChunk(bytes);
        if(status)return status;
    }
    return kIOReturnSuccess;
}

/* ---- bring-up */

IOReturn GpuSpace::prepare(const GpuSpaceConfig &config,uint64_t *root)
{
    if(chunks_)return kIOReturnBusy;
    if(!root)return kIOReturnBadArgument;
    if(!lock_.init() || !range_lock_.init() || !grow_.init() || !tlbi_lock_.init() || !(chunks_=new Chunk[MaxChunks]{}))return kIOReturnNoMemory;
    config_=config;hint_=config.pool_start;block_hint_=alignUp(config.pool_start,BlockAlign);
    trim_cursor_=config.pool_start;
    __atomic_store_n(&walk_coherent_,config.walk_coherent,__ATOMIC_RELEASE);
    IOReturn status=grow(1);
    if(status)return status;
    const ArmSmmu4KPagedConfig kit={config.input_bits,config.output_bits,0,config.bytes};
    const ArmSmmu4KPagedPages pages={this,tableAllocate,tableRelease,tableCpu,tablePublish,nullptr};
    if(ArmSmmu4KPagedInit(&space_,&kit,&pages))return kIOReturnBadArgument;
    *root=space_.root_physical;
    return kIOReturnSuccess;
}
IOReturn GpuSpace::attach(const GpuSmmuBinding &smmu)
{
    if(!space_.prepared || attached_ || !smmu.ops.io || !smmu.ops.verify || !smmu.ops.fault || !smmu.context_offset)
        return kIOReturnBadArgument;
    ops_=smmu.ops;bank_=smmu.bank;asid_=smmu.asid;context_offset_=smmu.context_offset;
    const IOReturn status=ops_.verify(ops_.cookie,bank_);
    attached_=!status;
    if(attached_)ArmSmmu4KPagedSetBbmSync(&space_,tableBbmSync,this);
    return status;
}

/* ---- addresses */

/* The first range that ends past iova. */
size_t GpuSpace::after(uint64_t iova) const
{
    size_t low=0,high=count_;
    while(low<high) {
        const size_t mid=low+(high-low)/2;
        if(ranges_[mid]->iova+ranges_[mid]->bytes<=iova)low=mid+1;else high=mid;
    }
    return low;
}
IOReturn GpuSpace::insert(GpuRange *range,size_t at)
{
    if(count_==capacity_) {
        const size_t capacity=capacity_?2*capacity_:1024;
        GpuRange **wider=IONew(GpuRange *,capacity);
        if(!wider)return kIOReturnNoMemory;
        if(count_)memcpy(wider,ranges_,count_*sizeof *ranges_);
        if(ranges_)IODelete(ranges_,GpuRange *,capacity_);
        ranges_=wider;capacity_=capacity;
    }
    memmove(ranges_+at+1,ranges_+at,(count_-at)*sizeof *ranges_);
    ranges_[at]=range;++count_;
    return kIOReturnSuccess;
}
IOReturn GpuSpace::reserve(GpuRange *range,uint64_t bytes,uint64_t kept)
{
    if(range->bytes || !bytes || bytes%GpuPageSize || bytes>GpuMemoryMaxBytes)return kIOReturnBadArgument;
    GpuHeld held(range_lock_);
    if(taken_+bytes+kept>config_.pool_end-config_.pool_start)return kIOReturnNoResources;
    const bool want_block=bytes>=BlockAlign;
    const uint64_t align=want_block?BlockAlign:PoolAlign;
    uint64_t iova=alignUp(hint_,align);
    if(want_block && block_hint_>iova)iova=block_hint_;
    uint64_t first_gap=UINT64_MAX;
    size_t at=after(iova);
    for(;;) {
        if((iova^(iova+bytes-1))>=Line) {
            while(at<count_ && ranges_[at]->iova+ranges_[at]->bytes<=iova)++at;
            if(first_gap==UINT64_MAX && (iova^(iova+align-1))<Line &&
                iova<config_.pool_end && align<=config_.pool_end-iova &&
                (at==count_ || ranges_[at]->iova>=iova+align))
                first_gap=iova;
            iova=alignUp(iova+1,Line);at=after(iova);
        }
        if(iova>=config_.pool_end || bytes>config_.pool_end-iova)return kIOReturnNoResources;
        if(at==count_ || ranges_[at]->iova>=iova+bytes)break;
        if(first_gap==UINT64_MAX && ranges_[at]->iova>=iova+align)first_gap=iova;
        const uint64_t end=alignUp(ranges_[at]->iova+ranges_[at]->bytes,align);
        if(end>iova)iova=end;
        ++at;
    }
    const IOReturn status=insert(range,at);
    if(status)return status;
    range->iova=iova;range->bytes=bytes;taken_+=bytes;
    const uint64_t next_aligned=alignUp(iova+bytes,align);
    if(!want_block)hint_=first_gap!=UINT64_MAX?first_gap:next_aligned;
    else {
        if(iova==hint_)hint_=alignUp(iova+bytes,PoolAlign);
        block_hint_=first_gap!=UINT64_MAX?first_gap:next_aligned;
    }
    return kIOReturnSuccess;
}
IOReturn GpuSpace::reserveAt(GpuRange *range,uint64_t iova,uint64_t bytes)
{
    if(range->bytes || !bytes || (iova|bytes)%GpuPageSize || bytes>config_.bytes || iova>config_.bytes-bytes)
        return kIOReturnBadArgument;
    GpuHeld held(range_lock_);
    const size_t at=after(iova);
    if(at<count_ && ranges_[at]->iova<iova+bytes)return kIOReturnBusy;
    const IOReturn status=insert(range,at);
    if(!status) {range->iova=iova;range->bytes=bytes;taken_+=bytes;}
    return status;
}
void GpuSpace::release(GpuRange *range)
{
    if(!range->bytes)return;
    unmap(range);
    GpuHeld held(range_lock_);
    const size_t at=after(range->iova);
    memmove(ranges_+at,ranges_+at+1,(count_-at-1)*sizeof *ranges_);
    --count_;taken_-=range->bytes;
    if(range->iova>=config_.pool_start && range->iova<hint_)hint_=range->iova&~(PoolAlign-1);
    if(range->iova>=config_.pool_start) {
        const uint64_t blk=range->iova&~(BlockAlign-1);
        const uint64_t min_blk=alignUp(config_.pool_start,BlockAlign);
        const uint64_t clamped=blk<min_blk?min_blk:blk;
        if(clamped<block_hint_)block_hint_=clamped;
    }
    *range=GpuRange{};
}

/* ---- the tables */

/* The tables or the TLB are in an unknown state: the streams fault from now on, so no page is reached any more. */
void GpuSpace::fail()
{
    __atomic_store_n(&dead_,true,__ATOMIC_RELEASE);
    if(ops_.fault)ops_.fault(ops_.cookie,bank_);
}
IOReturn GpuSpace::map(GpuRange *range,const GpuMemory &memory,GpuAccess access,GpuMapStats *stats)
{
    if(!memory.wired() || memory.bytes()!=range->bytes)return kIOReturnBadArgument;
    if(memory.readOnly())access.permissions&=~unsigned(ArmSmmu4KWrite);
    RunCursor cursor={memory.spans()};
    const IOReturn status=mapRuns(range,{&cursor,nextRun},access,stats);
    if(!status && stats) {
        /* Exact O(spanCount) granularity accounting without extra page-table walks:
         * GpuMemory::lookUp() coalesces all contiguous runs, so every 64 KiB Contiguous L3 group
         * and every 2 MiB L2 block lies wholly inside a single span with matching alignment bits. */
        constexpr uint64_t kContigBytes=UINT64_C(65536);
        constexpr uint64_t kContigMask=kContigBytes-1u;
        uint64_t total_64k=0;
        const GpuSpan *spans=memory.spans();
        const size_t n=memory.spanCount();
        for(size_t i=0;i<n;++i) {
            const uint64_t va=range->iova+spans[i].offset;
            const uint64_t pa=spans[i].physical;
            if(((va^pa)&kContigMask)==0u) {
                const uint64_t lo=(va+kContigMask)&~kContigMask;
                const uint64_t hi=(va+spans[i].bytes)&~kContigMask;
                if(hi>lo)total_64k+=(hi-lo)>>16;
            }
        }
        const uint64_t b2m=stats->blocks_2m;
        const uint64_t b2m_as_64k=b2m<<5;
        const uint64_t b64k=total_64k>b2m_as_64k?(total_64k-b2m_as_64k):0ull;
        const uint64_t total_4k=range->bytes>>12;
        const uint64_t covered_4k=(b2m<<9)+(b64k<<4);
        stats->blocks_64k=b64k;
        stats->pages_4k=total_4k>covered_4k?(total_4k-covered_4k):0ull;
    }
    return status;
}
IOReturn GpuSpace::fill(GpuRange *range,const GpuMemory &page,GpuAccess access)
{
    if(!page.wired() || page.bytes()!=GpuPageSize)return kIOReturnBadArgument;
    uint64_t physical=page.spans()[0].physical;
    return mapRuns(range,{&physical,samePage},access);
}
/* A refused try reads no run. */
IOReturn GpuSpace::mapRuns(GpuRange *range,const ArmSmmu4KPagedRuns &runs,GpuAccess access,GpuMapStats *stats)
{
    if(!range->bytes || range->mapped)return kIOReturnBadArgument;
    const auto now=(stats && stats->now)?stats->now:nullptr;
    for(;;) {
        size_t need=0;
        {
            const uint64_t lw0=now?now():0ull;
            GpuHeld held(lock_);
            const uint64_t m0=now?now():0ull;
            if(stats)stats->lock_wait_abs+=m0-lw0;
            if(!attached_ || dead())return kIOReturnNotReady;
            /* Fast path: when enough free table pages cover the O(1) worst-case table depth,
             * skip the redundant ArmSmmu4KPagedNeed page-table walk (ArmSmmu4KPagedMap already
             * validates and walks once, and Cancel returns unused reserved table pages in O(tables)). */
            const size_t worst=ArmSmmu4KPagedWorstCase(&space_,range->iova,range->bytes);
            if(worst && worst<=free_pages_) {
                need=worst;
            } else if(ArmSmmu4KPagedNeed(&space_,range->iova,range->bytes,&need)) {
                if(stats)stats->map_abs+=(now?now():0ull)-m0;
                fail();
                return kIOReturnIOError;
            }
            ArmSmmu4KPagedReservation tables{};
            if(need<=free_pages_ && !ArmSmmu4KPagedReserve(&space_,need,&tables)) {
                const unsigned attr=access.cached
                    ? unsigned(ArmSmmu4KAttrWriteBack)
                    : (access.llcc?unsigned(ArmSmmu4KAttrOuterWbInnerNc):unsigned(ArmSmmu4KAttrNormalNc));
                range->attrs={access.permissions,attr,access.cached?3u:2u};   /* inner shareable (WB-IS) or outer shareable (NC / Outer-WB LLCC) */
                ArmSmmu4KPagedPlan plan;
                const uint64_t blocks_before=space_.counters.blocks;
                const ArmSmmu4KStatus status=ArmSmmu4KPagedMap(&space_,&tables,range->iova,range->bytes,&runs,&range->attrs,&plan);
                ArmSmmu4KPagedCancel(&space_,&tables);
                if(stats)stats->map_abs+=(now?now():0ull)-m0;
                if(status) {fail();return kIOReturnIOError;}
                if(stats)stats->blocks_2m=space_.counters.blocks-blocks_before;
                __atomic_store_n(&range->mapped,true,__ATOMIC_RELEASE);
                return kIOReturnSuccess;
            }
            if(stats)stats->map_abs+=(now?now():0ull)-m0;
        }
        const uint64_t g0=now?now():0ull;
        const IOReturn status=grow(need);
        if(stats)stats->map_abs+=(now?now():0ull)-g0;
        if(status)return status;
    }
}
/* range null or full_asid: everything of the context. Called WITHOUT lock_ (serialized by tlbi_lock_).
 * Uses strided TLBIVAL: 2 MiB stride for pure L2 blocks (architecturally guaranteed) and strict 4 KiB
 * stride for L3 leaves up to ArmSmmu4KPagedTlbPageLimit (512 pages = 2 MiB), avoiding global
 * TLBIASID(ASID=2) nukes. 64 KiB CONTIGUOUS bit-52 stride is NOT enabled by default (SM8635
 * hardware bit-52 TLB coalescing 待对照 muyu 实时 FDT/厂商模块核实). */
void GpuSpace::invalidate(const GpuRange *range,bool full_asid,uint32_t tlb_stride)
{
    GpuHeld tlbi(tlbi_lock_);
    if(dead())return;
    ArmSmmu4KProgramResult res{};
    ArmSmmu4KStatus status;
    const uint32_t stride=(tlb_stride==uint32_t(ARM_SMMU_4K_BLOCK_SIZE))?uint32_t(ARM_SMMU_4K_BLOCK_SIZE):uint32_t(GpuPageSize);
    if(!full_asid && range && range->bytes &&
        ((range->iova|range->bytes)&(uint64_t(stride)-1u))==0u &&
        (range->bytes/uint64_t(stride))<=ArmSmmu4KTlbPageLimit) {
        const ArmSmmu4KRange r={range->iova,0,range->bytes,ArmSmmu4KRead,0,2};
        status=ArmSmmu4KSyncContextTlbPagesWithStride(ops_.io,context_offset_,asid_,&r,1,stride,SyncBudget,&res);
    } else {
        status=ArmSmmu4KSyncContextTlb(ops_.io,context_offset_,asid_,0,SyncBudget,&res);
    }
    if(status)fail();
}
void GpuSpace::unmap(GpuRange *range)
{
    if(!__atomic_load_n(&range->mapped,__ATOMIC_ACQUIRE))return;
    GpuRange copy{};
    bool full_asid=false;
    uint32_t tlb_stride=0;
    bool flushed=false;
    {
        GpuHeld held(lock_);
        if(!range->mapped)return;
        __atomic_store_n(&range->mapped,false,__ATOMIC_RELEASE);
        if(dead())return;
        copy=*range;
        ArmSmmu4KPagedPlan plan;
        if(ArmSmmu4KPagedUnmap(&space_,copy.iova,copy.bytes,&copy.attrs,nullptr,0,&plan)) {fail();return;}
        if(plan.leaves)noteTrimLocked(copy.iova,copy.bytes);
        full_asid=(plan.kind==ArmSmmu4KPagedTlbAsid);
        tlb_stride=plan.tlb_stride;
        if(power_.begin && !power_.begin(power_.context)) __atomic_store_n(&stale_,true,__ATOMIC_RELEASE);
        else flushed=true;
    }
    /* Run synchronous SMMU TLBI after releasing GpuSpace::lock_ so concurrent submit()/readable() never stall. */
    if(flushed) {
        invalidate(&copy,full_asid,tlb_stride);
        if(power_.end)power_.end(power_.context);
        return;
    }
    while(!power_.still || !power_.still(power_.context)) {
        bool retry=false;
        {
            GpuHeld held(lock_);
            if(dead())return;
            if(power_.begin && !power_.begin(power_.context)) __atomic_store_n(&stale_,true,__ATOMIC_RELEASE);
            else retry=true;
        }
        if(retry) {
            invalidate(&copy,full_asid,tlb_stride);
            if(power_.end)power_.end(power_.context);
            return;
        }
    }
}
void GpuSpace::settle()
{
    if(!__atomic_load_n(&stale_,__ATOMIC_ACQUIRE) || dead())return;
    {
        GpuHeld held(lock_);
        if(!stale_ || dead())return;
        __atomic_store_n(&stale_,false,__ATOMIC_RELEASE);
    }
    invalidate(nullptr,true);
}
void GpuSpace::noteTrimLocked(uint64_t iova,uint64_t bytes)
{
    if(!bytes || !config_.bytes)return;
    const uint64_t lo=iova&~(BlockAlign-1u);
    uint64_t hi=iova+bytes;
    hi=(hi>config_.bytes-BlockAlign)?config_.bytes:alignUp(hi,BlockAlign);
    if(hi<=lo)return;
    const uint64_t span=hi-lo;
    if(trim_count_) {
        TrimRange &top=trim_ranges_[trim_count_-1u];
        const uint64_t top_end=top.iova+top.bytes;
        if(lo<=top_end && hi>=top.iova) {
            const uint64_t merged_lo=lo<top.iova?lo:top.iova;
            const uint64_t merged_hi=hi>top_end?hi:top_end;
            top.iova=merged_lo;
            top.bytes=merged_hi-merged_lo;
            return;
        }
    }
    if(trim_count_<MaxTrimRanges) {
        trim_ranges_[trim_count_++]={lo,span};
    } else {
        trim_sweep_=true;
    }
}
size_t GpuSpace::trimTables(uint64_t budget_us,uint64_t (*now_ns)(void))
{
    if(!attached_ || dead())return 0u;
    if(power_.begin && !power_.begin(power_.context))return 0u;
    auto readNowNs=[&]() -> uint64_t {
        if(now_ns)return now_ns();
#if !defined(ADRENO830_HOST_TEST) && !defined(MUYU_GPU_CORE_HOST_TEST)
        return a830AbsToNs(a830Now());
#else
        return 0ull;
#endif
    };
    uint64_t retired[TrimBatch];
    size_t n=0u,steps=0u;
    ArmSmmu4KStatus status=ArmSmmu4KSuccess;
    {
        GpuHeld held(lock_);
        if(dead() || (!trim_count_ && !trim_sweep_)) {
            if(power_.end)power_.end(power_.context);
            return 0u;
        }
        const uint64_t began_ns=readNowNs();
        const uint64_t budget_ns=budget_us*1000ull;
        auto spent=[&]() -> bool {
            if(n>=TrimBatch)return true;
            if(began_ns && budget_ns)return (readNowNs()-began_ns)>=budget_ns;
            return steps>=TrimMaxSteps;
        };
        auto runSlice=[&](uint64_t iova,uint64_t bytes) -> bool {
            ArmSmmu4KPagedPlan plan{};
            status=ArmSmmu4KPagedTrimRange(&space_,iova,bytes,retired+n,TrimBatch-n,&plan);
            ++steps;
            if(status)return false;
            n+=plan.retired;
            return !plan.kept_empty;
        };
        while(!status && trim_count_ && !spent()) {
            TrimRange &r=trim_ranges_[trim_count_-1u];
            const uint64_t slice=r.bytes>TrimSliceBytes?TrimSliceBytes:r.bytes;
            if(!runSlice(r.iova,slice))break;
            r.iova+=slice;r.bytes-=slice;
            if(!r.bytes)--trim_count_;
        }
        while(!status && trim_sweep_ && !spent()) {
            const uint64_t end=config_.pool_end?config_.pool_end:config_.bytes;
            if(trim_cursor_<config_.pool_start || trim_cursor_>=end)trim_cursor_=config_.pool_start;
            const uint64_t left=end-trim_cursor_;
            const uint64_t slice=left>TrimSliceBytes?TrimSliceBytes:left;
            if(!slice || !runSlice(trim_cursor_,slice))break;
            trim_cursor_+=slice;
            if(trim_cursor_>=end) {trim_sweep_=false;trim_cursor_=config_.pool_start;}
        }
        if(status)fail();
        if(!status && n) {
            /* Hold lock_ across TLBIASID + TLBSYNC -> Release so concurrent mapRuns() cannot
             * reuse an unlinked L2 slot before walk caches are flushed (ARMv8 BBM; lock order
             * lock_ -> tlbi_lock_ matches tableBbmSync). */
            invalidate(nullptr,true);
            ArmSmmu4KPagedRelease(&space_,retired,n);
            __atomic_fetch_add(&trimmed_tables_,n,__ATOMIC_RELAXED);
        }
    }
    if(power_.end)power_.end(power_.context);
    return status?0u:n;
}

bool GpuSpace::readable(uint32_t owner,uint64_t iova,uint64_t bytes)
{
    GpuHeld held(range_lock_);
    const size_t at=after(iova);
    if(at==count_)return false;
    const GpuRange &r=*ranges_[at];
    return __atomic_load_n(&r.mapped,__ATOMIC_ACQUIRE) && r.owner==owner &&
        iova>=r.iova && bytes<=r.bytes && iova-r.iova<=r.bytes-bytes;
}
uint32_t GpuSpace::ownerAt(uint64_t iova)
{
    GpuHeld held(range_lock_);
    const size_t at=after(iova);
    return at<count_ && ranges_[at]->iova<=iova?ranges_[at]->owner:0;
}
